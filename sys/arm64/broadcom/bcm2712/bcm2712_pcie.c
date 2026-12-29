/*-
 * SPDX-License-Identifier: ISC
 *
 * Copyright (c) 2020, 2025 Mark Kettenis <kettenis@openbsd.org>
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
 * PCI Express host controller of the Broadcom BCM2712 (Raspberry Pi 5).
 *
 * There are three instances: pcie0 is unused, pcie1 is routed to the external
 * FFC connector and pcie2 connects the RP1 south bridge.
 *
 * Compared to the BCM2711 controller (bcm2838_pci.c) the bridge reset moved to
 * a reset controller, the debug register block moved, message signalled
 * interrupts are handled by an external controller (bcm2712_mip.c), and system
 * memory is not identity mapped on the bus side.  The latter is described by
 * the dma-ranges property and handled with a busdma tag offset.
 *
 * Hardware initialisation derived from the OpenBSD bcmpcie(4) driver.
 *
 * Loader tunables, where N is the number of the controller in the
 * documentation and not the unit number, which depends on what is enabled:
 *
 * hw.bcm2712_pcie.N.max_link_speed
 *	PCIe generation (1 to 3), overrides max-link-speed of the device tree.
 * hw.bcm2712_pcie.N.max_payload
 *	Raise the Max Payload Size to at most this many bytes (up to 512).
 *	The default 0 keeps the setting of the hardware.
 * hw.bcm2712_pcie.1.dma32
 *	Set to 1 for cards that cannot use 64-bit addresses for DMA, or whose
 *	driver does not.  This slows down all others, because data then has to
 *	be copied unless it is in the first 2 GB of the memory.
 * hw.bcm2712_pcie.1.link_retries
 *	How often to reset the card again if there is no link.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rman.h>
#include <sys/sysctl.h>

#include <machine/bus.h>
#include <machine/intr.h>
#include <machine/md_var.h>
#include <machine/resource.h>

#include <dev/hwreset/hwreset.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/ofw/ofw_pci.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/pci/pci_host_generic.h>
#include <dev/pci/pci_host_generic_fdt.h>
#include <dev/pci/pcib_private.h>

#include "pcib_if.h"

#define	PCIE_RC_CAP			0x00ac	/* PCIe capability */
#define	 PCIE_LINK_CTL2_SPEED_MASK	0x000f
#define	PCIE_RC_ID_VAL3			0x043c
#define	 PCIE_RC_ID_VAL3_CLASS_MASK	0x00ffffff
#define	PCIE_RC_LINK_CAP		0x04dc
#define	 PCIE_RC_LINK_CAP_SPEED_MASK	0x0000000f
#define	PCIE_RC_ROOT_CAP		0x04f8
#define	 PCIE_RC_ROOT_CAP_L1SS_MASK	(0x1f << 3)
#define	 PCIE_RC_ROOT_CAP_L1SS_OFF	(2 << 3)

#define	PCIE_RC_VDM_CTL1		0x0a0c	/* Vendors to match */
#define	PCIE_RC_VDM_CTL0		0x0a20
#define	 PCIE_RC_VDM_CTL0_ENABLED	(1 << 16)
#define	 PCIE_RC_VDM_CTL0_ANY_TAG	(1 << 17)
#define	 PCIE_RC_VDM_CTL0_ANY_VENDOR	(1 << 18)

#define	PCIE_RC_MDIO_ADDR		0x1100
#define	PCIE_RC_MDIO_WR_DATA		0x1104
#define	 PCIE_RC_MDIO_DONE		(1U << 31)
#define	PCIE_RC_PHY_CTL_15		0x184c
#define	 PCIE_RC_PHY_CTL_15_PM_CLK_MASK	0x000000ff
#define	 PCIE_RC_PHY_CTL_15_PM_CLK_54M	18	/* 18.52 ns */

#define	PCIE_MISC_CTRL			0x4008
#define	 PCIE_MISC_CTRL_RCB_64B		(1 << 7)
#define	 PCIE_MISC_CTRL_RCB_MPS		(1 << 10)
#define	 PCIE_MISC_CTRL_SCB_ACCESS_EN	(1 << 12)
#define	 PCIE_MISC_CTRL_CFG_READ_UR	(1 << 13)
#define	 PCIE_MISC_CTRL_BURST_MASK	(3 << 20)
#define	 PCIE_MISC_CTRL_BURST_512	(2 << 20)

/* CPU to PCI (outbound) windows. */
#define	PCIE_OUT_WINDOWS		4
#define	PCIE_OUT_PCI_LO(n)		(0x400c + (n) * 8)
#define	PCIE_OUT_PCI_HI(n)		(0x4010 + (n) * 8)
#define	PCIE_OUT_BASE_LIMIT(n)		(0x4070 + (n) * 4)
#define	PCIE_OUT_BASE_HI(n)		(0x4080 + (n) * 8)
#define	PCIE_OUT_LIMIT_HI(n)		(0x4084 + (n) * 8)

/* PCI to CPU (inbound) windows. */
#define	PCIE_IN_WINDOWS			3
#define	PCIE_IN_BAR_LO(n)		(0x402c + (n) * 8)
#define	 PCIE_IN_BAR_SIZE_MASK		0x1f
#define	PCIE_IN_BAR_HI(n)		(0x4030 + (n) * 8)
#define	PCIE_IN_REMAP_LO(n)		(0x40ac + (n) * 8)
#define	 PCIE_IN_REMAP_EN		(1 << 0)
#define	PCIE_IN_REMAP_HI(n)		(0x40b0 + (n) * 8)

#define	PCIE_MISC_RETRY_TIMEOUT		0x405c
#define	PCIE_MISC_PCIE_CTRL		0x4064
#define	 PCIE_MISC_PCIE_CTRL_PERSTB	(1 << 2)
#define	PCIE_MISC_PCIE_STATUS		0x4068
#define	 PCIE_MISC_PCIE_STATUS_PHY_UP	(1 << 4)
#define	 PCIE_MISC_PCIE_STATUS_DL_UP	(1 << 5)
#define	 PCIE_MISC_PCIE_STATUS_LINK_UP	\
    (PCIE_MISC_PCIE_STATUS_PHY_UP | PCIE_MISC_PCIE_STATUS_DL_UP)
