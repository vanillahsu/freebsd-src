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
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * AK7375 from Asahi Kasei: moves the lens of a camera with a voice coil.  It is
 * in modules with an IMX519.  There is no public data sheet; the registers are
 * those that the driver of Linux uses.
 *
 * The chip has power only while frames are captured.  Without power a spring
 * holds the lens.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/videoio.h>

#include <dev/iicbus/iicbus.h>
#include <dev/iicbus/iiconf.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/regulator/regulator.h>
#include <dev/video/video.h>

#include "camlens_if.h"

#define	AK7375_POSITION		0x00	/* 16 bits, the upper 12 are used */
#define	 AK7375_POSITION_SHIFT	4
#define	 AK7375_POSITION_MAX	4095
#define	AK7375_MODE		0x02
#define	 AK7375_MODE_ACTIVE	0x00
#define	 AK7375_MODE_STANDBY	0x40

#define	AK7375_POWER_ON_MS	10

/*
 * The lens moves in steps, or it would hit its end with a noise.  All the way
 * takes 64 of them.
 */
#define	AK7375_STEP		64
#define	AK7375_STEP_MS		1

struct ak7375_softc {
	device_t	dev;
	struct sx	lock;
	regulator_t	supply;
	bool		active;
	int32_t		position;	/* As set by the user */
	int32_t		current;	/* While active */
};

static struct ofw_compat_data compat_data[] = {
	{ "asahi-kasei,ak7375",	1 },
	{ NULL,			0 }
};

/*
 * Register access.  Signals must not interrupt it, or the lens could not be
 * stopped when a program is killed.
 */
static int
ak7375_write(struct ak7375_softc *sc, uint8_t *data, u_int len)
{
	struct iic_msg msg;
	int error;

	msg.slave = iicbus_get_addr(sc->dev);
	msg.flags = IIC_M_WR;
	msg.len = len;
	msg.buf = data;
	/* After an error the lens may jump, so try it once more. */
	error = iicbus_transfer_excl(sc->dev, &msg, 1, IIC_WAIT);
	if (error != 0)
		error = iicbus_transfer_excl(sc->dev, &msg, 1, IIC_WAIT);
	return (iic2errno(error));
}

static int
ak7375_set_mode(struct ak7375_softc *sc, uint8_t mode)
{
	uint8_t data[2] = { AK7375_MODE, mode };

	return (ak7375_write(sc, data, sizeof(data)));
}

static int
ak7375_write_position(struct ak7375_softc *sc, int32_t position)
{
	uint8_t data[3] = { AK7375_POSITION };
	int error;

	be16enc(&data[1], position << AK7375_POSITION_SHIFT);
	error = ak7375_write(sc, data, sizeof(data));
	if (error == 0)
		sc->current = position;
	return (error);
}

static int
ak7375_move(struct ak7375_softc *sc, int32_t position)
{
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);
	while (sc->current != position) {
		if (position > sc->current)
			error = ak7375_write_position(sc,
			    MIN(sc->current + AK7375_STEP, position));
		else
			error = ak7375_write_position(sc,
			    MAX(sc->current - AK7375_STEP, position));
		if (error != 0)
			return (error);
		pause_sbt("ak7375", AK7375_STEP_MS * SBT_1MS, 0, 0);
	}
	return (0);
}

static int
ak7375_power_on(struct ak7375_softc *sc)
{
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);
	if (sc->supply != NULL) {
		error = regulator_enable(sc->supply);
		if (error != 0) {
			device_printf(sc->dev, "cannot enable the supply\n");
			return (error);
		}
	}
	pause_sbt("ak7375", AK7375_POWER_ON_MS * SBT_1MS, 0, 0);
	return (0);
}

static void
ak7375_power_off(struct ak7375_softc *sc)
{
	sx_assert(&sc->lock, SA_XLOCKED);
	if (sc->supply != NULL)
		(void)regulator_disable(sc->supply);
}

/* Put the lens down gently.  With a broken bus it only loses its power. */
static void
ak7375_park(struct ak7375_softc *sc)
{
	(void)ak7375_move(sc, 0);
	(void)ak7375_set_mode(sc, AK7375_MODE_STANDBY);
	ak7375_power_off(sc);
}

/*
 * Interface for the receiver.
 */
static int
ak7375_probe_hw(device_t dev)
{
	struct ak7375_softc *sc;
	int error;

	sc = device_get_softc(dev);
	error = 0;
	sx_xlock(&sc->lock);
	if (sc->supply == NULL) {
		error = regulator_get_by_ofw_property(dev, 0, "vdd-supply",
		    &sc->supply);
		if (error != 0) {
			sc->supply = NULL;
			/* Without that property it is always on. */
			if (error != ENOENT) {
				device_printf(dev,
				    "cannot get the supply: %d\n", error);
				goto out;
			}
		}
	}
	error = ak7375_power_on(sc);
	if (error != 0)
		goto out;
	/* The chip has no known identification.  This does not move the lens. */
	error = ak7375_set_mode(sc, AK7375_MODE_STANDBY);
	if (error != 0)
		device_printf(dev, "no answer from the lens: %d\n", error);
	else
		device_printf(dev, "the lens answers\n");
	ak7375_power_off(sc);
out:
	sx_xunlock(&sc->lock);
	return (error);
}

