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
 * Audio output of the HDMI ports of the BCM2712 (Raspberry Pi 5).
 *
 * The firmware sets up the display and FreeBSD has no driver for it.  This one
 * only adds stereo PCM to a link that is already up, and never writes to
 * registers that the picture depends on.  Reading a register of a port without
 * a clock can hang the CPU, so the clocks are always checked before.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/rman.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <machine/bus.h>
#include <machine/resource.h>

#ifdef HAVE_KERNEL_OPTION_HEADERS
#include "opt_snd.h"
#endif

#include <dev/sound/pcm/sound.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm/broadcom/bcm2835/bcm2835_firmware.h>
#include <arm64/broadcom/bcm2712/bcm2712_dma40.h>
#include <arm64/broadcom/bcm2712/bcm2712_hdmi.h>

#include "mixer_if.h"

/* "hd", shared by both ports */
#define	HD_MAI_CTL(port)	(0x10 + (port) * 0x20)
#define	 MAI_CTL_RESET		(1 << 0)
#define	 MAI_CTL_ERRORF		(1 << 1)	/* Full, write 1 to clear */
#define	 MAI_CTL_ERRORE		(1 << 2)	/* Empty, the same */
#define	 MAI_CTL_ENABLE		(1 << 3)
#define	 MAI_CTL_CHNUM(n)	((n) << 4)
#define	 MAI_CTL_FLUSH		(1 << 9)
#define	 MAI_CTL_WHOLSMP	(1 << 12)
#define	 MAI_CTL_CHALIGN	(1 << 13)
#define	 MAI_CTL_DLATE		(1 << 15)	/* The same */
#define	HD_MAI_THR(port)	(0x14 + (port) * 0x20)
#define	 MAI_THR_C1		0x10101c1c
#define	 MAI_THR_D0		0x08080e1c	/* 7-bit fields */
#define	HD_MAI_FMT(port)	(0x18 + (port) * 0x20)
#define	 MAI_FMT_PCM		(2 << 16)
#define	 MAI_FMT_RATE_SHIFT	8
#define	HD_MAI_DATA(port)	(0x1c + (port) * 0x20)
#define	HD_MAI_SMP(port)	(0x20 + (port) * 0x20)
#define	 MAI_SMP(n, m)		((n) << 8 | ((m) - 1))
#define	HD_VID_CTL(port)	(0x44 + (port) * 4)
#define	 VID_CTL_ENABLE		(1U << 31)

/* "hdmi" */
#define	HDMI_MAI_CHANNEL_MAP	0x0a4
#define	 CHANNEL_MAP_STEREO	0x10
#define	HDMI_MAI_CONFIG		0x0a8
#define	 MAI_CONFIG_STEREO	(1 << 27 | 1 << 26 | 0x3)
#define	HDMI_AUDIO_PACKET	0x0c0
/* Send zeros if there is nothing, 0xf marks a block, two channels. */
#define	 AUDIO_PACKET_STEREO	(1 << 29 | 1 << 24 | BLOCK_MARK << 10 | 0x3)
#define	HDMI_RAM_PACKET_CONFIG	0x0c4
#define	 RAM_PACKET_ENABLE	(1 << 16)
#define	HDMI_RAM_PACKET_STATUS	0x0cc
#define	HDMI_CRP_CFG		0x0d0
#define	 CRP_CFG_EXTERNAL_CTS	(1 << 24)
#define	HDMI_CTS_0		0x0d4
#define	HDMI_CTS_1		0x0d8
#define	HDMI_SCHEDULER_CONTROL	0x0e8
#define	 SCHEDULER_HDMI		(1 << 0 | 1 << 1)	/* Requested, active */
#define	HDMI_HORZA		0x0ec
#define	HDMI_HORZB		0x0f0
#define	HDMI_VERTA0		0x0f4
#define	HDMI_VERTB0		0x0f8
#define	HDMI_DEEP_COLOR		0x18c
#define	HDMI_HOTPLUG		0x1c8

/* "phy" and "rm" */
#define	PHY_PLL_REFCLK		0x01c
#define	 PLL_REFCLK_54MHZ	0x2036
#define	PHY_PLL_POST_KDIV	0x028
#define	 PLL_POST_KDIV_1	0x9
#define	PHY_PLL_VCOCLK_DIV	0x02c
#define	 PLL_VCODIV_EN		(1 << 10)
#define	 PLL_VCODIV_MASK	0x3ff
#define	PHY_PLL_CFG		0x044
#define	 PLL_CFG_PDIV_MASK	0xf
#define	RM_OFFSET		0x018
#define	 RM_OFFSET_MASK		0x7fffffff

/* "packet", a slot has 9 words and starts with the header. */
#define	PACKET_AUDIO_SLOT	4
#define	PACKET_WORDS		9
#define	PACKET_AUDIO(word)						\
	((PACKET_AUDIO_SLOT * PACKET_WORDS + (word)) * 4)

/* Registers of the "dvp" clock and reset controller, only ever read */
#define	DVP_SW_INIT		0x04
#define	 DVP_SW_INIT_PORT(port)	(1 << (1 + (port)))	/* In reset */
#define	DVP_MISC_CONFIG		0x08
#define	 DVP_MISC_NO_CLK(port)	(1 << (3 + (port)))	/* 108 MHz is off */

#define	HDMI_OSC		54000000
#define	HDMI_VCO_MIN		8000000000UL
#define	HDMI_VCO_MAX		12000000000UL
#define	HDMI_TMDS_MIN		25000000
#define	HDMI_TMDS_MAX		600000000
#define	HDMI_PACKET_TIMEOUT_MS	100

/*
 * The ring has to consist of complete blocks of the channel status.  A period
 * takes 20 ms at 48 kHz.
 */
#define	BLOCK_FRAMES		192
#define	BLOCK_MARK		0xf
#define	FRAME_SIZE		8
#define	PERIOD_FRAMES		(5 * BLOCK_FRAMES)
#define	PERIOD_SIZE		(PERIOD_FRAMES * FRAME_SIZE)
#define	NPERIODS		8
#define	RING_FRAMES		(NPERIODS * PERIOD_FRAMES)
#define	RING_SIZE		(NPERIODS * PERIOD_SIZE)

enum {
	RES_HD,
	RES_HDMI,
	RES_PHY,
	RES_RM,
	RES_PACKET,
	RES_COUNT
};