#define	PCIE_MISC_UBUS_CTRL		0x40a4
#define	 PCIE_MISC_UBUS_REPLY_ERR_DIS	(1 << 13)
#define	 PCIE_MISC_UBUS_REPLY_DECERR_DIS (1 << 19)
#define	PCIE_MISC_UBUS_TIMEOUT		0x40a8
#define	PCIE_MISC_CTRL_1		0x40a0
#define	 PCIE_MISC_CTRL_1_VDM_QOS_EN	(1 << 5)
#define	PCIE_MISC_VDM_QOS_MAP_HI	0x4164
#define	PCIE_MISC_VDM_QOS_MAP_LO	0x4168
#define	PCIE_MISC_AXI_INTF_CTRL		0x416c
#define	 PCIE_MISC_AXI_MAX_REQUESTS_MASK 0x3f
#define	 PCIE_MISC_AXI_MAX_REQUESTS_15	15
/* The vendor's driver and OpenBSD disagree on the position of this bit. */
#define	 PCIE_MISC_AXI_QOS_PROPAGATION	(1 << 7)
#define	 PCIE_MISC_AXI_NO_QOS_GATING	(1 << 11)
#define	 PCIE_MISC_AXI_QOS_TIMING_FIX	(1 << 12)
#define	 PCIE_MISC_AXI_RCLK_QOS_FIX	(1 << 13)
#define	PCIE_MISC_AXI_READ_ERROR_DATA	0x4170

#define	PCIE_HARD_DEBUG			0x4304
#define	 PCIE_HARD_DEBUG_CLKREQ_DEBUG	(1 << 1)
#define	 PCIE_HARD_DEBUG_REFCLK_OVRD_EN	(1 << 16)
#define	 PCIE_HARD_DEBUG_REFCLK_OVRD	(1 << 20)
#define	 PCIE_HARD_DEBUG_L1SS_ENABLE	(1 << 21)
#define	 PCIE_HARD_DEBUG_SERDES_IDDQ	(1 << 27)
#define	 PCIE_HARD_DEBUG_CLKREQ_MASK	\
    (PCIE_HARD_DEBUG_CLKREQ_DEBUG | PCIE_HARD_DEBUG_REFCLK_OVRD_EN | \
    PCIE_HARD_DEBUG_REFCLK_OVRD | PCIE_HARD_DEBUG_L1SS_ENABLE)

/* Window into the configuration space of devices below the root port. */
#define	PCIE_EXT_CFG_DATA		0x8000
#define	PCIE_EXT_CFG_INDEX		0x9000

/* UBUS (750 MHz) clocks; the retry timeout has to be the shorter one. */
#define	UBUS_TIMEOUT_250MS		0x0b2d0000
#define	RETRY_TIMEOUT_240MS		0x0aba0000

#define	MDIO_SET_ADDR			0x1f

#define	PCIE_EXTERNAL_INDEX		1	/* The one with a connector */
#define	PCIE_LINK_RETRIES		2
#define	PCIE_QOS_CLASSES		8	/* 4 bits for each */
#define	PCIE_RETRY_PERST_MS		100
#define	PCIE_MAX_PERST_MS		1000

/* Leaves room for the BARs below 4 GB. */
#define	PCIE_DMA32_SIZE			0x80000000ul

struct bcm2712_pcie_dma_range {
	uint64_t	pci_base;
	uint64_t	phys_base;
	uint64_t	size;
};

struct bcm2712_pcie_softc {
	struct generic_pcie_fdt_softc base;
	device_t		dev;
	struct mtx		config_mtx;
	hwreset_t		rst_rescal;
	hwreset_t		rst_bridge;
	struct bcm2712_pcie_dma_range dma_ranges[PCIE_IN_WINDOWS];
	int			ndma_ranges;
	struct resource		*dma_holes[MAX_RANGES_TUPLES]; /* Not for BARs */
	struct sysctl_ctx_list	sysctl_ctx;
	int			index;		/* Controller number */
	int			max_speed;	/* 0 if not limited */
	bool			speed_retry;	/* Try lower speeds as well */
	int			link_retries;	/* Per speed */
	int			perst_ms;	/* Reset time with clock */
};

static struct ofw_compat_data compat_data[] = {
	{ "brcm,bcm2712-pcie",	1 },
	{ NULL,			0 }
};

static uint32_t
bcm2712_pcie_rd4(struct bcm2712_pcie_softc *sc, bus_size_t reg)
{
	return (le32toh(bus_read_4(sc->base.base.res, reg)));
}

static void
bcm2712_pcie_wr4(struct bcm2712_pcie_softc *sc, bus_size_t reg, uint32_t val)
{
	bus_write_4(sc->base.base.res, reg, htole32(val));
}

static void
bcm2712_pcie_mod4(struct bcm2712_pcie_softc *sc, bus_size_t reg, uint32_t clr,
    uint32_t set)
{
	bcm2712_pcie_wr4(sc, reg, (bcm2712_pcie_rd4(sc, reg) & ~clr) | set);
}

static int
bcm2712_pcie_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "BCM2712 PCI-express controller");
	return (BUS_PROBE_DEFAULT);
}

static bool
bcm2712_pcie_link_up(struct bcm2712_pcie_softc *sc)
{
	return ((bcm2712_pcie_rd4(sc, PCIE_MISC_PCIE_STATUS) &
	    PCIE_MISC_PCIE_STATUS_LINK_UP) == PCIE_MISC_PCIE_STATUS_LINK_UP);
}

static bool
bcm2712_pcie_tunable(struct bcm2712_pcie_softc *sc, const char *name, int *val)
{
	char path[64];

	snprintf(path, sizeof(path), "hw.bcm2712_pcie.%d.%s", sc->index, name);
	return (TUNABLE_INT_FETCH(path, val) != 0);
}

/*
 * Configuration space.
 */
static bool
bcm2712_pcie_config_valid(struct bcm2712_pcie_softc *sc, u_int bus, u_int slot,
    u_int func, u_int reg)
{
	if (bus < sc->base.base.bus_start || bus > sc->base.base.bus_end)
		return (false);
	if (slot > PCI_SLOTMAX || func > PCI_FUNCMAX || reg > PCIE_REGMAX)
		return (false);

	/* The root bus only holds the root port. */
	if (bus == sc->base.base.bus_start)
		return (slot == 0 && func == 0);

	/* Forwarding a request without a link results in a bus error. */
	return (bcm2712_pcie_link_up(sc));
}

