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
 * Fan of the Raspberry Pi 5, connected to a channel of a PWM controller.
 *
 * The temperature of the SoC is polled from the firmware.  The fan runs at
 * full speed if it cannot be determined.  The temperatures to change the speed
 * at are those of the thermal zone in the device tree that uses the fan.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/pwm/ofw_pwm.h>
#include <dev/pwm/pwmc.h>

#include <arm/broadcom/bcm2835/bcm2835_firmware.h>

#include "pwmbus_if.h"

#define	RPI_FAN_MAX_LEVELS	8
#define	RPI_FAN_MAX_DUTY	255
#define	RPI_FAN_POLL_MS		2000
/* Polls without a rotation before the fan is considered to be stuck. */
#define	RPI_FAN_STUCK_POLLS	5

/*
 * Limits for the values of the device tree.  The firmware throttles the SoC at
 * 85 degrees, there is no point in starting the fan later than that.
 */
#define	RPI_FAN_MAX_TRIP	85000
#define	RPI_FAN_MAX_HYSTERESIS	30000
#define	RPI_FAN_NO_TRIP		INT_MAX

/* All temperatures are in millidegree Celsius. */
struct rpi_fan_trip {
	int	temp;
	int	hyst;	/* Decrease needed before the fan slows down. */
};

/* Used for level 1 and up if the device tree doesn't have any. */
static const struct rpi_fan_trip rpi_fan_default_trips[] = {
	{ 50000, 5000 },
	{ 60000, 5000 },
	{ 67500, 5000 },
	{ 75000, 5000 },
};

/* Provided by rp1_pwm.c. */
int	rp1_pwm_read_reg(device_t dev, uint32_t reg, uint32_t *val);

struct rpi_fan_softc {
	device_t		dev;
	pwm_channel_t		pwm;
	struct sx		lock;
	struct timeout_task	task;
	pcell_t			duty[RPI_FAN_MAX_LEVELS];
	struct rpi_fan_trip	trips[RPI_FAN_MAX_LEVELS - 1];
	int			nlevels;
	int			level;
	int			manual;	/* Level set by the user or -1 */
	int			temp;
	bool			enabled;
	bool			warned;
	bool			stopping;

	/* The register with the speed of the fan. */
	phandle_t		rpm_xref;	/* 0 if there is none */
	pcell_t			rpm_offset;
	int			stuck;
	bool			has_rpm;	/* Known to be working */
};

static struct ofw_compat_data compat_data[] = {
	{ "pwm-fan",	1 },
	{ NULL,		0 }
};

static int
rpi_fan_probe(device_t dev)
{
	phandle_t root;

	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);
	/* The binding is generic, but the temperature source is not. */
	root = OF_finddevice("/");
	if (!ofw_bus_node_is_compatible(root, "brcm,bcm2712"))
		return (ENXIO);

	device_set_desc(dev, "Raspberry Pi fan");
	return (BUS_PROBE_DEFAULT);
}

static int
rpi_fan_read_temp(int *temp)
{
	union msg_get_temperature_body msg;
	device_t firmware;
	int error;

	firmware = devclass_get_device(devclass_find("bcm2835_firmware"), 0);
	if (firmware == NULL)
		return (ENXIO);
	memset(&msg, 0, sizeof(msg));
	msg.req.temperature_id = 0;
	error = bcm2835_firmware_property(firmware,
	    BCM2835_FIRMWARE_TAG_GET_TEMPERATURE, &msg, sizeof(msg));
	if (error != 0)
		return (error);
	/* The firmware reports 0 if it does not know. */
	if (msg.resp.value == 0)
		return (EIO);
	*temp = msg.resp.value;
	return (0);
}

static int
rpi_fan_set_level(struct rpi_fan_softc *sc, int level)
{
	u_int duty;
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);
	duty = (uint64_t)sc->pwm->period * sc->duty[level] / RPI_FAN_MAX_DUTY;
	error = PWMBUS_CHANNEL_CONFIG(sc->pwm->dev, sc->pwm->channel,
	    sc->pwm->period, duty);
	if (error == 0)
		sc->level = level;
	return (error);
}