static const struct {
	const char	*name;
	int		flags;
} hdmi_audio_res[RES_COUNT] = {
	[RES_HD] =	{ "hd",		RF_ACTIVE | RF_SHAREABLE },
	[RES_HDMI] =	{ "hdmi",	RF_ACTIVE },
	[RES_PHY] =	{ "phy",	RF_ACTIVE },
	[RES_RM] =	{ "rm",		RF_ACTIVE },
	[RES_PACKET] =	{ "packet",	RF_ACTIVE },
};

struct hdmi_audio_softc {
	device_t		dev;
	int			port;
	struct resource		*res[RES_COUNT];
	int			rid[RES_COUNT];
	bus_space_tag_t		dvp_bst;
	bus_space_handle_t	dvp_bsh;
	bus_size_t		dvp_size;
	phandle_t		dma_xref;
	uint32_t		dma_spec;
	uint32_t		mai_thr;
	struct intr_config_hook	hook;
	struct sysctl_ctx_list	sysctl_ctx;

	/* Protects the registers from a change of the mode */
	struct sx		sx;
	eventhandler_tag	mode_tag;
	bool			ready;		/* There is a device. */
	bool			changing;	/* Don't read registers. */

	uint32_t		tmds_rate;
	char			tmds_source[32];

	/* Protected by the lock of the channel */
	struct pcm_channel	*chan;
	struct snd_dbuf		*buf;
	struct bcm_dma40_chan	*dma;
	const struct hdmi_audio_rate *rate;
	const char		*refused;	/* Reason, already logged */
	const char		*down;		/* After a change of the mode */
	bool			running;
	bool			paused;		/* During such a change */
	bool			resume;		/* Start after it */
	bool			dead;		/* After the shutdown */

	uint32_t		n;
	uint32_t		cts;
	u_int			underruns;
	u_int			dma_errors;
};

static const struct hdmi_audio_rate {
	uint32_t	rate;
	uint32_t	smp;		/* 108 MHz / rate */
	uint32_t	n;		/* Has to be a multiple of 128 */
	uint8_t		fmt;
	uint8_t		status[5];	/* IEC 60958 channel status */
} hdmi_audio_rates[] = {
	{ 32000, MAI_SMP(3375, 1), 4096, 7, { 0x04, 0, 0, 0x03, 0xcb } },
	{ 44100, MAI_SMP(120000, 49), 6272, 8, { 0x04, 0, 0, 0x00, 0xfb } },
	{ 48000, MAI_SMP(2250, 1), 6144, 9, { 0x04, 0, 0, 0x02, 0xdb } },
};

static const uint32_t hdmi_audio_infoframe[PACKET_WORDS] = {
	0x000a0184,	/* Type, version and length */
	0x00000170,	/* Checksum, two channels, the rest as in the stream */
};

static int hdmi_audio_enable = 0;
SYSCTL_NODE(_hw, OID_AUTO, bcm2712_hdmi_audio, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "HDMI audio of the BCM2712");
SYSCTL_INT(_hw_bcm2712_hdmi_audio, OID_AUTO, enable, CTLFLAG_RDTUN,
    &hdmi_audio_enable, 0, "Use the HDMI ports for audio");

#define	RD4(sc, block, reg)						\
	bus_read_4((sc)->res[block], (reg))
#define	WR4(sc, block, reg, val)					\
	bus_write_4((sc)->res[block], (reg), (val))

/*
 * Convert to the subframes of IEC 60958: a mark for the first frame of a block
 * in the bits 3:0, the sample in 27:4, the channel status in 30 and the parity
 * of 30:4 in 31.
 */
static void
hdmi_audio_convert(const int32_t *src, uint32_t *dst, u_int frames,
    const uint8_t *status)
{
	uint32_t base, mark, val;
	u_int ch, f, i;

	for (i = 0; i < frames; i++) {
		f = i % BLOCK_FRAMES;
		mark = f == 0 ? BLOCK_MARK : 0;
		base = 0;
		if (f < 5 * 8 && (status[f / 8] & 1 << (f % 8)) != 0)
			base = 1U << 30;
		for (ch = 0; ch < 2; ch++) {
			val = base | ((uint32_t)*src++ >> 8) << 4;
			val |= (uint32_t)__builtin_parity(val) << 31;
			*dst++ = val | mark;
		}
	}
}

/* Cycles of the TMDS clock in n / (128 * rate) seconds */
static uint32_t
hdmi_audio_cts(uint32_t tmds_rate, uint32_t n, uint32_t rate)
{
	return (((uint64_t)tmds_rate * n + 64 * rate) / (128 * (uint64_t)rate));
}

/* Rate of the TMDS characters from the PLL, or 0 if the set-up is unknown */
static uint32_t
hdmi_audio_pll_rate(uint32_t refclk, uint32_t kdiv, uint32_t cfg, uint32_t div,
    uint32_t offset)
{
	uint64_t vco;
	uint32_t vcodiv;

	vcodiv = div & PLL_VCODIV_MASK;
	if (refclk != PLL_REFCLK_54MHZ || kdiv != PLL_POST_KDIV_1 ||
	    (cfg & PLL_CFG_PDIV_MASK) != 0 || (div & PLL_VCODIV_EN) == 0 ||
	    vcodiv == 0)
		return (0);
	/* The offset is in units of 2^-21 of the reference. */
	vco = (uint64_t)(offset & RM_OFFSET_MASK) * HDMI_OSC >> 21;
	if (vco < HDMI_VCO_MIN || vco > HDMI_VCO_MAX)
		return (0);
	return ((vco + 5 * vcodiv) / (10 * vcodiv));
}

/* Does the rate give a common refresh rate with the timings? */
static bool
hdmi_audio_rate_plausible(uint32_t rate, uint32_t horza, uint32_t horzb,
    uint32_t verta, uint32_t vertb)
{
	/* Those divided by 1.001 are well within the tolerance of 1 %. */
	static const uint8_t refresh[] = { 24, 25, 30, 50, 60, 75, 100, 120 };
	uint64_t expected, frame, high;
	u_int i;

	frame = (horza & 0x3fff) + (horza >> 16 & 0x1fff) +
	    (horzb & 0x7ff) + (horzb >> 16 & 0x7ff);
	frame *= (verta & 0x1fff) + (verta >> 16 & 0x7f) +
	    (verta >> 24 & 0x1f) + (vertb & 0x1ff);
	if (rate < HDMI_TMDS_MIN || rate > HDMI_TMDS_MAX)
		return (false);
	for (i = 0; i < nitems(refresh); i++) {
		expected = frame * refresh[i];
		/*
		 * The front porch reads as 0 on the D0 stepping, which makes
		 * the frame up to 2 % too short.
		 */
		high = expected / ((verta >> 16 & 0x7f) == 0 ? 40 : 100);
		if (rate >= expected - expected / 100 &&
		    rate <= expected + high)
			return (true);
	}
	return (false);
}

