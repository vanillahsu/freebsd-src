/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Driver for Microchip MCP23008 8-bit I2C GPIO expander.
 */

#include <sys/cdefs.h>
#include "opt_platform.h"

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/gpio.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/systm.h>

#ifdef FDT
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#endif

#include <dev/iicbus/iicbus.h>
#include <dev/iicbus/iiconf.h>

#include <dev/gpio/gpiobusvar.h>

#include "gpio_if.h"

/* MCP23008 register map */
#define	MCP23008_IODIR		0x00	/* I/O direction (1 = input) */
#define	MCP23008_IPOL		0x01	/* Input polarity */
#define	MCP23008_GPINTEN	0x02	/* Interrupt-on-change control */
#define	MCP23008_DEFVAL		0x03	/* Default compare for interrupt */
#define	MCP23008_INTCON		0x04	/* Interrupt control */
#define	MCP23008_IOCON		0x05	/* Configuration */
#define	MCP23008_GPPU		0x06	/* Pull-up resistor (1 = enabled) */
#define	MCP23008_INTF		0x07	/* Interrupt flag */
#define	MCP23008_INTCAP		0x08	/* Interrupt capture */
#define	MCP23008_GPIO		0x09	/* Port register */
#define	MCP23008_OLAT		0x0a	/* Output latch */

#define	MCP23008_NUM_PINS	8
#define	MCP23008_PIN_CAPS	(GPIO_PIN_INPUT | GPIO_PIN_OUTPUT | \
				 GPIO_PIN_PULLUP)

struct mcp23008_softc {
	device_t	dev;
	device_t	busdev;
	struct sx	lock;
	uint8_t		iodir;
	uint8_t		gppu;
	uint8_t		olat;
};

#ifdef FDT
static struct ofw_compat_data compat_data[] = {
	{ "microchip,mcp23008",	1 },
	{ NULL,			0 }
};
#endif

static int
mcp23008_read(struct mcp23008_softc *sc, uint8_t reg, uint8_t *val)
{
	int error;

	error = iicdev_readfrom(sc->dev, reg, val, 1, IIC_WAIT);
	return (iic2errno(error));
}

static int
mcp23008_write(struct mcp23008_softc *sc, uint8_t reg, uint8_t val)
{
	int error;

	error = iicdev_writeto(sc->dev, reg, &val, 1, IIC_WAIT);
	return (iic2errno(error));
}

static int
mcp23008_probe(device_t dev)
{

#ifdef FDT
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);
#endif
	device_set_desc(dev, "Microchip MCP23008 I/O expander");
	return (BUS_PROBE_DEFAULT);
}

static int
mcp23008_attach(device_t dev)
{
	struct mcp23008_softc *sc;
	int error;

	sc = device_get_softc(dev);
	sc->dev = dev;

	sx_init(&sc->lock, "mcp23008");

	/* Sync cached registers with hardware state. */
	error = mcp23008_read(sc, MCP23008_IODIR, &sc->iodir);
	if (error == 0)
		error = mcp23008_read(sc, MCP23008_GPPU, &sc->gppu);
	if (error == 0)
		error = mcp23008_read(sc, MCP23008_OLAT, &sc->olat);
	if (error != 0) {
		device_printf(dev, "failed to read initial state: %d\n", error);
		sx_destroy(&sc->lock);
		return (error);
	}

#ifdef FDT
	OF_device_register_xref(OF_xref_from_node(ofw_bus_get_node(dev)), dev);
#endif
	sc->busdev = gpiobus_add_bus(dev);
	if (sc->busdev == NULL) {
		device_printf(dev, "Could not create busdev child\n");
#ifdef FDT
		OF_device_unregister_xref(
		    OF_xref_from_node(ofw_bus_get_node(dev)), dev);
#endif
		sx_destroy(&sc->lock);
		return (ENXIO);
	}

	bus_attach_children(dev);
	return (0);
}

static int
mcp23008_detach(device_t dev)
{
	struct mcp23008_softc *sc;
	int error;

	sc = device_get_softc(dev);

	error = gpiobus_detach_bus(dev);
	if (error != 0)
		return (error);

#ifdef FDT
	OF_device_unregister_xref(OF_xref_from_node(ofw_bus_get_node(dev)),
	    dev);
#endif
	sx_destroy(&sc->lock);
	return (0);
}

static device_t
mcp23008_get_bus(device_t dev)
{
	struct mcp23008_softc *sc;

	sc = device_get_softc(dev);
	return (sc->busdev);
}

static int
mcp23008_pin_max(device_t dev __unused, int *maxpin)
{

	if (maxpin == NULL)
		return (EINVAL);
	*maxpin = MCP23008_NUM_PINS - 1;
	return (0);
}

static int
mcp23008_pin_getcaps(device_t dev __unused, uint32_t pin, uint32_t *caps)
{

	if (pin >= MCP23008_NUM_PINS || caps == NULL)
		return (EINVAL);
	*caps = MCP23008_PIN_CAPS;
	return (0);
}

static int
mcp23008_pin_getname(device_t dev __unused, uint32_t pin, char *name)
{

	if (pin >= MCP23008_NUM_PINS || name == NULL)
		return (EINVAL);
	snprintf(name, GPIOMAXNAME, "GP%u", pin);
	return (0);
}

