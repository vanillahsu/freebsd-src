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
 * Sony IMX519 image sensor, as on 16 megapixel camera modules for the Raspberry
 * Pi.
 *
 * Only what is needed to get raw Bayer frames over two MIPI CSI-2 lanes.  The
 * driver of the receiver is in charge, see camsensor_if.m.
 *
 * Only registers with a standard meaning (MIPI CCS, formerly SMIA++) are used.
 * Other drivers also write a few hundred vendor registers without a public
 * description.  Those are left at their reset values here.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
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
#define	IMX519_W		0x10000
#define	IMX519_ADDR(reg)	((reg) & 0xffff)

#define	IMX519_CHIP_ID		(IMX519_W | 0x0016)
#define	 IMX519_CHIP_ID_VAL	0x0519
#define	IMX519_STREAM		0x0100
#define	IMX519_ORIENTATION	0x0101
#define	 IMX519_ORIENTATION_H	0x01	/* Mirror */
#define	 IMX519_ORIENTATION_V	0x02
#define	IMX519_FAST_STANDBY	0x0106
#define	IMX519_CSI_MODE		0x0111
#define	 IMX519_CSI_MODE_DPHY	2
#define	IMX519_DATA_FORMAT	(IMX519_W | 0x0112)
#define	IMX519_LANES		0x0114	/* Number of lanes - 1 */
#define	IMX519_XCLK_FREQ	(IMX519_W | 0x0136)	/* MHz, 8.8 */
#define	IMX519_EXPOSURE		(IMX519_W | 0x0202)
#define	IMX519_GAIN		(IMX519_W | 0x0204)
#define	IMX519_DIGITAL_GAIN	(IMX519_W | 0x020e)	/* 8.8 */
#define	IMX519_HDR_MODE		0x0220
#define	IMX519_VT_PIX_DIV	0x0301
#define	IMX519_VT_SYS_DIV	0x0303
#define	IMX519_VT_PRE_DIV	0x0305
#define	IMX519_VT_MULT		(IMX519_W | 0x0306)
#define	IMX519_OP_PIX_DIV	0x0309
#define	IMX519_OP_SYS_DIV	0x030b
#define	IMX519_OP_PRE_DIV	0x030d
#define	IMX519_OP_MULT		(IMX519_W | 0x030e)
#define	IMX519_PLL_MODE		0x0310
#define	 IMX519_PLL_MODE_DUAL	1
#define	IMX519_FRAME_LENGTH	(IMX519_W | 0x0340)
#define	IMX519_LINE_LENGTH	(IMX519_W | 0x0342)
#define	IMX519_X_START		(IMX519_W | 0x0344)
#define	IMX519_Y_START		(IMX519_W | 0x0346)
#define	IMX519_X_END		(IMX519_W | 0x0348)
#define	IMX519_Y_END		(IMX519_W | 0x034a)
#define	IMX519_WIDTH		(IMX519_W | 0x034c)
#define	IMX519_HEIGHT		(IMX519_W | 0x034e)
#define	IMX519_SCALING_MODE	0x0401
#define	IMX519_SCALE_M		(IMX519_W | 0x0404)	/* 16 is 1:1 */
#define	IMX519_CROP_X		(IMX519_W | 0x0408)
#define	IMX519_CROP_Y		(IMX519_W | 0x040a)
#define	IMX519_CROP_WIDTH	(IMX519_W | 0x040c)
#define	IMX519_CROP_HEIGHT	(IMX519_W | 0x040e)
#define	IMX519_TEST_PATTERN	(IMX519_W | 0x0600)
#define	IMX519_TEST_RED		(IMX519_W | 0x0602)
#define	IMX519_TEST_GREEN_R	(IMX519_W | 0x0604)
#define	IMX519_TEST_BLUE	(IMX519_W | 0x0606)
#define	IMX519_TEST_GREEN_B	(IMX519_W | 0x0608)
#define	IMX519_LINK_RATE_H	(IMX519_W | 0x0820)	/* Mbit/s, 16.16 */
#define	IMX519_LINK_RATE_L	(IMX519_W | 0x0822)
#define	IMX519_BINNING_MODE	0x0900
#define	IMX519_BINNING_TYPE	0x0901
#define	IMX519_BINNING_WEIGHT	0x0902
#define	IMX519_SHADING		0x0b00

