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
 * Goodix GT911 capacitive I2C touchscreen driver feeding evdev multi-touch.
 */

#include "opt_platform.h"

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/rman.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>

#include <machine/resource.h>

#ifdef FDT
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#endif

#include <dev/evdev/input.h>
#include <dev/evdev/evdev.h>

#include <dev/iicbus/iic.h>
#include <dev/iicbus/iicbus.h>
#include <dev/iicbus/iiconf.h>

#define	GT911_REG_PRODUCT_ID	0x8140
#define	GT911_REG_FW_VERSION	0x8144
#define	GT911_REG_X_RES		0x8146
#define	GT911_REG_Y_RES		0x8148
#define	GT911_REG_STATUS	0x814E
#define	GT911_REG_POINTS	0x814F

#define	GT911_STATUS_READY	0x80
#define	GT911_STATUS_COUNT_MASK	0x0F

#define	GT911_POINT_SIZE	8
#define	GT911_MAX_POINTS	10

#define	GT911_DEFAULT_WIDTH	800
#define	GT911_DEFAULT_HEIGHT	480
#define	GT911_DEFAULT_POLL_MS	16

#define	GT911_VENDOR_GOODIX	0x0416
#define	GT911_PRODUCT_ID_911	0x0911

static SYSCTL_NODE(_hw, OID_AUTO, gt911, CTLFLAG_RW | CTLFLAG_MPSAFE, 0,
    "Goodix GT911 touchscreen");

static int gt911_enable = 0;
SYSCTL_INT(_hw_gt911, OID_AUTO, enable, CTLFLAG_RDTUN, &gt911_enable, 0,
    "Enable Goodix GT911 polling and register access (0 = dormant)");

struct gt911_softc {
	device_t		sc_dev;
	struct sx		sc_lock;
	struct sysctl_ctx_list	sc_sysctl_ctx;
	struct evdev_dev	*sc_evdev;
	struct timeout_task	sc_poll_task;
	struct task		sc_irq_task;
	struct resource		*sc_irq_res;
	void			*sc_irq_cookie;
	int			sc_irq_rid;

	uint16_t		sc_addr;
	uint16_t		sc_fw_ver;
	uint32_t		sc_max_x;
	uint32_t		sc_max_y;
	int			sc_poll_ms;
	int			sc_poll_ticks;
	uint32_t		sc_errors;

	bool			sc_enabled;
	bool			sc_use_irq;
	bool			sc_polling;
	bool			sc_detaching;
	bool			sc_invert_x;
	bool			sc_invert_y;
	bool			sc_swap_xy;
	char			sc_product_id[5];
};

#ifdef FDT
static struct ofw_compat_data compat_data[] = {
	{ "goodix,gt911",	1 },
	{ NULL,			0 }
};
#endif

static evdev_open_t gt911_ev_open;
static evdev_close_t gt911_ev_close;

static const struct evdev_methods gt911_evdev_methods = {
	.ev_open = &gt911_ev_open,
	.ev_close = &gt911_ev_close,
};

static int
gt911_read_reg(struct gt911_softc *sc, uint16_t reg, uint8_t *buf, uint16_t len)
{
	uint8_t addr_buf[2];
	struct iic_msg msgs[2];
	int err;

	sx_assert(&sc->sc_lock, SA_XLOCKED);

	addr_buf[0] = (reg >> 8) & 0xff;
	addr_buf[1] = reg & 0xff;

	msgs[0].slave = sc->sc_addr;
	msgs[0].flags = IIC_M_WR | IIC_M_NOSTOP;
	msgs[0].len = sizeof(addr_buf);
	msgs[0].buf = addr_buf;

	msgs[1].slave = sc->sc_addr;
	msgs[1].flags = IIC_M_RD;
	msgs[1].len = len;
	msgs[1].buf = buf;

	err = iicbus_transfer_excl(sc->sc_dev, msgs, nitems(msgs), IIC_WAIT);
	return (iic2errno(err));
}

