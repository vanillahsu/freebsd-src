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
 * GPIO controller of the BCM2712, as found in Broadcom set-top box chips.
 *
 * Derived from the OpenBSD bcmstbgpio(4) driver.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/gpio.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rman.h>
#include <sys/sysctl.h>

#include <machine/bus.h>
#include <machine/intr.h>
#include <machine/resource.h>

#include <dev/gpio/gpiobusvar.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include "gpio_if.h"
#include "pic_if.h"

#define	GIO_DATA(bank)		(0x04 + (bank) * 32)
#define	GIO_IODIR(bank)		(0x08 + (bank) * 32)	/* 1: input */
#define	GIO_EC(bank)		(0x0c + (bank) * 32)	/* 1: rising, high */
#define	GIO_EI(bank)		(0x10 + (bank) * 32)	/* 1: both edges */
#define	GIO_MASK(bank)		(0x14 + (bank) * 32)	/* 1: enabled */
#define	GIO_LEVEL(bank)		(0x18 + (bank) * 32)	/* 1: level */
#define	GIO_STAT(bank)		(0x1c + (bank) * 32)

#define	GIO_NBANKS		2
#define	GIO_BANK_PINS		32
#define	GIO_NPINS		(GIO_NBANKS * GIO_BANK_PINS)
#define	GIO_BANK(pin)		((pin) / GIO_BANK_PINS)
#define	GIO_BIT(pin)		(1U << ((pin) % GIO_BANK_PINS))

/* Address of the controller in the always-on domain, see below. */
#define	GIO_AON_ADDR		0x7d517c00

#define	GIO_INTR_CAPS							\
    (GPIO_INTR_LEVEL_LOW | GPIO_INTR_LEVEL_HIGH |			\
    GPIO_INTR_EDGE_RISING | GPIO_INTR_EDGE_FALLING |			\
    GPIO_INTR_EDGE_BOTH)
#define	GIO_CAPS		(GPIO_PIN_INPUT | GPIO_PIN_OUTPUT |	\
    GPIO_PIN_PRESET_LOW | GPIO_PIN_PRESET_HIGH | GIO_INTR_CAPS)

static SYSCTL_NODE(_hw, OID_AUTO, bcm2712_gpio, CTLFLAG_RD | CTLFLAG_MPSAFE,
    NULL, "BCM2712 GPIO controller");

/*
 * The controller in the always-on domain switches the power of the SD card.
 * With it available the regulator drivers attach, and the card is turned off at
 * the end of the boot unless the SDHCI driver has claimed its regulators.
 */
static int bcm2712_gpio_aon = 0;
SYSCTL_INT(_hw_bcm2712_gpio, OID_AUTO, aon, CTLFLAG_RDTUN, &bcm2712_gpio_aon, 0,
    "Attach the controller in the always-on domain");

struct bcm2712_gpio_irqsrc {
	struct intr_irqsrc	isrc;
	u_int			pin;
	uint32_t		mode;
};

struct bcm2712_gpio_softc {
	device_t		dev;
	device_t		busdev;
	struct resource		*res[2];
	void			*cookie;
	struct mtx		mtx;
	bool			aon;
	pcell_t			widths[GIO_NBANKS];
	u_int			npins;		/* including holes */
	struct bcm2712_gpio_irqsrc irqs[GIO_NPINS];
};

static struct resource_spec bcm2712_gpio_spec[] = {
	{ SYS_RES_MEMORY,	0,	RF_ACTIVE },
	{ SYS_RES_IRQ,		0,	RF_ACTIVE | RF_OPTIONAL },
	{ -1, 0 }
};

/*
 * The firmware uses the interrupt registers of the always-on controller to
 * watch the PMIC.  Without an interrupt this driver never touches them.
 */
static struct resource_spec bcm2712_gpio_aon_spec[] = {
	{ SYS_RES_MEMORY,	0,	RF_ACTIVE },
	{ -1, 0 }
};

