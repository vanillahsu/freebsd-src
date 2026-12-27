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
 * Sony IMX219 image sensor, as on the Raspberry Pi camera module 2.
 *
 * Only what is needed to get raw Bayer frames over two MIPI CSI-2 lanes.  The
 * driver of the receiver is in charge, see camsensor_if.m.  The meaning of some
 * registers is not public.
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

#include <dev/clk/clk.h>
#include <dev/iicbus/iicbus.h>
#include <dev/iicbus/iiconf.h>
#include <dev/iicbus/sensor/camsensor.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/regulator/regulator.h>

#include "camsensor_if.h"

/* 16 bit wide registers, the others have 8 bits. */
#define	IMX219_W		0x10000
#define	IMX219_ADDR(reg)	((reg) & 0xffff)

#define	IMX219_CHIP_ID		(IMX219_W | 0x0000)
#define	 IMX219_CHIP_ID_VAL	0x0219
#define	IMX219_STREAM		0x0100
#define	IMX219_LANES		0x0114	/* Number of lanes - 1 */
#define	IMX219_DPHY_CTRL	0x0128
#define	IMX219_XCLK_FREQ	(IMX219_W | 0x012a)	/* MHz, 8.8 */
#define	IMX219_GAIN		0x0157
#define	IMX219_EXPOSURE		(IMX219_W | 0x015a)
#define	IMX219_FRAME_LENGTH	(IMX219_W | 0x0160)
#define	IMX219_LINE_LENGTH	(IMX219_W | 0x0162)
#define	IMX219_X_START		(IMX219_W | 0x0164)
#define	IMX219_X_END		(IMX219_W | 0x0166)
#define	IMX219_Y_START		(IMX219_W | 0x0168)
#define	IMX219_Y_END		(IMX219_W | 0x016a)
#define	IMX219_WIDTH		(IMX219_W | 0x016c)
#define	IMX219_HEIGHT		(IMX219_W | 0x016e)
#define	IMX219_X_ODD_INC	0x0170
#define	IMX219_Y_ODD_INC	0x0171
#define	IMX219_BIN_H		0x0174
#define	IMX219_BIN_V		0x0175
#define	IMX219_DATA_FORMAT	(IMX219_W | 0x018c)
#define	IMX219_VT_PIX_DIV	0x0301
#define	IMX219_VT_SYS_DIV	0x0303
#define	IMX219_VT_PRE_DIV	0x0304
#define	IMX219_OP_PRE_DIV	0x0305
#define	IMX219_VT_MULT		(IMX219_W | 0x0306)
#define	IMX219_OP_PIX_DIV	0x0309
#define	IMX219_OP_SYS_DIV	0x030b
#define	IMX219_OP_MULT		(IMX219_W | 0x030c)
#define	IMX219_TEST_PATTERN	(IMX219_W | 0x0600)
#define	IMX219_TEST_WIDTH	(IMX219_W | 0x0624)
#define	IMX219_TEST_HEIGHT	(IMX219_W | 0x0626)

#define	IMX219_XCLK		24000000	/* Hz */
#define	IMX219_LINK_FREQ	456000000	/* 24 MHz / 3 * 114 / 2 */
#define	IMX219_NLANES		2
#define	IMX219_PPL		3448		/* Pixel clocks per line */
#define	IMX219_LPF		1763		/* Lines per frame, 30 Hz */

#define	IMX219_POWER_ON_MS	20		/* At least 6.2 are needed */

struct imx219_reg {
	uint32_t	reg;
	uint16_t	val;
};

static const struct imx219_reg imx219_init[] = {
	{ IMX219_STREAM,	0 },
	/* This unlocks the vendor registers. */
	{ 0x30eb, 0x05 }, { 0x30eb, 0x0c },
	{ 0x300a, 0xff }, { 0x300b, 0xff },
	{ 0x30eb, 0x05 }, { 0x30eb, 0x09 },
	{ 0x455e, 0x00 }, { 0x471e, 0x4b }, { 0x4767, 0x0f },
	{ 0x4750, 0x14 }, { 0x4540, 0x00 }, { 0x47b4, 0x14 },
	{ 0x4713, 0x30 }, { 0x478b, 0x10 }, { 0x478f, 0x10 },
	{ 0x4793, 0x10 }, { 0x4797, 0x0e }, { 0x479b, 0x0e },
	{ IMX219_X_ODD_INC,	1 },
	{ IMX219_Y_ODD_INC,	1 },
	{ IMX219_DPHY_CTRL,	0 },
	{ IMX219_XCLK_FREQ,	IMX219_XCLK / 1000000 << 8 },
	/* A pixel rate of 182.4 MHz, and 912 Mbit/s on each lane. */
	{ IMX219_VT_PIX_DIV,	5 },
	{ IMX219_VT_SYS_DIV,	1 },
	{ IMX219_VT_PRE_DIV,	3 },
	{ IMX219_OP_PRE_DIV,	3 },
	{ IMX219_VT_MULT,	57 },
	{ IMX219_OP_SYS_DIV,	1 },
	{ IMX219_OP_MULT,	114 },
	{ IMX219_LANES,		IMX219_NLANES - 1 },
	{ IMX219_LINE_LENGTH,	IMX219_PPL },
	{ IMX219_FRAME_LENGTH,	IMX219_LPF },
};