static int
mcp23008_pin_getflags(device_t dev, uint32_t pin, uint32_t *pflags)
{
	struct mcp23008_softc *sc;
	uint8_t bit, iodir, gppu;
	int error;

	if (pin >= MCP23008_NUM_PINS || pflags == NULL)
		return (EINVAL);

	sc = device_get_softc(dev);
	bit = 1U << pin;

	sx_xlock(&sc->lock);
	error = mcp23008_read(sc, MCP23008_IODIR, &iodir);
	if (error == 0)
		error = mcp23008_read(sc, MCP23008_GPPU, &gppu);
	if (error != 0) {
		sx_xunlock(&sc->lock);
		return (error);
	}
	sc->iodir = iodir;
	sc->gppu = gppu;
	sx_xunlock(&sc->lock);

	*pflags = (iodir & bit) != 0 ? GPIO_PIN_INPUT : GPIO_PIN_OUTPUT;
	if ((gppu & bit) != 0)
		*pflags |= GPIO_PIN_PULLUP;

	return (0);
}

static int
mcp23008_pin_setflags(device_t dev, uint32_t pin, uint32_t flags)
{
	struct mcp23008_softc *sc;
	uint8_t bit, new_iodir, new_gppu;
	int error;

	if (pin >= MCP23008_NUM_PINS)
		return (EINVAL);
	if ((flags & ~MCP23008_PIN_CAPS) != 0)
		return (EINVAL);
	if ((flags & (GPIO_PIN_INPUT | GPIO_PIN_OUTPUT)) ==
	    (GPIO_PIN_INPUT | GPIO_PIN_OUTPUT))
		return (EINVAL);

	sc = device_get_softc(dev);
	bit = 1U << pin;

	sx_xlock(&sc->lock);
	new_iodir = sc->iodir;
	new_gppu = sc->gppu;

	if ((flags & GPIO_PIN_INPUT) != 0)
		new_iodir |= bit;
	else if ((flags & GPIO_PIN_OUTPUT) != 0)
		new_iodir &= ~bit;

	if ((flags & GPIO_PIN_PULLUP) != 0)
		new_gppu |= bit;
	else
		new_gppu &= ~bit;

	error = mcp23008_write(sc, MCP23008_IODIR, new_iodir);
	if (error != 0) {
		sx_xunlock(&sc->lock);
		return (error);
	}
	sc->iodir = new_iodir;

	error = mcp23008_write(sc, MCP23008_GPPU, new_gppu);
	if (error != 0) {
		sx_xunlock(&sc->lock);
		return (error);
	}
	sc->gppu = new_gppu;

	sx_xunlock(&sc->lock);
	return (0);
}

static int
mcp23008_pin_get(device_t dev, uint32_t pin, unsigned int *val)
{
	struct mcp23008_softc *sc;
	uint8_t regval;
	int error;

	if (pin >= MCP23008_NUM_PINS || val == NULL)
		return (EINVAL);

	sc = device_get_softc(dev);

	sx_xlock(&sc->lock);
	error = mcp23008_read(sc, MCP23008_GPIO, &regval);
	sx_xunlock(&sc->lock);
	if (error != 0)
		return (error);

	*val = (regval & (1U << pin)) != 0 ? 1 : 0;
	return (0);
}

static int
mcp23008_pin_set(device_t dev, uint32_t pin, unsigned int val)
{
	struct mcp23008_softc *sc;
	uint8_t bit, new_olat;
	int error;

	if (pin >= MCP23008_NUM_PINS)
		return (EINVAL);

	sc = device_get_softc(dev);
	bit = 1U << pin;

	sx_xlock(&sc->lock);
	new_olat = sc->olat;
	if (val != 0)
		new_olat |= bit;
	else
		new_olat &= ~bit;

	error = mcp23008_write(sc, MCP23008_OLAT, new_olat);
	if (error == 0)
		sc->olat = new_olat;
	sx_xunlock(&sc->lock);

	return (error);
}

static int
mcp23008_pin_toggle(device_t dev, uint32_t pin)
{
	struct mcp23008_softc *sc;
	uint8_t new_olat;
	int error;

	if (pin >= MCP23008_NUM_PINS)
		return (EINVAL);

	sc = device_get_softc(dev);

	sx_xlock(&sc->lock);
	new_olat = sc->olat ^ (1U << pin);
	error = mcp23008_write(sc, MCP23008_OLAT, new_olat);
	if (error == 0)
		sc->olat = new_olat;
	sx_xunlock(&sc->lock);

	return (error);
}

static device_method_t mcp23008_methods[] = {
	DEVMETHOD(device_probe,		mcp23008_probe),
	DEVMETHOD(device_attach,	mcp23008_attach),
	DEVMETHOD(device_detach,	mcp23008_detach),

	/* GPIO methods */
	DEVMETHOD(gpio_get_bus,		mcp23008_get_bus),
	DEVMETHOD(gpio_pin_max,		mcp23008_pin_max),
	DEVMETHOD(gpio_pin_getcaps,	mcp23008_pin_getcaps),
	DEVMETHOD(gpio_pin_getflags,	mcp23008_pin_getflags),
	DEVMETHOD(gpio_pin_setflags,	mcp23008_pin_setflags),
	DEVMETHOD(gpio_pin_getname,	mcp23008_pin_getname),
	DEVMETHOD(gpio_pin_get,		mcp23008_pin_get),
	DEVMETHOD(gpio_pin_set,		mcp23008_pin_set),
	DEVMETHOD(gpio_pin_toggle,	mcp23008_pin_toggle),

	DEVMETHOD_END
};

static driver_t mcp23008_driver = {
	"gpio",
	mcp23008_methods,
	sizeof(struct mcp23008_softc)
};

DRIVER_MODULE(mcp23008, iicbus, mcp23008_driver, 0, 0);
MODULE_DEPEND(mcp23008, iicbus, IICBUS_MINVER, IICBUS_PREFVER, IICBUS_MAXVER);
MODULE_DEPEND(mcp23008, gpiobus, 1, 1, 1);
MODULE_VERSION(mcp23008, 1);
#ifdef FDT
IICBUS_FDT_PNP_INFO(compat_data);
#endif
