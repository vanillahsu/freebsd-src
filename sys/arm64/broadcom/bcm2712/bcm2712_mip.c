/*-
 * SPDX-License-Identifier: ISC
 *
 * Copyright (c) 2025 Mark Kettenis <kettenis@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * MSI-X Interrupt Peripheral (MIP) of the Broadcom BCM2712.
 *
 * The MIP turns PCIe message writes into edge triggered GICv2 SPIs.  It plays
 * the same role as a GICv2m frame, so the interrupt sources are borrowed from
 * the GIC in the same way.
 *
 * Register programming derived from the OpenBSD bcmmip(4) driver.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/cpuset.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/proc.h>
#include <sys/rman.h>

#include <machine/bus.h>
#include <machine/intr.h>
#include <machine/resource.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <arm/arm/gic.h>
#include <arm/arm/gic_common.h>

#include "gic_if.h"
#include "msi_if.h"

#define	MIP_INT_CFGL_HOST	0x20
#define	MIP_INT_CFGH_HOST	0x30
#define	MIP_INT_MASKL_HOST	0x40
#define	MIP_INT_MASKH_HOST	0x50
#define	MIP_INT_MASKL_VPU	0x60
#define	MIP_INT_MASKH_VPU	0x70

/* A device may be granted at most this many MSI messages. */
#define	MIP_MSI_ALIGN		32

struct bcm2712_mip_softc {
	device_t	dev;
	device_t	gic;
	struct resource	*res;
	uint64_t	msi_addr;	/* PCI address messages are sent to */
	u_int		irq_start;	/* First GIC interrupt number */
	u_int		irq_count;
	u_int		msi_offset;	/* Message data of irq_start */
};

static struct ofw_compat_data compat_data[] = {
	{ "brcm,bcm2712-mip",	1 },
	{ NULL,			0 }
};

static int
bcm2712_mip_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "BCM2712 MSI-X interrupt peripheral");
	return (BUS_PROBE_DEFAULT);
}

static int
bcm2712_mip_attach(device_t dev)
{
	struct bcm2712_mip_softc *sc;
	struct arm_gic_softc *gic_sc;
	pcell_t ranges[5], offset;
	rman_res_t start, count;
	phandle_t node, xref;
	int error, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	node = ofw_bus_get_node(dev);

	/* <&gic GIC_SPI first-spi trigger count> */
	if (OF_getencprop(node, "msi-ranges", ranges, sizeof(ranges)) !=
	    sizeof(ranges) || ranges[1] != 0 || ranges[4] == 0) {
		device_printf(dev, "missing or unsupported msi-ranges\n");
		return (ENXIO);
	}
	offset = 0;
	OF_getencprop(node, "brcm,msi-offset", &offset, sizeof(offset));
	sc->msi_offset = offset;
	sc->irq_start = GIC_FIRST_SPI + ranges[2] + offset;
	sc->irq_count = ranges[4];

	sc->gic = OF_device_from_xref(ranges[0]);
	if (sc->gic == NULL) {
		device_printf(dev, "interrupt controller not found\n");
		return (ENXIO);
	}
	gic_sc = device_get_softc(sc->gic);
	if (sc->irq_start + sc->irq_count > gic_sc->nirqs) {
		device_printf(dev, "msi-ranges exceeds the %u interrupts of "
		    "the GIC\n", gic_sc->nirqs);
		return (ENXIO);
	}

	/*
	 * The second register range is the address as seen from the PCIe bus,
	 * it must not be mapped.
	 */
	error = bus_get_resource(dev, SYS_RES_MEMORY, 1, &start, &count);
	if (error != 0) {
		device_printf(dev, "no message address\n");
		return (error);
	}
	sc->msi_addr = start;

	rid = 0;
	sc->res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->res == NULL) {
		device_printf(dev, "cannot allocate memory resource\n");
		return (ENXIO);
	}

	/* Route everything to the host as edge triggered interrupts. */
	bus_write_4(sc->res, MIP_INT_MASKL_VPU, 0xffffffff);
	bus_write_4(sc->res, MIP_INT_MASKH_VPU, 0xffffffff);
	bus_write_4(sc->res, MIP_INT_CFGL_HOST, 0xffffffff);
	bus_write_4(sc->res, MIP_INT_CFGH_HOST, 0xffffffff);
	bus_write_4(sc->res, MIP_INT_MASKL_HOST, 0);
	bus_write_4(sc->res, MIP_INT_MASKH_HOST, 0);

	GIC_RESERVE_MSI_RANGE(sc->gic, sc->irq_start, sc->irq_count);

	xref = OF_xref_from_node(node);
	OF_device_register_xref(xref, dev);
	error = intr_msi_register(dev, xref);
	if (error != 0) {
		device_printf(dev, "cannot register MSI controller: %d\n",
		    error);
		return (error);
	}

	if (bootverbose)
		device_printf(dev, "using GIC interrupts %u to %u\n",
		    sc->irq_start, sc->irq_start + sc->irq_count - 1);
	return (0);
}