static int
ak7375_start(device_t dev)
{
	struct ak7375_softc *sc;
	int error;

	sc = device_get_softc(dev);
	sx_xlock(&sc->lock);
	if (sc->active) {
		sx_xunlock(&sc->lock);
		return (EBUSY);
	}
	error = ak7375_power_on(sc);
	if (error != 0) {
		sx_xunlock(&sc->lock);
		return (error);
	}
	error = ak7375_set_mode(sc, AK7375_MODE_ACTIVE);
	sc->current = 0;
	if (error == 0)
		error = ak7375_write_position(sc, 0);
	if (error == 0)
		error = ak7375_move(sc, sc->position);
	if (error == 0)
		sc->active = true;
	else {
		device_printf(dev, "cannot move the lens: %d\n", error);
		ak7375_park(sc);
	}
	sx_xunlock(&sc->lock);
	return (error);
}

static void
ak7375_stop(device_t dev)
{
	struct ak7375_softc *sc;

	sc = device_get_softc(dev);
	sx_xlock(&sc->lock);
	if (sc->active) {
		ak7375_park(sc);
		sc->active = false;
	}
	sx_xunlock(&sc->lock);
}

static int
ak7375_query_control(device_t dev, struct video_control_desc *desc)
{
	if (desc->id != V4L2_CID_FOCUS_ABSOLUTE)
		return (EINVAL);
	desc->type = V4L2_CTRL_TYPE_INTEGER;
	strlcpy(desc->name, "Focus", sizeof(desc->name));
	desc->minimum = 0;
	desc->maximum = AK7375_POSITION_MAX;
	desc->step = 1;
	desc->default_value = 0;
	desc->flags = 0;
	return (0);
}

static int
ak7375_get_control(device_t dev, struct video_control *control)
{
	struct ak7375_softc *sc;

	if (control->id != V4L2_CID_FOCUS_ABSOLUTE)
		return (EINVAL);
	sc = device_get_softc(dev);
	sx_slock(&sc->lock);
	control->value = sc->position;
	sx_sunlock(&sc->lock);
	return (0);
}

static int
ak7375_set_control(device_t dev, const struct video_control *control)
{
	struct ak7375_softc *sc;
	int error;

	if (control->id != V4L2_CID_FOCUS_ABSOLUTE)
		return (EINVAL);
	if (control->value < 0 || control->value > AK7375_POSITION_MAX)
		return (ERANGE);

	sc = device_get_softc(dev);
	error = 0;
	sx_xlock(&sc->lock);
	if (sc->active)
		error = ak7375_move(sc, control->value);
	if (error == 0)
		sc->position = control->value;
	sx_xunlock(&sc->lock);
	return (error);
}

/*
 * Device interface.
 */
static int
ak7375_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "AK7375 lens driver");
	return (BUS_PROBE_DEFAULT);
}

static int
ak7375_attach(device_t dev)
{
	struct ak7375_softc *sc;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sx_init(&sc->lock, device_get_nameunit(dev));

	/*
	 * The regulator may attach later, so the hardware is not touched before
	 * the receiver asks for it.
	 */
	OF_device_register_xref(OF_xref_from_node(ofw_bus_get_node(dev)), dev);
	return (0);
}

/* The receiver keeps a reference. */
static int
ak7375_detach(device_t dev)
{
	return (EBUSY);
}

static device_method_t ak7375_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		ak7375_probe),
	DEVMETHOD(device_attach,	ak7375_attach),
	DEVMETHOD(device_detach,	ak7375_detach),

	/* Camera lens interface */
	DEVMETHOD(camlens_probe_hw,	ak7375_probe_hw),
	DEVMETHOD(camlens_start,	ak7375_start),
	DEVMETHOD(camlens_stop,		ak7375_stop),
	DEVMETHOD(camlens_query_control, ak7375_query_control),
	DEVMETHOD(camlens_get_control,	ak7375_get_control),
	DEVMETHOD(camlens_set_control,	ak7375_set_control),

	DEVMETHOD_END
};

DEFINE_CLASS_0(ak7375, ak7375_driver, ak7375_methods,
    sizeof(struct ak7375_softc));
DRIVER_MODULE(ak7375, iicbus, ak7375_driver, 0, 0);
MODULE_VERSION(ak7375, 1);
MODULE_DEPEND(ak7375, iicbus, IICBUS_MINVER, IICBUS_PREFVER, IICBUS_MAXVER);
IICBUS_FDT_PNP_INFO(compat_data);
