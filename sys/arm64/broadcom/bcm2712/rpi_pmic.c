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
 * Measurements of the power management chip of the Raspberry Pi 5: voltages and
 * currents of the supply rails and temperatures.  The chip is only accessible
 * through the firmware.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm/broadcom/bcm2835/bcm2835_firmware.h>

#define	RPI_PMIC_TAG_GET_ADC	0x0003009f
#define	RPI_PMIC_NVALUES	35
#define	RPI_PMIC_TAG_GENCMD	0x00030080
#define	RPI_PMIC_CMD		"pmic_read_adc"
#define	RPI_PMIC_CACHE_TIME	(500 * SBT_1MS)
#define	RPI_PMIC_TZ_ZEROC	2731

struct rpi_pmic_msg {
	uint32_t	index;		/* Of the first value */
	uint32_t	length;		/* Number of values */
	uint32_t	values[RPI_PMIC_NVALUES];	/* uA, uV or uC */
};
CTASSERT(sizeof(struct rpi_pmic_msg) == 148);

/* A command as text, and the answer to it */
struct rpi_pmic_text {
	uint32_t	error;
	char		text[1020];
};
CTASSERT(sizeof(struct rpi_pmic_text) == 1024);

/* Indices into the values. */
static const struct rpi_pmic_rail {
	const char	*name;
	int		curr;		/* -1 if not measured */
	int		volt;
} rpi_pmic_rails[] = {
	{ "3v7_wl_sw",	0,	8 },
	{ "3v3_sys",	1,	9 },
	{ "1v8_sys",	2,	10 },
	{ "ddr_vdd2",	3,	11 },
	{ "ddr_vddq",	4,	12 },
	{ "1v1_sys",	5,	13 },
	{ "0v8_sw",	6,	14 },
	{ "vdd_core",	7,	15 },
	{ "0v8_aon",	16,	19 },
	{ "3v3_dac",	17,	20 },
	{ "3v3_adc",	18,	21 },
	{ "hdmi",	22,	23 },
	{ "ext5v",	-1,	24 },	/* Input */
	{ "batt",	-1,	25 },	/* RTC battery */
};

static const struct rpi_pmic_temp {
	const char	*name;
	int		index;
} rpi_pmic_temps[] = {
	{ "temp1",	26 },
	{ "temp2",	27 },
	{ "temp3",	28 },
	{ "temp4",	29 },
	{ "temp5",	30 },
	{ "temp6",	31 },
	{ "temp7",	32 },
	{ "temp8",	33 },
	{ "bg",		34 },
};

struct rpi_pmic_softc {
	device_t	dev;
	struct sx	lock;
	sbintime_t	updated;	/* 0 if there are no values yet */
	bool		text;		/* Old firmware, no temperatures */
	uint64_t	valid;		/* Bit mask of the values */
	uint32_t	values[RPI_PMIC_NVALUES];
};
CTASSERT(RPI_PMIC_NVALUES < 64);

/*
 * Parse lines like "VDD_CORE_A current(7)=1.23456A", with the same indices as
 * in the binary message.  Returns the mask of the values.
 */
static uint64_t
rpi_pmic_parse(const char *s, uint32_t *values)
{
	uint64_t valid;
	uint32_t micro, scale;
	u_long index;
	char *end;
	bool known, negative;
	int i;

	valid = 0;
	while ((s = strchr(s, '(')) != NULL) {
		s++;
		if (*s < '0' || *s > '9')
			continue;
		index = strtoul(s, &end, 10);
		if (end[0] != ')' || end[1] != '=')
			continue;
		s = end + 2;
		negative = *s == '-';
		if (negative)
			s++;
		if (*s < '0' || *s > '9')
			continue;
		for (micro = 0; *s >= '0' && *s <= '9' && micro < 100; s++)
			micro = micro * 10 + (*s - '0');
		micro *= 1000000;
		if (*s == '.')
			for (s++, scale = 100000; *s >= '0' && *s <= '9';
			    s++, scale /= 10)
				micro += (*s - '0') * scale;
		known = false;
		for (i = 0; i < nitems(rpi_pmic_rails); i++)
			if ((*s == 'A' && rpi_pmic_rails[i].curr >= 0 &&
			    rpi_pmic_rails[i].curr == index) ||
			    (*s == 'V' && rpi_pmic_rails[i].volt == index))
				known = true;
		if (!known)
			continue;
		values[index] = negative ? 0 : micro;
		valid |= 1UL << index;
	}
	return (valid);
}

