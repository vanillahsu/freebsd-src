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
 * Real time clock of the Raspberry Pi 5.  It is part of the power management
 * chip, which is only accessible through the firmware.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/clock.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm/broadcom/bcm2835/bcm2835_firmware.h>

#include "clock_if.h"

#define	RPI_RTC_TAG_GET_REG	0x00030087
#define	RPI_RTC_TAG_SET_REG	0x00038087
#define	RPI_RTC_REG_TIME	0
#define	RPI_RTC_REG_ALARM	1
#define	RPI_RTC_REG_ALARM_PENDING 2	/* Write 1 to clear. */
#define	RPI_RTC_REG_ALARM_ENABLE 3
#define	RPI_RTC_REG_CHARGE_UV	4	/* 0 if the battery isn't charged. */
#define	RPI_RTC_REG_CHARGE_MIN_UV 5
#define	RPI_RTC_REG_CHARGE_MAX_UV 6
#define	RPI_RTC_REG_BATTERY_UV	7

/*
 * Without a battery the clock starts at zero when the power is applied.  No
 * Raspberry Pi 5 has been around before 2023.
 */
#define	RPI_RTC_MIN_TIME	1672531200

static int
rpi_rtc_read_reg(device_t dev, uint32_t reg, uint32_t *val)
{
	uint32_t msg[2];
	int error;

	msg[0] = reg;
	msg[1] = 0;
	error = bcm2835_firmware_property(device_get_parent(dev),
	    RPI_RTC_TAG_GET_REG, msg, sizeof(msg));
	if (error == 0)
		*val = msg[1];
	return (error);
}

static int
rpi_rtc_write_reg(device_t dev, uint32_t reg, uint32_t val)
{
	uint32_t msg[2];

	msg[0] = reg;
	msg[1] = val;
	return (bcm2835_firmware_property(device_get_parent(dev),
	    RPI_RTC_TAG_SET_REG, msg, sizeof(msg)));
}

static int
rpi_rtc_gettime(device_t dev, struct timespec *ts)
{
	uint32_t val;
	int error;

	error = rpi_rtc_read_reg(dev, RPI_RTC_REG_TIME, &val);
	if (error != 0)
		return (error);
	if (val < RPI_RTC_MIN_TIME)
		return (EINVAL);

	ts->tv_sec = val;
	ts->tv_nsec = 0;
	return (0);
}

static int
rpi_rtc_settime(device_t dev, struct timespec *ts)
{
	if (ts->tv_sec < 0 || ts->tv_sec > UINT32_MAX)
		return (EINVAL);
	return (rpi_rtc_write_reg(dev, RPI_RTC_REG_TIME, ts->tv_sec));
}

/*
 * Charging a battery that is not made for it is dangerous.  This must only be
 * called with a voltage that somebody has asked for.
 */
static int
rpi_rtc_set_charge(device_t dev, uint32_t uv)
{
	uint32_t max, min;
	int error;

	if (uv != 0) {
		error = rpi_rtc_read_reg(dev, RPI_RTC_REG_CHARGE_MIN_UV, &min);
		if (error == 0)
			error = rpi_rtc_read_reg(dev,
			    RPI_RTC_REG_CHARGE_MAX_UV, &max);
		if (error != 0)
			return (error);
		if (min == 0 || uv < min || uv > max)
			return (EINVAL);
	}
	return (rpi_rtc_write_reg(dev, RPI_RTC_REG_CHARGE_UV, uv));
}

static void
rpi_rtc_init_charge(device_t dev)
{
	phandle_t node;
	pcell_t uv;
	int error;

	/* This is not our node, see rpi_rtc_identify(). */
	node = ofw_bus_find_compatible(OF_finddevice("/"),
	    "raspberrypi,rpi-rtc");
	if (node == 0 || !ofw_bus_node_status_okay(node) ||
	    OF_getencprop(node, "trickle-charge-microvolt", &uv,
	    sizeof(uv)) != sizeof(uv))
		return;
	error = rpi_rtc_set_charge(dev, uv);
	if (error != 0)
		device_printf(dev, "cannot set charging voltage to %u uV: %d\n",
		    uv, error);
	else if (uv != 0)
		device_printf(dev, "charging the battery to %u uV\n", uv);
}