/*
 * All modes run at 30 Hz.  The one with 1640x1232 pixels and 8 bits is missing
 * because it needs another kind of binning, with other units for the exposure.
 */
static const struct imx219_mode {
	uint32_t	pixelformat;
	uint16_t	width;
	uint16_t	height;
	uint16_t	x;		/* First column and row */
	uint16_t	y;
	uint8_t		binning;	/* Pixels in each direction */
	uint8_t		bits;
} imx219_modes[] = {
	{ V4L2_PIX_FMT_SRGGB8,		1920, 1080, 680, 692, 1, 8 },
	{ V4L2_PIX_FMT_SRGGB10P,	1920, 1080, 680, 692, 1, 10 },
	{ V4L2_PIX_FMT_SRGGB10P,	1640, 1232, 0, 0, 2, 10 },
};

static const struct imx219_ctrl {
	uint32_t	id;
	uint32_t	reg;
	const char	*name;
	int32_t		min;
	int32_t		max;
	int32_t		def;
} imx219_ctrls[] = {
	{ V4L2_CID_EXPOSURE, IMX219_EXPOSURE,
	    "Exposure (lines)", 4, IMX219_LPF - 4, 1600 },
	/* The gain is 256 / (256 - value). */
	{ V4L2_CID_GAIN, IMX219_GAIN,
	    "Analogue gain", 0, 232, 0 },
	/* Off, solid colour, colour bars, grey bars, noise. */
	{ V4L2_CID_PRIVATE_BASE, IMX219_TEST_PATTERN,
	    "Test pattern", 0, 4, 0 },
};

struct imx219_softc {
	device_t	dev;
	struct sx	lock;
	regulator_t	supply;
	bool		streaming;
	int32_t		ctrl[nitems(imx219_ctrls)];
};

static struct ofw_compat_data compat_data[] = {
	{ "sony,imx219",	1 },
	{ NULL,			0 }
};

/*
 * Register access.  Signals must not interrupt it, or the sensor could not be
 * stopped when a program is killed.
 */
static int
imx219_read_2(struct imx219_softc *sc, uint32_t reg, uint16_t *val)
{
	struct iic_msg msgs[2];
	uint8_t addr[2], data[2];
	int error;

	be16enc(addr, IMX219_ADDR(reg));
	msgs[0].slave = msgs[1].slave = iicbus_get_addr(sc->dev);
	msgs[0].flags = IIC_M_WR | IIC_M_NOSTOP;
	msgs[0].len = sizeof(addr);
	msgs[0].buf = addr;
	msgs[1].flags = IIC_M_RD;
	msgs[1].len = sizeof(data);
	msgs[1].buf = data;
	error = iicbus_transfer_excl(sc->dev, msgs, nitems(msgs), IIC_WAIT);
	if (error != 0)
		return (iic2errno(error));
	*val = be16dec(data);
	return (0);
}

static int
imx219_write(struct imx219_softc *sc, uint32_t reg, uint16_t val)
{
	struct iic_msg msg;
	uint8_t data[4];

	be16enc(data, IMX219_ADDR(reg));
	if ((reg & IMX219_W) != 0) {
		be16enc(&data[2], val);
		msg.len = 4;
	} else {
		data[2] = val;
		msg.len = 3;
	}
	msg.slave = iicbus_get_addr(sc->dev);
	msg.flags = IIC_M_WR;
	msg.buf = data;
	return (iic2errno(iicbus_transfer_excl(sc->dev, &msg, 1, IIC_WAIT)));
}

static int
imx219_write_table(struct imx219_softc *sc, const struct imx219_reg *regs,
    u_int n)
{
	int error;
	u_int i;

	error = 0;
	for (i = 0; i < n && error == 0; i++)
		error = imx219_write(sc, regs[i].reg, regs[i].val);
	return (error);
}

static int
imx219_power_on(struct imx219_softc *sc)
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
	pause_sbt("imx219", IMX219_POWER_ON_MS * SBT_1MS, 0, 0);
	return (0);
}