static bus_size_t
bcm2712_pcie_config_select(struct bcm2712_pcie_softc *sc, u_int bus,
    u_int slot, u_int func, u_int reg)
{
	mtx_assert(&sc->config_mtx, MA_OWNED);

	if (bus == sc->base.base.bus_start)
		return (reg);

	bcm2712_pcie_wr4(sc, PCIE_EXT_CFG_INDEX,
	    PCIE_ADDR_OFFSET(bus, slot, func, 0));
	return (PCIE_EXT_CFG_DATA + reg);
}

static uint32_t
bcm2712_pcie_read_config(device_t dev, u_int bus, u_int slot, u_int func,
    u_int reg, int bytes)
{
	struct bcm2712_pcie_softc *sc;
	struct resource *res;
	bus_size_t offset;
	uint32_t data;

	sc = device_get_softc(dev);
	if (!bcm2712_pcie_config_valid(sc, bus, slot, func, reg))
		return (~0U);

	res = sc->base.base.res;
	mtx_lock_spin(&sc->config_mtx);
	offset = bcm2712_pcie_config_select(sc, bus, slot, func, reg);
	switch (bytes) {
	case 1:
		data = bus_read_1(res, offset);
		break;
	case 2:
		data = le16toh(bus_read_2(res, offset));
		break;
	case 4:
		data = le32toh(bus_read_4(res, offset));
		break;
	default:
		data = ~0U;
		break;
	}
	mtx_unlock_spin(&sc->config_mtx);

	return (data);
}

static void
bcm2712_pcie_write_config(device_t dev, u_int bus, u_int slot, u_int func,
    u_int reg, uint32_t val, int bytes)
{
	struct bcm2712_pcie_softc *sc;
	struct resource *res;
	bus_size_t offset;

	sc = device_get_softc(dev);
	if (!bcm2712_pcie_config_valid(sc, bus, slot, func, reg))
		return;

	res = sc->base.base.res;
	mtx_lock_spin(&sc->config_mtx);
	offset = bcm2712_pcie_config_select(sc, bus, slot, func, reg);
	switch (bytes) {
	case 1:
		bus_write_1(res, offset, val);
		break;
	case 2:
		bus_write_2(res, offset, htole16(val));
		break;
	case 4:
		bus_write_4(res, offset, htole32(val));
		break;
	default:
		break;
	}
	mtx_unlock_spin(&sc->config_mtx);
}

/*
 * Address translation.
 */
static int
bcm2712_pcie_parse_dma_ranges(struct bcm2712_pcie_softc *sc)
{
	struct bcm2712_pcie_dma_range *range;
	pcell_t *cells, *p, acells, pacells, scells;
	phandle_t node;
	ssize_t ncells;
	int i, tuple;

	node = ofw_bus_get_node(sc->dev);
	acells = 3;
	OF_getencprop(node, "#address-cells", &acells, sizeof(acells));
	scells = 2;
	OF_getencprop(node, "#size-cells", &scells, sizeof(scells));
	pacells = 2;
	OF_getencprop(OF_parent(node), "#address-cells", &pacells,
	    sizeof(pacells));
	if (acells != 3 || pacells != 2 || scells != 2) {
		device_printf(sc->dev, "unsupported dma-ranges format\n");
		return (ENXIO);
	}

	tuple = acells + pacells + scells;
	ncells = OF_getencprop_alloc_multi(node, "dma-ranges", sizeof(*cells),
	    (void **)&cells);
	if (ncells <= 0) {
		device_printf(sc->dev, "missing dma-ranges\n");
		return (ENXIO);
	}

	for (i = 0, p = cells; i < ncells / tuple; i++, p += tuple) {
		if (i == PCIE_IN_WINDOWS) {
			device_printf(sc->dev,
			    "too many dma-ranges, ignoring the last %zd\n",
			    ncells / tuple - i);
			break;
		}
		range = &sc->dma_ranges[i];
		range->pci_base = (uint64_t)p[1] << 32 | p[2];
		range->phys_base = (uint64_t)p[3] << 32 | p[4];
		range->size = (uint64_t)p[5] << 32 | p[6];
		sc->ndma_ranges++;
	}
	OF_prop_free(cells);
	return (0);
}

static void
bcm2712_pcie_release_dma(struct bcm2712_pcie_softc *sc)
{
	int i;

	for (i = 0; i < nitems(sc->dma_holes); i++) {
		if (sc->dma_holes[i] != NULL)
			rman_release_resource(sc->dma_holes[i]);
		sc->dma_holes[i] = NULL;
	}
}

/*
 * Keep the BARs away from the addresses that lead to the memory.  That is
 * only possible below 4 GB, and only where the DT has space for BARs.
 */
static int
bcm2712_pcie_reserve_dma(struct bcm2712_pcie_softc *sc,
    const struct bcm2712_pcie_dma_range *range)
{
	struct pcie_range *r;
	uint64_t end, start;
	int i;

	for (i = 0; i < MAX_RANGES_TUPLES; i++) {
		r = &sc->base.base.ranges[i];
		if (r->size == 0 || (FLAG_TYPE(r->flags) != FLAG_TYPE_MEM &&
		    FLAG_TYPE(r->flags) != FLAG_TYPE_PMEM))
			continue;
		start = MAX(range->pci_base, r->pci_base);
		end = MIN(MIN(range->pci_base + range->size, 1ul << 32),
		    r->pci_base + r->size);
		if (start >= end)
			continue;
		sc->dma_holes[i] = rman_reserve_resource(
		    FLAG_TYPE(r->flags) == FLAG_TYPE_PMEM ?
		    &sc->base.base.pmem_rman : &sc->base.base.mem_rman,
		    start, end - 1, end - start, 0, sc->dev);
		if (sc->dma_holes[i] == NULL) {
			device_printf(sc->dev, "cannot reserve DMA window\n");
			return (ENXIO);
		}
	}
	return (0);
}