static int
rpi_fan_pick_level(struct rpi_fan_softc *sc)
{
	int i, level, trip;

	level = 0;
	for (i = 0; i + 1 < sc->nlevels; i++) {
		trip = sc->trips[i].temp;
		if (trip == RPI_FAN_NO_TRIP)
			continue;
		if (sc->level > i)
			trip -= sc->trips[i].hyst;
		if (sc->temp >= trip)
			level = i + 1;
	}
	return (level);
}

/* The highest level used by the trip points, or -1. */
static int
rpi_fan_hottest_level(struct rpi_fan_softc *sc)
{
	int i;

	for (i = sc->nlevels - 1; i > 0; i--) {
		if (sc->trips[i - 1].temp != RPI_FAN_NO_TRIP)
			return (i);
	}
	return (-1);
}

static int
rpi_fan_read_rpm(struct rpi_fan_softc *sc, uint32_t *rpm)
{
	device_t dev;
	int error;

	dev = OF_device_from_xref(sc->rpm_xref);
	if (dev == NULL)
		return (ENXIO);
	error = rp1_pwm_read_reg(dev, sc->rpm_offset, rpm);
	/* Failed reads from PCIe devices return this. */
	if (error == 0 && *rpm == UINT32_MAX)
		error = EIO;
	return (error);
}

/* This is only to inform, the speed is never changed because of it. */
static void
rpi_fan_check_rpm(struct rpi_fan_softc *sc)
{
	uint32_t rpm;

	if (sc->rpm_xref == 0 || rpi_fan_read_rpm(sc, &rpm) != 0)
		return;
	if (rpm != 0)
		sc->has_rpm = true;
	if (rpm != 0 || !sc->has_rpm || sc->duty[sc->level] == 0) {
		sc->stuck = 0;
		return;
	}
	if (sc->stuck <= RPI_FAN_STUCK_POLLS &&
	    ++sc->stuck == RPI_FAN_STUCK_POLLS)
		device_printf(sc->dev, "warning: the fan does not turn\n");
}

static int
rpi_fan_init_pwm(struct rpi_fan_softc *sc)
{
	int error;

	if (sc->pwm == NULL) {
		error = pwm_get_by_ofw_idx(sc->dev, ofw_bus_get_node(sc->dev),
		    0, &sc->pwm);
		if (error != 0) {
			sc->pwm = NULL;
			return (error);
		}
	}
	(void)PWMBUS_CHANNEL_SET_FLAGS(sc->pwm->dev, sc->pwm->channel,
	    sc->pwm->flags & PWM_POLARITY_INVERTED);
	error = rpi_fan_set_level(sc, sc->nlevels - 1);
	if (error == 0)
		error = PWMBUS_CHANNEL_ENABLE(sc->pwm->dev, sc->pwm->channel,
		    true);
	if (error == 0)
		sc->enabled = true;
	return (error);
}

static void
rpi_fan_task(void *arg, int pending)
{
	struct rpi_fan_softc *sc;
	int error, level;

	sc = arg;
	sx_xlock(&sc->lock);
	/* The PWM controller is behind PCIe and may attach after the fan. */
	if (!sc->enabled) {
		error = rpi_fan_init_pwm(sc);
		if (error != 0) {
			if (sc->pwm != NULL && !sc->warned) {
				device_printf(sc->dev,
				    "cannot start fan: %d\n", error);
				sc->warned = true;
			}
			goto out;
		}
		sc->warned = false;
	}

	rpi_fan_check_rpm(sc);
	error = rpi_fan_read_temp(&sc->temp);
	if (error != 0 && !sc->warned) {
		device_printf(sc->dev, "cannot read temperature: %d\n", error);
		sc->warned = true;
	}
	if (error != 0)
		level = sc->nlevels - 1;
	else {
		level = rpi_fan_pick_level(sc);
		/* A manual level must not let the SoC overheat. */
		if (level == rpi_fan_hottest_level(sc))
			level = sc->nlevels - 1;
		else if (sc->manual >= 0)
			level = sc->manual;
	}
	if (level != sc->level)
		(void)rpi_fan_set_level(sc, level);
out:
	if (!sc->stopping)
		taskqueue_enqueue_timeout(taskqueue_thread, &sc->task,
		    MAX(1, RPI_FAN_POLL_MS * hz / 1000));
	sx_xunlock(&sc->lock);
}

