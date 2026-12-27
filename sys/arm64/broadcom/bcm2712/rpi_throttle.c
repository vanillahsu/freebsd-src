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
 * State of the Raspberry Pi 5 as reported by the firmware: under-voltage and
 * throttling, measured clock rates and the identity of the board.  Shuts down
 * if the SoC stays at its critical temperature although the firmware throttles.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>
#include <sys/time.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm/broadcom/bcm2835/bcm2835_firmware.h>

#define	RPI_THROTTLE_POLL_MS	2000
#define	RPI_THROTTLE_RETRY_SEC	60

/* All temperatures are in millidegree Celsius. */
#define	RPI_THROTTLE_CRIT_TEMP	110000	/* If the device tree has none */
#define	RPI_THROTTLE_CRIT_MIN	90000	/* Range of believable values */
#define	RPI_THROTTLE_CRIT_MAX	120000
#define	RPI_THROTTLE_TEMP_MAX	150000
#define	RPI_THROTTLE_CRIT_COUNT	3	/* Readings before the shutdown */

#define	OCCURRED(bit)		((bit) << BCM2835_FIRMWARE_THROTTLED_OCCURRED_SHIFT)

static int rpi_throttle_log = 1;
TUNABLE_INT("hw.rpi_throttle.log", &rpi_throttle_log);

static int rpi_throttle_critical = 1;
TUNABLE_INT("hw.rpi_throttle.critical_poweroff", &rpi_throttle_critical);

static const struct timeval rpi_throttle_log_interval = { 60, 0 };

static const struct rpi_throttle_state {
	const char	*name;
	const char	*descr;
	uint32_t	bit;
} rpi_throttle_states[] = {
	{ "undervoltage", "The supply voltage is too low",
	    BCM2835_FIRMWARE_THROTTLED_UNDERVOLTAGE },
	{ "freq_capped", "The ARM frequency is capped",
	    BCM2835_FIRMWARE_THROTTLED_FREQ_CAPPED },
	{ "throttled", "The clocks are throttled",
	    BCM2835_FIRMWARE_THROTTLED_THROTTLED },
	{ "soft_temp_limit", "The soft temperature limit is active",
	    BCM2835_FIRMWARE_THROTTLED_SOFT_TEMP },
};

static const struct rpi_throttle_clock {
	const char	*name;
	uint32_t	id;
} rpi_throttle_clocks[] = {
	{ "emmc",	BCM2835_FIRMWARE_CLOCK_ID_EMMC },
	{ "uart",	BCM2835_FIRMWARE_CLOCK_ID_UART },
	{ "arm",	BCM2835_FIRMWARE_CLOCK_ID_ARM },
	{ "core",	BCM2835_FIRMWARE_CLOCK_ID_CORE },
	{ "v3d",	BCM2835_FIRMWARE_CLOCK_ID_V3D },
	{ "h264",	BCM2835_FIRMWARE_CLOCK_ID_H264 },
	{ "isp",	BCM2835_FIRMWARE_CLOCK_ID_ISP },
	{ "sdram",	BCM2835_FIRMWARE_CLOCK_ID_SDRAM },
	{ "pixel",	BCM2835_FIRMWARE_CLOCK_ID_PIXEL },
	{ "pwm",	BCM2835_FIRMWARE_CLOCK_ID_PWM },
	{ "hevc",	BCM2835_FIRMWARE_CLOCK_ID_HEVC },
	{ "emmc2",	BCM2838_FIRMWARE_CLOCK_ID_EMMC2 },
	{ "m2mc",	BCM2835_FIRMWARE_CLOCK_ID_M2MC },
	{ "pixel_bvb",	BCM2835_FIRMWARE_CLOCK_ID_PIXEL_BVB },
	{ "vec",	BCM2835_FIRMWARE_CLOCK_ID_VEC },
	{ "disp",	BCM2835_FIRMWARE_CLOCK_ID_DISP },
};