/* Restrict DMA to the start of the memory, everything else is bounced. */
static int
bcm2712_pcie_limit_dma(struct bcm2712_pcie_softc *sc,
    const struct bcm2712_pcie_dma_range *range)
{
	bus_dma_tag_t dmat;
	int error;

	error = bus_dma_tag_create(bus_get_dma_tag(sc->dev), 1, 0,
	    range->size - 1, BUS_SPACE_MAXADDR, NULL, NULL, BUS_SPACE_MAXSIZE,
	    BUS_SPACE_UNRESTRICTED, BUS_SPACE_MAXSIZE,
	    sc->base.base.coherent ? BUS_DMA_COHERENT : 0, NULL, NULL, &dmat);
	if (error != 0) {
		device_printf(sc->dev, "cannot create DMA tag: %d\n", error);
		return (error);
	}
	bus_dma_tag_destroy(sc->base.base.dmat);
	sc->base.base.dmat = dmat;
	device_printf(sc->dev, "DMA is limited to the first %ju MB\n",
	    (uintmax_t)range->size >> 20);
	return (0);
}

/*
 * System memory starts at physical address 0.  Tell busdma where the bus side
 * of that window is.
 */
static int
bcm2712_pcie_setup_dma_offset(struct bcm2712_pcie_softc *sc)
{
	struct bcm2712_pcie_dma_range *range;
	int dma32, error, i;

	dma32 = 0;
	if (sc->index == PCIE_EXTERNAL_INDEX)
		bcm2712_pcie_tunable(sc, "dma32", &dma32);

	for (i = 0; i < sc->ndma_ranges; i++) {
		range = &sc->dma_ranges[i];
		if (range->phys_base != 0 || range->size == 0)
			continue;
		if (dma32 != 0) {
			range->pci_base = 0;
			range->size = MIN(range->size, PCIE_DMA32_SIZE);
		}
		error = bcm2712_pcie_reserve_dma(sc, range);
		if (error != 0)
			return (error);
		if (dma32 != 0 || range->size < ptoa((vm_paddr_t)Maxmem)) {
			error = bcm2712_pcie_limit_dma(sc, range);
			if (error != 0)
				return (error);
		}
		bus_dma_tag_set_offset(sc->base.base.dmat, range->pci_base);
		return (0);
	}
	device_printf(sc->dev, "no dma-range for system memory\n");
	return (ENXIO);
}

/* Encode the size of an inbound window, 0 disables it. */
static uint32_t
bcm2712_pcie_encode_size(uint64_t size)
{
	int shift;

	shift = flsll(size - 1);
	if (shift >= 12 && shift <= 15)
		return (0x1c + shift - 12);	/* 4 KB to 32 KB */
	if (shift >= 16 && shift <= 36)
		return (shift - 15);		/* 64 KB to 64 GB */
	return (0);
}

static void
bcm2712_pcie_setup_inbound(struct bcm2712_pcie_softc *sc)
{
	struct bcm2712_pcie_dma_range *range;
	int i;

	for (i = 0; i < PCIE_IN_WINDOWS; i++) {
		if (i >= sc->ndma_ranges) {
			bcm2712_pcie_wr4(sc, PCIE_IN_BAR_LO(i), 0);
			bcm2712_pcie_wr4(sc, PCIE_IN_BAR_HI(i), 0);
			bcm2712_pcie_wr4(sc, PCIE_IN_REMAP_LO(i), 0);
			bcm2712_pcie_wr4(sc, PCIE_IN_REMAP_HI(i), 0);
			continue;
		}
		range = &sc->dma_ranges[i];
		bcm2712_pcie_wr4(sc, PCIE_IN_BAR_LO(i),
		    ((uint32_t)range->pci_base & ~PCIE_IN_BAR_SIZE_MASK) |
		    bcm2712_pcie_encode_size(range->size));
		bcm2712_pcie_wr4(sc, PCIE_IN_BAR_HI(i), range->pci_base >> 32);
		bcm2712_pcie_wr4(sc, PCIE_IN_REMAP_LO(i),
		    ((uint32_t)range->phys_base & ~PAGE_MASK) |
		    PCIE_IN_REMAP_EN);
		bcm2712_pcie_wr4(sc, PCIE_IN_REMAP_HI(i),
		    range->phys_base >> 32);
	}
}

static void
bcm2712_pcie_setup_outbound(struct bcm2712_pcie_softc *sc)
{
	struct pcie_range *range;
	uint64_t base, limit;
	int i, win;

	for (i = 0, win = 0; i < MAX_RANGES_TUPLES; i++) {
		range = &sc->base.base.ranges[i];
		if (range->size == 0 ||
		    FLAG_TYPE(range->flags) == FLAG_TYPE_IO)
			continue;
		if (win == PCIE_OUT_WINDOWS) {
			device_printf(sc->dev, "too many outbound windows\n");
			break;
		}

		/* The CPU side has a granularity of 1 MB. */
		base = range->phys_base >> 20;
		limit = (range->phys_base + range->size - 1) >> 20;
		bcm2712_pcie_wr4(sc, PCIE_OUT_PCI_LO(win), range->pci_base);
		bcm2712_pcie_wr4(sc, PCIE_OUT_PCI_HI(win),
		    range->pci_base >> 32);
		bcm2712_pcie_wr4(sc, PCIE_OUT_BASE_LIMIT(win),
		    (limit & 0xfff) << 20 | (base & 0xfff) << 4);
		bcm2712_pcie_wr4(sc, PCIE_OUT_BASE_HI(win), base >> 12);
		bcm2712_pcie_wr4(sc, PCIE_OUT_LIMIT_HI(win), limit >> 12);
		win++;
	}
}

/*
 * Hardware initialisation.
 */
static int
bcm2712_pcie_mdio_write(struct bcm2712_pcie_softc *sc, uint16_t addr,
    uint16_t data)
{
	int i;

	bcm2712_pcie_wr4(sc, PCIE_RC_MDIO_ADDR, addr);
	bcm2712_pcie_rd4(sc, PCIE_RC_MDIO_ADDR);
	bcm2712_pcie_wr4(sc, PCIE_RC_MDIO_WR_DATA, PCIE_RC_MDIO_DONE | data);
	for (i = 0; i < 10; i++) {
		if ((bcm2712_pcie_rd4(sc, PCIE_RC_MDIO_WR_DATA) &
		    PCIE_RC_MDIO_DONE) == 0)
			return (0);
		DELAY(10);
	}
	return (ETIMEDOUT);
}