/* Banks can have less than 32 pins, which leaves holes in the numbering. */
static bool
bcm2712_gpio_pin_valid(struct bcm2712_gpio_softc *sc, uint32_t pin)
{
	return (pin < sc->npins &&
	    pin % GIO_BANK_PINS < sc->widths[GIO_BANK(pin)]);
}

static void
bcm2712_gpio_modify(struct bcm2712_gpio_softc *sc, bus_size_t reg,
    uint32_t mask, bool set)
{
	uint32_t val;

	mtx_assert(&sc->mtx, MA_OWNED);
	val = bus_read_4(sc->res[0], reg);
	if (set)
		val |= mask;
	else
		val &= ~mask;
	bus_write_4(sc->res[0], reg, val);
}

/*
 * GPIO interface.
 */
static device_t
bcm2712_gpio_get_bus(device_t dev)
{
	struct bcm2712_gpio_softc *sc;

	sc = device_get_softc(dev);
	return (sc->busdev);
}

static int
bcm2712_gpio_pin_max(device_t dev, int *maxpin)
{
	struct bcm2712_gpio_softc *sc;

	sc = device_get_softc(dev);
	*maxpin = sc->npins - 1;
	return (0);
}

static int
bcm2712_gpio_pin_getname(device_t dev, uint32_t pin, char *name)
{
	struct bcm2712_gpio_softc *sc;

	sc = device_get_softc(dev);
	if (!bcm2712_gpio_pin_valid(sc, pin))
		return (EINVAL);
	snprintf(name, GPIOMAXNAME, "gpio%u", pin);
	return (0);
}

static int
bcm2712_gpio_pin_getcaps(device_t dev, uint32_t pin, uint32_t *caps)
{
	struct bcm2712_gpio_softc *sc;

	sc = device_get_softc(dev);
	if (!bcm2712_gpio_pin_valid(sc, pin))
		return (EINVAL);
	*caps = GIO_CAPS;
	if (sc->res[1] == NULL)
		*caps &= ~GIO_INTR_CAPS;
	return (0);
}

static int
bcm2712_gpio_pin_getflags(device_t dev, uint32_t pin, uint32_t *flags)
{
	struct bcm2712_gpio_softc *sc;

	sc = device_get_softc(dev);
	if (!bcm2712_gpio_pin_valid(sc, pin))
		return (EINVAL);
	*flags = (bus_read_4(sc->res[0], GIO_IODIR(GIO_BANK(pin))) &
	    GIO_BIT(pin)) != 0 ? GPIO_PIN_INPUT : GPIO_PIN_OUTPUT;
	return (0);
}

static int
bcm2712_gpio_pin_setflags(device_t dev, uint32_t pin, uint32_t flags)
{
	struct bcm2712_gpio_softc *sc;
	u_int bank;

	sc = device_get_softc(dev);
	if (!bcm2712_gpio_pin_valid(sc, pin) || (flags & ~GIO_CAPS) != 0)
		return (EINVAL);
	if ((flags & (GPIO_PIN_INPUT | GPIO_PIN_OUTPUT)) ==
	    (GPIO_PIN_INPUT | GPIO_PIN_OUTPUT))
		return (EINVAL);

	bank = GIO_BANK(pin);
	mtx_lock_spin(&sc->mtx);
	if ((flags & GPIO_PIN_OUTPUT) != 0) {
		if ((flags & (GPIO_PIN_PRESET_LOW | GPIO_PIN_PRESET_HIGH)) != 0)
			bcm2712_gpio_modify(sc, GIO_DATA(bank), GIO_BIT(pin),
			    (flags & GPIO_PIN_PRESET_HIGH) != 0);
		bcm2712_gpio_modify(sc, GIO_IODIR(bank), GIO_BIT(pin), false);
	} else if ((flags & GPIO_PIN_INPUT) != 0)
		bcm2712_gpio_modify(sc, GIO_IODIR(bank), GIO_BIT(pin), true);
	mtx_unlock_spin(&sc->mtx);
	return (0);
}