static int
hdmi_audio_fw_clock(uint32_t tag, uint32_t id, uint32_t *val)
{
	union msg_clock_state_body msg;
	device_t firmware;
	int error;

	firmware = devclass_get_device(devclass_find("bcm2835_firmware"), 0);
	if (firmware == NULL)
		return (ENXIO);
	/* The messages for the state and for the rates look the same. */
	memset(&msg, 0, sizeof(msg));
	msg.req.clock_id = id;
	error = bcm2835_firmware_property_quiet(firmware, tag, &msg,
	    sizeof(msg));
	if (error == 0)
		*val = msg.resp.state;
	return (error);
}

/*
 * The following three have to succeed in this order.  They return what is
 * wrong.  Only the first one sleeps.
 */
static const char *
hdmi_audio_check_clock(void)
{
	uint32_t val;

	/* Old firmware may not know the state. */
	if (hdmi_audio_fw_clock(BCM2835_FIRMWARE_TAG_GET_CLOCK_STATE,
	    BCM2835_FIRMWARE_CLOCK_ID_M2MC, &val) == 0 &&
	    (val & (BCM2835_FIRMWARE_CLOCK_STATE_ON |
	    BCM2835_FIRMWARE_CLOCK_STATE_NO_CLOCK)) !=
	    BCM2835_FIRMWARE_CLOCK_STATE_ON)
		return ("the HDMI clock is off");
	if (hdmi_audio_fw_clock(BCM2835_FIRMWARE_TAG_GET_CLOCK_RATE,
	    BCM2835_FIRMWARE_CLOCK_ID_M2MC, &val) != 0)
		return ("the rate of the HDMI clock is unknown");
	/*
	 * The rate is 0 on a Raspberry Pi 5 although the firmware shows a
	 * picture, probably because nobody but the firmware asked for one.
	 */
	if (val == 0 &&
	    hdmi_audio_fw_clock(BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED,
	    BCM2835_FIRMWARE_CLOCK_ID_M2MC, &val) != 0)
		return ("the HDMI clock cannot be measured");
	if (val == 0)
		return ("the HDMI clock does not run");
	return (NULL);
}

static uint32_t
hdmi_audio_dvp_read(struct hdmi_audio_softc *sc, bus_size_t reg)
{
	return (bus_space_read_4(sc->dvp_bst, sc->dvp_bsh, reg));
}

static const char *
hdmi_audio_check_dvp(struct hdmi_audio_softc *sc)
{
	if ((hdmi_audio_dvp_read(sc, DVP_SW_INIT) &
	    DVP_SW_INIT_PORT(sc->port)) != 0)
		return ("the port is in reset");
	if ((hdmi_audio_dvp_read(sc, DVP_MISC_CONFIG) &
	    DVP_MISC_NO_CLK(sc->port)) != 0)
		return ("the audio clock is off");
	return (NULL);
}

static const char *
hdmi_audio_check_link(struct hdmi_audio_softc *sc)
{
	if ((RD4(sc, RES_HD, HD_VID_CTL(sc->port)) & VID_CTL_ENABLE) == 0)
		return ("there is no picture");
	if ((RD4(sc, RES_HDMI, HDMI_SCHEDULER_CONTROL) & SCHEDULER_HDMI) !=
	    SCHEDULER_HDMI)
		return ("the link is not in HDMI mode");
	if ((RD4(sc, RES_HDMI, HDMI_RAM_PACKET_CONFIG) &
	    RAM_PACKET_ENABLE) == 0)
		return ("the link sends no packets");
	return (NULL);
}

static void
hdmi_audio_set_rate(struct hdmi_audio_softc *sc, uint32_t rate,
    const char *source)
{
	sc->tmds_rate = rate;
	strlcpy(sc->tmds_source, source, sizeof(sc->tmds_source));
}

static bool
hdmi_audio_find_tmds_rate(struct hdmi_audio_softc *sc)
{
	static const struct {
		const char	*name;
		uint32_t	tag;
		uint32_t	id;
	} clocks[] = {
		{ "firmware clock pixel_bvb",
		    BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED,
		    BCM2835_FIRMWARE_CLOCK_ID_PIXEL_BVB },
		{ "firmware clock pixel",
		    BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED,
		    BCM2835_FIRMWARE_CLOCK_ID_PIXEL },
		{ "firmware clock pixel",
		    BCM2835_FIRMWARE_TAG_GET_CLOCK_RATE,
		    BCM2835_FIRMWARE_CLOCK_ID_PIXEL },
	};
	char name[48];
	uint32_t horza, horzb, rate, verta, vertb;
	int i, val;

	horza = RD4(sc, RES_HDMI, HDMI_HORZA);
	horzb = RD4(sc, RES_HDMI, HDMI_HORZB);
	verta = RD4(sc, RES_HDMI, HDMI_VERTA0);
	vertb = RD4(sc, RES_HDMI, HDMI_VERTB0);
	snprintf(name, sizeof(name), "hw.bcm2712_hdmi_audio.%d.tmds_rate",
	    device_get_unit(sc->dev));
	if (TUNABLE_INT_FETCH(name, &val) && val != 0) {
		if (val < HDMI_TMDS_MIN || val > HDMI_TMDS_MAX)
			device_printf(sc->dev, "%s is out of range\n", name);
		else if (!sc->ready || hdmi_audio_rate_plausible(val, horza,
		    horzb, verta, vertb)) {
			/* It is for the first mode, maybe not for others. */
			hdmi_audio_set_rate(sc, val, "tunable");
			return (true);
		}
	}

	rate = hdmi_audio_pll_rate(RD4(sc, RES_PHY, PHY_PLL_REFCLK),
	    RD4(sc, RES_PHY, PHY_PLL_POST_KDIV), RD4(sc, RES_PHY, PHY_PLL_CFG),
	    RD4(sc, RES_PHY, PHY_PLL_VCOCLK_DIV), RD4(sc, RES_RM, RM_OFFSET));
	if (hdmi_audio_rate_plausible(rate, horza, horzb, verta, vertb)) {
		hdmi_audio_set_rate(sc, rate, "PLL");
		return (true);
	}
	if (rate != 0) {
		/*
		 * It may be deep colour.  The clocks of the firmware are for
		 * the pixels and would give a wrong CTS then.
		 */
		device_printf(sc->dev, "the PLL rate of %u Hz does not fit the "
		    "video mode, set %s to use it\n", rate, name);
		return (false);
	}
	for (i = 0; i < nitems(clocks); i++) {
		if (hdmi_audio_fw_clock(clocks[i].tag, clocks[i].id,
		    &rate) == 0 && hdmi_audio_rate_plausible(rate, horza,
		    horzb, verta, vertb)) {
			hdmi_audio_set_rate(sc, rate, clocks[i].name);
			return (true);
		}
	}
	return (false);
}