struct rpi_throttle_softc {
	device_t		dev;
	struct timeout_task	task;
	struct timeout_task	temp_task;
	int			crit_temp;
	int			crit_count;
	struct timeval		last_log;
	uint32_t		last;	/* State seen by the task */
	bool			warned;
	uint32_t		revision;
	char			serial[17];
};

static int
rpi_throttle_get_state(struct rpi_throttle_softc *sc, uint32_t *state)
{
	uint32_t val;
	int error;

	/*
	 * Linux sends 0xffff to clear the bits of the past conditions.  Keep
	 * them for the user.
	 */
	val = 0;
	error = bcm2835_firmware_property_quiet(device_get_parent(sc->dev),
	    BCM2835_FIRMWARE_TAG_GET_THROTTLED, &val, sizeof(val));
	if (error == 0)
		*state = val;
	return (error);
}

static int
rpi_throttle_get_clock(struct rpi_throttle_softc *sc, uint32_t id,
    uint32_t *rate)
{
	union msg_get_clock_rate_body msg;
	int error;

	memset(&msg, 0, sizeof(msg));
	msg.req.clock_id = id;
	error = bcm2835_firmware_property_quiet(device_get_parent(sc->dev),
	    BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED, &msg, sizeof(msg));
	if (error == 0)
		*rate = msg.resp.rate_hz;
	return (error);
}

static int
rpi_throttle_raw_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t state;
	int error;

	error = rpi_throttle_get_state(arg1, &state);
	if (error != 0)
		return (error);
	return (sysctl_handle_int(oidp, &state, 0, req));
}

static int
rpi_throttle_state_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t state;
	int error, val;

	error = rpi_throttle_get_state(arg1, &state);
	if (error != 0)
		return (error);
	val = (state & (uint32_t)arg2) != 0;
	return (sysctl_handle_int(oidp, &val, 0, req));
}

static int
rpi_throttle_clock_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t rate;
	int error;

	error = rpi_throttle_get_clock(arg1, arg2, &rate);
	if (error != 0)
		return (error);
	return (sysctl_handle_int(oidp, &rate, 0, req));
}

static void
rpi_throttle_task(void *arg, int pending)
{
	struct rpi_throttle_softc *sc;
	uint32_t bits, state;
	int error;

	sc = arg;
	error = rpi_throttle_get_state(sc, &state);
	if (error != 0) {
		if (!sc->warned)
			device_printf(sc->dev, "cannot read state, "
			    "under-voltage may not be logged: %d\n", error);
		sc->warned = true;
		taskqueue_enqueue_timeout(taskqueue_thread, &sc->task,
		    RPI_THROTTLE_RETRY_SEC * hz);
		return;
	}
	sc->warned = false;

	/* The second bit reveals what happened between two polls. */
	bits = BCM2835_FIRMWARE_THROTTLED_UNDERVOLTAGE |
	    OCCURRED(BCM2835_FIRMWARE_THROTTLED_UNDERVOLTAGE);
	if ((state & ~sc->last & bits) != 0 &&
	    ratecheck(&sc->last_log, &rpi_throttle_log_interval))
		device_printf(sc->dev,
		    "under-voltage detected, check the power supply\n");
	sc->last = state;

	taskqueue_enqueue_timeout(taskqueue_thread, &sc->task,
	    MAX(1, RPI_THROTTLE_POLL_MS * hz / 1000));
}

static bool
rpi_throttle_get_temp(struct rpi_throttle_softc *sc, uint32_t *temp)
{
	union msg_get_temperature_body msg;

	memset(&msg, 0, sizeof(msg));
	if (bcm2835_firmware_property_quiet(device_get_parent(sc->dev),
	    BCM2835_FIRMWARE_TAG_GET_TEMPERATURE, &msg, sizeof(msg)) != 0)
		return (false);
	/* The firmware reports 0 if it does not know. */
	if (msg.resp.value == 0 || msg.resp.value > RPI_THROTTLE_TEMP_MAX)
		return (false);
	*temp = msg.resp.value;
	return (true);
}

