/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Driver for Lite-On LTR-303ALS-01 ambient light sensor (I2C address 0x29).
 *
 * Hardware access is opt-in via the hw.ltr303.enable=1 loader tunable so
 * attaching on unverified hardware does not mutate sensor control registers.
 */

#include <sys/cdefs.h>
#include "opt_platform.h"

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include <dev/iicbus/iicbus.h>
#include <dev/iicbus/iiconf.h>

#ifdef FDT
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#endif

/* Register map */
#define	LTR303_ALS_CONTR	0x80
#define	LTR303_ALS_MEAS_RATE	0x85
#define	LTR303_PART_ID		0x86
#define	LTR303_MANUFAC_ID	0x87
#define	LTR303_ALS_DATA_CH1_0	0x88
#define	LTR303_ALS_STATUS	0x8c

#define	LTR303_CONTR_ACTIVE	0x01
#define	LTR303_STATUS_INVALID	0x80
#define	LTR303_PART_ID_EXPECT	0xa0
#define	LTR303_MANUFAC_EXPECT	0x05

static int ltr303_enable = 0;

SYSCTL_NODE(_hw, OID_AUTO, ltr303, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "LTR-303ALS-01 ambient light sensor");
SYSCTL_INT(_hw_ltr303, OID_AUTO, enable, CTLFLAG_RDTUN, &ltr303_enable, 0,
    "Enable LTR-303ALS-01 hardware access");

struct ltr303_softc {
	device_t		sc_dev;
	uint8_t			sc_addr;
	struct sx		sc_lock;
	struct sysctl_ctx_list	sc_sysctl_ctx;
	bool			sc_enabled;
	uint8_t			sc_contr;
	uint8_t			sc_meas_rate;
};

#ifdef FDT
static const struct ofw_compat_data compat_data[] = {
	{ "liteon,ltr303",	true },
	{ NULL,			false },
};
#endif

static int
ltr303_read_regs(struct ltr303_softc *sc, uint8_t reg, uint8_t *buf,
    uint16_t len)
{
	struct iic_msg msgs[2] = {
		{
			.slave = sc->sc_addr,
			.flags = IIC_M_WR | IIC_M_NOSTOP,
			.len = 1,
			.buf = &reg,
		},
		{
			.slave = sc->sc_addr,
			.flags = IIC_M_RD,
			.len = len,
			.buf = buf,
		},
	};

	sx_assert(&sc->sc_lock, SA_XLOCKED);
	return (iic2errno(iicbus_transfer_excl(sc->sc_dev, msgs, nitems(msgs),
	    IIC_WAIT)));
}

static int
ltr303_write_reg(struct ltr303_softc *sc, uint8_t reg, uint8_t val)
{
	uint8_t buf[2] = { reg, val };
	struct iic_msg msg = {
		.slave = sc->sc_addr,
		.flags = IIC_M_WR,
		.len = sizeof(buf),
		.buf = buf,
	};

	sx_assert(&sc->sc_lock, SA_XLOCKED);
	return (iic2errno(iicbus_transfer_excl(sc->sc_dev, &msg, 1, IIC_WAIT)));
}

static int64_t
ltr303_gain_factor(uint8_t contr)
{
	switch ((contr >> 2) & 0x07) {
	case 0:
		return (1);
	case 1:
		return (2);
	case 2:
		return (4);
	case 3:
		return (8);
	case 6:
		return (48);
	case 7:
		return (96);
	default:
		return (1);
	}
}

/* Integration time factor scaled by 10 (e.g., 10 = 1.0x, 5 = 0.5x). */
static int64_t
ltr303_int_factor10(uint8_t meas_rate)
{
	switch ((meas_rate >> 3) & 0x07) {
	case 0:
		return (10);	/* 100 ms */
	case 1:
		return (5);	/* 50 ms */
	case 2:
		return (20);	/* 200 ms */
	case 3:
		return (40);	/* 400 ms */
	case 4:
		return (15);	/* 150 ms */
	case 5:
		return (25);	/* 250 ms */
	case 6:
		return (30);	/* 300 ms */
	case 7:
		return (35);	/* 350 ms */
	default:
		return (10);
	}
}

/*
 * Integer-only LTR-303ALS-01 lux formula matching retermsens.c:
 *   ratio < 0.45: (1.7743 * ch0 + 1.1059 * ch1) / (gain * int_t)
 *   ratio < 0.64: (4.2785 * ch0 - 1.9548 * ch1) / (gain * int_t)
 *   ratio < 0.85: (0.5926 * ch0 + 0.1185 * ch1) / (gain * int_t)
 *   otherwise:    0
 */
static int
ltr303_calc_lux(uint16_t ch0, uint16_t ch1, uint8_t contr, uint8_t meas_rate)
{
	uint64_t sum, ch1_scaled;
	int64_t gain, int_t10, num, denom;

	sum = (uint64_t)ch0 + (uint64_t)ch1;
	if (sum == 0)
		return (0);

	ch1_scaled = (uint64_t)ch1 * 100;
	if (ch1_scaled < sum * 45)
		num = 17743LL * ch0 + 11059LL * ch1;
	else if (ch1_scaled < sum * 64)
		num = 42785LL * ch0 - 19548LL * ch1;
	else if (ch1_scaled < sum * 85)
		num = 5926LL * ch0 + 1185LL * ch1;
	else
		return (0);

	if (num <= 0)
		return (0);

	gain = ltr303_gain_factor(contr);
	int_t10 = ltr303_int_factor10(meas_rate);
	denom = 1000LL * gain * int_t10;

	return ((int)(num / denom));
}