#define	IMX519_XCLK		24000000	/* Hz */
#define	IMX519_LINK_FREQ	408000000	/* 24 MHz / 4 * 272 / 2 / 2 */
#define	IMX519_NLANES		2
#define	IMX519_BITS		10

/*
 * The shortest frame of all modes, so that the exposure has the same limit in
 * each.  It has to end some lines before the frame does.
 */
#define	IMX519_LPF_MIN		2184
#define	IMX519_LINES		3496	/* Of the pixel array */
#define	IMX519_EXPOSURE_MAX	(IMX519_LPF_MIN - 32)

#define	IMX519_GAIN_SCALE	4

#define	IMX519_POWER_ON_MS	20		/* At least 8 are needed */

struct imx519_reg {
	uint32_t	reg;
	uint16_t	val;
};

static const struct imx519_reg imx519_init[] = {
	{ IMX519_STREAM,	0 },
	{ IMX519_XCLK_FREQ,	IMX519_XCLK / 1000000 << 8 },
	{ IMX519_FAST_STANDBY,	0 },
	{ IMX519_CSI_MODE,	IMX519_CSI_MODE_DPHY },
	{ IMX519_DATA_FORMAT,	IMX519_BITS << 8 | IMX519_BITS },
	{ IMX519_LANES,		IMX519_NLANES - 1 },
	{ IMX519_HDR_MODE,	0 },
	/*
	 * 24 MHz / 6 * 320 / (4 * 6) is the clock of the pixel array, which
	 * handles 8 pixels at a time: 426.7 million pixels per second.
	 */
	{ IMX519_VT_PIX_DIV,	6 },
	{ IMX519_VT_SYS_DIV,	4 },
	{ IMX519_VT_PRE_DIV,	6 },
	{ IMX519_VT_MULT,	320 },
	/* 24 MHz / 4 * 272 / 2 are 816 Mbit/s on each lane. */
	{ IMX519_OP_PIX_DIV,	IMX519_BITS },
	{ IMX519_OP_SYS_DIV,	2 },
	{ IMX519_OP_PRE_DIV,	4 },
	{ IMX519_OP_MULT,	272 },
	{ IMX519_PLL_MODE,	IMX519_PLL_MODE_DUAL },
	/*
	 * The rate of all lanes would be 1632.  This is what the driver of
	 * Linux has for the same clocks.
	 */
	{ IMX519_LINK_RATE_H,	2592 },
	{ IMX519_LINK_RATE_L,	0 },
	{ IMX519_SCALING_MODE,	0 },
	{ IMX519_SCALE_M,	16 },
	{ IMX519_CROP_X,	0 },
	{ IMX519_CROP_Y,	0 },
	{ IMX519_SHADING,	0 },
	{ IMX519_DIGITAL_GAIN,	0x100 },
	/* The solid colour is red. */
	{ IMX519_TEST_RED,	0x3ff },
	{ IMX519_TEST_GREEN_R,	0 },
	{ IMX519_TEST_BLUE,	0 },
	{ IMX519_TEST_GREEN_B,	0 },
};

/*
 * All modes run at 30 Hz and combine 2x2 pixels.  With the pixel rate above a
 * line takes ppl pixels, and a frame lpf lines.
 */
