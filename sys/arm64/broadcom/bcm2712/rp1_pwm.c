/*-
 * SPDX-License-Identifier: ISC
 *
 * Copyright (c) 2025 Marcus Glocker <mglocker@openbsd.org>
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
 * PWM controller of the RP1 (Raspberry Pi 5).
 *
 * Derived from the OpenBSD rpipwm(4) driver.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/clk/clk.h>
#include <dev/fdt/fdt_pinctrl.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/pwm/pwmbus.h>
#include <dev/pwm/pwmc.h>

#include "pwmbus_if.h"

#define	RP1_PWM_NCHANNELS	4

#define	PWM_GLOBAL_CTRL		0x00
#define	 PWM_GLOBAL_CTRL_EN(ch)	(1U << (ch))
#define	 PWM_GLOBAL_CTRL_UPDATE	(1U << 31)
#define	PWM_CHAN_CTRL(ch)	(0x14 + (ch) * 16)
#define	 PWM_CHAN_CTRL_TRAILING	(1 << 0)
#define	 PWM_CHAN_CTRL_INVERT	(1 << 3)
#define	 PWM_CHAN_CTRL_FIFO_POP	(1 << 8)
#define	PWM_CHAN_RANGE(ch)	(0x18 + (ch) * 16)
#define	PWM_CHAN_DUTY(ch)	(0x20 + (ch) * 16)

#define	NS_PER_SEC		1000000000ULL

/* For the fan driver, which has the same prototype. */
int	rp1_pwm_read_reg(device_t dev, uint32_t reg, uint32_t *val);

struct rp1_pwm_softc {
	device_t	dev;
	struct resource	*res;
	struct mtx	mtx;
	clk_t		clk;
	uint64_t	clk_freq;
	struct {
		u_int	period;
		u_int	duty;
	} chan[RP1_PWM_NCHANNELS];
};

static int
rp1_pwm_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "raspberrypi,rp1-pwm"))
		return (ENXIO);

	device_set_desc(dev, "RP1 PWM controller");
	return (BUS_PROBE_DEFAULT);
}

static int
rp1_pwm_attach(device_t dev)
{
	struct rp1_pwm_softc *sc;
	phandle_t node;
	int error, i, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	node = ofw_bus_get_node(dev);

	rid = 0;
	sc->res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->res == NULL) {
		device_printf(dev, "cannot allocate memory resource\n");
		return (ENXIO);
	}

	error = clk_get_by_ofw_index(dev, 0, 0, &sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot get clock\n");
		goto fail;
	}
	clk_set_assigned(dev, node);
	error = clk_enable(sc->clk);
	if (error == 0)
		error = clk_get_freq(sc->clk, &sc->clk_freq);
	if (error == 0 && sc->clk_freq == 0)
		error = ENXIO;
	if (error != 0) {
		device_printf(dev, "cannot enable clock\n");
		goto fail;
	}

	mtx_init(&sc->mtx, device_get_nameunit(dev), NULL, MTX_DEF);
	for (i = 0; i < RP1_PWM_NCHANNELS; i++) {
		sc->chan[i].period =
		    ((uint64_t)bus_read_4(sc->res, PWM_CHAN_RANGE(i)) + 1) *
		    NS_PER_SEC / sc->clk_freq;
		sc->chan[i].duty = bus_read_4(sc->res, PWM_CHAN_DUTY(i)) *
		    NS_PER_SEC / sc->clk_freq;
	}

	OF_device_register_xref(OF_xref_from_node(node), dev);
	device_add_child(dev, "pwmbus", DEVICE_UNIT_ANY);
	bus_attach_children(dev);
	return (0);

fail:
	if (sc->clk != NULL)
		clk_release(sc->clk);
	bus_release_resource(dev, SYS_RES_MEMORY, 0, sc->res);
	return (error);
}

/* Make changed settings effective. */
static void
rp1_pwm_update(struct rp1_pwm_softc *sc, uint32_t clr, uint32_t set)
{
	uint32_t val;

	mtx_assert(&sc->mtx, MA_OWNED);
	val = bus_read_4(sc->res, PWM_GLOBAL_CTRL);
	val = (val & ~clr) | set;
	bus_write_4(sc->res, PWM_GLOBAL_CTRL, val);
	bus_write_4(sc->res, PWM_GLOBAL_CTRL, val | PWM_GLOBAL_CTRL_UPDATE);
}

static int
rp1_pwm_channel_count(device_t dev, u_int *nchannel)
{
	*nchannel = RP1_PWM_NCHANNELS;
	return (0);
}

static int
rp1_pwm_channel_config(device_t dev, u_int channel, u_int period, u_int duty)
{
	struct rp1_pwm_softc *sc;
	uint64_t ticks;
	uint32_t ctrl;

	sc = device_get_softc(dev);
	if (channel >= RP1_PWM_NCHANNELS || duty > period)
		return (EINVAL);
	ticks = period * sc->clk_freq / NS_PER_SEC;
	if (ticks < 2 || ticks > UINT32_MAX)
		return (EINVAL);

	mtx_lock(&sc->mtx);
	/* Keep the polarity and select the only supported mode. */
	ctrl = bus_read_4(sc->res, PWM_CHAN_CTRL(channel)) &
	    PWM_CHAN_CTRL_INVERT;
	bus_write_4(sc->res, PWM_CHAN_CTRL(channel),
	    ctrl | PWM_CHAN_CTRL_TRAILING | PWM_CHAN_CTRL_FIFO_POP);
	/*
	 * The counter runs from 0 to RANGE inclusive, and the output is active
	 * while it is below DUTY.
	 */
	bus_write_4(sc->res, PWM_CHAN_RANGE(channel), ticks - 1);
	bus_write_4(sc->res, PWM_CHAN_DUTY(channel),
	    duty * sc->clk_freq / NS_PER_SEC);
	rp1_pwm_update(sc, 0, 0);
	sc->chan[channel].period = period;
	sc->chan[channel].duty = duty;
	mtx_unlock(&sc->mtx);
	return (0);
}

