/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Driver for STMicroelectronics LIS3DHTR / LIS331DLH 3-axis accelerometer
 * (I2C address 0x19).
 *
 * Hardware access is opt-in via the hw.lis3dh.enable=1 loader tunable so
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
#define	LIS_WHO_AM_I		0x0f
#define	LIS_CTRL_REG1		0x20
#define	LIS_CTRL_REG4		0x23
#define	LIS_OUT_X_L		0x28
#define	LIS_AUTO_INC		0x80

#define	LIS3DH_WHO_AM_I_VAL	0x33
#define	LIS331DLH_WHO_AM_I_VAL	0x32

#define	LIS3DH_CTRL1_NORMAL	0x57	/* 100 Hz, normal mode, X/Y/Z on */
#define	LIS331DLH_CTRL1_NORMAL	0x27	/* 50 Hz, normal mode, X/Y/Z on */

#define	LIS_AXIS_X		0
#define	LIS_AXIS_Y		1
#define	LIS_AXIS_Z		2

static int lis3dh_enable = 0;

SYSCTL_NODE(_hw, OID_AUTO, lis3dh, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "LIS3DHTR / LIS331DLH 3-axis accelerometer");
SYSCTL_INT(_hw_lis3dh, OID_AUTO, enable, CTLFLAG_RDTUN, &lis3dh_enable, 0,
    "Enable LIS3DHTR / LIS331DLH hardware access");

struct lis3dh_softc {
	device_t		sc_dev;
	uint8_t			sc_addr;
	struct sx		sc_lock;
	struct sysctl_ctx_list	sc_sysctl_ctx;
	bool			sc_enabled;
	uint8_t			sc_who_am_i;
	uint8_t			sc_ctrl4;
};

#ifdef FDT
static const struct ofw_compat_data compat_data[] = {
	{ "st,lis331dlh",	true },
	{ "st,lis3dh",		true },
	{ NULL,			false },
};
#endif

static int
lis3dh_read_regs(struct lis3dh_softc *sc, uint8_t reg, uint8_t *buf,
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
lis3dh_write_reg(struct lis3dh_softc *sc, uint8_t reg, uint8_t val)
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

/*
 * Integer-only scaling formula matching retermsens.c.
 */
static int
lis3dh_scale_mg(int16_t raw, uint8_t who_am_i, uint8_t ctrl4)
{
	uint8_t fs = (ctrl4 >> 4) & 0x03;
	bool hr = (ctrl4 & 0x08) != 0;
	int shift, mg_per_lsb;

	if (who_am_i == LIS331DLH_WHO_AM_I_VAL) {
		/* LIS331DLH: 12-bit left-justified */
		shift = 4;
		switch (fs) {
		case 0:
			mg_per_lsb = 1;		/* +-2g */
			break;
		case 1:
			mg_per_lsb = 2;		/* +-4g */
			break;
		default:
			mg_per_lsb = 4;		/* +-8g */
			break;
		}
	} else if (hr) {
		/* LIS3DH high-resolution mode: 12-bit left-justified */
		shift = 4;
		switch (fs) {
		case 0:
			mg_per_lsb = 1;		/* +-2g */
			break;
		case 1:
			mg_per_lsb = 2;		/* +-4g */
			break;
		case 2:
			mg_per_lsb = 4;		/* +-8g */
			break;
		default:
			mg_per_lsb = 12;	/* +-16g */
			break;
		}
	} else {
		/* LIS3DH normal mode: 10-bit left-justified */
		shift = 6;
		switch (fs) {
		case 0:
			mg_per_lsb = 4;		/* +-2g */
			break;
		case 1:
			mg_per_lsb = 8;		/* +-4g */
			break;
		case 2:
			mg_per_lsb = 16;	/* +-8g */
			break;
		default:
			mg_per_lsb = 48;	/* +-16g */
			break;
		}
	}

	return ((raw >> shift) * mg_per_lsb);
}

static int
lis3dh_read_axis_mg(struct lis3dh_softc *sc, int axis, int *val)
{
	uint8_t raw[6];
	int16_t sample;
	int error;

	sx_xlock(&sc->sc_lock);
	if (!sc->sc_enabled) {
		sx_xunlock(&sc->sc_lock);
		return (ENXIO);
	}

	error = lis3dh_read_regs(sc, (uint8_t)(LIS_OUT_X_L | LIS_AUTO_INC),
	    raw, sizeof(raw));
	if (error == 0) {
		sample = (int16_t)(raw[axis * 2] |
		    ((uint16_t)raw[axis * 2 + 1] << 8));
		*val = lis3dh_scale_mg(sample, sc->sc_who_am_i, sc->sc_ctrl4);
	}
	sx_xunlock(&sc->sc_lock);

	return (error);
}

static int
lis3dh_axis_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct lis3dh_softc *sc;
	int axis, error, val;

	sc = arg1;
	axis = arg2;
	val = 0;

	if (req->oldptr != NULL) {
		error = lis3dh_read_axis_mg(sc, axis, &val);
		if (error != 0)
			return (error);
	}

	return (sysctl_handle_int(oidp, &val, 0, req));
}