static bool
hdmi_audio_wait_packet(struct hdmi_audio_softc *sc, bool active)
{
	int i;

	for (i = 0; i <= HDMI_PACKET_TIMEOUT_MS; i++) {
		if (((RD4(sc, RES_HDMI, HDMI_RAM_PACKET_STATUS) &
		    1 << PACKET_AUDIO_SLOT) != 0) == active)
			return (true);
		pause_sbt("hdmiau", SBT_1MS, 0, 0);
	}
	return (false);
}

/* The other slots belong to the firmware. */
static void
hdmi_audio_enable_packet(struct hdmi_audio_softc *sc, bool enable)
{
	uint32_t val;

	val = RD4(sc, RES_HDMI, HDMI_RAM_PACKET_CONFIG);
	if (enable)
		val |= 1 << PACKET_AUDIO_SLOT;
	else
		val &= ~(1 << PACKET_AUDIO_SLOT);
	WR4(sc, RES_HDMI, HDMI_RAM_PACKET_CONFIG, val);
}

static bool
hdmi_audio_send_infoframe(struct hdmi_audio_softc *sc)
{
	int i;

	hdmi_audio_enable_packet(sc, false);
	if (!hdmi_audio_wait_packet(sc, false))
		return (false);
	for (i = 0; i < PACKET_WORDS; i++)
		WR4(sc, RES_PACKET, PACKET_AUDIO(i), hdmi_audio_infoframe[i]);
	hdmi_audio_enable_packet(sc, true);
	return (hdmi_audio_wait_packet(sc, true));
}

static void
hdmi_audio_dma_intr(void *arg, bool error)
{
	struct hdmi_audio_softc *sc;

	sc = arg;
	if (error)
		sc->dma_errors++;	/* The channel will time out. */
	else
		chn_intr(sc->chan);
}

static void
hdmi_audio_fill(struct hdmi_audio_softc *sc)
{
	/*
	 * The position of the new samples isn't known.  Writing the same words
	 * again does no harm.
	 */
	hdmi_audio_convert((const int32_t *)sc->buf->buf,
	    bcm_dma40_ring(sc->dma), RING_FRAMES, sc->rate->status);
	bcm_dma40_sync(sc->dma);
}

static int
hdmi_audio_start(struct hdmi_audio_softc *sc)
{
	const struct hdmi_audio_rate *rate;
	const char *reason;
	int port;

	CHN_LOCKASSERT(sc->chan);
	if (sc->dead)
		return (ENXIO);
	if (sc->paused) {
		/* The channel waits much longer for an interrupt. */
		sc->resume = true;
		return (0);
	}
	/* The state of the main clock can't be read here. */
	reason = sc->down;
	if (reason == NULL)
		reason = hdmi_audio_check_dvp(sc);
	if (reason == NULL)
		reason = hdmi_audio_check_link(sc);
	if (reason != NULL) {
		if (reason != sc->refused)
			device_printf(sc->dev, "cannot play: %s\n", reason);
		sc->refused = reason;
		return (EIO);
	}
	sc->refused = NULL;
	if ((RD4(sc, RES_HDMI, HDMI_RAM_PACKET_CONFIG) &
	    1 << PACKET_AUDIO_SLOT) == 0)
		hdmi_audio_enable_packet(sc, true);

	port = sc->port;
	rate = sc->rate;
	sc->n = rate->n;
	sc->cts = hdmi_audio_cts(sc->tmds_rate, rate->n, rate->rate);
	hdmi_audio_fill(sc);

	WR4(sc, RES_HD, HD_MAI_CTL(port), MAI_CTL_RESET | MAI_CTL_FLUSH |
	    MAI_CTL_DLATE | MAI_CTL_ERRORE | MAI_CTL_ERRORF);
	WR4(sc, RES_HD, HD_MAI_SMP(port), rate->smp);
	WR4(sc, RES_HD, HD_MAI_FMT(port),
	    MAI_FMT_PCM | rate->fmt << MAI_FMT_RATE_SHIFT);
	WR4(sc, RES_HD, HD_MAI_THR(port), sc->mai_thr);
	WR4(sc, RES_HDMI, HDMI_MAI_CONFIG, MAI_CONFIG_STEREO);
	WR4(sc, RES_HDMI, HDMI_MAI_CHANNEL_MAP, CHANNEL_MAP_STEREO);
	WR4(sc, RES_HDMI, HDMI_AUDIO_PACKET, AUDIO_PACKET_STEREO);
	WR4(sc, RES_HDMI, HDMI_CRP_CFG, CRP_CFG_EXTERNAL_CTS | sc->n);
	WR4(sc, RES_HDMI, HDMI_CTS_0, sc->cts);
	WR4(sc, RES_HDMI, HDMI_CTS_1, sc->cts);

	bcm_dma40_start(sc->dma);
	WR4(sc, RES_HD, HD_MAI_CTL(port), MAI_CTL_CHNUM(2) | MAI_CTL_WHOLSMP |
	    MAI_CTL_CHALIGN | MAI_CTL_ENABLE);
	sc->running = true;
	return (0);
}