static int
bcm2712_mip_alloc_msix(device_t dev, device_t child, device_t *pic,
    struct intr_irqsrc **isrcp)
{
	struct bcm2712_mip_softc *sc;
	int error;

	sc = device_get_softc(dev);
	error = GIC_ALLOC_MSIX(sc->gic, sc->irq_start, sc->irq_count, isrcp);
	if (error != 0)
		return (error);

	*pic = dev;
	return (0);
}

static int
bcm2712_mip_release_msix(device_t dev, device_t child,
    struct intr_irqsrc *isrc)
{
	struct bcm2712_mip_softc *sc;

	sc = device_get_softc(dev);
	return (GIC_RELEASE_MSIX(sc->gic, isrc));
}

/*
 * pci(4) drops the upper half of the message address if the MSI capability of
 * the device has no room for it.  MSI-X always has 64 bit addresses.
 */
static bool
bcm2712_mip_can_reach(struct bcm2712_mip_softc *sc, device_t child)
{
	int cap;

	if (sc->msi_addr <= UINT32_MAX)
		return (true);
	if (pci_find_cap(child, PCIY_MSI, &cap) != 0)
		return (false);
	return ((pci_read_config(child, cap + PCIR_MSI_CTRL, 2) &
	    PCIM_MSICTRL_64BIT) != 0);
}

static int
bcm2712_mip_alloc_msi(device_t dev, device_t child, int count, int maxcount,
    device_t *pic, struct intr_irqsrc **srcs)
{
	struct bcm2712_mip_softc *sc;
	int error;

	sc = device_get_softc(dev);
	if (!bcm2712_mip_can_reach(sc, child)) {
		/* pci(4) retries with fewer messages, complain only once. */
		if (bootverbose && count == 1)
			device_printf(child,
			    "no 64 bit MSI addresses, MSI not available\n");
		return (ENXIO);
	}

	/* A single message has no alignment constraints. */
	if (count == 1)
		return (bcm2712_mip_alloc_msix(dev, child, pic, srcs));

	/*
	 * A device ORs the message number into the data, so the data of the
	 * first message has to be naturally aligned.  The GIC aligns the
	 * interrupt number, which is only the same thing if both are congruent.
	 */
	if (((sc->irq_start - sc->msi_offset) % MIP_MSI_ALIGN) != 0)
		return (ENXIO);

	error = GIC_ALLOC_MSI(sc->gic, sc->irq_start, sc->irq_count, count,
	    maxcount, srcs);
	if (error != 0)
		return (error);

	*pic = dev;
	return (0);
}

static int
bcm2712_mip_release_msi(device_t dev, device_t child, int count,
    struct intr_irqsrc **isrc)
{
	struct bcm2712_mip_softc *sc;

	sc = device_get_softc(dev);
	return (GIC_RELEASE_MSI(sc->gic, count, isrc));
}

static int
bcm2712_mip_map_msi(device_t dev, device_t child, struct intr_irqsrc *isrc,
    uint64_t *addr, uint32_t *data)
{
	struct bcm2712_mip_softc *sc;

	sc = device_get_softc(dev);

	*addr = sc->msi_addr;
	*data = arm_gic_isrc_irq(isrc) - sc->irq_start + sc->msi_offset;
	return (0);
}

static device_method_t bcm2712_mip_methods[] = {
	DEVMETHOD(device_probe,		bcm2712_mip_probe),
	DEVMETHOD(device_attach,	bcm2712_mip_attach),

	DEVMETHOD(msi_alloc_msi,	bcm2712_mip_alloc_msi),
	DEVMETHOD(msi_release_msi,	bcm2712_mip_release_msi),
	DEVMETHOD(msi_alloc_msix,	bcm2712_mip_alloc_msix),
	DEVMETHOD(msi_release_msix,	bcm2712_mip_release_msix),
	DEVMETHOD(msi_map_msi,		bcm2712_mip_map_msi),

	DEVMETHOD_END
};

DEFINE_CLASS_0(bcm2712_mip, bcm2712_mip_driver, bcm2712_mip_methods,
    sizeof(struct bcm2712_mip_softc));
EARLY_DRIVER_MODULE(bcm2712_mip, simplebus, bcm2712_mip_driver, 0, 0,
    BUS_PASS_INTERRUPT + BUS_PASS_ORDER_LATE);