static int
rpi_pmic_read_text(struct rpi_pmic_softc *sc)
{
	struct rpi_pmic_text *msg;
	uint64_t valid;
	int error;

	msg = malloc(sizeof(*msg), M_TEMP, M_WAITOK | M_ZERO);
	strlcpy(msg->text, RPI_PMIC_CMD, sizeof(msg->text));
	error = bcm2835_firmware_property_quiet(device_get_parent(sc->dev),
	    RPI_PMIC_TAG_GENCMD, msg, sizeof(*msg));
	if (error == 0 && msg->error != 0)
		error = EIO;
	if (error == 0) {
		msg->text[sizeof(msg->text) - 1] = '\0';
		valid = rpi_pmic_parse(msg->text, sc->values);
		/* All that there were at the first time are needed. */
		if (valid == 0 || (sc->valid & ~valid) != 0)
			error = EIO;
		else if (sc->valid == 0)
			sc->valid = valid;
	}
	free(msg, M_TEMP);
	return (error);
}

static int
rpi_pmic_read_binary(struct rpi_pmic_softc *sc)
{
	struct rpi_pmic_msg msg;
	int error, i;

	memset(&msg, 0, sizeof(msg));
	msg.length = htole32(RPI_PMIC_NVALUES);
	error = bcm2835_firmware_property_quiet(device_get_parent(sc->dev),
	    RPI_PMIC_TAG_GET_ADC, &msg, sizeof(msg));
	if (error != 0)
		return (error);
	if (le32toh(msg.length) != RPI_PMIC_NVALUES)
		return (EIO);

	for (i = 0; i < RPI_PMIC_NVALUES; i++)
		sc->values[i] = le32toh(msg.values[i]);
	sc->valid = (1UL << RPI_PMIC_NVALUES) - 1;
	return (0);
}

static int
rpi_pmic_update(struct rpi_pmic_softc *sc)
{
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);
	if (sc->updated != 0 &&
	    sbinuptime() - sc->updated < RPI_PMIC_CACHE_TIME)
		return (0);

	if (sc->text)
		error = rpi_pmic_read_text(sc);
	else
		error = rpi_pmic_read_binary(sc);
	if (error != 0)
		return (error);
	sc->updated = sbinuptime();
	return (0);
}

static int
rpi_pmic_get(struct rpi_pmic_softc *sc, int index, uint32_t *val)
{
	int error;

	sx_xlock(&sc->lock);
	error = rpi_pmic_update(sc);
	if (error == 0)
		*val = sc->values[index];
	sx_xunlock(&sc->lock);
	return (error);
}

/* Voltages and currents, converted from micro to milli. */
static int
rpi_pmic_milli_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t val;
	int error;

	error = rpi_pmic_get(arg1, arg2, &val);
	if (error != 0)
		return (error);
	val /= 1000;
	return (sysctl_handle_int(oidp, &val, 0, req));
}

static int
rpi_pmic_temp_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t val;
	int error, temp;

	error = rpi_pmic_get(arg1, arg2, &val);
	if (error != 0)
		return (error);
	/* The unit of "IK" is 0.1 K. */
	temp = (int32_t)val / 100000 + RPI_PMIC_TZ_ZEROC;
	return (sysctl_handle_int(oidp, &temp, 0, req));
}

static int
rpi_pmic_power_sysctl(SYSCTL_HANDLER_ARGS)
{
	const struct rpi_pmic_rail *rail;
	struct rpi_pmic_softc *sc;
	uint64_t power;
	u_int val;
	int error, i;

	sc = arg1;
	power = 0;
	sx_xlock(&sc->lock);
	error = rpi_pmic_update(sc);
	for (i = 0; error == 0 && i < nitems(rpi_pmic_rails); i++) {
		rail = &rpi_pmic_rails[i];
		if (rail->curr >= 0)
			power += (uint64_t)sc->values[rail->curr] *
			    sc->values[rail->volt] / 1000000;
	}
	sx_xunlock(&sc->lock);
	if (error != 0)
		return (error);
	val = power / 1000;
	return (sysctl_handle_int(oidp, &val, 0, req));
}