static int
ltr303_get_lux(struct ltr303_softc *sc, int *lux)
{
	uint8_t status, raw[4];
	uint16_t ch1, ch0;
	int error;

	sx_xlock(&sc->sc_lock);
	if (!sc->sc_enabled) {
		sx_xunlock(&sc->sc_lock);
		return (ENXIO);
	}

	error = ltr303_read_regs(sc, LTR303_ALS_STATUS, &status, 1);
	if (error != 0)
		goto out;
	if ((status & LTR303_STATUS_INVALID) != 0) {
		error = EAGAIN;
		goto out;
	}

	error = ltr303_read_regs(sc, LTR303_ALS_DATA_CH1_0, raw, sizeof(raw));
	if (error != 0)
		goto out;

	ch1 = (uint16_t)(raw[0] | ((uint16_t)raw[1] << 8));
	ch0 = (uint16_t)(raw[2] | ((uint16_t)raw[3] << 8));
	*lux = ltr303_calc_lux(ch0, ch1, sc->sc_contr, sc->sc_meas_rate);

out:
	sx_xunlock(&sc->sc_lock);
	return (error);
}

static int
ltr303_lux_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct ltr303_softc *sc;
	int error, val;

	sc = arg1;
	val = 0;

	if (req->oldptr != NULL) {
		error = ltr303_get_lux(sc, &val);
		if (error != 0)
			return (error);
	}

	return (sysctl_handle_int(oidp, &val, 0, req));
}

static int
ltr303_probe(device_t dev)
{
	int rc;

#ifdef FDT
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data)
		rc = BUS_PROBE_DEFAULT;
	else
		return (ENXIO);
#else
	rc = BUS_PROBE_NOWILDCARD;
#endif
	device_set_desc(dev, "LTR-303ALS-01 ambient light sensor");
	return (rc);
}

static int
ltr303_attach(device_t dev)
{
	struct ltr303_softc *sc;
	struct sysctl_oid_list *tree;
	uint8_t part_id, man_id, contr, meas_rate;
	int error;

	sc = device_get_softc(dev);
	sc->sc_dev = dev;
	sc->sc_addr = iicbus_get_addr(dev);
	sc->sc_enabled = false;
	sc->sc_contr = LTR303_CONTR_ACTIVE;
	sc->sc_meas_rate = 0x03;	/* Datasheet default: 100 ms / 500 ms */

	sx_init(&sc->sc_lock, "ltr303");
	sysctl_ctx_init(&sc->sc_sysctl_ctx);

	if (ltr303_enable != 0) {
		sx_xlock(&sc->sc_lock);
		error = ltr303_read_regs(sc, LTR303_PART_ID, &part_id, 1);
		if (error == 0)
			error = ltr303_read_regs(sc, LTR303_MANUFAC_ID,
			    &man_id, 1);
		if (error != 0) {
			sx_xunlock(&sc->sc_lock);
			device_printf(dev, "failed to read ID registers (%d)\n",
			    error);
			goto out_sysctl;
		}
		if (part_id != LTR303_PART_ID_EXPECT ||
		    man_id != LTR303_MANUFAC_EXPECT) {
			device_printf(dev,
			    "unexpected ID: PART_ID=0x%02x MANUFAC_ID=0x%02x\n",
			    part_id, man_id);
		}

		error = ltr303_read_regs(sc, LTR303_ALS_CONTR, &contr, 1);
		if (error != 0) {
			sx_xunlock(&sc->sc_lock);
			device_printf(dev, "failed to read ALS_CONTR (%d)\n",
			    error);
			goto out_sysctl;
		}
		if ((contr & LTR303_CONTR_ACTIVE) == 0) {
			contr |= LTR303_CONTR_ACTIVE;
			error = ltr303_write_reg(sc, LTR303_ALS_CONTR, contr);
			if (error != 0) {
				sx_xunlock(&sc->sc_lock);
				device_printf(dev,
				    "failed to enable active mode (%d)\n",
				    error);
				goto out_sysctl;
			}
		}
		sc->sc_contr = contr;

		if (ltr303_read_regs(sc, LTR303_ALS_MEAS_RATE, &meas_rate,
		    1) == 0)
			sc->sc_meas_rate = meas_rate;

		sc->sc_enabled = true;
		sx_xunlock(&sc->sc_lock);
	}

out_sysctl:
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	SYSCTL_ADD_PROC(&sc->sc_sysctl_ctx, tree, OID_AUTO, "lux",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    ltr303_lux_sysctl, "I", "Ambient light intensity, lux");

	return (0);
}

static int
ltr303_detach(device_t dev)
{
	struct ltr303_softc *sc;

	sc = device_get_softc(dev);
	sysctl_ctx_free(&sc->sc_sysctl_ctx);
	sx_destroy(&sc->sc_lock);
	return (0);
}

static device_method_t ltr303_methods[] = {
	DEVMETHOD(device_probe,		ltr303_probe),
	DEVMETHOD(device_attach,	ltr303_attach),
	DEVMETHOD(device_detach,	ltr303_detach),

	DEVMETHOD_END
};

static driver_t ltr303_driver = {
	"ltr303",
	ltr303_methods,
	sizeof(struct ltr303_softc)
};

DRIVER_MODULE(ltr303, iicbus, ltr303_driver, 0, 0);
MODULE_DEPEND(ltr303, iicbus, IICBUS_MINVER, IICBUS_PREFVER, IICBUS_MAXVER);
MODULE_VERSION(ltr303, 1);
IICBUS_FDT_PNP_INFO(compat_data);