static void
hdmi_audio_stop(struct hdmi_audio_softc *sc)
{
	int port;

	CHN_LOCKASSERT(sc->chan);
	sc->resume = false;
	if (!sc->running)
		return;
	sc->running = false;
	/* The other way round a transfer could wait forever for its request. */
	bcm_dma40_stop(sc->dma);
	if (hdmi_audio_check_dvp(sc) != NULL)
		return;
	port = sc->port;
	WR4(sc, RES_HD, HD_MAI_CTL(port),
	    MAI_CTL_DLATE | MAI_CTL_ERRORE | MAI_CTL_ERRORF);
	WR4(sc, RES_HD, HD_MAI_CTL(port), MAI_CTL_RESET);
	WR4(sc, RES_HD, HD_MAI_CTL(port), MAI_CTL_ERRORF);
	WR4(sc, RES_HD, HD_MAI_CTL(port), MAI_CTL_FLUSH);
}

static void
hdmi_audio_refill(struct hdmi_audio_softc *sc)
{
	const char *reason;
	uint32_t val;

	CHN_LOCKASSERT(sc->chan);
	if (!sc->running)
		return;
	hdmi_audio_fill(sc);

	reason = hdmi_audio_check_dvp(sc);
	if (reason != NULL) {
		/* The channel will time out. */
		device_printf(sc->dev, "playback stopped: %s\n", reason);
		hdmi_audio_stop(sc);
		return;
	}
	val = RD4(sc, RES_HD, HD_MAI_CTL(sc->port)) &
	    (MAI_CTL_DLATE | MAI_CTL_ERRORE | MAI_CTL_ERRORF);
	if (val == 0)
		return;
	if ((val & MAI_CTL_ERRORE) != 0)
		sc->underruns++;
	WR4(sc, RES_HD, HD_MAI_CTL(sc->port), MAI_CTL_CHNUM(2) |
	    MAI_CTL_WHOLSMP | MAI_CTL_CHALIGN | MAI_CTL_ENABLE | val);
}

static void *
hdmi_audio_chan_init(kobj_t obj, void *devinfo, struct snd_dbuf *b,
    struct pcm_channel *c, int dir)
{
	struct hdmi_audio_softc *sc;
	device_t dma;
	void *buf;
	int error;

	sc = devinfo;
	dma = OF_device_from_xref(sc->dma_xref);
	if (dma == NULL) {
		device_printf(sc->dev, "no DMA controller\n");
		return (NULL);
	}
	sc->chan = c;
	sc->buf = b;
	sc->paused = sc->changing;
	sc->rate = &hdmi_audio_rates[nitems(hdmi_audio_rates) - 1];
	error = bcm_dma40_alloc_cyclic(dma, sc->dma_spec,
	    rman_get_start(sc->res[RES_HD]) + HD_MAI_DATA(sc->port),
	    PERIOD_SIZE, NPERIODS, hdmi_audio_dma_intr, sc, &sc->dma);
	if (error != 0) {
		device_printf(sc->dev, "cannot get a DMA channel: %d\n", error);
		sc->chan = NULL;
		return (NULL);
	}
	buf = malloc(RING_SIZE, M_DEVBUF, M_WAITOK | M_ZERO);
	if (sndbuf_setup(b, buf, RING_SIZE) != 0) {
		free(buf, M_DEVBUF);
		bcm_dma40_free(sc->dma);
		sc->chan = NULL;
		return (NULL);
	}
	return (sc);
}

static int
hdmi_audio_chan_free(kobj_t obj, void *data)
{
	struct hdmi_audio_softc *sc;

	/* The channel is stopped, but its interrupt may still be running. */
	sc = data;
	bcm_dma40_free(sc->dma);
	sc->chan = NULL;
	free(sc->buf->buf, M_DEVBUF);
	return (0);
}

static int
hdmi_audio_chan_setformat(kobj_t obj, void *data, uint32_t format)
{
	return (format == SND_FORMAT(AFMT_S32_LE, 2, 0) ? 0 : EINVAL);
}

static uint32_t
hdmi_audio_chan_setspeed(kobj_t obj, void *data, uint32_t speed)
{
	struct hdmi_audio_softc *sc;
	int i;

	sc = data;
	for (i = 0; i < nitems(hdmi_audio_rates) - 1; i++) {
		if (speed <= hdmi_audio_rates[i].rate)
			break;
	}
	sc->rate = &hdmi_audio_rates[i];
	return (sc->rate->rate);
}

static uint32_t
hdmi_audio_chan_setblocksize(kobj_t obj, void *data, uint32_t blocksize)
{
	struct hdmi_audio_softc *sc;

	sc = data;
	if (sndbuf_resize(sc->buf, NPERIODS, PERIOD_SIZE) != 0)
		return (0);
	return (PERIOD_SIZE);
}

static int
hdmi_audio_chan_trigger(kobj_t obj, void *data, int go)
{
	struct hdmi_audio_softc *sc;

	sc = data;
	switch (go) {
	case PCMTRIG_START:
		return (hdmi_audio_start(sc));
	case PCMTRIG_EMLDMAWR:
		hdmi_audio_refill(sc);
		break;
	case PCMTRIG_STOP:
	case PCMTRIG_ABORT:
		hdmi_audio_stop(sc);
		break;
	}
	return (0);
}

static uint32_t
hdmi_audio_chan_getptr(kobj_t obj, void *data)
{
	struct hdmi_audio_softc *sc;

	sc = data;
	return (rounddown(bcm_dma40_position(sc->dma), FRAME_SIZE));
}

static struct pcmchan_caps *
hdmi_audio_chan_getcaps(kobj_t obj, void *data)
{
	static uint32_t formats[] = {
		SND_FORMAT(AFMT_S32_LE, 2, 0),
		0
	};
	static struct pcmchan_caps caps = { 32000, 48000, formats, 0 };

	return (&caps);
}

static kobj_method_t hdmi_audio_chan_methods[] = {
	KOBJMETHOD(channel_init,	hdmi_audio_chan_init),
	KOBJMETHOD(channel_free,	hdmi_audio_chan_free),
	KOBJMETHOD(channel_setformat,	hdmi_audio_chan_setformat),
	KOBJMETHOD(channel_setspeed,	hdmi_audio_chan_setspeed),
	KOBJMETHOD(channel_setblocksize, hdmi_audio_chan_setblocksize),
	KOBJMETHOD(channel_trigger,	hdmi_audio_chan_trigger),
	KOBJMETHOD(channel_getptr,	hdmi_audio_chan_getptr),
	KOBJMETHOD(channel_getcaps,	hdmi_audio_chan_getcaps),
	KOBJMETHOD_END
};
CHANNEL_DECLARE(hdmi_audio_chan);