static const struct imx519_mode {
	uint16_t	width;
	uint16_t	height;
	uint16_t	x_start;	/* Part of the pixel array */
	uint16_t	x_end;
	uint16_t	y_start;
	uint16_t	y_end;
	uint16_t	ppl;
	uint16_t	lpf;
} imx519_modes[] = {
	/*
	 * Near the center of the sensor.  Only a start at a multiple of 16
	 * lines, and as many lines as needed, gave a clean picture: others
	 * had stripes in the blue pixels, or wrong colors in the last lines.
	 * With a vertical flip that counts from the last line of the sensor,
	 * see imx519_write_mode().
	 */
	{ 1920, 1080, 408, 4247, 672, 2831, 6027, 2360 },
	/* All of it. */
	{ 2328, 1748, 0, 4655, 0, 3495, 6512, IMX519_LPF_MIN },
};

static const struct imx519_ctrl {
	uint32_t	id;
	uint32_t	reg;
	const char	*name;
	int32_t		min;
	int32_t		max;
	int32_t		def;
} imx519_ctrls[] = {
	{ V4L2_CID_EXPOSURE, IMX519_EXPOSURE,
	    "Exposure (lines)", 20, IMX519_EXPOSURE_MAX, 1600 },
	/*
	 * The gain is 256 / (256 - value), as with the IMX219.  The register
	 * has IMX519_GAIN_SCALE times the resolution.
	 */
	{ V4L2_CID_GAIN, IMX519_GAIN,
	    "Analogue gain", 0, 240, 0 },
	/* Off, solid colour, colour bars, grey bars, noise. */
	{ V4L2_CID_PRIVATE_BASE, IMX519_TEST_PATTERN,
	    "Test pattern", 0, 4, 0 },
	/* Both are in the same register. */
	{ V4L2_CID_HFLIP, IMX519_ORIENTATION,
	    "Horizontal flip", 0, 1, 0 },
	{ V4L2_CID_VFLIP, IMX519_ORIENTATION,
	    "Vertical flip", 0, 1, 0 },
};

static SYSCTL_NODE(_hw, OID_AUTO, imx519, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "IMX519 image sensor");
static int imx519_rotation = 0;
SYSCTL_INT(_hw_imx519, OID_AUTO, rotation, CTLFLAG_RDTUN, &imx519_rotation, 0,
    "Rotation of the picture after boot, 0 or 180 degrees");

struct imx519_softc {
	device_t	dev;
	struct sx	lock;
	regulator_t	supply;
	bool		streaming;
	int32_t		ctrl[nitems(imx519_ctrls)];
};

static struct ofw_compat_data compat_data[] = {
	{ "sony,imx519",	1 },
	{ NULL,			0 }
};

/*
 * Register access.  Signals must not interrupt it, or the sensor could not be
 * stopped when a program is killed.
 */