static int
rp1_pwm_channel_get_config(device_t dev, u_int channel, u_int *period,
    u_int *duty)
{
	struct rp1_pwm_softc *sc;

	sc = device_get_softc(dev);
	if (channel >= RP1_PWM_NCHANNELS)
		return (EINVAL);
	mtx_lock(&sc->mtx);
	*period = sc->chan[channel].period;
	*duty = sc->chan[channel].duty;
	mtx_unlock(&sc->mtx);
	return (0);
}

static int
rp1_pwm_channel_set_flags(device_t dev, u_int channel, uint32_t flags)
{
	struct rp1_pwm_softc *sc;
	uint32_t ctrl;

	sc = device_get_softc(dev);
	if (channel >= RP1_PWM_NCHANNELS ||
	    (flags & ~PWM_POLARITY_INVERTED) != 0)
		return (EINVAL);

	mtx_lock(&sc->mtx);
	ctrl = bus_read_4(sc->res, PWM_CHAN_CTRL(channel));
	if ((flags & PWM_POLARITY_INVERTED) != 0)
		ctrl |= PWM_CHAN_CTRL_INVERT;
	else
		ctrl &= ~PWM_CHAN_CTRL_INVERT;
	bus_write_4(sc->res, PWM_CHAN_CTRL(channel), ctrl);
	rp1_pwm_update(sc, 0, 0);
	mtx_unlock(&sc->mtx);
	return (0);
}

static int
rp1_pwm_channel_get_flags(device_t dev, u_int channel, uint32_t *flags)
{
	struct rp1_pwm_softc *sc;

	sc = device_get_softc(dev);
	if (channel >= RP1_PWM_NCHANNELS)
		return (EINVAL);
	*flags = (bus_read_4(sc->res, PWM_CHAN_CTRL(channel)) &
	    PWM_CHAN_CTRL_INVERT) != 0 ? PWM_POLARITY_INVERTED : 0;
	return (0);
}

static int
rp1_pwm_channel_enable(device_t dev, u_int channel, bool enable)
{
	struct rp1_pwm_softc *sc;

	sc = device_get_softc(dev);
	if (channel >= RP1_PWM_NCHANNELS)
		return (EINVAL);
	mtx_lock(&sc->mtx);
	rp1_pwm_update(sc, PWM_GLOBAL_CTRL_EN(channel),
	    enable ? PWM_GLOBAL_CTRL_EN(channel) : 0);
	mtx_unlock(&sc->mtx);
	return (0);
}

static int
rp1_pwm_channel_is_enabled(device_t dev, u_int channel, bool *enabled)
{
	struct rp1_pwm_softc *sc;

	sc = device_get_softc(dev);
	if (channel >= RP1_PWM_NCHANNELS)
		return (EINVAL);
	*enabled = (bus_read_4(sc->res, PWM_GLOBAL_CTRL) &
	    PWM_GLOBAL_CTRL_EN(channel)) != 0;
	return (0);
}

static phandle_t
rp1_pwm_get_node(device_t bus, device_t dev)
{
	/* pwmbus shares our node. */
	return (ofw_bus_get_node(bus));
}

static device_method_t rp1_pwm_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		rp1_pwm_probe),
	DEVMETHOD(device_attach,	rp1_pwm_attach),

	/* ofw_bus interface */
	DEVMETHOD(ofw_bus_get_node,	rp1_pwm_get_node),

	/* pwmbus interface */
	DEVMETHOD(pwmbus_channel_count,		rp1_pwm_channel_count),
	DEVMETHOD(pwmbus_channel_config,	rp1_pwm_channel_config),
	DEVMETHOD(pwmbus_channel_get_config,	rp1_pwm_channel_get_config),
	DEVMETHOD(pwmbus_channel_set_flags,	rp1_pwm_channel_set_flags),
	DEVMETHOD(pwmbus_channel_get_flags,	rp1_pwm_channel_get_flags),
	DEVMETHOD(pwmbus_channel_enable,	rp1_pwm_channel_enable),
	DEVMETHOD(pwmbus_channel_is_enabled,	rp1_pwm_channel_is_enabled),

	DEVMETHOD_END
};

DEFINE_CLASS_0(pwm, rp1_pwm_driver, rp1_pwm_methods,
    sizeof(struct rp1_pwm_softc));

/*
 * The firmware of the RP1 stores the speed of the fan in an otherwise unused
 * register, the device tree tells which one.
 */
int
rp1_pwm_read_reg(device_t dev, uint32_t reg, uint32_t *val)
{
	struct rp1_pwm_softc *sc;

	if (device_get_driver(dev) != &rp1_pwm_driver ||
	    !device_is_attached(dev))
		return (ENXIO);
	sc = device_get_softc(dev);
	if (reg % 4 != 0 || reg >= rman_get_size(sc->res))
		return (EINVAL);
	*val = bus_read_4(sc->res, reg);
	return (0);
}

DRIVER_MODULE(rp1_pwm, simplebus, rp1_pwm_driver, 0, 0);
