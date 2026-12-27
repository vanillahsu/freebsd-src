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
 * Reset controllers found on the Broadcom BCM2712 (Raspberry Pi 5):
 *
 *  - brcm,brcmstb-reset: the generic software reset controller, organised in
 *    banks of 32 lines.
 *  - brcm,bcm7216-pcie-sata-rescal: the shared PCIe/SATA PHY calibration
 *    block, which is modelled as a self-deasserting reset.
 *
 * Derived from the OpenBSD bcmstbreset(4) and bcmstbrescal(4) drivers.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/hwreset/hwreset.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include "hwreset_if.h"

/* Software reset controller. */
#define	SW_INIT_BANK_SIZE	24
#define	SW_INIT_SET(bank)	(0x00 + (bank) * SW_INIT_BANK_SIZE)
#define	SW_INIT_CLR(bank)	(0x04 + (bank) * SW_INIT_BANK_SIZE)
#define	SW_INIT_STATUS(bank)	(0x08 + (bank) * SW_INIT_BANK_SIZE)

/* PHY calibration block. */
#define	RESCAL_START		0x00
#define	 RESCAL_START_BIT	(1 << 0)
#define	RESCAL_STATUS		0x08
#define	 RESCAL_STATUS_BIT	(1 << 0)

struct bcm2712_reset_softc {
	device_t	dev;
	struct resource	*res;
	struct mtx	mtx;
	u_int		nresets;
};

static struct ofw_compat_data reset_compat_data[] = {
	{ "brcm,brcmstb-reset",		1 },
	{ NULL,				0 }
};

static struct ofw_compat_data rescal_compat_data[] = {
	{ "brcm,bcm7216-pcie-sata-rescal",	1 },
	{ NULL,					0 }
};

static int
bcm2712_reset_attach_common(device_t dev)
{
	struct bcm2712_reset_softc *sc;
	int rid;

	sc = device_get_softc(dev);
	sc->dev = dev;

	rid = 0;
	sc->res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->res == NULL) {
		device_printf(dev, "cannot allocate memory resource\n");
		return (ENXIO);
	}
	mtx_init(&sc->mtx, device_get_nameunit(dev), NULL, MTX_DEF);
	sc->nresets = rman_get_size(sc->res) / SW_INIT_BANK_SIZE * 32;

	hwreset_register_ofw_provider(dev);
	return (0);
}

static int
bcm2712_reset_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, reset_compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "Broadcom STB reset controller");
	return (BUS_PROBE_DEFAULT);
}

static int
bcm2712_reset_assert(device_t dev, intptr_t id, bool value)
{
	struct bcm2712_reset_softc *sc;
	u_int bank;

	sc = device_get_softc(dev);
	if (id < 0 || id >= sc->nresets)
		return (EINVAL);

	bank = id / 32;
	bus_write_4(sc->res, value ? SW_INIT_SET(bank) : SW_INIT_CLR(bank),
	    1U << (id % 32));
	return (0);
}

static int
bcm2712_reset_is_asserted(device_t dev, intptr_t id, bool *value)
{
	struct bcm2712_reset_softc *sc;

	sc = device_get_softc(dev);
	if (id < 0 || id >= sc->nresets)
		return (EINVAL);

	*value = (bus_read_4(sc->res, SW_INIT_STATUS(id / 32)) &
	    (1U << (id % 32))) != 0;
	return (0);
}

static device_method_t bcm2712_reset_methods[] = {
	DEVMETHOD(device_probe,		bcm2712_reset_probe),
	DEVMETHOD(device_attach,	bcm2712_reset_attach_common),

	DEVMETHOD(hwreset_assert,	bcm2712_reset_assert),
	DEVMETHOD(hwreset_is_asserted,	bcm2712_reset_is_asserted),

	DEVMETHOD_END
};

DEFINE_CLASS_0(bcm2712_reset, bcm2712_reset_driver, bcm2712_reset_methods,
    sizeof(struct bcm2712_reset_softc));
EARLY_DRIVER_MODULE(bcm2712_reset, simplebus, bcm2712_reset_driver, 0, 0,
    BUS_PASS_RESOURCE);

static int
bcm2712_rescal_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, rescal_compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "Broadcom STB PCIe/SATA PHY calibration");
	return (BUS_PROBE_DEFAULT);
}

static int
bcm2712_rescal_assert(device_t dev, intptr_t id, bool value)
{
	struct bcm2712_reset_softc *sc;
	int error, i;

	/* The calibration deasserts itself, there is nothing to undo. */
	if (!value)
		return (0);

	sc = device_get_softc(dev);
	error = ETIMEDOUT;
	mtx_lock(&sc->mtx);
	bus_write_4(sc->res, RESCAL_START,
	    bus_read_4(sc->res, RESCAL_START) | RESCAL_START_BIT);
	for (i = 0; i < 10; i++) {
		if ((bus_read_4(sc->res, RESCAL_STATUS) &
		    RESCAL_STATUS_BIT) != 0) {
			error = 0;
			break;
		}
		DELAY(100);
	}
	bus_write_4(sc->res, RESCAL_START,
	    bus_read_4(sc->res, RESCAL_START) & ~RESCAL_START_BIT);
	mtx_unlock(&sc->mtx);

	if (error != 0)
		device_printf(dev, "PHY calibration timed out\n");
	return (error);
}

static int
bcm2712_rescal_is_asserted(device_t dev, intptr_t id, bool *value)
{
	*value = false;
	return (0);
}

static device_method_t bcm2712_rescal_methods[] = {
	DEVMETHOD(device_probe,		bcm2712_rescal_probe),
	DEVMETHOD(device_attach,	bcm2712_reset_attach_common),

	DEVMETHOD(hwreset_assert,	bcm2712_rescal_assert),
	DEVMETHOD(hwreset_is_asserted,	bcm2712_rescal_is_asserted),

	DEVMETHOD_END
};

DEFINE_CLASS_0(bcm2712_rescal, bcm2712_rescal_driver, bcm2712_rescal_methods,
    sizeof(struct bcm2712_reset_softc));
EARLY_DRIVER_MODULE(bcm2712_rescal, simplebus, bcm2712_rescal_driver, 0, 0,
    BUS_PASS_RESOURCE);
