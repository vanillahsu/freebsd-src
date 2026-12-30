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
 * Phase 1 safe skeleton driver for the Seeed reTerminal STM32G030F6
 * I2C display bridge / backlight co-processor (0x45 legacy, 0x56 newer).
 */

#include <sys/cdefs.h>
#include "opt_platform.h"

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#ifdef FDT
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#endif

#include <dev/backlight/backlight.h>
#include <dev/iicbus/iicbus.h>
#include <dev/iicbus/iiconf.h>

#include "backlight_if.h"

/*
 * Set to 1 only after verifying the STM32G030F6 register map (0x45 / 0x56)
 * on real hardware running firmware v1.9+.
 */
#define	RETERM_STM32_HW_VERIFIED	0

#define	RETERM_STM32_ADDR_LEGACY	0x45
#define	RETERM_STM32_ADDR_NEW		0x56
#define	RETERM_STM32_BRIGHTNESS_MAX	255

#if RETERM_STM32_HW_VERIFIED
/* Populate with verified firmware v1.9+ register offset before enabling. */
#define	RETERM_STM32_REG_BACKLIGHT	0x00
#endif

static int reterm_stm32_enable = 0;

SYSCTL_NODE(_hw, OID_AUTO, reterm_stm32, CTLFLAG_RW | CTLFLAG_MPSAFE, 0,
    "Seeed reTerminal STM32G030 I2C bridge");
SYSCTL_INT(_hw_reterm_stm32, OID_AUTO, enable, CTLFLAG_RWTUN,
    &reterm_stm32_enable, 0,
    "Enable reTerminal STM32G030 register access "
    "(default 0; snapshotted at attach)");

struct reterm_stm32_softc {
	device_t		dev;
	struct cdev		*bl_cdev;
	struct sx		lock;
	struct sysctl_ctx_list	sysctl_ctx;
	uint32_t		addr_7bit;
	int			enabled;
	int			brightness;
};

#ifdef FDT
static struct ofw_compat_data compat_data[] = {
	{ "i2c_dsi,ili9881x",		1 },
	{ "seeed,reterminal-stm32",	1 },
	{ NULL,				0 }
};
#endif

#if RETERM_STM32_HW_VERIFIED
static int
reterm_stm32_pct_to_raw(uint32_t pct)
{

	if (pct > 100)
		pct = 100;
	return ((int)((pct * RETERM_STM32_BRIGHTNESS_MAX + 50) / 100));
}

static int
reterm_stm32_write_reg(struct reterm_stm32_softc *sc, uint8_t reg, uint8_t val)
{
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);
	error = iicdev_writeto(sc->dev, reg, &val, 1, IIC_WAIT);
	return (iic2errno(error));
}
#endif

static uint32_t
reterm_stm32_raw_to_pct(int raw)
{

	if (raw <= 0)
		return (0);
	if (raw >= RETERM_STM32_BRIGHTNESS_MAX)
		return (100);
	return ((uint32_t)((raw * 100 + RETERM_STM32_BRIGHTNESS_MAX / 2) /
	    RETERM_STM32_BRIGHTNESS_MAX));
}

static int
reterm_stm32_backlight_update_status(device_t dev,
    struct backlight_props *props)
{
	struct reterm_stm32_softc *sc;
#if RETERM_STM32_HW_VERIFIED
	int error, val;
#endif

	sc = device_get_softc(dev);
	if (props->brightness > 100)
		return (EINVAL);

	if (!sc->enabled || reterm_stm32_enable == 0)
		return (EOPNOTSUPP);

#if RETERM_STM32_HW_VERIFIED
	val = reterm_stm32_pct_to_raw(props->brightness);
	sx_xlock(&sc->lock);
	error = reterm_stm32_write_reg(sc, RETERM_STM32_REG_BACKLIGHT,
	    (uint8_t)val);
	if (error == 0)
		sc->brightness = val;
	sx_xunlock(&sc->lock);
	return (error);
#else
	/*
	 * Register map for STM32G030F6 firmware v1.9+ (0x45 / 0x56) is not
	 * yet verified on real hardware. Refuse writes until verified.
	 */
	return (EOPNOTSUPP);
#endif
}

static int
reterm_stm32_backlight_get_status(device_t dev, struct backlight_props *props)
{
	struct reterm_stm32_softc *sc;

	sc = device_get_softc(dev);
	sx_xlock(&sc->lock);
	props->brightness = reterm_stm32_raw_to_pct(sc->brightness);
	sx_xunlock(&sc->lock);
	props->nlevels = 0;
	return (0);
}

static int
reterm_stm32_backlight_get_info(device_t dev __unused,
    struct backlight_info *info)
{

	info->type = BACKLIGHT_TYPE_PANEL;
	strlcpy(info->name, "reterm_stm32", BACKLIGHTMAXNAMELENGTH);
	return (0);
}

static int
reterm_stm32_sysctl_state(SYSCTL_HANDLER_ARGS)
{
	struct reterm_stm32_softc *sc = arg1;
	const char *state;

	if (sc->enabled && reterm_stm32_enable != 0)
		state = RETERM_STM32_HW_VERIFIED ? "ready" : "stub";
	else
		state = "disabled";
	return (sysctl_handle_string(oidp, __DECONST(char *, state), 0, req));
}