/* Run the PHY PLL from the 54 MHz crystal. */
static int
bcm2712_pcie_setup_refclk(struct bcm2712_pcie_softc *sc)
{
	static const struct {
		uint16_t addr;
		uint16_t data;
	} regs[] = {
		{ MDIO_SET_ADDR, 0x1600 },
		{ 0x16, 0x50b9 },
		{ 0x17, 0xbda1 },
		{ 0x18, 0x0094 },
		{ 0x19, 0x97b4 },
		{ 0x1b, 0x5030 },
		{ 0x1c, 0x5030 },
		{ 0x1e, 0x0007 },
	};
	int error, i;

	for (i = 0; i < nitems(regs); i++) {
		error = bcm2712_pcie_mdio_write(sc, regs[i].addr,
		    regs[i].data);
		if (error != 0)
			return (error);
	}
	DELAY(100);

	bcm2712_pcie_mod4(sc, PCIE_RC_PHY_CTL_15,
	    PCIE_RC_PHY_CTL_15_PM_CLK_MASK, PCIE_RC_PHY_CTL_15_PM_CLK_54M);
	return (0);
}

static void
bcm2712_pcie_setup_clkreq(struct bcm2712_pcie_softc *sc)
{
	char mode[16];
	uint32_t val;

	strlcpy(mode, "default", sizeof(mode));
	if (OF_getprop(ofw_bus_get_node(sc->dev), "brcm,clkreq-mode", mode,
	    sizeof(mode)) > 0)
		mode[sizeof(mode) - 1] = '\0';

	if (strcmp(mode, "default") == 0)
		val = PCIE_HARD_DEBUG_L1SS_ENABLE;
	else if (strcmp(mode, "no-l1ss") == 0)
		val = PCIE_HARD_DEBUG_CLKREQ_DEBUG;
	else	/* "safe": always drive the reference clock. */
		val = PCIE_HARD_DEBUG_REFCLK_OVRD |
		    PCIE_HARD_DEBUG_REFCLK_OVRD_EN;

	/* Do not advertise L1 substates that cannot work. */
	if ((val & PCIE_HARD_DEBUG_L1SS_ENABLE) == 0)
		bcm2712_pcie_mod4(sc, PCIE_RC_ROOT_CAP,
		    PCIE_RC_ROOT_CAP_L1SS_MASK, PCIE_RC_ROOT_CAP_L1SS_OFF);

	bcm2712_pcie_mod4(sc, PCIE_HARD_DEBUG, PCIE_HARD_DEBUG_CLKREQ_MASK,
	    val);
}

/*
 * The device tree has a priority for the memory accesses of each traffic class
 * of the RP1.  Its camera receiver loses data if these have to wait too long.
 */
static void
bcm2712_pcie_setup_vdm_qos(struct bcm2712_pcie_softc *sc)
{
	uint8_t prio[PCIE_QOS_CLASSES];
	uint32_t map;
	int enable, i;

	bcm2712_pcie_mod4(sc, PCIE_MISC_CTRL_1, PCIE_MISC_CTRL_1_VDM_QOS_EN,
	    0);
	enable = 1;
	(void)bcm2712_pcie_tunable(sc, "vdm_qos", &enable);
	if (enable == 0 || OF_getprop(ofw_bus_get_node(sc->dev),
	    "brcm,vdm-qos-map", prio, sizeof(prio)) != sizeof(prio))
		return;

	map = 0;
	for (i = 0; i < PCIE_QOS_CLASSES; i++)
		map |= (uint32_t)(prio[i] & 0xf) << (i * 4);
	/* The same with and without a request for a higher priority. */
	bcm2712_pcie_wr4(sc, PCIE_MISC_VDM_QOS_MAP_LO, map);
	bcm2712_pcie_wr4(sc, PCIE_MISC_VDM_QOS_MAP_HI, map);
	bcm2712_pcie_wr4(sc, PCIE_RC_VDM_CTL1, 0);
	bcm2712_pcie_mod4(sc, PCIE_RC_VDM_CTL0, 0, PCIE_RC_VDM_CTL0_ENABLED |
	    PCIE_RC_VDM_CTL0_ANY_TAG | PCIE_RC_VDM_CTL0_ANY_VENDOR);
	bcm2712_pcie_mod4(sc, PCIE_MISC_CTRL_1, 0,
	    PCIE_MISC_CTRL_1_VDM_QOS_EN);
	if (bootverbose)
		device_printf(sc->dev, "priorities of memory accesses 0x%08x\n",
		    map);
}

/*
 * Avoid inbound requests being starved by getting the lowest priority.
 */
static void
bcm2712_pcie_setup_qos(struct bcm2712_pcie_softc *sc)
{
	bcm2712_pcie_mod4(sc, PCIE_MISC_AXI_INTF_CTRL,
	    PCIE_MISC_AXI_QOS_PROPAGATION,
	    PCIE_MISC_AXI_RCLK_QOS_FIX | PCIE_MISC_AXI_QOS_TIMING_FIX |
	    PCIE_MISC_AXI_NO_QOS_GATING);

	/*
	 * The fix is missing if its bit cannot be set, limit the number of
	 * outstanding requests instead.
	 */
	if ((bcm2712_pcie_rd4(sc, PCIE_MISC_AXI_INTF_CTRL) &
	    PCIE_MISC_AXI_QOS_TIMING_FIX) == 0)
		bcm2712_pcie_mod4(sc, PCIE_MISC_AXI_INTF_CTRL,
		    PCIE_MISC_AXI_MAX_REQUESTS_MASK,
		    PCIE_MISC_AXI_MAX_REQUESTS_15);

	bcm2712_pcie_setup_vdm_qos(sc);
}

static void
bcm2712_pcie_get_max_speed(struct bcm2712_pcie_softc *sc)
{
	pcell_t prop;
	int speed;

	if (OF_getencprop(ofw_bus_get_node(sc->dev), "max-link-speed", &prop,
	    sizeof(prop)) > 0 && prop >= 1 && prop <= 3)
		sc->max_speed = prop;

	if (bcm2712_pcie_tunable(sc, "max_link_speed", &speed)) {
		if (speed >= 1 && speed <= 3) {
			sc->max_speed = speed;
			sc->speed_retry = true;
		} else
			device_printf(sc->dev,
			    "ignoring invalid max_link_speed %d\n", speed);
	}

	/* Generation 3 is beyond what the board is specified for. */
	if (sc->max_speed > 2)
		sc->speed_retry = true;
}