static int
rpi_fan_level_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct rpi_fan_softc *sc;
	int error, val;

	sc = arg1;
	val = sc->manual;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val < -1 || val >= sc->nlevels)
		return (EINVAL);

	sx_xlock(&sc->lock);
	sc->manual = val;
	if (val >= 0 && sc->enabled)
		error = rpi_fan_set_level(sc, val);
	sx_xunlock(&sc->lock);
	return (error);
}

static int
rpi_fan_rpm_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t val;
	int error;

	error = rpi_fan_read_rpm(arg1, &val);
	if (error != 0)
		return (error);
	return (sysctl_handle_32(oidp, &val, 0, req));
}

/* Add the trip point of a cooling map if it is about this fan. */
static void
rpi_fan_parse_map(struct rpi_fan_softc *sc, phandle_t map)
{
	struct rpi_fan_trip *trip;
	phandle_t fan, node;
	pcell_t *cells, hyst, temp, xref;
	int i, n;

	if (OF_getencprop(map, "trip", &xref, sizeof(xref)) <= 0)
		return;
	node = OF_node_from_xref(xref);
	if (OF_getencprop(node, "temperature", &temp, sizeof(temp)) <= 0)
		return;
	if (OF_getencprop(node, "hysteresis", &hyst, sizeof(hyst)) <= 0)
		hyst = 0;

	n = OF_getencprop_alloc_multi(map, "cooling-device", sizeof(*cells),
	    (void **)&cells);
	if (n <= 0)
		return;
	fan = ofw_bus_get_node(sc->dev);
	/* Each entry consists of a device and its lowest and highest level. */
	for (i = 0; i + 2 < n; i += 3) {
		if (OF_node_from_xref(cells[i]) != fan ||
		    cells[i + 1] == 0 || cells[i + 1] >= sc->nlevels)
			continue;
		trip = &sc->trips[cells[i + 1] - 1];
		if ((int)temp < trip->temp) {
			trip->temp = (int)temp;
			trip->hyst = (int)hyst;
		}
	}
	OF_prop_free(cells);
}

static bool
rpi_fan_parse_trips(struct rpi_fan_softc *sc)
{
	phandle_t map, maps, zone, zones;
	int i, last;

	for (i = 0; i < nitems(sc->trips); i++)
		sc->trips[i].temp = RPI_FAN_NO_TRIP;
	zones = OF_finddevice("/thermal-zones");
	if (zones == -1)
		return (false);
	for (zone = OF_child(zones); zone > 0; zone = OF_peer(zone)) {
		maps = ofw_bus_find_child(zone, "cooling-maps");
		if (maps == 0)
			continue;
		for (map = OF_child(maps); map > 0; map = OF_peer(map))
			rpi_fan_parse_map(sc, map);
	}

	/* A higher level has to need a higher temperature. */
	last = -1;
	for (i = 0; i < nitems(sc->trips); i++) {
		if (sc->trips[i].temp == RPI_FAN_NO_TRIP)
			continue;
		if (sc->trips[i].temp <= last ||
		    sc->trips[i].temp > RPI_FAN_MAX_TRIP ||
		    sc->trips[i].hyst < 0 ||
		    sc->trips[i].hyst > RPI_FAN_MAX_HYSTERESIS) {
			device_printf(sc->dev, "ignoring implausible "
			    "temperature for level %d and all others\n", i + 1);
			return (false);
		}
		last = sc->trips[i].temp;
	}
	return (last != -1);
}