static int
gt911_write_u8(struct gt911_softc *sc, uint16_t reg, uint8_t val)
{
	uint8_t buf[3];
	struct iic_msg msg;
	int err;

	sx_assert(&sc->sc_lock, SA_XLOCKED);

	buf[0] = (reg >> 8) & 0xff;
	buf[1] = reg & 0xff;
	buf[2] = val;

	msg.slave = sc->sc_addr;
	msg.flags = IIC_M_WR;
	msg.len = sizeof(buf);
	msg.buf = buf;

	err = iicbus_transfer_excl(sc->sc_dev, &msg, 1, IIC_WAIT);
	return (iic2errno(err));
}

static void
gt911_read_report(struct gt911_softc *sc)
{
	uint8_t pts[GT911_MAX_POINTS * GT911_POINT_SIZE];
	uint8_t status;
	uint32_t i, npoints, x, y;
	int err, id;

	sx_assert(&sc->sc_lock, SA_XLOCKED);

	err = gt911_read_reg(sc, GT911_REG_STATUS, &status, 1);
	if (err != 0) {
		sc->sc_errors++;
		return;
	}

	if ((status & GT911_STATUS_READY) == 0)
		return;

	npoints = status & GT911_STATUS_COUNT_MASK;
	if (npoints > GT911_MAX_POINTS)
		npoints = GT911_MAX_POINTS;

	if (npoints > 0) {
		err = gt911_read_reg(sc, GT911_REG_POINTS, pts,
		    (uint16_t)(npoints * GT911_POINT_SIZE));
		if (err != 0) {
			sc->sc_errors++;
			(void)gt911_write_u8(sc, GT911_REG_STATUS, 0);
			return;
		}
	}

	/* Clear status byte so controller prepares the next report. */
	err = gt911_write_u8(sc, GT911_REG_STATUS, 0);
	if (err != 0)
		sc->sc_errors++;

	for (i = 0; i < npoints; i++) {
		const uint8_t *p = &pts[i * GT911_POINT_SIZE];

		id = p[0];
		if (id >= GT911_MAX_POINTS)
			continue;

		x = (uint32_t)p[1] | ((uint32_t)p[2] << 8);
		y = (uint32_t)p[3] | ((uint32_t)p[4] << 8);
		if (x > sc->sc_max_x)
			x = sc->sc_max_x;
		if (y > sc->sc_max_y)
			y = sc->sc_max_y;
		/* Per touchscreen.yaml, swapping is done after inverting. */
		if (sc->sc_invert_x)
			x = sc->sc_max_x - x;
		if (sc->sc_invert_y)
			y = sc->sc_max_y - y;
		if (sc->sc_swap_xy) {
			uint32_t tmp = x;

			x = y;
			y = tmp;
		}

		evdev_push_event(sc->sc_evdev, EV_ABS, ABS_MT_SLOT, id);
		evdev_push_event(sc->sc_evdev, EV_ABS, ABS_MT_TRACKING_ID, id);
		evdev_push_event(sc->sc_evdev, EV_ABS, ABS_MT_POSITION_X,
		    (int32_t)x);
		evdev_push_event(sc->sc_evdev, EV_ABS, ABS_MT_POSITION_Y,
		    (int32_t)y);
	}
	/* EVDEV_FLAG_MT_AUTOREL releases any active slots not pushed above. */
	evdev_sync(sc->sc_evdev);
}

static void
gt911_irq_task(void *arg, int pending __unused)
{
	struct gt911_softc *sc = arg;

	sx_xlock(&sc->sc_lock);
	if (sc->sc_polling && !sc->sc_detaching)
		gt911_read_report(sc);
	sx_xunlock(&sc->sc_lock);
}

static void
gt911_intr(void *arg)
{
	struct gt911_softc *sc = arg;

	taskqueue_enqueue(taskqueue_thread, &sc->sc_irq_task);
}

static void
gt911_poll_task(void *arg, int pending __unused)
{
	struct gt911_softc *sc = arg;

	sx_xlock(&sc->sc_lock);
	if (!sc->sc_polling || sc->sc_detaching) {
		sx_xunlock(&sc->sc_lock);
		return;
	}

	gt911_read_report(sc);

	if (!sc->sc_use_irq && sc->sc_polling && !sc->sc_detaching) {
		taskqueue_enqueue_timeout(taskqueue_thread, &sc->sc_poll_task,
		    sc->sc_poll_ticks);
	}
	sx_xunlock(&sc->sc_lock);
}