static int
bcm2712_gpio_pin_get(device_t dev, uint32_t pin, unsigned int *val)
{
	struct bcm2712_gpio_softc *sc;

	sc = device_get_softc(dev);
	if (!bcm2712_gpio_pin_valid(sc, pin))
		return (EINVAL);
	*val = (bus_read_4(sc->res[0], GIO_DATA(GIO_BANK(pin))) &
	    GIO_BIT(pin)) != 0;
	return (0);
}

static int
bcm2712_gpio_pin_set(device_t dev, uint32_t pin, unsigned int val)
{
	struct bcm2712_gpio_softc *sc;

	sc = device_get_softc(dev);
	if (!bcm2712_gpio_pin_valid(sc, pin))
		return (EINVAL);
	mtx_lock_spin(&sc->mtx);
	bcm2712_gpio_modify(sc, GIO_DATA(GIO_BANK(pin)), GIO_BIT(pin),
	    val != 0);
	mtx_unlock_spin(&sc->mtx);
	return (0);
}

static int
bcm2712_gpio_pin_toggle(device_t dev, uint32_t pin)
{
	struct bcm2712_gpio_softc *sc;
	uint32_t val;

	sc = device_get_softc(dev);
	if (!bcm2712_gpio_pin_valid(sc, pin))
		return (EINVAL);
	mtx_lock_spin(&sc->mtx);
	val = bus_read_4(sc->res[0], GIO_DATA(GIO_BANK(pin)));
	bus_write_4(sc->res[0], GIO_DATA(GIO_BANK(pin)), val ^ GIO_BIT(pin));
	mtx_unlock_spin(&sc->mtx);
	return (0);
}

/*
 * Interrupt controller interface.
 */
static int
bcm2712_gpio_intr(void *arg)
{
	struct bcm2712_gpio_softc *sc;
	struct bcm2712_gpio_irqsrc *gi;
	uint32_t status;
	u_int bank;
	int handled;

	sc = arg;
	handled = FILTER_STRAY;
	for (bank = 0; bank < howmany(sc->npins, GIO_BANK_PINS); bank++) {
		status = bus_read_4(sc->res[0], GIO_STAT(bank)) &
		    bus_read_4(sc->res[0], GIO_MASK(bank));
		while (status != 0) {
			gi = &sc->irqs[bank * GIO_BANK_PINS + ffs(status) - 1];
			status &= ~GIO_BIT(gi->pin);

			/* Don't lose edges that arrive from here on. */
			if ((gi->mode & GPIO_INTR_EDGE_MASK) != 0)
				bus_write_4(sc->res[0], GIO_STAT(bank),
				    GIO_BIT(gi->pin));
			if (intr_isrc_dispatch(&gi->isrc,
			    curthread->td_intr_frame) != 0) {
				PIC_DISABLE_INTR(sc->dev, &gi->isrc);
				device_printf(sc->dev,
				    "stray interrupt %u disabled\n", gi->pin);
			}
			handled = FILTER_HANDLED;
		}
	}
	return (handled);
}

static void
bcm2712_gpio_pic_mask(device_t dev, struct intr_irqsrc *isrc, bool enable)
{
	struct bcm2712_gpio_softc *sc;
	u_int pin;

	sc = device_get_softc(dev);
	pin = ((struct bcm2712_gpio_irqsrc *)isrc)->pin;
	mtx_lock_spin(&sc->mtx);
	bcm2712_gpio_modify(sc, GIO_MASK(GIO_BANK(pin)), GIO_BIT(pin), enable);
	mtx_unlock_spin(&sc->mtx);
}

static void
bcm2712_gpio_pic_enable_intr(device_t dev, struct intr_irqsrc *isrc)
{
	bcm2712_gpio_pic_mask(dev, isrc, true);
}

static void
bcm2712_gpio_pic_disable_intr(device_t dev, struct intr_irqsrc *isrc)
{
	bcm2712_gpio_pic_mask(dev, isrc, false);
}