static int
reterm_stm32_sysctl_addr(SYSCTL_HANDLER_ARGS)
{
	struct reterm_stm32_softc *sc = arg1;
	char buf[8];

	snprintf(buf, sizeof(buf), "0x%02x", sc->addr_7bit);
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}

static int
reterm_stm32_sysctl_brightness(SYSCTL_HANDLER_ARGS)
{
	struct reterm_stm32_softc *sc = arg1;
	int error, val;

	sx_xlock(&sc->lock);
	val = sc->brightness;
	sx_xunlock(&sc->lock);

	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);

	if (val < 0 || val > RETERM_STM32_BRIGHTNESS_MAX)
		return (EINVAL);

	if (!sc->enabled || reterm_stm32_enable == 0)
		return (EOPNOTSUPP);

#if RETERM_STM32_HW_VERIFIED
	sx_xlock(&sc->lock);
	error = reterm_stm32_write_reg(sc, RETERM_STM32_REG_BACKLIGHT,
	    (uint8_t)val);
	if (error == 0)
		sc->brightness = val;
	sx_xunlock(&sc->lock);
	return (error);
#else
	/*
	 * Register map for STM32G030F6 firmware v1.9+ (0x45 / 0x56) is not
	 * yet verified on real hardware. Refuse writes until verified.
	 */
	return (EOPNOTSUPP);
#endif
}

static int
reterm_stm32_probe(device_t dev)
{

#ifdef FDT
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);
#endif
	device_set_desc(dev, "Seeed reTerminal STM32G030 bridge/backlight");
	return (BUS_PROBE_DEFAULT);
}

static int
reterm_stm32_attach(device_t dev)
{
	struct reterm_stm32_softc *sc;
	struct sysctl_oid *tree;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->addr_7bit = iicbus_get_addr(dev) >> 1;
	sc->enabled = (reterm_stm32_enable != 0);
	sc->brightness = 0;

	if (sc->addr_7bit != RETERM_STM32_ADDR_LEGACY &&
	    sc->addr_7bit != RETERM_STM32_ADDR_NEW) {
		device_printf(dev,
		    "unexpected I2C address 0x%02x (expected 0x%02x or 0x%02x)\n",
		    sc->addr_7bit, RETERM_STM32_ADDR_LEGACY,
		    RETERM_STM32_ADDR_NEW);
	}

	sx_init(&sc->lock, "reterm_stm32");
	sysctl_ctx_init(&sc->sysctl_ctx);

	tree = device_get_sysctl_tree(dev);
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
	    "state", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE,
	    sc, 0, reterm_stm32_sysctl_state, "A",
	    "Bridge state (disabled, stub, or ready)");
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
	    "addr", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE,
	    sc, 0, reterm_stm32_sysctl_addr, "A",
	    "7-bit I2C slave address");
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
	    "brightness", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE,
	    sc, 0, reterm_stm32_sysctl_brightness, "I",
	    "Backlight brightness (0-255; opt-in, requires hw verification)");

	sc->bl_cdev = backlight_register("reterm_stm32", dev);
	if (sc->bl_cdev == NULL)
		device_printf(dev, "cannot register backlight device\n");

	if (!sc->enabled) {
		device_printf(dev,
		    "addr 0x%02x (disabled; set hw.reterm_stm32.enable=1 to opt in)\n",
		    sc->addr_7bit);
	} else {
		device_printf(dev,
		    "addr 0x%02x (%s, hw_verified=%d)\n",
		    sc->addr_7bit, RETERM_STM32_HW_VERIFIED ? "ready" : "stub",
		    RETERM_STM32_HW_VERIFIED);
	}

	return (0);
}

static int
reterm_stm32_detach(device_t dev)
{
	struct reterm_stm32_softc *sc;

	sc = device_get_softc(dev);
	if (sc->bl_cdev != NULL)
		backlight_destroy(sc->bl_cdev);
	sysctl_ctx_free(&sc->sysctl_ctx);
	sx_destroy(&sc->lock);
	return (0);
}

static device_method_t reterm_stm32_methods[] = {
	DEVMETHOD(device_probe,		reterm_stm32_probe),
	DEVMETHOD(device_attach,	reterm_stm32_attach),
	DEVMETHOD(device_detach,	reterm_stm32_detach),

	/* backlight interface */
	DEVMETHOD(backlight_update_status,	reterm_stm32_backlight_update_status),
	DEVMETHOD(backlight_get_status,		reterm_stm32_backlight_get_status),
	DEVMETHOD(backlight_get_info,		reterm_stm32_backlight_get_info),

	DEVMETHOD_END
};

static driver_t reterm_stm32_driver = {
	"reterm_stm32",
	reterm_stm32_methods,
	sizeof(struct reterm_stm32_softc)
};

DRIVER_MODULE(reterm_stm32, iicbus, reterm_stm32_driver, NULL, NULL);
MODULE_VERSION(reterm_stm32, 1);
MODULE_DEPEND(reterm_stm32, iicbus, IICBUS_MINVER, IICBUS_PREFVER, IICBUS_MAXVER);
MODULE_DEPEND(reterm_stm32, backlight, 1, 1, 1);
IICBUS_FDT_PNP_INFO(compat_data);