static void
rpi_throttle_temp_task(void *arg, int pending)
{
	struct rpi_throttle_softc *sc;
	uint32_t temp;

	sc = arg;
	if (!rpi_throttle_get_temp(sc, &temp) || temp < sc->crit_temp)
		sc->crit_count = 0;
	else if (++sc->crit_count >= RPI_THROTTLE_CRIT_COUNT) {
		device_printf(sc->dev, "critical temperature reached "
		    "(%u.%u C), shutting down\n", temp / 1000,
		    temp % 1000 / 100);
		shutdown_nice(RB_POWEROFF);
		return;
	}
	taskqueue_enqueue_timeout(taskqueue_thread, &sc->temp_task,
	    MAX(1, RPI_THROTTLE_POLL_MS * hz / 1000));
}

/* The lowest critical trip point of the thermal zones */
static int
rpi_throttle_find_crit_temp(void)
{
	phandle_t trip, trips, zone, zones;
	pcell_t temp;
	char type[16];
	int crit;

	crit = INT_MAX;
	zones = OF_finddevice("/thermal-zones");
	if (zones == -1)
		return (RPI_THROTTLE_CRIT_TEMP);
	for (zone = OF_child(zones); zone > 0; zone = OF_peer(zone)) {
		trips = ofw_bus_find_child(zone, "trips");
		if (trips == 0)
			continue;
		for (trip = OF_child(trips); trip > 0; trip = OF_peer(trip)) {
			memset(type, 0, sizeof(type));
			if (OF_getprop(trip, "type", type,
			    sizeof(type) - 1) <= 0 ||
			    strcmp(type, "critical") != 0 ||
			    OF_getencprop(trip, "temperature", &temp,
			    sizeof(temp)) <= 0)
				continue;
			if (temp >= RPI_THROTTLE_CRIT_MIN &&
			    temp <= RPI_THROTTLE_CRIT_MAX)
				crit = MIN(crit, (int)temp);
		}
	}
	return (crit != INT_MAX ? crit : RPI_THROTTLE_CRIT_TEMP);
}

static void
rpi_throttle_add_states(struct rpi_throttle_softc *sc,
    struct sysctl_ctx_list *ctx, struct sysctl_oid_list *tree)
{
	const struct rpi_throttle_state *st;
	struct sysctl_oid_list *occurred;
	int i;

	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "raw",
	    CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    rpi_throttle_raw_sysctl, "IX", "State as given by the firmware");
	occurred = SYSCTL_CHILDREN(SYSCTL_ADD_NODE(ctx, tree, OID_AUTO,
	    "occurred", CTLFLAG_RD | CTLFLAG_MPSAFE, NULL,
	    "Conditions that have occurred since boot"));
	for (i = 0; i < nitems(rpi_throttle_states); i++) {
		st = &rpi_throttle_states[i];
		SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, st->name,
		    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, st->bit,
		    rpi_throttle_state_sysctl, "I", st->descr);
		SYSCTL_ADD_PROC(ctx, occurred, OID_AUTO, st->name,
		    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc,
		    OCCURRED(st->bit), rpi_throttle_state_sysctl, "I",
		    st->descr);
	}
}

static void
rpi_throttle_add_clocks(struct rpi_throttle_softc *sc,
    struct sysctl_ctx_list *ctx, struct sysctl_oid_list *tree)
{
	const struct rpi_throttle_clock *clk;
	struct sysctl_oid_list *clocks;
	uint32_t rate;
	int i;

	clocks = SYSCTL_CHILDREN(SYSCTL_ADD_NODE(ctx, tree, OID_AUTO, "clock",
	    CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, "Measured clock rates"));
	for (i = 0; i < nitems(rpi_throttle_clocks); i++) {
		clk = &rpi_throttle_clocks[i];
		if (rpi_throttle_get_clock(sc, clk->id, &rate) != 0 ||
		    rate == 0)
			continue;
		SYSCTL_ADD_PROC(ctx, clocks, OID_AUTO, clk->name,
		    CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, clk->id,
		    rpi_throttle_clock_sysctl, "IU", "Measured rate (Hz)");
	}
}