/* There is only the volume that sound(4) does in software. */
static int
hdmi_audio_mixer_init(struct snd_mixer *m)
{
	mix_setparentchild(m, SOUND_MIXER_VOLUME, SOUND_MASK_PCM);
	mix_setrealdev(m, SOUND_MIXER_VOLUME, SOUND_MIXER_NONE);
	mix_setdevs(m, SOUND_MASK_VOLUME | SOUND_MASK_PCM);
	return (0);
}

static int
hdmi_audio_mixer_set(struct snd_mixer *m, unsigned dev, unsigned left,
    unsigned right)
{
	return (0);
}

static uint32_t
hdmi_audio_mixer_setrecsrc(struct snd_mixer *m, uint32_t src)
{
	return (0);
}

static kobj_method_t hdmi_audio_mixer_methods[] = {
	KOBJMETHOD(mixer_init,		hdmi_audio_mixer_init),
	KOBJMETHOD(mixer_set,		hdmi_audio_mixer_set),
	KOBJMETHOD(mixer_setrecsrc,	hdmi_audio_mixer_setrecsrc),
	KOBJMETHOD_END
};
MIXER_DECLARE(hdmi_audio_mixer);

static int
hdmi_audio_pcm_probe(device_t dev)
{
	struct hdmi_audio_softc *sc;

	sc = device_get_softc(device_get_parent(dev));
	device_set_descf(dev, "Raspberry Pi 5 HDMI%d audio", sc->port);
	return (BUS_PROBE_DEFAULT);
}

static int
hdmi_audio_pcm_attach(device_t dev)
{
	struct hdmi_audio_softc *sc;
	char status[SND_STATUSLEN];

	sc = device_get_softc(device_get_parent(dev));
	pcm_init(dev, sc);
	pcm_setflags(dev, pcm_getflags(dev) | SD_F_MPSAFE | SD_F_SOFTPCMVOL);
	snprintf(status, sizeof(status), "on %s", device_get_nameunit(sc->dev));
	if (mixer_init(dev, &hdmi_audio_mixer_class, sc) != 0 ||
	    pcm_addchan(dev, PCMDIR_PLAY, &hdmi_audio_chan_class, sc) != 0 ||
	    pcm_register(dev, status) != 0) {
		pcm_unregister(dev);
		return (ENXIO);
	}
	return (0);
}

static int
hdmi_audio_pcm_detach(device_t dev)
{
	return (pcm_unregister(dev));
}

/* The state of a port for bug reports */
static int
hdmi_audio_regs_sysctl(SYSCTL_HANDLER_ARGS)
{
	static const struct {
		const char	*name;
		int		block;
		bus_size_t	reg[2];		/* Of both ports */
		uint32_t	undefined;	/* Bits */
	} regs[] = {
#define	REG_HD(name)	#name, RES_HD, { HD_##name(0), HD_##name(1) }
#define	REG(block, pfx, name) \
	#name, RES_##block, { pfx##name, pfx##name }
		{ REG_HD(VID_CTL) },
		{ REG_HD(MAI_CTL), MAI_CTL_RESET },
		{ REG_HD(MAI_THR) },
		{ REG_HD(MAI_FMT) },
		{ REG_HD(MAI_SMP) },
		{ REG(HDMI, HDMI_, SCHEDULER_CONTROL) },
		{ REG(HDMI, HDMI_, RAM_PACKET_CONFIG) },
		{ REG(HDMI, HDMI_, RAM_PACKET_STATUS) },
		{ REG(HDMI, HDMI_, HOTPLUG) },
		{ REG(HDMI, HDMI_, DEEP_COLOR) },
		{ REG(HDMI, HDMI_, HORZA) },
		{ REG(HDMI, HDMI_, HORZB) },
		{ REG(HDMI, HDMI_, VERTA0) },
		{ REG(HDMI, HDMI_, VERTB0) },
		{ REG(HDMI, HDMI_, MAI_CHANNEL_MAP) },
		{ REG(HDMI, HDMI_, MAI_CONFIG) },
		{ REG(HDMI, HDMI_, AUDIO_PACKET) },
		{ REG(HDMI, HDMI_, CRP_CFG) },
		{ REG(HDMI, HDMI_, CTS_0) },
		{ REG(HDMI, HDMI_, CTS_1) },
		{ REG(PHY, PHY_, PLL_REFCLK) },
		{ REG(PHY, PHY_, PLL_POST_KDIV) },
		{ REG(PHY, PHY_, PLL_VCOCLK_DIV) },
		{ REG(PHY, PHY_, PLL_CFG) },
		{ REG(RM, , RM_OFFSET) },
#undef REG
#undef REG_HD
	};
	static const struct {
		const char	*name;
		uint32_t	tag;
		uint32_t	id;
	} clocks[] = {
		{ "clock hdmi state", BCM2835_FIRMWARE_TAG_GET_CLOCK_STATE,
		    BCM2835_FIRMWARE_CLOCK_ID_M2MC },
		{ "clock hdmi rate", BCM2835_FIRMWARE_TAG_GET_CLOCK_RATE,
		    BCM2835_FIRMWARE_CLOCK_ID_M2MC },
		{ "clock hdmi measured",
		    BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED,
		    BCM2835_FIRMWARE_CLOCK_ID_M2MC },
		{ "clock pixel measured",
		    BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED,
		    BCM2835_FIRMWARE_CLOCK_ID_PIXEL },
		{ "clock pixel_bvb measured",
		    BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED,
		    BCM2835_FIRMWARE_CLOCK_ID_PIXEL_BVB },
	};
	struct hdmi_audio_softc *sc;
	struct sbuf *sb;
	const char *reason;
	uint32_t val;
	int error, i;

	sc = arg1;
	error = sysctl_wire_old_buffer(req, 0);
	if (error != 0)
		return (error);
	sb = sbuf_new_for_sysctl(NULL, NULL, 2048, req);
	if (sb == NULL)
		return (ENOMEM);
	sbuf_putc(sb, '\n');
	for (i = 0; i < nitems(clocks); i++) {
		error = hdmi_audio_fw_clock(clocks[i].tag, clocks[i].id, &val);
		if (error != 0)
			sbuf_printf(sb, "%s: error %d\n", clocks[i].name,
			    error);
		else
			sbuf_printf(sb, "%s: %u\n", clocks[i].name, val);
	}
	sbuf_printf(sb, "DVP_SW_INIT: 0x%08x\n",
	    hdmi_audio_dvp_read(sc, DVP_SW_INIT));
	sbuf_printf(sb, "DVP_MISC_CONFIG: 0x%08x\n",
	    hdmi_audio_dvp_read(sc, DVP_MISC_CONFIG));
	sx_slock(&sc->sx);
	reason = sc->changing ? "the mode is being changed" :
	    hdmi_audio_check_clock();
	if (reason == NULL)
		reason = hdmi_audio_check_dvp(sc);
	if (reason != NULL)
		sbuf_printf(sb, "The other registers cannot be read, %s.\n",
		    reason);
	for (i = 0; reason == NULL && i < nitems(regs); i++)
		sbuf_printf(sb, "%s: 0x%08x\n", regs[i].name,
		    RD4(sc, regs[i].block, regs[i].reg[sc->port]) &
		    ~regs[i].undefined);
	sx_sunlock(&sc->sx);
	error = sbuf_finish(sb);
	sbuf_delete(sb);
	return (error);
}

