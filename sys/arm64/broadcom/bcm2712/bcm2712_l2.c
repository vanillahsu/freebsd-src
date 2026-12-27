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
 * Second level interrupt controllers of the BCM2712.  They merge up to 32
 * level triggered interrupts into a single one.
 *
 * Derived from the OpenBSD bcmstbintc(4) driver.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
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

#include "pic_if.h"

#define	L2_STATUS		0x00
#define	L2_MASK_STATUS		0x04
#define	L2_MASK_SET		0x08
#define	L2_MASK_CLEAR		0x0c

#define	L2_NIRQS		32

struct bcm2712_l2_irqsrc {
	struct intr_irqsrc	isrc;
	u_int			irq;
};

struct bcm2712_l2_softc {
	device_t		dev;
	struct resource		*res[2];
	void			*cookie;
	struct bcm2712_l2_irqsrc irqs[L2_NIRQS];
};

static struct resource_spec bcm2712_l2_spec[] = {
	{ SYS_RES_MEMORY,	0,	RF_ACTIVE },
	{ SYS_RES_IRQ,		0,	RF_ACTIVE },
	{ -1, 0 }
};

static int
bcm2712_l2_intr(void *arg)
{
	struct bcm2712_l2_softc *sc;
	uint32_t status;
	u_int irq;

	sc = arg;
	status = bus_read_4(sc->res[0], L2_STATUS) &
	    ~bus_read_4(sc->res[0], L2_MASK_STATUS);
	if (status == 0)
		return (FILTER_STRAY);

	while (status != 0) {
		irq = ffs(status) - 1;
		status &= ~(1U << irq);
		if (intr_isrc_dispatch(&sc->irqs[irq].isrc,
		    curthread->td_intr_frame) != 0) {
			bus_write_4(sc->res[0], L2_MASK_SET, 1U << irq);
			device_printf(sc->dev,
			    "stray interrupt %u disabled\n", irq);
		}
	}
	return (FILTER_HANDLED);
}

static void
bcm2712_l2_enable_intr(device_t dev, struct intr_irqsrc *isrc)
{
	struct bcm2712_l2_softc *sc;

	sc = device_get_softc(dev);
	bus_write_4(sc->res[0], L2_MASK_CLEAR,
	    1U << ((struct bcm2712_l2_irqsrc *)isrc)->irq);
}

static void
bcm2712_l2_disable_intr(device_t dev, struct intr_irqsrc *isrc)
{
	struct bcm2712_l2_softc *sc;

	sc = device_get_softc(dev);
	bus_write_4(sc->res[0], L2_MASK_SET,
	    1U << ((struct bcm2712_l2_irqsrc *)isrc)->irq);
}

static void
bcm2712_l2_pre_ithread(device_t dev, struct intr_irqsrc *isrc)
{
	bcm2712_l2_disable_intr(dev, isrc);
}

static void
bcm2712_l2_post_ithread(device_t dev, struct intr_irqsrc *isrc)
{
	bcm2712_l2_enable_intr(dev, isrc);
}

static void
bcm2712_l2_post_filter(device_t dev, struct intr_irqsrc *isrc)
{
}

static int
bcm2712_l2_map_intr(device_t dev, struct intr_map_data *data,
    struct intr_irqsrc **isrcp)
{
	struct bcm2712_l2_softc *sc;
	struct intr_map_data_fdt *daf;

	if (data->type != INTR_MAP_DATA_FDT)
		return (ENOTSUP);
	daf = (struct intr_map_data_fdt *)data;
	if (daf->ncells != 1 || daf->cells[0] >= L2_NIRQS)
		return (EINVAL);

	sc = device_get_softc(dev);
	*isrcp = &sc->irqs[daf->cells[0]].isrc;
	return (0);
}

static int
bcm2712_l2_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "brcm,bcm7271-l2-intc"))
		return (ENXIO);

	device_set_desc(dev, "BCM2712 L2 interrupt controller");
	return (BUS_PROBE_DEFAULT);
}

static int
bcm2712_l2_attach(device_t dev)
{
	struct bcm2712_l2_softc *sc;
	phandle_t xref;
	int error, i;

	sc = device_get_softc(dev);
	sc->dev = dev;

	if (bus_alloc_resources(dev, bcm2712_l2_spec, sc->res) != 0) {
		device_printf(dev, "cannot allocate resources\n");
		return (ENXIO);
	}
	bus_write_4(sc->res[0], L2_MASK_SET, 0xffffffff);

	for (i = 0; i < L2_NIRQS; i++) {
		sc->irqs[i].irq = i;
		error = intr_isrc_register(&sc->irqs[i].isrc, dev, 0, "%s,%d",
		    device_get_nameunit(dev), i);
		if (error != 0) {
			/* Not registered, see below. */
			sc->irqs[i].isrc.isrc_dev = NULL;
			goto fail;
		}
	}

	error = bus_setup_intr(dev, sc->res[1], INTR_TYPE_MISC | INTR_MPSAFE,
	    bcm2712_l2_intr, NULL, sc, &sc->cookie);
	if (error != 0) {
		device_printf(dev, "cannot set up interrupt\n");
		goto fail;
	}

	xref = OF_xref_from_node(ofw_bus_get_node(dev));
	if (intr_pic_register(dev, xref) == NULL) {
		device_printf(dev, "cannot register interrupt controller\n");
		error = ENXIO;
		goto fail;
	}
	OF_device_register_xref(xref, dev);
	return (0);

fail:
	if (sc->cookie != NULL)
		bus_teardown_intr(dev, sc->res[1], sc->cookie);
	for (i = 0; i < L2_NIRQS; i++) {
		if (sc->irqs[i].isrc.isrc_dev != NULL)
			intr_isrc_deregister(&sc->irqs[i].isrc);
	}
	bus_release_resources(dev, bcm2712_l2_spec, sc->res);
	return (error);
}

static device_method_t bcm2712_l2_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		bcm2712_l2_probe),
	DEVMETHOD(device_attach,	bcm2712_l2_attach),

	/* Interrupt controller interface */
	DEVMETHOD(pic_enable_intr,	bcm2712_l2_enable_intr),
	DEVMETHOD(pic_disable_intr,	bcm2712_l2_disable_intr),
	DEVMETHOD(pic_map_intr,		bcm2712_l2_map_intr),
	DEVMETHOD(pic_pre_ithread,	bcm2712_l2_pre_ithread),
	DEVMETHOD(pic_post_ithread,	bcm2712_l2_post_ithread),
	DEVMETHOD(pic_post_filter,	bcm2712_l2_post_filter),

	DEVMETHOD_END
};

DEFINE_CLASS_0(bcm2712_l2, bcm2712_l2_driver, bcm2712_l2_methods,
    sizeof(struct bcm2712_l2_softc));
EARLY_DRIVER_MODULE(bcm2712_l2, simplebus, bcm2712_l2_driver, 0, 0,
    BUS_PASS_INTERRUPT + BUS_PASS_ORDER_LATE);