static void
bcm2712_pcie_limit_speed(struct bcm2712_pcie_softc *sc, int speed)
{
	uint32_t val;

	bcm2712_pcie_mod4(sc, PCIE_RC_LINK_CAP, PCIE_RC_LINK_CAP_SPEED_MASK,
	    speed);
	val = le16toh(bus_read_2(sc->base.base.res,
	    PCIE_RC_CAP + PCIER_LINK_CTL2));
	val = (val & ~PCIE_LINK_CTL2_SPEED_MASK) | speed;
	bus_write_2(sc->base.base.res, PCIE_RC_CAP + PCIER_LINK_CTL2,
	    htole16(val));
}

/* Only for the external connector, the RP1 is known to work. */
static void
bcm2712_pcie_get_retries(struct bcm2712_pcie_softc *sc)
{
	pcell_t prop;
	int val;

	if (sc->index != PCIE_EXTERNAL_INDEX)
		return;
	sc->link_retries = PCIE_LINK_RETRIES;
	if (bcm2712_pcie_tunable(sc, "link_retries", &val))
		sc->link_retries = MIN(MAX(val, 0), 10);
	/* Set by the vendor's dtparam pciex1_tperst_clk_ms. */
	if (OF_getencprop(ofw_bus_get_node(sc->dev), "brcm,tperst-clk-ms",
	    &prop, sizeof(prop)) > 0)
		sc->perst_ms = MIN(prop, PCIE_MAX_PERST_MS);
}

static int
bcm2712_pcie_reset(struct bcm2712_pcie_softc *sc)
{
	int error;

	error = hwreset_assert(sc->rst_rescal);
	if (error != 0) {
		device_printf(sc->dev, "PHY calibration failed: %d\n", error);
		return (error);
	}
	hwreset_deassert(sc->rst_rescal);

	/* Hold the device in reset while the bridge is reinitialised. */
	bcm2712_pcie_mod4(sc, PCIE_MISC_PCIE_CTRL, PCIE_MISC_PCIE_CTRL_PERSTB,
	    0);

	error = hwreset_assert(sc->rst_bridge);
	if (error == 0) {
		DELAY(200);
		error = hwreset_deassert(sc->rst_bridge);
	}
	if (error != 0) {
		device_printf(sc->dev, "bridge reset failed: %d\n", error);
		return (error);
	}

	bcm2712_pcie_mod4(sc, PCIE_HARD_DEBUG, PCIE_HARD_DEBUG_SERDES_IDDQ, 0);
	DELAY(200);
	return (0);
}

/* Release the device from reset and wait for the link. */
static bool
bcm2712_pcie_train(struct bcm2712_pcie_softc *sc)
{
	int i;

	/* Give the device the time mandated by the spec. */
	bcm2712_pcie_mod4(sc, PCIE_MISC_PCIE_CTRL, 0,
	    PCIE_MISC_PCIE_CTRL_PERSTB);
	pause_sbt("bcmpcie", 100 * SBT_1MS, 0, C_PREL(1));

	for (i = 0; !bcm2712_pcie_link_up(sc); i++) {
		if (i == 100)
			return (false);
		DELAY(1000);
	}

	/*
	 * The link comes up at generation 1 and changes the speed afterwards.
	 * Check that it survives the equalisation done for generation 3.
	 */
	if (sc->max_speed > 2) {
		pause_sbt("bcmpcie", 100 * SBT_1MS, 0, C_PREL(1));
		return (bcm2712_pcie_link_up(sc));
	}
	return (true);
}

static int
bcm2712_pcie_init_hw(struct bcm2712_pcie_softc *sc)
{
	int error, retries;

	error = bcm2712_pcie_reset(sc);
	if (error != 0)
		return (error);

	bcm2712_pcie_mod4(sc, PCIE_MISC_CTRL, PCIE_MISC_CTRL_BURST_MASK,
	    PCIE_MISC_CTRL_BURST_512 | PCIE_MISC_CTRL_SCB_ACCESS_EN |
	    PCIE_MISC_CTRL_CFG_READ_UR | PCIE_MISC_CTRL_RCB_64B |
	    PCIE_MISC_CTRL_RCB_MPS);

	bcm2712_pcie_setup_inbound(sc);
	bcm2712_pcie_setup_outbound(sc);

	/* The controller identifies as an endpoint by default. */
	bcm2712_pcie_mod4(sc, PCIE_RC_ID_VAL3, PCIE_RC_ID_VAL3_CLASS_MASK,
	    PCIC_BRIDGE << 16 | PCIS_BRIDGE_PCI << 8);

	/*
	 * Return all ones for failed reads instead of raising an external
	 * abort, as is expected for probing the configuration space.
	 */
	bcm2712_pcie_mod4(sc, PCIE_MISC_UBUS_CTRL, 0,
	    PCIE_MISC_UBUS_REPLY_ERR_DIS | PCIE_MISC_UBUS_REPLY_DECERR_DIS);
	bcm2712_pcie_wr4(sc, PCIE_MISC_AXI_READ_ERROR_DATA, 0xffffffff);
	bcm2712_pcie_wr4(sc, PCIE_MISC_UBUS_TIMEOUT, UBUS_TIMEOUT_250MS);
	bcm2712_pcie_wr4(sc, PCIE_MISC_RETRY_TIMEOUT, RETRY_TIMEOUT_240MS);
	bcm2712_pcie_setup_qos(sc);

	error = bcm2712_pcie_setup_refclk(sc);
	if (error != 0) {
		device_printf(sc->dev, "cannot set up the reference clock\n");
		return (error);
	}
	bcm2712_pcie_get_max_speed(sc);
	if (sc->max_speed != 0)
		bcm2712_pcie_limit_speed(sc, sc->max_speed);

	/* The device may not request the clock before the link is up. */
	bcm2712_pcie_mod4(sc, PCIE_HARD_DEBUG, PCIE_HARD_DEBUG_CLKREQ_MASK,
	    PCIE_HARD_DEBUG_REFCLK_OVRD | PCIE_HARD_DEBUG_REFCLK_OVRD_EN);

	bcm2712_pcie_get_retries(sc);
	if (sc->perst_ms != 0)
		pause_sbt("bcmpcie", sc->perst_ms * SBT_1MS, 0, C_PREL(1));

	/* Some devices need more than one attempt, or a longer reset. */
	retries = sc->link_retries;
	while (!bcm2712_pcie_train(sc)) {
		if (retries > 0)
			retries--;
		else if (sc->speed_retry && sc->max_speed > 1) {
			device_printf(sc->dev,
			    "no link at generation %d, trying %d\n",
			    sc->max_speed, sc->max_speed - 1);
			sc->max_speed--;
			bcm2712_pcie_limit_speed(sc, sc->max_speed);
			retries = sc->link_retries;
		} else
			goto nolink;
		bcm2712_pcie_mod4(sc, PCIE_MISC_PCIE_CTRL,
		    PCIE_MISC_PCIE_CTRL_PERSTB, 0);
		pause_sbt("bcmpcie", MAX(sc->perst_ms, PCIE_RETRY_PERST_MS) *
		    SBT_1MS, 0, C_PREL(1));
	}
	bcm2712_pcie_setup_clkreq(sc);
	return (0);

nolink:
	device_printf(sc->dev, "no link, nothing connected?\n");
	return (ENXIO);
}