static void
rpi_throttle_add_board(struct rpi_throttle_softc *sc,
    struct sysctl_ctx_list *ctx, struct sysctl_oid_list *tree)
{
	uint32_t serial[2];

	if (bcm2835_firmware_property_quiet(device_get_parent(sc->dev),
	    BCM2835_FIRMWARE_TAG_GET_BOARD_REVISION, &sc->revision,
	    sizeof(sc->revision)) == 0)
		SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "board_revision",
		    CTLFLAG_RD | CTLFLAG_MPSAFE, &sc->revision, 0,
		    "Revision code of the board");

	memset(serial, 0, sizeof(serial));
	if (bcm2835_firmware_property_quiet(device_get_parent(sc->dev),
	    BCM2835_FIRMWARE_TAG_GET_BOARD_SERIAL, serial,
	    sizeof(serial)) == 0) {
		snprintf(sc->serial, sizeof(sc->serial), "%08x%08x", serial[1],
		    serial[0]);
		SYSCTL_ADD_STRING(ctx, tree, OID_AUTO, "board_serial",
		    CTLFLAG_RD | CTLFLAG_MPSAFE, sc->serial, 0,
		    "Serial number of the board");
	}
}

/* The firmware can be used without polling once the interrupts are enabled. */
static void
rpi_throttle_init(void *arg)
{
	struct rpi_throttle_softc *sc;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *tree;
	uint32_t state;

	sc = arg;
	ctx = device_get_sysctl_ctx(sc->dev);
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));

	rpi_throttle_add_board(sc, ctx, tree);
	rpi_throttle_add_clocks(sc, ctx, tree);
	if (rpi_throttle_critical != 0) {
		sc->crit_temp = rpi_throttle_find_crit_temp();
		SYSCTL_ADD_INT(ctx, tree, OID_AUTO, "critical_temperature",
		    CTLFLAG_RD | CTLFLAG_MPSAFE, &sc->crit_temp, 0,
		    "Shut down at this temperature (millidegree Celsius)");
		taskqueue_enqueue_timeout(taskqueue_thread, &sc->temp_task, hz);
	}
	if (rpi_throttle_get_state(sc, &state) != 0)
		return;
	rpi_throttle_add_states(sc, ctx, tree);
	if (rpi_throttle_log != 0)
		taskqueue_enqueue_timeout(taskqueue_thread, &sc->task, hz);
}

/* There is no node for it in the device tree. */
static void
rpi_throttle_identify(driver_t *driver, device_t parent)
{
	if (!ofw_bus_node_is_compatible(OF_finddevice("/"), "brcm,bcm2712"))
		return;
	if (device_find_child(parent, driver->name, DEVICE_UNIT_ANY) == NULL)
		BUS_ADD_CHILD(parent, 0, driver->name, DEVICE_UNIT_ANY);
}

static int
rpi_throttle_probe(device_t dev)
{
	device_set_desc(dev, "Raspberry Pi firmware state");
	return (BUS_PROBE_NOWILDCARD);
}

static int
rpi_throttle_attach(device_t dev)
{
	struct rpi_throttle_softc *sc;

	sc = device_get_softc(dev);
	sc->dev = dev;
	TIMEOUT_TASK_INIT(taskqueue_thread, &sc->task, 0, rpi_throttle_task,
	    sc);
	TIMEOUT_TASK_INIT(taskqueue_thread, &sc->temp_task, 0,
	    rpi_throttle_temp_task, sc);
	config_intrhook_oneshot(rpi_throttle_init, sc);
	return (0);
}

static device_method_t rpi_throttle_methods[] = {
	/* Device interface */
	DEVMETHOD(device_identify,	rpi_throttle_identify),
	DEVMETHOD(device_probe,		rpi_throttle_probe),
	DEVMETHOD(device_attach,	rpi_throttle_attach),

	DEVMETHOD_END
};

DEFINE_CLASS_0(rpi_throttle, rpi_throttle_driver, rpi_throttle_methods,
    sizeof(struct rpi_throttle_softc));
DRIVER_MODULE(rpi_throttle, bcm2835_firmware, rpi_throttle_driver, 0, 0);