static int
imx519_read_2(struct imx519_softc *sc, uint32_t reg, uint16_t *val)
{
	struct iic_msg msgs[2];
	uint8_t addr[2], data[2];
	int error;

	be16enc(addr, IMX519_ADDR(reg));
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
imx519_write(struct imx519_softc *sc, uint32_t reg, uint16_t val)
{
	struct iic_msg msg;
	uint8_t data[4];

	be16enc(data, IMX519_ADDR(reg));
	if ((reg & IMX519_W) != 0) {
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
imx519_write_table(struct imx519_softc *sc, const struct imx519_reg *regs,
    u_int n)
{
	int error;
	u_int i;

	error = 0;
	for (i = 0; i < n && error == 0; i++)
		error = imx519_write(sc, regs[i].reg, regs[i].val);
	return (error);
}

static int
imx519_power_on(struct imx519_softc *sc)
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
	pause_sbt("imx519", IMX519_POWER_ON_MS * SBT_1MS, 0, 0);
	return (0);
}

static void
imx519_power_off(struct imx519_softc *sc)
{
	sx_assert(&sc->lock, SA_XLOCKED);
	if (sc->supply != NULL)
		(void)regulator_disable(sc->supply);
}

/* The value for the register. */
static u_int
imx519_orientation(struct imx519_softc *sc)
{
	u_int flips, i;

	sx_assert(&sc->lock, SA_LOCKED);
	flips = 0;
	for (i = 0; i < nitems(imx519_ctrls); i++) {
		if (sc->ctrl[i] == 0)
			continue;
		if (imx519_ctrls[i].id == V4L2_CID_HFLIP)
			flips |= IMX519_ORIENTATION_H;
		else if (imx519_ctrls[i].id == V4L2_CID_VFLIP)
			flips |= IMX519_ORIENTATION_V;
	}
	return (flips);
}

/*
 * Interface for the receiver.
 */

/* The crystal is on the module, the device tree just tells what it is. */
static int
imx519_check_xclk(struct imx519_softc *sc)
{
	uint64_t freq;
	clk_t clk;
	int error;

	if (clk_get_by_ofw_index(sc->dev, 0, 0, &clk) != 0)
		return (0);
	error = clk_get_freq(clk, &freq);
	clk_release(clk);
	if (error == 0 && freq != IMX519_XCLK) {
		device_printf(sc->dev, "unsupported clock of %ju Hz\n",
		    (uintmax_t)freq);
		return (ENXIO);
	}
	return (0);
}

static int
imx519_probe_hw(device_t dev)
{
	struct imx519_softc *sc;
	uint16_t id;
	int error;

	sc = device_get_softc(dev);
	error = imx519_check_xclk(sc);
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
	error = imx519_power_on(sc);
	if (error != 0)
		goto out;
	error = imx519_read_2(sc, IMX519_CHIP_ID, &id);
	if (error != 0)
		device_printf(dev, "no answer from the sensor: %d\n", error);
	else if (id != IMX519_CHIP_ID_VAL) {
		device_printf(dev, "unexpected chip id 0x%04x\n", id);
		error = ENXIO;
	} else
		device_printf(dev, "chip id 0x%04x\n", id);
	imx519_power_off(sc);
out:
	sx_xunlock(&sc->lock);
	return (error);
}

static int
imx519_get_mode(device_t dev, u_int index, struct camsensor_mode *mode)
{
	/*
	 * The sensor starts at the other end of the lines, or with the last
	 * line, so that the frame begins with a pixel of another color.
	 */
	static const uint32_t formats[] = {
		[0] = V4L2_PIX_FMT_SRGGB10P,
		[IMX519_ORIENTATION_H] = V4L2_PIX_FMT_SGRBG10P,
		[IMX519_ORIENTATION_V] = V4L2_PIX_FMT_SGBRG10P,
		[IMX519_ORIENTATION_H | IMX519_ORIENTATION_V] =
		    V4L2_PIX_FMT_SBGGR10P,
	};
	struct imx519_softc *sc;
	const struct imx519_mode *m;

	sc = device_get_softc(dev);
	if (index >= nitems(imx519_modes))
		return (EINVAL);
	m = &imx519_modes[index];
	memset(mode, 0, sizeof(*mode));
	sx_slock(&sc->lock);
	mode->pixelformat = formats[imx519_orientation(sc)];
	sx_sunlock(&sc->lock);
	mode->width = m->width;
	mode->height = m->height;
	mode->bits = IMX519_BITS;
	mode->data_type = CSI2_DT_RAW10;
	mode->lanes = IMX519_NLANES;
	mode->link_freq = IMX519_LINK_FREQ;
	mode->interval.numerator = 1;
	mode->interval.denominator = 30;
	return (0);
}

static int
imx519_write_mode(struct imx519_softc *sc, const struct imx519_mode *m)
{
	/*
	 * A vertical flip reads from y_end to y_start.  Mirror the part of the
	 * sensor too, to keep the distance of the first line from the edge.
	 */
	const bool vflip = (imx519_orientation(sc) & IMX519_ORIENTATION_V) != 0;
	const struct imx519_reg regs[] = {
		{ IMX519_FRAME_LENGTH,	m->lpf },
		{ IMX519_LINE_LENGTH,	m->ppl },
		{ IMX519_X_START,	m->x_start },
		{ IMX519_X_END,		m->x_end },
		{ IMX519_Y_START,	vflip ?
		    IMX519_LINES - 1 - m->y_end : m->y_start },
		{ IMX519_Y_END,		vflip ?
		    IMX519_LINES - 1 - m->y_start : m->y_end },
		{ IMX519_BINNING_MODE,	1 },
		{ IMX519_BINNING_TYPE,	0x22 },
		/* As in Linux, the standard does not define this value. */
		{ IMX519_BINNING_WEIGHT, 0x0a },
		{ IMX519_WIDTH,		m->width },
		{ IMX519_HEIGHT,	m->height },
		{ IMX519_CROP_WIDTH,	m->width },
		{ IMX519_CROP_HEIGHT,	m->height },
	};

	return (imx519_write_table(sc, regs, nitems(regs)));
}

static int
imx519_write_ctrl(struct imx519_softc *sc, u_int i, int32_t value)
{
	if (imx519_ctrls[i].reg == IMX519_GAIN)
		value *= IMX519_GAIN_SCALE;
	else if (imx519_ctrls[i].reg == IMX519_ORIENTATION)
		value = imx519_orientation(sc);
	return (imx519_write(sc, imx519_ctrls[i].reg, value));
}

static int
imx519_start(device_t dev, u_int index)
{
	struct imx519_softc *sc;
	int error;
	u_int i;

	sc = device_get_softc(dev);
	if (index >= nitems(imx519_modes))
		return (EINVAL);

	sx_xlock(&sc->lock);
	if (sc->streaming) {
		sx_xunlock(&sc->lock);
		return (EBUSY);
	}
	error = imx519_power_on(sc);
	if (error != 0) {
		sx_xunlock(&sc->lock);
		return (error);
	}
	error = imx519_write_table(sc, imx519_init, nitems(imx519_init));
	if (error == 0)
		error = imx519_write_mode(sc, &imx519_modes[index]);
	for (i = 0; i < nitems(imx519_ctrls) && error == 0; i++)
		error = imx519_write_ctrl(sc, i, sc->ctrl[i]);
	if (error == 0)
		error = imx519_write(sc, IMX519_STREAM, 1);
	if (error == 0)
		sc->streaming = true;
	else {
		device_printf(dev, "cannot start: %d\n", error);
		imx519_power_off(sc);
		error = EIO;
	}
	sx_xunlock(&sc->lock);
	return (error);
}

static void
imx519_stop(device_t dev)
{
	struct imx519_softc *sc;

	sc = device_get_softc(dev);
	sx_xlock(&sc->lock);
	if (sc->streaming) {
		(void)imx519_write(sc, IMX519_STREAM, 0);
		imx519_power_off(sc);
		sc->streaming = false;
	}
	sx_xunlock(&sc->lock);
}

static int
imx519_find_ctrl(uint32_t id)
{
	u_int i;

	for (i = 0; i < nitems(imx519_ctrls); i++) {
		if (imx519_ctrls[i].id == id)
			return (i);
	}
	return (-1);
}

static int
imx519_query_control(device_t dev, struct video_control_desc *desc)
{
	struct imx519_softc *sc;
	const struct imx519_ctrl *c;
	int i;

	sc = device_get_softc(dev);
	i = imx519_find_ctrl(desc->id);
	if (i < 0)
		return (EINVAL);
	c = &imx519_ctrls[i];
	desc->type = c->reg == IMX519_ORIENTATION ? V4L2_CTRL_TYPE_BOOLEAN :
	    V4L2_CTRL_TYPE_INTEGER;
	strlcpy(desc->name, c->name, sizeof(desc->name));
	desc->minimum = c->min;
	desc->maximum = c->max;
	desc->step = 1;
	desc->default_value = c->def;
	desc->flags = 0;
	if (c->reg == IMX519_ORIENTATION) {
		/* It changes the format, see imx519_get_mode(). */
		sx_slock(&sc->lock);
		if (sc->streaming)
			desc->flags = V4L2_CTRL_FLAG_GRABBED;
		sx_sunlock(&sc->lock);
	}
	return (0);
}

static int
imx519_get_control(device_t dev, struct video_control *control)
{
	struct imx519_softc *sc;
	int i;

	sc = device_get_softc(dev);
	i = imx519_find_ctrl(control->id);
	if (i < 0)
		return (EINVAL);
	sx_slock(&sc->lock);
	control->value = sc->ctrl[i];
	sx_sunlock(&sc->lock);
	return (0);
}

static int
imx519_set_control(device_t dev, const struct video_control *control)
{
	struct imx519_softc *sc;
	int error, i;

	sc = device_get_softc(dev);
	i = imx519_find_ctrl(control->id);
	if (i < 0)
		return (EINVAL);
	if (control->value < imx519_ctrls[i].min ||
	    control->value > imx519_ctrls[i].max)
		return (ERANGE);

	error = 0;
	sx_xlock(&sc->lock);
	if (sc->streaming) {
		if (imx519_ctrls[i].reg == IMX519_ORIENTATION)
			error = EBUSY;
		else
			error = imx519_write_ctrl(sc, i, control->value);
	}
	if (error == 0)
		sc->ctrl[i] = control->value;
	sx_xunlock(&sc->lock);
	return (error);
}

/*
 * Device interface.
 */
static int
imx519_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "Sony IMX519 image sensor");
	return (BUS_PROBE_DEFAULT);
}