static int
lis3dh_who_am_i_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct lis3dh_softc *sc;
	int error, val;
	uint8_t id;

	sc = arg1;
	val = 0;

	if (req->oldptr != NULL) {
		sx_xlock(&sc->sc_lock);
		if (!sc->sc_enabled) {
			sx_xunlock(&sc->sc_lock);
			return (ENXIO);
		}
		error = lis3dh_read_regs(sc, LIS_WHO_AM_I, &id, 1);
		sx_xunlock(&sc->sc_lock);
		if (error != 0)
			return (error);
		val = id;
	}

	return (sysctl_handle_int(oidp, &val, 0, req));
}

static int
lis3dh_probe(device_t dev)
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
	device_set_desc(dev, "LIS3DHTR / LIS331DLH accelerometer");
	return (rc);
}

static int
lis3dh_attach(device_t dev)
{
	struct lis3dh_softc *sc;
	struct sysctl_oid_list *tree;
	uint8_t who_am_i, ctrl1, ctrl4, enable_val;
	int error;

	sc = device_get_softc(dev);
	sc->sc_dev = dev;
	sc->sc_addr = iicbus_get_addr(dev);
	sc->sc_enabled = false;
	sc->sc_who_am_i = 0;
	sc->sc_ctrl4 = 0;

	sx_init(&sc->sc_lock, "lis3dh");
	sysctl_ctx_init(&sc->sc_sysctl_ctx);

	if (lis3dh_enable != 0) {
		sx_xlock(&sc->sc_lock);
		error = lis3dh_read_regs(sc, LIS_WHO_AM_I, &who_am_i, 1);
		if (error != 0) {
			sx_xunlock(&sc->sc_lock);
			device_printf(dev, "failed to read WHO_AM_I (%d)\n",
			    error);
			goto out_sysctl;
		}
		sc->sc_who_am_i = who_am_i;

		if (who_am_i == LIS331DLH_WHO_AM_I_VAL) {
			enable_val = LIS331DLH_CTRL1_NORMAL;
		} else {
			if (who_am_i != LIS3DH_WHO_AM_I_VAL)
				device_printf(dev,
				    "unexpected WHO_AM_I=0x%02x\n", who_am_i);
			enable_val = LIS3DH_CTRL1_NORMAL;
		}

		error = lis3dh_read_regs(sc, LIS_CTRL_REG1, &ctrl1, 1);
		if (error != 0) {
			sx_xunlock(&sc->sc_lock);
			device_printf(dev, "failed to read CTRL_REG1 (%d)\n",
			    error);
			goto out_sysctl;
		}
		if ((ctrl1 & 0x07) != 0x07 ||
		    (ctrl1 & (who_am_i == LIS331DLH_WHO_AM_I_VAL ? 0xe0 :
		    0xf0)) == 0) {
			error = lis3dh_write_reg(sc, LIS_CTRL_REG1, enable_val);
			if (error != 0) {
				sx_xunlock(&sc->sc_lock);
				device_printf(dev,
				    "failed to enable normal mode (%d)\n",
				    error);
				goto out_sysctl;
			}
		}

		if (lis3dh_read_regs(sc, LIS_CTRL_REG4, &ctrl4, 1) == 0)
			sc->sc_ctrl4 = ctrl4;

		sc->sc_enabled = true;
		sx_xunlock(&sc->sc_lock);
	}

out_sysctl:
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	SYSCTL_ADD_PROC(&sc->sc_sysctl_ctx, tree, OID_AUTO, "who_am_i",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    lis3dh_who_am_i_sysctl, "I", "WHO_AM_I register value");
	SYSCTL_ADD_PROC(&sc->sc_sysctl_ctx, tree, OID_AUTO, "x_mg",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, LIS_AXIS_X,
	    lis3dh_axis_sysctl, "I", "X-axis acceleration, mg");
	SYSCTL_ADD_PROC(&sc->sc_sysctl_ctx, tree, OID_AUTO, "y_mg",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, LIS_AXIS_Y,
	    lis3dh_axis_sysctl, "I", "Y-axis acceleration, mg");
	SYSCTL_ADD_PROC(&sc->sc_sysctl_ctx, tree, OID_AUTO, "z_mg",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, LIS_AXIS_Z,
	    lis3dh_axis_sysctl, "I", "Z-axis acceleration, mg");

	return (0);
}

static int
lis3dh_detach(device_t dev)
{
	struct lis3dh_softc *sc;

	sc = device_get_softc(dev);
	sysctl_ctx_free(&sc->sc_sysctl_ctx);
	sx_destroy(&sc->sc_lock);
	return (0);
}

static device_method_t lis3dh_methods[] = {
	DEVMETHOD(device_probe,		lis3dh_probe),
	DEVMETHOD(device_attach,	lis3dh_attach),
	DEVMETHOD(device_detach,	lis3dh_detach),

	DEVMETHOD_END
};

static driver_t lis3dh_driver = {
	"lis3dh",
	lis3dh_methods,
	sizeof(struct lis3dh_softc)
};

DRIVER_MODULE(lis3dh, iicbus, lis3dh_driver, 0, 0);
MODULE_DEPEND(lis3dh, iicbus, IICBUS_MINVER, IICBUS_PREFVER, IICBUS_MAXVER);
MODULE_VERSION(lis3dh, 1);
IICBUS_FDT_PNP_INFO(compat_data);