static void
hdmi_audio_add_sysctls(struct hdmi_audio_softc *sc)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *tree;

	/* Not that of the device, it is still in use during the detach. */
	ctx = &sc->sysctl_ctx;
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));
	/* It reads more than the attach, so only if somebody asks for it. */
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "regs",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE | CTLFLAG_SKIP, sc, 0,
	    hdmi_audio_regs_sysctl, "A", "Clocks and registers of the port");
	SYSCTL_ADD_U32(ctx, tree, OID_AUTO, "tmds_rate", CTLFLAG_RD,
	    &sc->tmds_rate, 0, "Clock rate of the link (Hz)");
	SYSCTL_ADD_STRING(ctx, tree, OID_AUTO, "tmds_source", CTLFLAG_RD,
	    sc->tmds_source, 0, "Where the clock rate is from");
	SYSCTL_ADD_U32(ctx, tree, OID_AUTO, "n", CTLFLAG_RD, &sc->n, 0,
	    "N of the last playback");
	SYSCTL_ADD_U32(ctx, tree, OID_AUTO, "cts", CTLFLAG_RD, &sc->cts, 0,
	    "CTS of the last playback");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "underruns", CTLFLAG_RD,
	    &sc->underruns, 0, "Periods in which the FIFO ran empty");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "dma_errors", CTLFLAG_RD,
	    &sc->dma_errors, 0, "DMA errors");
}

static const char *
hdmi_audio_setup(struct hdmi_audio_softc *sc)
{
	const char *reason;

	reason = hdmi_audio_check_clock();
	if (reason == NULL)
		reason = hdmi_audio_check_dvp(sc);
	if (reason == NULL)
		reason = hdmi_audio_check_link(sc);
	if (reason != NULL)
		return (reason);
	if (!hdmi_audio_find_tmds_rate(sc))
		return ("the clock rate of the link is unknown");
	if (!hdmi_audio_send_infoframe(sc))
		return ("the infoframe cannot be sent");
	return (NULL);
}

/*
 * rpi_kms(4) changes the mode.  The playback stops for that time, and then
 * needs the new clock rate.
 */
static void
hdmi_audio_mode(void *arg, int port, bool begin)
{
	struct hdmi_audio_softc *sc;
	const char *reason;
	bool resume;

	sc = arg;
	if (port != sc->port)
		return;
	sx_xlock(&sc->sx);
	if (begin) {
		if (sc->chan != NULL) {
			CHN_LOCK(sc->chan);
			resume = sc->running || sc->resume;
			hdmi_audio_stop(sc);
			sc->resume = resume;
			sc->paused = true;
			CHN_UNLOCK(sc->chan);
		}
		sc->changing = true;
	} else {
		sc->changing = false;
		reason = sc->ready ? hdmi_audio_setup(sc) : NULL;
		if (sc->chan != NULL) {
			CHN_LOCK(sc->chan);
			sc->down = reason;
			sc->paused = false;
			/* If it is down, the mode may change once more. */
			if (sc->resume && reason == NULL) {
				sc->resume = false;
				(void)hdmi_audio_start(sc);
			}
			CHN_UNLOCK(sc->chan);
		}
	}
	sx_xunlock(&sc->sx);
}

/* The firmware can be used without polling once the interrupts are enabled. */
static void
hdmi_audio_init(void *arg)
{
	struct hdmi_audio_softc *sc;
	const char *reason;

	sc = arg;
	sx_xlock(&sc->sx);
	reason = sc->changing ? "the mode is being changed" :
	    hdmi_audio_setup(sc);
	sc->ready = reason == NULL;
	sx_xunlock(&sc->sx);
	hdmi_audio_add_sysctls(sc);
	if (reason != NULL)
		device_printf(sc->dev, "HDMI%d has no audio, %s (details: "
		    "sysctl dev.%s.%d.regs)\n", sc->port, reason,
		    device_get_name(sc->dev), device_get_unit(sc->dev));
	else {
		bus_topo_lock();
		device_add_child(sc->dev, "pcm", DEVICE_UNIT_ANY);
		bus_attach_children(sc->dev);
		bus_topo_unlock();
	}
	config_intrhook_disestablish(&sc->hook);
}

static const struct ofw_compat_data hdmi_audio_compat_data[] = {
	{ "brcm,bcm2712-hdmi0",	1 },
	{ "brcm,bcm2712-hdmi1",	2 },
	{ NULL,			0 }
};

/* The nodes are disabled unless Linux shall use them, which doesn't matter. */
static int
hdmi_audio_probe(device_t dev)
{
	if (hdmi_audio_enable == 0)
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, hdmi_audio_compat_data)->ocd_data ==
	    0)
		return (ENXIO);
	if (!ofw_bus_node_is_compatible(OF_finddevice("/"), "brcm,bcm2712") ||
	    !OF_hasprop(ofw_bus_get_node(dev), "dmas"))
		return (ENXIO);

	device_set_desc(dev, "BCM2712 HDMI audio");
	return (BUS_PROBE_DEFAULT);
}