/* The firmware can be used without polling once the interrupts are enabled. */
static void
rpi_pmic_init(void *arg)
{
	struct rpi_pmic_softc *sc;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *curr, *temp, *tree, *volt;
	const struct rpi_pmic_rail *rail;
	int binerror, error, i;

	sc = arg;
	sx_xlock(&sc->lock);
	error = binerror = rpi_pmic_update(sc);
	if (error != 0) {
		sc->text = true;
		error = rpi_pmic_update(sc);
	}
	sx_xunlock(&sc->lock);
	if (error != 0) {
		device_printf(sc->dev, "no values from the firmware, errors "
		    "%d and %d\n", binerror, error);
		return;
	}
	if (sc->text && bootverbose)
		device_printf(sc->dev, "old firmware (%d), no temperatures\n",
		    binerror);

	ctx = device_get_sysctl_ctx(sc->dev);
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));
	volt = SYSCTL_CHILDREN(SYSCTL_ADD_NODE(ctx, tree, OID_AUTO, "volt",
	    CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, "Voltages"));
	curr = SYSCTL_CHILDREN(SYSCTL_ADD_NODE(ctx, tree, OID_AUTO, "curr",
	    CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, "Currents"));

	for (i = 0; i < nitems(rpi_pmic_rails); i++) {
		rail = &rpi_pmic_rails[i];
		if ((sc->valid & 1UL << rail->volt) != 0)
			SYSCTL_ADD_PROC(ctx, volt, OID_AUTO, rail->name,
			    CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc,
			    rail->volt, rpi_pmic_milli_sysctl, "IU",
			    "Voltage (mV)");
		if (rail->curr >= 0 && (sc->valid & 1UL << rail->curr) != 0)
			SYSCTL_ADD_PROC(ctx, curr, OID_AUTO, rail->name,
			    CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc,
			    rail->curr, rpi_pmic_milli_sysctl, "IU",
			    "Current (mA)");
	}
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "power",
	    CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    rpi_pmic_power_sysctl, "IU",
	    "Power of the measured rails (mW), without USB and other 5V loads");
	if (sc->text)
		return;
	temp = SYSCTL_CHILDREN(SYSCTL_ADD_NODE(ctx, tree, OID_AUTO, "temp",
	    CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, "Temperatures"));
	for (i = 0; i < nitems(rpi_pmic_temps); i++)
		SYSCTL_ADD_PROC(ctx, temp, OID_AUTO, rpi_pmic_temps[i].name,
		    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc,
		    rpi_pmic_temps[i].index, rpi_pmic_temp_sysctl, "IK",
		    "Temperature");
}

/* There is no node for it in the device tree. */
static void
rpi_pmic_identify(driver_t *driver, device_t parent)
{
	if (!ofw_bus_node_is_compatible(OF_finddevice("/"), "brcm,bcm2712"))
		return;
	if (device_find_child(parent, driver->name, DEVICE_UNIT_ANY) == NULL)
		BUS_ADD_CHILD(parent, 0, driver->name, DEVICE_UNIT_ANY);
}

static int
rpi_pmic_probe(device_t dev)
{
	device_set_desc(dev, "Raspberry Pi PMIC sensors");
	return (BUS_PROBE_NOWILDCARD);
}

static int
rpi_pmic_attach(device_t dev)
{
	struct rpi_pmic_softc *sc;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sx_init(&sc->lock, device_get_nameunit(dev));
	config_intrhook_oneshot(rpi_pmic_init, sc);
	return (0);
}

static device_method_t rpi_pmic_methods[] = {
	/* Device interface */
	DEVMETHOD(device_identify,	rpi_pmic_identify),
	DEVMETHOD(device_probe,		rpi_pmic_probe),
	DEVMETHOD(device_attach,	rpi_pmic_attach),

	DEVMETHOD_END
};

DEFINE_CLASS_0(rpi_pmic, rpi_pmic_driver, rpi_pmic_methods,
    sizeof(struct rpi_pmic_softc));
DRIVER_MODULE(rpi_pmic, bcm2835_firmware, rpi_pmic_driver, 0, 0);
