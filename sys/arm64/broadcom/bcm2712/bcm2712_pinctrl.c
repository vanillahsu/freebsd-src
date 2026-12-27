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
 * Pin controller of the BCM2712.
 *
 * Only pins used as GPIO and those of the SDIO bus and the UART of the Wi-Fi and
 * Bluetooth module are handled.
 * Everything else, in particular the pins of the SD card, stays the way the
 * firmware set it up.
 *
 * Register layout from the OpenBSD bcmstbpinctrl(4) driver.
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

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/fdt/fdt_pinctrl.h>

#include "fdt_pinctrl_if.h"

#define	FUNC_GPIO		0
#define	FUNC_MASK		0xf
#define	BIAS_NONE		0
#define	BIAS_PULL_DOWN		1
#define	BIAS_PULL_UP		2
#define	BIAS_MASK		0x3

struct bcm2712_pin {
	const char	*name;
	uint8_t		func_reg;
	uint8_t		func_shift;
	uint8_t		bias_reg;
	uint8_t		bias_shift;
	uint8_t		sd2;		/* Value for function sd2, or 0 */
	uint8_t		uart0;		/* Value for function uart0, or 0 */
};

static const struct bcm2712_pin bcm2712_c0_pins[] = {
	{ "gpio20",	0x08, 16,	0x20, 24 },	/* Power button */
	{ "gpio24",	0x0c, 0,	0x24, 2,	0, 3 },	/* Bluetooth RTS */
	{ "gpio25",	0x0c, 4,	0x24, 4,	0, 4 },	/* Bluetooth CTS */
	{ "gpio26",	0x0c, 8,	0x24, 6,	0, 4 },	/* Bluetooth TXD */
	{ "gpio27",	0x0c, 12,	0x24, 8,	0, 4 },	/* Bluetooth RXD */
	{ "gpio28",	0x0c, 16,	0x24, 10 },	/* Wi-Fi power */
	{ "gpio29",	0x0c, 20,	0x24, 12 },	/* Bluetooth power */
	{ "gpio30",	0x0c, 24,	0x24, 14,	4 },	/* Wi-Fi clock */
	{ "gpio31",	0x0c, 28,	0x24, 16,	4 },	/* Wi-Fi command */
	{ "gpio32",	0x10, 0,	0x24, 18,	4 },	/* Wi-Fi data */
	{ "gpio33",	0x10, 4,	0x24, 20,	3 },
	{ "gpio34",	0x10, 8,	0x24, 22,	4 },
	{ "gpio35",	0x10, 12,	0x24, 24,	3 },
	{ NULL }
};

static const struct bcm2712_pin bcm2712_d0_pins[] = {
	{ "gpio20",	0x04, 16,	0x14, 4 },
	{ "gpio24",	0x08, 0,	0x14, 12,	0, 4 },
	{ "gpio25",	0x08, 4,	0x14, 14,	0, 4 },
	{ "gpio26",	0x08, 8,	0x14, 16,	0, 4 },
	{ "gpio27",	0x08, 12,	0x14, 18,	0, 4 },
	{ "gpio28",	0x08, 16,	0x14, 20 },
	{ "gpio29",	0x08, 20,	0x14, 22 },
	{ "gpio30",	0x08, 24,	0x14, 24,	1 },
	{ "gpio31",	0x08, 28,	0x14, 26,	1 },
	{ "gpio32",	0x0c, 0,	0x14, 28,	1 },
	{ "gpio33",	0x0c, 4,	0x18, 0,	1 },
	{ "gpio34",	0x0c, 8,	0x18, 2,	1 },
	{ "gpio35",	0x0c, 12,	0x18, 4,	1 },
	{ NULL }
};

struct bcm2712_pinctrl_softc {
	device_t			dev;
	struct resource			*res;
	struct mtx			mtx;
	const struct bcm2712_pin	*pins;
};

static struct ofw_compat_data compat_data[] = {
	{ "brcm,bcm2712-pinctrl",	(uintptr_t)bcm2712_c0_pins },
	{ "brcm,bcm2712c0-pinctrl",	(uintptr_t)bcm2712_c0_pins },
	{ "brcm,bcm2712d0-pinctrl",	(uintptr_t)bcm2712_d0_pins },
	{ NULL,				0 }
};