/*
 * The forwarding windows of the root port have undefined contents.  Close them
 * so that pcib(4) sizes them according to the needs of the devices.
 */
static void
bcm2712_pcie_close_windows(device_t dev, u_int bus)
{
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_IOBASEL_1, 0xf0, 1);
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_IOLIMITL_1, 0, 1);
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_MEMBASE_1, 0xfff0, 2);
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_MEMLIMIT_1, 0, 2);
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_PMBASEL_1, 0xfff0, 2);
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_PMLIMITL_1, 0, 2);
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_PMBASEH_1, 0, 4);
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_PMLIMITH_1, 0, 4);
}

/*
 * Return the encoded Max Payload Size supported by all functions of the device
 * below the root port, or -1 if any of them is not a plain endpoint.
 */
static int
bcm2712_pcie_endpoint_mps(device_t dev, u_int bus)
{
	uint32_t hdrtype, type;
	u_int func, maxfunc, ptr;
	int i, mps;

	mps = PCIEM_CAP_MAX_PAYLOAD;
	maxfunc = 0;
	for (func = 0; func <= maxfunc; func++) {
		if (bcm2712_pcie_read_config(dev, bus, 0, func, PCIR_VENDOR,
		    2) == PCIV_INVALID) {
			if (func == 0)
				return (-1);
			continue;
		}
		hdrtype = bcm2712_pcie_read_config(dev, bus, 0, func,
		    PCIR_HDRTYPE, 1);
		if ((hdrtype & PCIM_HDRTYPE) != PCIM_HDRTYPE_NORMAL)
			return (-1);
		if (func == 0 && (hdrtype & PCIM_MFDEV) != 0)
			maxfunc = PCI_FUNCMAX;
		if ((bcm2712_pcie_read_config(dev, bus, 0, func, PCIR_STATUS,
		    2) & PCIM_STATUS_CAPPRESENT) == 0)
			return (-1);

		/* The list may be corrupt, there is only room for 48 entries. */
		ptr = bcm2712_pcie_read_config(dev, bus, 0, func, PCIR_CAP_PTR,
		    1) & ~3;
		for (i = 0; i < 48 && ptr >= 0x40; i++) {
			if (bcm2712_pcie_read_config(dev, bus, 0, func,
			    ptr + PCICAP_ID, 1) == PCIY_EXPRESS)
				break;
			ptr = bcm2712_pcie_read_config(dev, bus, 0, func,
			    ptr + PCICAP_NEXTPTR, 1) & ~3;
		}
		if (i == 48 || ptr < 0x40)
			return (-1);

		type = bcm2712_pcie_read_config(dev, bus, 0, func,
		    ptr + PCIER_FLAGS, 2) & PCIEM_FLAGS_TYPE;
		if (type != PCIEM_TYPE_ENDPOINT &&
		    type != PCIEM_TYPE_LEGACY_ENDPOINT)
			return (-1);
		mps = imin(mps, bcm2712_pcie_read_config(dev, bus, 0, func,
		    ptr + PCIER_DEVICE_CAP, 2) & PCIEM_CAP_MAX_PAYLOAD);
	}
	return (mps);
}

/*
 * pci(4) only ever lowers the Max Payload Size of a root port, so it has to be
 * raised before the bus is enumerated.  pci(4) then configures the endpoint to
 * match.  It cannot do that for a hierarchy with a switch, where a device could
 * be left with a smaller size than what the root port sends.
 */
static void
bcm2712_pcie_setup_mps(struct bcm2712_pcie_softc *sc)
{
	device_t dev;
	size_t len;
	uint32_t buses, ctl;
	u_int bus;
	int limit, mps;
	bool tune;

	limit = 0;
	bcm2712_pcie_tunable(sc, "max_payload", &limit);
	if (limit == 0)
		return;
	dev = sc->dev;
	if (limit < 128 || limit > 512 || !powerof2(limit)) {
		device_printf(dev, "ignoring invalid max_payload %d\n", limit);
		return;
	}

	tune = false;
	len = sizeof(tune);
	if (kernel_sysctlbyname(curthread, "hw.pci.enable_mps_tune", &tune,
	    &len, NULL, 0, NULL, 0) != 0 || !tune) {
		device_printf(dev,
		    "ignoring max_payload, hw.pci.enable_mps_tune is off\n");
		return;
	}

	/* The bus has no number yet, assign one for the time being. */
	bus = sc->base.base.bus_start;
	buses = bcm2712_pcie_read_config(dev, bus, 0, 0, PCIR_PRIBUS_1, 4);
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_PRIBUS_1,
	    (buses & 0xff000000) | (bus + 1) << 16 | (bus + 1) << 8 | bus, 4);
	mps = bcm2712_pcie_endpoint_mps(dev, bus + 1);
	bcm2712_pcie_write_config(dev, bus, 0, 0, PCIR_PRIBUS_1, buses, 4);
	if (mps < 0) {
		device_printf(dev,
		    "ignoring max_payload, not a plain endpoint\n");
		return;
	}

	mps = imin(mps, bcm2712_pcie_read_config(dev, bus, 0, 0,
	    PCIE_RC_CAP + PCIER_DEVICE_CAP, 2) & PCIEM_CAP_MAX_PAYLOAD);
	mps = imin(mps, fls(limit) - 8);
	ctl = bcm2712_pcie_read_config(dev, bus, 0, 0,
	    PCIE_RC_CAP + PCIER_DEVICE_CTL, 2);
	if (mps > (ctl & PCIEM_CTL_MAX_PAYLOAD) >> 5) {
		ctl = (ctl & ~PCIEM_CTL_MAX_PAYLOAD) | mps << 5;
		bcm2712_pcie_write_config(dev, bus, 0, 0,
		    PCIE_RC_CAP + PCIER_DEVICE_CTL, ctl, 2);
	}
	device_printf(dev, "maximum payload size %d\n",
	    128 << ((ctl & PCIEM_CTL_MAX_PAYLOAD) >> 5));
}