static void
imx219_power_off(struct imx219_softc *sc)
{
	sx_assert(&sc->lock, SA_XLOCKED);
	if (sc->supply != NULL)
		(void)regulator_disable(sc->supply);
}

/*
 * Interface for the receiver.
 */

/* The crystal is on the module, the device tree just tells what it is. */
static int
imx219_check_xclk(struct imx219_softc *sc)
{
	uint64_t freq;
	clk_t clk;
	int error;

	if (clk_get_by_ofw_index(sc->dev, 0, 0, &clk) != 0)
		return (0);
	error = clk_get_freq(clk, &freq);
	clk_release(clk);
	if (error == 0 && freq != IMX219_XCLK) {
		device_printf(sc->dev, "unsupported clock of %ju Hz\n",
		    (uintmax_t)freq);
		return (ENXIO);
	}
	return (0);
}

static int
imx219_probe_hw(device_t dev)
{
	struct imx219_softc *sc;
	uint16_t id;
	int error;

	sc = device_get_softc(dev);
	error = imx219_check_xclk(sc);
	if (error != 0)
		return (error);

	sx_xlock(&sc->lock);
	if (sc->supply == NULL) {
		error = regulator_get_by_ofw_property(dev, 0, "VANA-supply",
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
	error = imx219_power_on(sc);
	if (error != 0)
		goto out;
	error = imx219_read_2(sc, IMX219_CHIP_ID, &id);
	if (error != 0)
		device_printf(dev, "no answer from the sensor: %d\n", error);
	else if (id != IMX219_CHIP_ID_VAL) {
		device_printf(dev, "unexpected chip id 0x%04x\n", id);
		error = ENXIO;
	} else {
		device_printf(dev, "chip id 0x%04x\n", id);
		/* The lanes only get to their idle state after streaming. */
		error = imx219_write(sc, IMX219_STREAM, 1);
		DELAY(100);
		if (error == 0)
			error = imx219_write(sc, IMX219_STREAM, 0);
		DELAY(100);
		if (error != 0)
			device_printf(dev, "write error: %d\n", error);
	}
	imx219_power_off(sc);
out:
	sx_xunlock(&sc->lock);
	return (error);
}

static int
imx219_get_mode(device_t dev, u_int index, struct camsensor_mode *mode)
{
	const struct imx219_mode *m;

	if (index >= nitems(imx219_modes))
		return (EINVAL);
	m = &imx219_modes[index];
	memset(mode, 0, sizeof(*mode));
	mode->pixelformat = m->pixelformat;
	mode->width = m->width;
	mode->height = m->height;
	mode->bits = m->bits;
	mode->data_type = m->bits == 8 ? CSI2_DT_RAW8 : CSI2_DT_RAW10;
	mode->lanes = IMX219_NLANES;
	mode->link_freq = IMX219_LINK_FREQ;
	mode->interval.numerator = 1;
	mode->interval.denominator = 30;
	return (0);
}

static int
imx219_write_mode(struct imx219_softc *sc, const struct imx219_mode *m)
{
	const struct imx219_reg regs[] = {
		{ IMX219_X_START,	m->x },
		{ IMX219_X_END,		m->x + m->width * m->binning - 1 },
		{ IMX219_Y_START,	m->y },
		{ IMX219_Y_END,		m->y + m->height * m->binning - 1 },
		{ IMX219_BIN_H,		m->binning - 1 },
		{ IMX219_BIN_V,		m->binning - 1 },
		{ IMX219_WIDTH,		m->width },
		{ IMX219_HEIGHT,	m->height },
		{ IMX219_TEST_WIDTH,	m->width },
		{ IMX219_TEST_HEIGHT,	m->height },
		{ IMX219_DATA_FORMAT,	m->bits << 8 | m->bits },
		{ IMX219_OP_PIX_DIV,	m->bits },
	};

	return (imx219_write_table(sc, regs, nitems(regs)));
}

static int
imx219_start(device_t dev, u_int index)
{
	struct imx219_softc *sc;
	int error;
	u_int i;

	sc = device_get_softc(dev);
	if (index >= nitems(imx219_modes))
		return (EINVAL);

	sx_xlock(&sc->lock);
	if (sc->streaming) {
		sx_xunlock(&sc->lock);
		return (EBUSY);
	}
	error = imx219_power_on(sc);
	if (error != 0) {
		sx_xunlock(&sc->lock);
		return (error);
	}
	error = imx219_write_table(sc, imx219_init, nitems(imx219_init));
	if (error == 0)
		error = imx219_write_mode(sc, &imx219_modes[index]);
	for (i = 0; i < nitems(imx219_ctrls) && error == 0; i++)
		error = imx219_write(sc, imx219_ctrls[i].reg, sc->ctrl[i]);
	if (error == 0)
		error = imx219_write(sc, IMX219_STREAM, 1);
	if (error == 0)
		sc->streaming = true;
	else {
		device_printf(dev, "cannot start: %d\n", error);
		imx219_power_off(sc);
		error = EIO;
	}
	sx_xunlock(&sc->lock);
	return (error);
}

static void
imx219_stop(device_t dev)
{
	struct imx219_softc *sc;

	sc = device_get_softc(dev);
	sx_xlock(&sc->lock);
	if (sc->streaming) {
		(void)imx219_write(sc, IMX219_STREAM, 0);
		imx219_power_off(sc);
		sc->streaming = false;
	}
	sx_xunlock(&sc->lock);
}

static int
imx219_find_ctrl(uint32_t id)
{
	u_int i;

	for (i = 0; i < nitems(imx219_ctrls); i++) {
		if (imx219_ctrls[i].id == id)
			return (i);
	}
	return (-1);
}

static int
imx219_query_control(device_t dev, struct video_control_desc *desc)
{
	const struct imx219_ctrl *c;
	int i;

	i = imx219_find_ctrl(desc->id);
	if (i < 0)
		return (EINVAL);
	c = &imx219_ctrls[i];
	desc->type = V4L2_CTRL_TYPE_INTEGER;
	strlcpy(desc->name, c->name, sizeof(desc->name));
	desc->minimum = c->min;
	desc->maximum = c->max;
	desc->step = 1;
	desc->default_value = c->def;
	desc->flags = 0;
	return (0);
}

static int
imx219_get_control(device_t dev, struct video_control *control)
{
	struct imx219_softc *sc;
	int i;

	sc = device_get_softc(dev);
	i = imx219_find_ctrl(control->id);
	if (i < 0)
		return (EINVAL);
	sx_slock(&sc->lock);
	control->value = sc->ctrl[i];
	sx_sunlock(&sc->lock);
	return (0);
}

static int
imx219_set_control(device_t dev, const struct video_control *control)
{
	struct imx219_softc *sc;
	int error, i;

	sc = device_get_softc(dev);
	i = imx219_find_ctrl(control->id);
	if (i < 0)
		return (EINVAL);
	if (control->value < imx219_ctrls[i].min ||
	    control->value > imx219_ctrls[i].max)
		return (ERANGE);

	error = 0;
	sx_xlock(&sc->lock);
	if (sc->streaming)
		error = imx219_write(sc, imx219_ctrls[i].reg, control->value);
	if (error == 0)
		sc->ctrl[i] = control->value;
	sx_xunlock(&sc->lock);
	return (error);
}

/*
 * Device interface.
 */
static int
imx219_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "Sony IMX219 image sensor");
	return (BUS_PROBE_DEFAULT);
}