static void
rpi_fan_init_trips(struct rpi_fan_softc *sc)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *tree;
	char name[32];
	int i;

	if (!rpi_fan_parse_trips(sc)) {
		for (i = 0; i < nitems(sc->trips); i++) {
			if (i < nitems(rpi_fan_default_trips))
				sc->trips[i] = rpi_fan_default_trips[i];
			else
				sc->trips[i].temp = RPI_FAN_NO_TRIP;
		}
	}

	ctx = device_get_sysctl_ctx(sc->dev);
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));
	for (i = 0; i + 1 < sc->nlevels; i++) {
		if (sc->trips[i].temp == RPI_FAN_NO_TRIP)
			continue;
		snprintf(name, sizeof(name), "trip%d", i + 1);
		SYSCTL_ADD_INT(ctx, tree, OID_AUTO, name, CTLFLAG_RD,
		    &sc->trips[i].temp, 0,
		    "Temperature to switch to this level at");
		snprintf(name, sizeof(name), "trip%d_hysteresis", i + 1);
		SYSCTL_ADD_INT(ctx, tree, OID_AUTO, name, CTLFLAG_RD,
		    &sc->trips[i].hyst, 0,
		    "Decrease of the temperature needed to leave this level");
	}
}

static int
rpi_fan_attach(device_t dev)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *tree;
	struct rpi_fan_softc *sc;
	phandle_t node;
	ssize_t len;
	int i;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->manual = -1;
	node = ofw_bus_get_node(dev);

	len = OF_getencprop(node, "cooling-levels", sc->duty,
	    sizeof(sc->duty));
	if (len < (ssize_t)(2 * sizeof(pcell_t))) {
		device_printf(dev, "missing cooling-levels\n");
		return (ENXIO);
	}
	sc->nlevels = MIN(len, sizeof(sc->duty)) / sizeof(pcell_t);
	for (i = 0; i < sc->nlevels; i++)
		sc->duty[i] = MIN(sc->duty[i], RPI_FAN_MAX_DUTY);

	if (OF_getencprop(node, "rpm-regmap", &sc->rpm_xref,
	    sizeof(sc->rpm_xref)) != sizeof(sc->rpm_xref) ||
	    OF_getencprop(node, "rpm-offset", &sc->rpm_offset,
	    sizeof(sc->rpm_offset)) != sizeof(sc->rpm_offset))
		sc->rpm_xref = 0;

	sx_init(&sc->lock, device_get_nameunit(dev));
	rpi_fan_init_trips(sc);

	ctx = device_get_sysctl_ctx(dev);
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	SYSCTL_ADD_INT(ctx, tree, OID_AUTO, "level", CTLFLAG_RD, &sc->level, 0,
	    "Current level");
	SYSCTL_ADD_INT(ctx, tree, OID_AUTO, "temperature", CTLFLAG_RD,
	    &sc->temp, 0, "SoC temperature in millidegree Celsius");
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "manual_level",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    rpi_fan_level_sysctl, "I",
	    "Level to run at unless it gets too hot, "
	    "-1 to follow the temperature");
	if (sc->rpm_xref != 0)
		SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "rpm",
		    CTLTYPE_U32 | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
		    rpi_fan_rpm_sysctl, "IU", "Revolutions per minute");

	TIMEOUT_TASK_INIT(taskqueue_thread, &sc->task, 0, rpi_fan_task, sc);
	taskqueue_enqueue_timeout(taskqueue_thread, &sc->task, hz);
	return (0);
}

/* Leave the fan running at full speed, nothing controls it anymore. */
static int
rpi_fan_shutdown(device_t dev)
{
	struct rpi_fan_softc *sc;

	/* After a panic the task never finishes. */
	if (SCHEDULER_STOPPED())
		return (0);

	sc = device_get_softc(dev);
	sx_xlock(&sc->lock);
	sc->stopping = true;
	sx_xunlock(&sc->lock);
	taskqueue_drain_timeout(taskqueue_thread, &sc->task);
	sx_xlock(&sc->lock);
	if (sc->enabled)
		(void)rpi_fan_set_level(sc, sc->nlevels - 1);
	sx_xunlock(&sc->lock);
	return (0);
}

static device_method_t rpi_fan_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		rpi_fan_probe),
	DEVMETHOD(device_attach,	rpi_fan_attach),
	DEVMETHOD(device_shutdown,	rpi_fan_shutdown),

	DEVMETHOD_END
};

DEFINE_CLASS_0(rpi_fan, rpi_fan_driver, rpi_fan_methods,
    sizeof(struct rpi_fan_softc));
DRIVER_MODULE(rpi_fan, simplebus, rpi_fan_driver, 0, 0);
DRIVER_MODULE(rpi_fan, ofwbus, rpi_fan_driver, 0, 0);