/* The status of a level interrupt can only be cleared once it is gone. */
static void
bcm2712_gpio_pic_post_filter(device_t dev, struct intr_irqsrc *isrc)
{
	struct bcm2712_gpio_softc *sc;
	struct bcm2712_gpio_irqsrc *gi;

	sc = device_get_softc(dev);
	gi = (struct bcm2712_gpio_irqsrc *)isrc;
	if ((gi->mode & GPIO_INTR_EDGE_MASK) == 0)
		bus_write_4(sc->res[0], GIO_STAT(GIO_BANK(gi->pin)),
		    GIO_BIT(gi->pin));
}

static void
bcm2712_gpio_pic_pre_ithread(device_t dev, struct intr_irqsrc *isrc)
{
	if ((((struct bcm2712_gpio_irqsrc *)isrc)->mode &
	    GPIO_INTR_EDGE_MASK) == 0)
		bcm2712_gpio_pic_mask(dev, isrc, false);
}

static void
bcm2712_gpio_pic_post_ithread(device_t dev, struct intr_irqsrc *isrc)
{
	if ((((struct bcm2712_gpio_irqsrc *)isrc)->mode &
	    GPIO_INTR_EDGE_MASK) == 0) {
		bcm2712_gpio_pic_post_filter(dev, isrc);
		bcm2712_gpio_pic_mask(dev, isrc, true);
	}
}

static int
bcm2712_gpio_pic_decode(struct bcm2712_gpio_softc *sc,
    struct intr_map_data *data, u_int *pinp, uint32_t *modep)
{
	struct intr_map_data_fdt *daf;
	struct intr_map_data_gpio *dag;
	uint32_t mode;
	u_int pin;

	if (data == NULL)
		return (ENOTSUP);
	switch (data->type) {
	case INTR_MAP_DATA_FDT:
		daf = (struct intr_map_data_fdt *)data;
		if (daf->ncells != 2)
			return (EINVAL);
		pin = daf->cells[0];
		switch (daf->cells[1]) {
		case 1:
			mode = GPIO_INTR_EDGE_RISING;
			break;
		case 2:
			mode = GPIO_INTR_EDGE_FALLING;
			break;
		case 3:
			mode = GPIO_INTR_EDGE_BOTH;
			break;
		case 4:
			mode = GPIO_INTR_LEVEL_HIGH;
			break;
		case 8:
			mode = GPIO_INTR_LEVEL_LOW;
			break;
		default:
			return (EINVAL);
		}
		break;
	case INTR_MAP_DATA_GPIO:
		dag = (struct intr_map_data_gpio *)data;
		pin = dag->gpio_pin_num;
		mode = dag->gpio_intr_mode;
		if (mode == 0 || !powerof2(mode) ||
		    (mode & ~GIO_INTR_CAPS) != 0)
			return (EINVAL);
		break;
	default:
		return (ENOTSUP);
	}
	if (!bcm2712_gpio_pin_valid(sc, pin))
		return (EINVAL);
	*pinp = pin;
	*modep = mode;
	return (0);
}

static int
bcm2712_gpio_pic_map_intr(device_t dev, struct intr_map_data *data,
    struct intr_irqsrc **isrcp)
{
	struct bcm2712_gpio_softc *sc;
	uint32_t mode;
	u_int pin;
	int error;

	sc = device_get_softc(dev);
	error = bcm2712_gpio_pic_decode(sc, data, &pin, &mode);
	if (error == 0)
		*isrcp = &sc->irqs[pin].isrc;
	return (error);
}

static int
bcm2712_gpio_pic_setup_intr(device_t dev, struct intr_irqsrc *isrc,
    struct resource *res, struct intr_map_data *data)
{
	struct bcm2712_gpio_softc *sc;
	struct bcm2712_gpio_irqsrc *gi;
	uint32_t mode;
	u_int bank, pin;
	int error;