static int
imx219_attach(device_t dev)
{
	struct imx219_softc *sc;
	u_int i;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sx_init(&sc->lock, device_get_nameunit(dev));
	for (i = 0; i < nitems(imx219_ctrls); i++)
		sc->ctrl[i] = imx219_ctrls[i].def;

	/*
	 * The regulator may attach later, so the hardware is not touched before
	 * the receiver asks for it.
	 */
	OF_device_register_xref(OF_xref_from_node(ofw_bus_get_node(dev)), dev);
	return (0);
}

/* The receiver keeps a reference. */
static int
imx219_detach(device_t dev)
{
	return (EBUSY);
}

static device_method_t imx219_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		imx219_probe),
	DEVMETHOD(device_attach,	imx219_attach),
	DEVMETHOD(device_detach,	imx219_detach),

	/* Camera sensor interface */
	DEVMETHOD(camsensor_probe_hw,	imx219_probe_hw),
	DEVMETHOD(camsensor_get_mode,	imx219_get_mode),
	DEVMETHOD(camsensor_start,	imx219_start),
	DEVMETHOD(camsensor_stop,	imx219_stop),
	DEVMETHOD(camsensor_query_control, imx219_query_control),
	DEVMETHOD(camsensor_get_control, imx219_get_control),
	DEVMETHOD(camsensor_set_control, imx219_set_control),

	DEVMETHOD_END
};

DEFINE_CLASS_0(imx219, imx219_driver, imx219_methods,
    sizeof(struct imx219_softc));
DRIVER_MODULE(imx219, iicbus, imx219_driver, 0, 0);
MODULE_VERSION(imx219, 1);
MODULE_DEPEND(imx219, iicbus, IICBUS_MINVER, IICBUS_PREFVER, IICBUS_MAXVER);
IICBUS_FDT_PNP_INFO(compat_data);