static int
gt911_ev_open(struct evdev_dev *evdev)
{
	struct gt911_softc *sc = evdev_get_softc(evdev);

	sx_xlock(&sc->sc_lock);
	if (sc->sc_detaching || !sc->sc_enabled) {
		sx_xunlock(&sc->sc_lock);
		return (ENXIO);
	}
	sc->sc_polling = true;
	if (sc->sc_use_irq) {
		/* Clear any latched touch report without arming periodic poll. */
		taskqueue_enqueue(taskqueue_thread, &sc->sc_irq_task);
	} else {
		taskqueue_enqueue_timeout(taskqueue_thread, &sc->sc_poll_task,
		    sc->sc_poll_ticks);
	}
	sx_xunlock(&sc->sc_lock);

	return (0);
}

static int
gt911_ev_close(struct evdev_dev *evdev)
{
	struct gt911_softc *sc = evdev_get_softc(evdev);

	sx_xlock(&sc->sc_lock);
	sc->sc_polling = false;
	sx_xunlock(&sc->sc_lock);

	if (sc->sc_use_irq) {
		(void)taskqueue_cancel(taskqueue_thread, &sc->sc_irq_task,
		    NULL);
	} else {
		(void)taskqueue_cancel_timeout(taskqueue_thread,
		    &sc->sc_poll_task, NULL);
	}

	return (0);
}

static void
gt911_init_sysctls(struct gt911_softc *sc)
{
	struct sysctl_oid *root;

	sysctl_ctx_init(&sc->sc_sysctl_ctx);
	root = device_get_sysctl_tree(sc->sc_dev);

	SYSCTL_ADD_BOOL(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "enabled", CTLFLAG_RD, &sc->sc_enabled, 0,
	    "Whether polling and I2C access are active");
	SYSCTL_ADD_BOOL(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "use_irq", CTLFLAG_RD, &sc->sc_use_irq, 0,
	    "Whether interrupt-driven reporting is active");
	SYSCTL_ADD_STRING(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "product_id", CTLFLAG_RD, sc->sc_product_id, 0,
	    "GT911 product ID string");
	SYSCTL_ADD_U16(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "fw_version", CTLFLAG_RD, &sc->sc_fw_ver, 0,
	    "GT911 firmware version");
	SYSCTL_ADD_U32(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "max_x", CTLFLAG_RD, &sc->sc_max_x, 0,
	    "Maximum X coordinate");
	SYSCTL_ADD_U32(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "max_y", CTLFLAG_RD, &sc->sc_max_y, 0,
	    "Maximum Y coordinate");
	SYSCTL_ADD_BOOL(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "invert_x", CTLFLAG_RD, &sc->sc_invert_x, 0,
	    "Invert X coordinate");
	SYSCTL_ADD_BOOL(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "invert_y", CTLFLAG_RD, &sc->sc_invert_y, 0,
	    "Invert Y coordinate");
	SYSCTL_ADD_BOOL(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "swap_xy", CTLFLAG_RD, &sc->sc_swap_xy, 0,
	    "Swap X and Y coordinates");
	SYSCTL_ADD_INT(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "poll_ms", CTLFLAG_RD, &sc->sc_poll_ms, 0,
	    "Polling interval in milliseconds");
	SYSCTL_ADD_U32(&sc->sc_sysctl_ctx, SYSCTL_CHILDREN(root), OID_AUTO,
	    "errors", CTLFLAG_RD, &sc->sc_errors, 0,
	    "Count of I2C transfer errors");
}

static int
gt911_probe(device_t dev)
{
#ifdef FDT
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);

	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "Goodix GT911 Capacitive Touchscreen");
	return (BUS_PROBE_DEFAULT);
#else
	return (ENXIO);
#endif
}