static int
bcm2712_pcie_sysctl_link(SYSCTL_HANDLER_ARGS)
{
	struct bcm2712_pcie_softc *sc;
	int val;

	sc = arg1;
	val = 0;
	if (bcm2712_pcie_link_up(sc)) {
		val = le16toh(bus_read_2(sc->base.base.res,
		    PCIE_RC_CAP + PCIER_LINK_STA)) & arg2;
		if (arg2 == PCIEM_LINK_STA_WIDTH)
			val >>= 4;
	}
	return (sysctl_handle_int(oidp, &val, 0, req));
}

/*
 * The handlers access the registers, so use a separate context that can be
 * freed before the resources are.
 */
static void
bcm2712_pcie_add_sysctls(struct bcm2712_pcie_softc *sc)
{
	struct sysctl_oid_list *children;

	sysctl_ctx_init(&sc->sysctl_ctx);
	children = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, children, OID_AUTO, "link_speed",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc,
	    PCIEM_LINK_STA_SPEED, bcm2712_pcie_sysctl_link, "I",
	    "Current PCIe generation of the link, 0 if down");
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, children, OID_AUTO, "link_width",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc,
	    PCIEM_LINK_STA_WIDTH, bcm2712_pcie_sysctl_link, "I",
	    "Current number of lanes of the link, 0 if down");
	SYSCTL_ADD_INT(&sc->sysctl_ctx, children, OID_AUTO, "max_link_speed",
	    CTLFLAG_RD, &sc->max_speed, 0,
	    "Highest PCIe generation permitted, 0 if not limited");
}

static int
bcm2712_pcie_attach(device_t dev)
{
	struct bcm2712_pcie_softc *sc;
	uint16_t status;
	int error;

	sc = device_get_softc(dev);
	sc->dev = dev;

	if (hwreset_get_by_ofw_name(dev, 0, "rescal", &sc->rst_rescal) != 0 ||
	    hwreset_get_by_ofw_name(dev, 0, "bridge", &sc->rst_bridge) != 0) {
		device_printf(dev, "cannot get resets\n");
		error = ENXIO;
		goto fail_reset;
	}

	error = bcm2712_pcie_parse_dma_ranges(sc);
	if (error != 0)
		goto fail_reset;

	error = pci_host_generic_setup_fdt(dev);
	if (error != 0)
		goto fail_reset;

	/* The controllers are at 0x1000100000, 0x1000110000 and 0x1000120000. */
	sc->index = (rman_get_start(sc->base.base.res) >> 16) & 0xf;

	/* Configuration space is also accessed from interrupt context. */
	mtx_init(&sc->config_mtx, "bcm2712_pcie config", NULL, MTX_SPIN);

	error = bcm2712_pcie_setup_dma_offset(sc);
	if (error != 0)
		goto fail;
	error = bcm2712_pcie_init_hw(sc);
	if (error != 0)
		goto fail;
	bcm2712_pcie_close_windows(dev, sc->base.base.bus_start);

	status = bcm2712_pcie_read_config(dev, sc->base.base.bus_start, 0, 0,
	    PCIE_RC_CAP + PCIER_LINK_STA, 2);
	device_printf(dev, "pcie%d link up, generation %d, x%d\n", sc->index,
	    status & PCIEM_LINK_STA_SPEED,
	    (status & PCIEM_LINK_STA_WIDTH) >> 4);
	bcm2712_pcie_setup_mps(sc);
	bcm2712_pcie_add_sysctls(sc);

	device_add_child(dev, "pci", DEVICE_UNIT_ANY);
	bus_attach_children(dev);
	return (0);

fail:
	bcm2712_pcie_release_dma(sc);
	mtx_destroy(&sc->config_mtx);
	pci_host_generic_destroy_fdt(dev);
fail_reset:
	if (sc->rst_bridge != NULL)
		hwreset_release(sc->rst_bridge);
	if (sc->rst_rescal != NULL)
		hwreset_release(sc->rst_rescal);
	return (error);
}

static int
bcm2712_pcie_detach(device_t dev)
{
	struct bcm2712_pcie_softc *sc;
	int error;

	sc = device_get_softc(dev);
	error = bus_generic_detach(dev);
	if (error != 0)
		return (error);

	sysctl_ctx_free(&sc->sysctl_ctx);
	bcm2712_pcie_mod4(sc, PCIE_MISC_PCIE_CTRL, PCIE_MISC_PCIE_CTRL_PERSTB,
	    0);
	bcm2712_pcie_release_dma(sc);
	mtx_destroy(&sc->config_mtx);
	pci_host_generic_destroy_fdt(dev);
	hwreset_release(sc->rst_bridge);
	hwreset_release(sc->rst_rescal);
	return (0);
}

static device_method_t bcm2712_pcie_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		bcm2712_pcie_probe),
	DEVMETHOD(device_attach,	bcm2712_pcie_attach),
	DEVMETHOD(device_detach,	bcm2712_pcie_detach),
	/* PERST# stays released, the console may be a UART of the RP1. */
	DEVMETHOD(device_shutdown,	bus_generic_shutdown),

	/* PCIB interface */
	DEVMETHOD(pcib_read_config,	bcm2712_pcie_read_config),
	DEVMETHOD(pcib_write_config,	bcm2712_pcie_write_config),

	DEVMETHOD_END
};

DEFINE_CLASS_1(pcib, bcm2712_pcie_driver, bcm2712_pcie_methods,
    sizeof(struct bcm2712_pcie_softc), generic_pcie_fdt_driver);
DRIVER_MODULE(bcm2712_pcie, simplebus, bcm2712_pcie_driver, 0, 0);