	sc = device_get_softc(dev);
	gi = (struct bcm2712_gpio_irqsrc *)isrc;
	error = bcm2712_gpio_pic_decode(sc, data, &pin, &mode);
	if (error != 0)
		return (error);
	if (pin != gi->pin)
		return (EINVAL);
	if (isrc->isrc_handlers != 0)
		return (mode == gi->mode ? 0 : EINVAL);

	gi->mode = mode;
	bank = GIO_BANK(pin);
	mtx_lock_spin(&sc->mtx);
	bcm2712_gpio_modify(sc, GIO_IODIR(bank), GIO_BIT(pin), true);
	bcm2712_gpio_modify(sc, GIO_LEVEL(bank), GIO_BIT(pin),
	    (mode & GPIO_INTR_EDGE_MASK) == 0);
	bcm2712_gpio_modify(sc, GIO_EI(bank), GIO_BIT(pin),
	    mode == GPIO_INTR_EDGE_BOTH);
	bcm2712_gpio_modify(sc, GIO_EC(bank), GIO_BIT(pin),
	    mode == GPIO_INTR_EDGE_RISING || mode == GPIO_INTR_LEVEL_HIGH);
	/* Forget what happened with the previous settings. */
	bus_write_4(sc->res[0], GIO_STAT(bank), GIO_BIT(pin));
	mtx_unlock_spin(&sc->mtx);
	return (0);
}

/*
 * Device interface.
 */
static phandle_t
bcm2712_gpio_get_node(device_t bus, device_t dev)
{
	/* gpiobus shares our node. */
	return (ofw_bus_get_node(bus));
}

static int
bcm2712_gpio_probe(device_t dev)
{
	pcell_t reg;

	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "brcm,brcmstb-gpio"))
		return (ENXIO);

	if (OF_getencprop(ofw_bus_get_node(dev), "reg", &reg,
	    sizeof(reg)) <= 0 ||
	    (reg == GIO_AON_ADDR && bcm2712_gpio_aon == 0))
		return (ENXIO);

	device_set_desc(dev, "BCM2712 GPIO controller");
	return (BUS_PROBE_DEFAULT);
}

static int
bcm2712_gpio_attach(device_t dev)
{
	struct bcm2712_gpio_softc *sc;
	struct resource_spec *spec;
	pcell_t reg;
	phandle_t node, xref;
	int error, i;

	sc = device_get_softc(dev);
	sc->dev = dev;
	node = ofw_bus_get_node(dev);

	sc->aon = OF_getencprop(node, "reg", &reg, sizeof(reg)) > 0 &&
	    reg == GIO_AON_ADDR;
	spec = sc->aon ? bcm2712_gpio_aon_spec : bcm2712_gpio_spec;

	if (bus_alloc_resources(dev, spec, sc->res) != 0) {
		device_printf(dev, "cannot allocate resources\n");
		return (ENXIO);
	}
	if (rman_get_size(sc->res[0]) < GIO_NBANKS * 32 ||
	    OF_getencprop(node, "brcm,gpio-bank-widths", sc->widths,
	    sizeof(sc->widths)) != sizeof(sc->widths) ||
	    sc->widths[0] == 0 || sc->widths[0] > GIO_BANK_PINS ||
	    (sc->widths[0] != GIO_BANK_PINS && !sc->aon) ||
	    sc->widths[1] == 0 || sc->widths[1] > GIO_BANK_PINS) {
		device_printf(dev, "unsupported number of pins\n");
		bus_release_resources(dev, spec, sc->res);
		return (ENXIO);
	}
	sc->npins = GIO_BANK_PINS + sc->widths[1];
	mtx_init(&sc->mtx, device_get_nameunit(dev), "bcm2712 gpio", MTX_SPIN);

	if (!sc->aon) {
		for (i = 0; i < GIO_NBANKS; i++)
			bus_write_4(sc->res[0], GIO_MASK(i), 0);
	}

	xref = OF_xref_from_node(node);
	if (sc->res[1] != NULL) {
		for (i = 0; i < sc->npins; i++) {
			sc->irqs[i].pin = i;
			error = intr_isrc_register(&sc->irqs[i].isrc, dev, 0,
			    "%s,%d", device_get_nameunit(dev), i);
			if (error != 0) {
				/* Not registered, see below. */
				sc->irqs[i].isrc.isrc_dev = NULL;
				goto fail;
			}
		}
		error = bus_setup_intr(dev, sc->res[1],
		    INTR_TYPE_MISC | INTR_MPSAFE, bcm2712_gpio_intr, NULL, sc,
		    &sc->cookie);
		if (error != 0) {
			device_printf(dev, "cannot set up interrupt\n");
			goto fail;
		}
		if (intr_pic_register(dev, xref) == NULL) {
			device_printf(dev,
			    "cannot register interrupt controller\n");
			error = ENXIO;
			goto fail;
		}
	}

	OF_device_register_xref(xref, dev);
	sc->busdev = gpiobus_add_bus(dev);
	if (sc->busdev == NULL)
		device_printf(dev, "cannot attach gpiobus\n");
	bus_attach_children(dev);
	return (0);

fail:
	if (sc->cookie != NULL)
		bus_teardown_intr(dev, sc->res[1], sc->cookie);
	for (i = 0; i < sc->npins; i++) {
		if (sc->irqs[i].isrc.isrc_dev != NULL)
			intr_isrc_deregister(&sc->irqs[i].isrc);
	}
	mtx_destroy(&sc->mtx);
	bus_release_resources(dev, spec, sc->res);
	return (error);
}