static int
gt911_attach(device_t dev)
{
	struct gt911_softc *sc;
	uint8_t buf[4];
	uint32_t dt_x, dt_y, out_max_x, out_max_y;
	int err;

	sc = device_get_softc(dev);
	sc->sc_dev = dev;
	sc->sc_addr = iicbus_get_addr(dev);
	sc->sc_max_x = GT911_DEFAULT_WIDTH;
	sc->sc_max_y = GT911_DEFAULT_HEIGHT;
	sc->sc_poll_ms = GT911_DEFAULT_POLL_MS;
	sc->sc_poll_ticks = hz * sc->sc_poll_ms / 1000;
	if (sc->sc_poll_ticks <= 0)
		sc->sc_poll_ticks = 1;

	sx_init(&sc->sc_lock, device_get_nameunit(dev));
	TASK_INIT(&sc->sc_irq_task, 0, gt911_irq_task, sc);
	TIMEOUT_TASK_INIT(taskqueue_thread, &sc->sc_poll_task, 0,
	    gt911_poll_task, sc);

	gt911_init_sysctls(sc);

	if (!gt911_enable) {
		device_printf(dev,
		    "dormant (set hw.gt911.enable=1 to activate)\n");
		return (0);
	}

#ifdef FDT
	{
		phandle_t node = ofw_bus_get_node(dev);

		dt_x = 0;
		dt_y = 0;
		if (OF_getencprop(node, "touchscreen-size-x",
		    &dt_x, sizeof(dt_x)) > 0 && dt_x > 0)
			sc->sc_max_x = dt_x;
		if (OF_getencprop(node, "touchscreen-size-y",
		    &dt_y, sizeof(dt_y)) > 0 && dt_y > 0)
			sc->sc_max_y = dt_y;
		sc->sc_invert_x = OF_hasprop(node, "touchscreen-inverted-x");
		sc->sc_invert_y = OF_hasprop(node, "touchscreen-inverted-y");
		sc->sc_swap_xy = OF_hasprop(node, "touchscreen-swapped-x-y");
	}
#else
	dt_x = 0;
	dt_y = 0;
#endif

	sx_xlock(&sc->sc_lock);
	err = gt911_read_reg(sc, GT911_REG_PRODUCT_ID, buf, 4);
	if (err != 0) {
		sx_xunlock(&sc->sc_lock);
		device_printf(dev, "failed to read product ID: %d\n", err);
		goto fail;
	}
	memcpy(sc->sc_product_id, buf, 4);
	sc->sc_product_id[4] = '\0';

	err = gt911_read_reg(sc, GT911_REG_FW_VERSION, buf, 2);
	if (err != 0) {
		sx_xunlock(&sc->sc_lock);
		device_printf(dev, "failed to read firmware version: %d\n",
		    err);
		goto fail;
	}
	sc->sc_fw_ver = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);

	if (dt_x == 0 || dt_y == 0) {
		if (gt911_read_reg(sc, GT911_REG_X_RES, buf, 4) == 0) {
			uint32_t hw_x = (uint32_t)buf[0] |
			    ((uint32_t)buf[1] << 8);
			uint32_t hw_y = (uint32_t)buf[2] |
			    ((uint32_t)buf[3] << 8);
			if (dt_x == 0 && hw_x > 0)
				sc->sc_max_x = hw_x;
			if (dt_y == 0 && hw_y > 0)
				sc->sc_max_y = hw_y;
		}
	}
	sx_xunlock(&sc->sc_lock);

	sc->sc_evdev = evdev_alloc();
	if (sc->sc_evdev == NULL) {
		err = ENOMEM;
		goto fail;
	}
	evdev_set_name(sc->sc_evdev, device_get_desc(dev));
	evdev_set_phys(sc->sc_evdev, device_get_nameunit(dev));
	evdev_set_id(sc->sc_evdev, BUS_I2C, GT911_VENDOR_GOODIX,
	    GT911_PRODUCT_ID_911, sc->sc_fw_ver);
	evdev_set_methods(sc->sc_evdev, sc, &gt911_evdev_methods);
	evdev_set_flag(sc->sc_evdev, EVDEV_FLAG_MT_STCOMPAT);
	evdev_set_flag(sc->sc_evdev, EVDEV_FLAG_MT_AUTOREL);
	evdev_support_prop(sc->sc_evdev, INPUT_PROP_DIRECT);
	evdev_support_event(sc->sc_evdev, EV_SYN);
	evdev_support_event(sc->sc_evdev, EV_ABS);

	out_max_x = sc->sc_swap_xy ? sc->sc_max_y : sc->sc_max_x;
	out_max_y = sc->sc_swap_xy ? sc->sc_max_x : sc->sc_max_y;

	evdev_support_abs(sc->sc_evdev, ABS_MT_SLOT, 0,
	    GT911_MAX_POINTS - 1, 0, 0, 0);
	evdev_support_abs(sc->sc_evdev, ABS_MT_TRACKING_ID, -1,
	    GT911_MAX_POINTS - 1, 0, 0, 0);
	evdev_support_abs(sc->sc_evdev, ABS_MT_POSITION_X, 0,
	    (int32_t)out_max_x, 0, 0, 0);
	evdev_support_abs(sc->sc_evdev, ABS_MT_POSITION_Y, 0,
	    (int32_t)out_max_y, 0, 0, 0);

	err = evdev_register(sc->sc_evdev);
	if (err != 0) {
		evdev_free(sc->sc_evdev);
		sc->sc_evdev = NULL;
		device_printf(dev, "evdev_register failed: %d\n", err);
		goto fail;
	}

	sc->sc_irq_rid = 0;
	sc->sc_irq_res = bus_alloc_resource_any(dev, SYS_RES_IRQ,
	    &sc->sc_irq_rid, RF_ACTIVE | RF_SHAREABLE);
	if (sc->sc_irq_res != NULL) {
		err = bus_setup_intr(dev, sc->sc_irq_res,
		    INTR_TYPE_MISC | INTR_MPSAFE, NULL, gt911_intr, sc,
		    &sc->sc_irq_cookie);
		if (err != 0) {
			device_printf(dev,
			    "bus_setup_intr failed (%d), falling back to polling\n",
			    err);
			bus_release_resource(dev, SYS_RES_IRQ, sc->sc_irq_rid,
			    sc->sc_irq_res);
			sc->sc_irq_res = NULL;
			sc->sc_irq_cookie = NULL;
		} else {
			sc->sc_use_irq = true;
		}
	}

	sc->sc_enabled = true;
	device_printf(dev,
	    "product ID '%s', fw 0x%04x, %ux%u (inv_x=%d inv_y=%d swap_xy=%d mode=%s)\n",
	    sc->sc_product_id, sc->sc_fw_ver, sc->sc_max_x, sc->sc_max_y,
	    sc->sc_invert_x, sc->sc_invert_y, sc->sc_swap_xy,
	    sc->sc_use_irq ? "irq" : "poll");
	return (0);