static int
hdmi_audio_parse_dma(struct hdmi_audio_softc *sc, phandle_t node)
{
	pcell_t dmas[2];

	if (OF_getencprop(node, "dmas", dmas, sizeof(dmas)) != sizeof(dmas))
		return (EINVAL);
	sc->dma_xref = dmas[0];
	sc->dma_spec = dmas[1];
	/* The request line tells the stepping of the SoC. */
	switch (sc->dma_spec & 0x1f) {
	case 10:
	case 17:
		sc->mai_thr = MAI_THR_C1;
		return (0);
	case 12:
	case 13:
		sc->mai_thr = MAI_THR_D0;
		return (0);
	}
	return (EINVAL);
}

static int
hdmi_audio_map_dvp(struct hdmi_audio_softc *sc, phandle_t node)
{
	pcell_t resets[2];
	phandle_t dvp;

	if (OF_getencprop(node, "resets", resets, sizeof(resets)) !=
	    sizeof(resets) || resets[1] != 1 + sc->port)
		return (EINVAL);
	dvp = OF_node_from_xref(resets[0]);
	if (!ofw_bus_node_is_compatible(dvp, "brcm,brcm2711-dvp"))
		return (EINVAL);
	return (OF_decode_addr(dvp, 0, &sc->dvp_bst, &sc->dvp_bsh,
	    &sc->dvp_size));
}

static void
hdmi_audio_release(struct hdmi_audio_softc *sc)
{
	int i;

	if (sc->dvp_size != 0)
		bus_space_unmap(sc->dvp_bst, sc->dvp_bsh, sc->dvp_size);
	for (i = 0; i < RES_COUNT; i++) {
		if (sc->res[i] != NULL)
			bus_release_resource(sc->dev, SYS_RES_MEMORY,
			    sc->rid[i], sc->res[i]);
	}
}

static int
hdmi_audio_attach(device_t dev)
{
	struct hdmi_audio_softc *sc;
	phandle_t node;
	int i;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->port = ofw_bus_search_compatible(dev,
	    hdmi_audio_compat_data)->ocd_data - 1;
	strlcpy(sc->tmds_source, "none", sizeof(sc->tmds_source));
	sx_init(&sc->sx, "HDMI audio");
	node = ofw_bus_get_node(dev);

	if (hdmi_audio_parse_dma(sc, node) != 0) {
		device_printf(dev, "unknown DMA request\n");
		goto fail;
	}
	for (i = 0; i < RES_COUNT; i++) {
		if (ofw_bus_find_string_index(node, "reg-names",
		    hdmi_audio_res[i].name, &sc->rid[i]) == 0)
			sc->res[i] = bus_alloc_resource_any(dev,
			    SYS_RES_MEMORY, &sc->rid[i],
			    hdmi_audio_res[i].flags);
		if (sc->res[i] == NULL) {
			device_printf(dev, "cannot allocate %s registers\n",
			    hdmi_audio_res[i].name);
			goto fail;
		}
	}
	if (hdmi_audio_map_dvp(sc, node) != 0) {
		sc->dvp_size = 0;
		device_printf(dev, "cannot map clock registers\n");
		goto fail;
	}

	sysctl_ctx_init(&sc->sysctl_ctx);
	sc->hook.ich_func = hdmi_audio_init;
	sc->hook.ich_arg = sc;
	if (config_intrhook_establish(&sc->hook) != 0)
		goto fail;
	sc->mode_tag = EVENTHANDLER_REGISTER(bcm2712_hdmi_mode,
	    hdmi_audio_mode, sc, EVENTHANDLER_PRI_ANY);
	return (0);

fail:
	hdmi_audio_release(sc);
	sx_destroy(&sc->sx);
	return (ENXIO);
}

static int
hdmi_audio_detach(device_t dev)
{
	struct hdmi_audio_softc *sc;
	int error;

	sc = device_get_softc(dev);
	/* It may still have to add the child. */
	config_intrhook_drain(&sc->hook);
	/* The channel must not go away while the mode changes. */
	sx_xlock(&sc->sx);
	error = bus_generic_detach(dev);
	if (error == 0)
		sc->ready = false;
	sx_xunlock(&sc->sx);
	if (error != 0)
		return (error);
	EVENTHANDLER_DEREGISTER(bcm2712_hdmi_mode, sc->mode_tag);
	sysctl_ctx_free(&sc->sysctl_ctx);
	if (sc->tmds_rate != 0 && !sc->changing &&
	    hdmi_audio_check_clock() == NULL &&
	    hdmi_audio_check_dvp(sc) == NULL)
		hdmi_audio_enable_packet(sc, false);
	hdmi_audio_release(sc);
	sx_destroy(&sc->sx);
	return (0);
}

static int
hdmi_audio_shutdown(device_t dev)
{
	struct hdmi_audio_softc *sc;

	sc = device_get_softc(dev);
	if (sc->chan != NULL) {
		CHN_LOCK(sc->chan);
		hdmi_audio_stop(sc);
		sc->dead = true;
		CHN_UNLOCK(sc->chan);
	}
	return (0);
}

static device_method_t hdmi_audio_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		hdmi_audio_probe),
	DEVMETHOD(device_attach,	hdmi_audio_attach),
	DEVMETHOD(device_detach,	hdmi_audio_detach),
	DEVMETHOD(device_shutdown,	hdmi_audio_shutdown),

	DEVMETHOD_END
};

DEFINE_CLASS_0(bcm2712_hdmi_audio, hdmi_audio_driver, hdmi_audio_methods,
    sizeof(struct hdmi_audio_softc));
DRIVER_MODULE(bcm2712_hdmi_audio, simplebus, hdmi_audio_driver, 0, 0);
MODULE_DEPEND(bcm2712_hdmi_audio, bcm2712_dma40, 1, 1, 1);
MODULE_DEPEND(bcm2712_hdmi_audio, sound, 1, 1, 1);
MODULE_VERSION(bcm2712_hdmi_audio, 1);

static device_method_t hdmi_audio_pcm_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		hdmi_audio_pcm_probe),
	DEVMETHOD(device_attach,	hdmi_audio_pcm_attach),
	DEVMETHOD(device_detach,	hdmi_audio_pcm_detach),

	DEVMETHOD_END
};

static driver_t hdmi_audio_pcm_driver = {
	"pcm",
	hdmi_audio_pcm_methods,
	PCM_SOFTC_SIZE,
};
DRIVER_MODULE(bcm2712_hdmi_pcm, bcm2712_hdmi_audio, hdmi_audio_pcm_driver, 0,
    0);
MODULE_DEPEND(bcm2712_hdmi_pcm, sound, 1, 1, 1);