static device_method_t bcm2712_gpio_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		bcm2712_gpio_probe),
	DEVMETHOD(device_attach,	bcm2712_gpio_attach),

	/* Bus interface */
	DEVMETHOD(bus_setup_intr,	bus_generic_setup_intr),
	DEVMETHOD(bus_teardown_intr,	bus_generic_teardown_intr),

	/* GPIO protocol */
	DEVMETHOD(gpio_get_bus,		bcm2712_gpio_get_bus),
	DEVMETHOD(gpio_pin_max,		bcm2712_gpio_pin_max),
	DEVMETHOD(gpio_pin_getname,	bcm2712_gpio_pin_getname),
	DEVMETHOD(gpio_pin_getflags,	bcm2712_gpio_pin_getflags),
	DEVMETHOD(gpio_pin_getcaps,	bcm2712_gpio_pin_getcaps),
	DEVMETHOD(gpio_pin_setflags,	bcm2712_gpio_pin_setflags),
	DEVMETHOD(gpio_pin_get,		bcm2712_gpio_pin_get),
	DEVMETHOD(gpio_pin_set,		bcm2712_gpio_pin_set),
	DEVMETHOD(gpio_pin_toggle,	bcm2712_gpio_pin_toggle),

	/* Interrupt controller interface */
	DEVMETHOD(pic_enable_intr,	bcm2712_gpio_pic_enable_intr),
	DEVMETHOD(pic_disable_intr,	bcm2712_gpio_pic_disable_intr),
	DEVMETHOD(pic_map_intr,		bcm2712_gpio_pic_map_intr),
	DEVMETHOD(pic_setup_intr,	bcm2712_gpio_pic_setup_intr),
	DEVMETHOD(pic_pre_ithread,	bcm2712_gpio_pic_pre_ithread),
	DEVMETHOD(pic_post_ithread,	bcm2712_gpio_pic_post_ithread),
	DEVMETHOD(pic_post_filter,	bcm2712_gpio_pic_post_filter),

	/* ofw_bus interface */
	DEVMETHOD(ofw_bus_get_node,	bcm2712_gpio_get_node),

	DEVMETHOD_END
};

DEFINE_CLASS_0(gpio, bcm2712_gpio_driver, bcm2712_gpio_methods,
    sizeof(struct bcm2712_gpio_softc));
EARLY_DRIVER_MODULE(bcm2712_gpio, simplebus, bcm2712_gpio_driver, 0, 0,
    BUS_PASS_INTERRUPT + BUS_PASS_ORDER_LAST);