fail:
	sysctl_ctx_free(&sc->sc_sysctl_ctx);
	sx_destroy(&sc->sc_lock);
	return (err);
}

static int
gt911_detach(device_t dev)
{
	struct gt911_softc *sc;

	sc = device_get_softc(dev);

	sx_xlock(&sc->sc_lock);
	sc->sc_detaching = true;
	sc->sc_polling = false;
	sx_xunlock(&sc->sc_lock);

	if (sc->sc_irq_cookie != NULL) {
		(void)bus_teardown_intr(dev, sc->sc_irq_res,
		    sc->sc_irq_cookie);
		sc->sc_irq_cookie = NULL;
	}
	if (sc->sc_irq_res != NULL) {
		(void)bus_release_resource(dev, SYS_RES_IRQ, sc->sc_irq_rid,
		    sc->sc_irq_res);
		sc->sc_irq_res = NULL;
	}

	taskqueue_drain(taskqueue_thread, &sc->sc_irq_task);
	taskqueue_drain_timeout(taskqueue_thread, &sc->sc_poll_task);

	if (sc->sc_evdev != NULL) {
		evdev_free(sc->sc_evdev);
		sc->sc_evdev = NULL;
	}

	sysctl_ctx_free(&sc->sc_sysctl_ctx);
	sx_destroy(&sc->sc_lock);

	return (0);
}

static device_method_t gt911_methods[] = {
	DEVMETHOD(device_probe,		gt911_probe),
	DEVMETHOD(device_attach,	gt911_attach),
	DEVMETHOD(device_detach,	gt911_detach),

	DEVMETHOD_END
};

static driver_t gt911_driver = {
	"gt911",
	gt911_methods,
	sizeof(struct gt911_softc),
};

DRIVER_MODULE(gt911, iicbus, gt911_driver, 0, 0);
MODULE_VERSION(gt911, 1);
MODULE_DEPEND(gt911, iicbus, IICBUS_MINVER, IICBUS_PREFVER, IICBUS_MAXVER);
MODULE_DEPEND(gt911, evdev, 1, 1, 1);
IICBUS_FDT_PNP_INFO(compat_data);