static int
imx519_attach(device_t dev)
{
	struct imx519_softc *sc;
	u_int i;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sx_init(&sc->lock, device_get_nameunit(dev));
	for (i = 0; i < nitems(imx519_ctrls); i++)
		sc->ctrl[i] = imx519_ctrls[i].def;
	if (imx519_rotation == 180) {
		for (i = 0; i < nitems(imx519_ctrls); i++) {
			if (imx519_ctrls[i].reg == IMX519_ORIENTATION)
				sc->ctrl[i] = 1;
		}
	} else if (imx519_rotation != 0)
		device_printf(dev, "hw.imx519.rotation is neither 0 nor 180\n");

	/*
	 * The regulator may attach later, so the hardware is not touched before
	 * the receiver asks for it.
	 */
	OF_device_register_xref(OF_xref_from_node(ofw_bus_get_node(dev)), dev);
	return (0);
}

/* The receiver keeps a reference. */
static int
imx519_detach(device_t dev)
{
	return (EBUSY);
}

static device_method_t imx519_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		imx519_probe),
	DEVMETHOD(device_attach,	imx519_attach),
	DEVMETHOD(device_detach,	imx519_detach),

	/* Camera sensor interface */
	DEVMETHOD(camsensor_probe_hw,	imx519_probe_hw),
	DEVMETHOD(camsensor_get_mode,	imx519_get_mode),
	DEVMETHOD(camsensor_start,	imx519_start),
	DEVMETHOD(camsensor_stop,	imx519_stop),
	DEVMETHOD(camsensor_query_control, imx519_query_control),
	DEVMETHOD(camsensor_get_control, imx519_get_control),
	DEVMETHOD(camsensor_set_control, imx519_set_control),

	DEVMETHOD_END
};

DEFINE_CLASS_0(imx519, imx519_driver, imx519_methods,
    sizeof(struct imx519_softc));
DRIVER_MODULE(imx519, iicbus, imx519_driver, 0, 0);
MODULE_VERSION(imx519, 1);
MODULE_DEPEND(imx519, iicbus, IICBUS_MINVER, IICBUS_PREFVER, IICBUS_MAXVER);
IICBUS_FDT_PNP_INFO(compat_data);