static int
rpi_rtc_charge_sysctl(SYSCTL_HANDLER_ARGS)
{
	device_t dev;
	uint32_t val;
	int error;

	dev = arg1;
	error = rpi_rtc_read_reg(dev, RPI_RTC_REG_CHARGE_UV, &val);
	if (error != 0)
		return (error);
	error = sysctl_handle_32(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	return (rpi_rtc_set_charge(dev, val));
}

static int
rpi_rtc_battery_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t val;
	int error;

	error = rpi_rtc_read_reg(arg1, RPI_RTC_REG_BATTERY_UV, &val);
	if (error != 0)
		return (error);
	return (sysctl_handle_32(oidp, &val, 0, req));
}

static int
rpi_rtc_alarm_sysctl(SYSCTL_HANDLER_ARGS)
{
	device_t dev;
	uint32_t now, val;
	int error;

	dev = arg1;
	error = rpi_rtc_read_reg(dev, RPI_RTC_REG_ALARM_ENABLE, &val);
	if (error == 0 && (val & 1) != 0)
		error = rpi_rtc_read_reg(dev, RPI_RTC_REG_ALARM, &val);
	else
		val = 0;
	if (error != 0)
		return (error);
	error = sysctl_handle_32(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);

	if (val == 0)
		return (rpi_rtc_write_reg(dev, RPI_RTC_REG_ALARM_ENABLE, 0));
	error = rpi_rtc_read_reg(dev, RPI_RTC_REG_TIME, &now);
	if (error != 0)
		return (error);
	if (val <= now)
		return (EINVAL);
	error = rpi_rtc_write_reg(dev, RPI_RTC_REG_ALARM, val);
	if (error == 0)
		error = rpi_rtc_write_reg(dev, RPI_RTC_REG_ALARM_ENABLE, 1);
	return (error);
}

/* Not all device trees have a node for the clock. */
static void
rpi_rtc_identify(driver_t *driver, device_t parent)
{
	if (!ofw_bus_node_is_compatible(OF_finddevice("/"), "brcm,bcm2712"))
		return;
	if (device_find_child(parent, driver->name, DEVICE_UNIT_ANY) == NULL)
		BUS_ADD_CHILD(parent, 0, driver->name, DEVICE_UNIT_ANY);
}

static int
rpi_rtc_probe(device_t dev)
{
	device_set_desc(dev, "Raspberry Pi RTC");
	return (BUS_PROBE_NOWILDCARD);
}

static int
rpi_rtc_attach(device_t dev)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *tree;

	/* An alarm that has gone off stays pending otherwise. */
	(void)rpi_rtc_write_reg(dev, RPI_RTC_REG_ALARM_PENDING, 1);
	rpi_rtc_init_charge(dev);

	ctx = device_get_sysctl_ctx(dev);
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "battery_uv",
	    CTLTYPE_U32 | CTLFLAG_RD | CTLFLAG_MPSAFE, dev, 0,
	    rpi_rtc_battery_sysctl, "IU", "Battery voltage in microvolts");
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "charge_uv",
	    CTLTYPE_U32 | CTLFLAG_RW | CTLFLAG_MPSAFE, dev, 0,
	    rpi_rtc_charge_sysctl, "IU",
	    "Voltage in microvolts to charge the battery to, 0 to not charge "
	    "it (only for rechargeable batteries!)");
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "wakealarm",
	    CTLTYPE_U32 | CTLFLAG_RW | CTLFLAG_MPSAFE, dev, 0,
	    rpi_rtc_alarm_sysctl, "IU",
	    "Time to power on at in seconds since 1970, 0 for never");

	clock_register(dev, 1000000);
	return (0);
}

static int
rpi_rtc_detach(device_t dev)
{
	clock_unregister(dev);
	return (0);
}

static device_method_t rpi_rtc_methods[] = {
	/* Device interface */
	DEVMETHOD(device_identify,	rpi_rtc_identify),
	DEVMETHOD(device_probe,		rpi_rtc_probe),
	DEVMETHOD(device_attach,	rpi_rtc_attach),
	DEVMETHOD(device_detach,	rpi_rtc_detach),

	/* Clock interface */
	DEVMETHOD(clock_gettime,	rpi_rtc_gettime),
	DEVMETHOD(clock_settime,	rpi_rtc_settime),

	DEVMETHOD_END
};

DEFINE_CLASS_0(rpi_rtc, rpi_rtc_driver, rpi_rtc_methods, 0);
DRIVER_MODULE(rpi_rtc, bcm2835_firmware, rpi_rtc_driver, 0, 0);