static void
bcm2712_pinctrl_modify(struct bcm2712_pinctrl_softc *sc, bus_size_t reg,
    uint32_t mask, uint32_t val)
{
	mtx_assert(&sc->mtx, MA_OWNED);
	bus_write_4(sc->res, reg, (bus_read_4(sc->res, reg) & ~mask) | val);
}

static void
bcm2712_pinctrl_configure_node(struct bcm2712_pinctrl_softc *sc,
    phandle_t node)
{
	const struct bcm2712_pin *pin;
	const char **names;
	char function[16];
	uint32_t func;
	int bias, i, n;
	bool gpio, sd2;

	if (OF_getprop(node, "function", function, sizeof(function)) <= 0)
		return;
	sd2 = strncmp(function, "sd2", sizeof(function)) == 0;
	gpio = strncmp(function, "gpio", sizeof(function)) == 0;
	if (!gpio && !sd2 && strncmp(function, "uart0", sizeof(function)) != 0)
		return;

	bias = -1;
	if (OF_hasprop(node, "bias-pull-up"))
		bias = BIAS_PULL_UP;
	else if (OF_hasprop(node, "bias-pull-down"))
		bias = BIAS_PULL_DOWN;
	else if (OF_hasprop(node, "bias-disable"))
		bias = BIAS_NONE;

	n = ofw_bus_string_list_to_array(node, "pins", &names);
	if (n <= 0)
		return;
	for (i = 0; i < n; i++) {
		for (pin = sc->pins; pin->name != NULL; pin++) {
			if (strcmp(pin->name, names[i]) == 0)
				break;
		}
		func = gpio ? FUNC_GPIO : sd2 ? pin->sd2 : pin->uart0;
		if (pin->name == NULL || (!gpio && func == 0)) {
			if (bootverbose)
				device_printf(sc->dev, "%s not configured\n",
				    names[i]);
			continue;
		}

		mtx_lock(&sc->mtx);
		if (bias != -1)
			bcm2712_pinctrl_modify(sc, pin->bias_reg,
			    BIAS_MASK << pin->bias_shift,
			    bias << pin->bias_shift);
		bcm2712_pinctrl_modify(sc, pin->func_reg,
		    FUNC_MASK << pin->func_shift,
		    func << pin->func_shift);
		mtx_unlock(&sc->mtx);
	}
	OF_prop_free(names);
}

static int
bcm2712_pinctrl_configure_pins(device_t dev, phandle_t cfgxref)
{
	struct bcm2712_pinctrl_softc *sc;
	phandle_t child, node;

	sc = device_get_softc(dev);
	node = OF_node_from_xref(cfgxref);

	bcm2712_pinctrl_configure_node(sc, node);
	for (child = OF_child(node); child > 0; child = OF_peer(child))
		bcm2712_pinctrl_configure_node(sc, child);
	return (0);
}

static int
bcm2712_pinctrl_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "BCM2712 pin controller");
	return (BUS_PROBE_DEFAULT);
}

static int
bcm2712_pinctrl_attach(device_t dev)
{
	struct bcm2712_pinctrl_softc *sc;
	int rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->pins = (const struct bcm2712_pin *)ofw_bus_search_compatible(dev,
	    compat_data)->ocd_data;

	rid = 0;
	sc->res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->res == NULL) {
		device_printf(dev, "cannot allocate memory resource\n");
		return (ENXIO);
	}
	mtx_init(&sc->mtx, device_get_nameunit(dev), NULL, MTX_DEF);

	fdt_pinctrl_register(dev, NULL);
	fdt_pinctrl_configure_tree(dev);
	return (0);
}

static device_method_t bcm2712_pinctrl_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		bcm2712_pinctrl_probe),
	DEVMETHOD(device_attach,	bcm2712_pinctrl_attach),

	/* fdt_pinctrl interface */
	DEVMETHOD(fdt_pinctrl_configure, bcm2712_pinctrl_configure_pins),

	DEVMETHOD_END
};

DEFINE_CLASS_0(bcm2712_pinctrl, bcm2712_pinctrl_driver,
    bcm2712_pinctrl_methods, sizeof(struct bcm2712_pinctrl_softc));
EARLY_DRIVER_MODULE(bcm2712_pinctrl, simplebus, bcm2712_pinctrl_driver, 0, 0,
    BUS_PASS_INTERRUPT + BUS_PASS_ORDER_EARLY);
