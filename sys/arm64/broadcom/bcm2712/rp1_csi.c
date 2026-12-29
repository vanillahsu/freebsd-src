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
 * Camera receiver of the RP1 (Raspberry Pi 5): a D-PHY, a CSI-2 host and a DMA
 * engine that writes frames to memory as they come from the sensor.  The front
 * end of the image signal processor behind it is not used, hence there are only
 * raw Bayer frames.
 *
 * There is no public documentation.  What is known comes from the driver of
 * Linux.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/callout.h>
#include <sys/ctype.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/priority.h>
#include <sys/rman.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>
#include <sys/videoio.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/clk/clk.h>
#include <dev/iicbus/sensor/camsensor.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/ofw/ofw_graph.h>
#include <dev/ofw/openfirm.h>
#include <dev/video/video.h>

#include "camlens_if.h"
#include "camsensor_if.h"
#include "video_if.h"

/* DMA engine.  It has four channels, only the first one is used. */
#define	CSI2_STATUS		0x000
#define	 CSI2_STATUS_FS		(1 << 0)	/* Start of a frame */
#define	 CSI2_STATUS_FE_ACK	(1 << 8)	/* End, data is in memory */
#define	 CSI2_STATUS_CH0	0x00011111	/* All of this channel */
#define	CSI2_DISCARDS(x)	(0x008 + (x) * 4)
#define	 CSI2_DISCARDS_AMOUNT(x) ((x) & 0xffffff)
#define	 CSI2_DISCARDS_DT(x)	(((x) >> 24) & 0x3f)
#define	CSI2_IRQ_MASK		0x020		/* Of errors */
#define	CSI2_CTRL		0x024
#define	 CSI2_CTRL_EOP_IS_EOL	(1 << 0)
#define	CSI2_CH_CTRL		0x028
#define	 CSI2_CH_CTRL_DMA_EN	(1 << 0)
#define	 CSI2_CH_CTRL_FORCE	(1 << 3)
#define	 CSI2_CH_CTRL_DT_SHIFT	7
#define	 CSI2_CH_CTRL_IRQ_FS	(1 << 13)
#define	 CSI2_CH_CTRL_IRQ_FE_ACK (1 << 15)
#define	 CSI2_CH_CTRL_PACK_LINE	(1 << 29)
#define	CSI2_CH_ADDR0		0x02c
#define	CSI2_CH_STRIDE		0x030
#define	CSI2_CH_LENGTH		0x034
#define	CSI2_CH_DEBUG		0x038
#define	CSI2_CH_ADDR1		0x03c
#define	CSI2_CH_FRAME_SIZE	0x040
#define	CSI2_UNIT_SHIFT		4	/* Of addresses and lengths */

/* CSI-2 host and D-PHY. */
#define	DPHY_VERSION		0x000
#define	DPHY_N_LANES		0x004
#define	DPHY_RESETN		0x008
#define	DPHY_SHUTDOWNZ		0x040
#define	DPHY_RSTZ		0x044
#define	DPHY_STOPSTATE		0x04c
#define	DPHY_TST_CTRL0		0x050
#define	 DPHY_TST_CTRL0_CLR	(1 << 0)
#define	 DPHY_TST_CTRL0_CLK	(1 << 1)
#define	DPHY_TST_CTRL1		0x054
#define	 DPHY_TST_CTRL1_EN	(1 << 16)
#define	 DPHY_TST_HSFREQ	0x44

/* Selection of the user of the lanes, which are shared with the DSI. */
#define	MIPICFG_CFG		0x004
#define	 MIPICFG_CFG_SEL_CSI	(1 << 0)
#define	MIPICFG_INTE		0x02c
#define	MIPICFG_INTS		0x034
#define	 MIPICFG_INT_CSI_DMA	(1 << 0)
#define	 MIPICFG_INT_PISP_FE	(1 << 4)

enum {
	RP1_CSI_RES_CSI2,
	RP1_CSI_RES_DPHY,
	RP1_CSI_RES_MIPICFG,
	RP1_CSI_NRES		/* The front end follows, it is not mapped */
};

#define	RP1_CSI_CLOCK		25000000
#define	RP1_CSI_NLANES		2
#define	RP1_CSI_NBUFS		3
#define	RP1_CSI_NO_FRAME_SEC	1

/* Counters of data that did not reach the memory, in the order of registers. */
static const char * const rp1_csi_discards[] = {
	"overflow", "inactive", "unmatched", "len_limit"
};
#define	RP1_CSI_OVERFLOW	0

enum rp1_csi_buf_state {
	RP1_CSI_BUF_FREE,
	RP1_CSI_BUF_NEXT,	/* Programmed, but not used yet */
	RP1_CSI_BUF_CURRENT,	/* A frame is being written */
	RP1_CSI_BUF_DONE	/* Belongs to the task */
};

struct rp1_csi_buf {
	STAILQ_ENTRY(rp1_csi_buf) link;
	enum rp1_csi_buf_state	state;
	void			*data;
	bus_dmamap_t		map;
	bus_addr_t		addr;
	uint32_t		sequence;
	bool			damaged;	/* Some data was lost */
};

struct rp1_csi_softc {
	device_t		dev;
	struct resource		*res[RP1_CSI_NRES];
	struct resource		*irq_res;
	void			*irq_cookie;
	clk_t			clk;
	uint32_t		version;
	device_t		sensor;
	device_t		lens;		/* May be NULL */
	struct video_device	*vd;
	u_int			mode;
	struct video_format	format;		/* While streaming */
	bus_dma_tag_t		tag;
	bus_size_t		buf_size;

	struct taskqueue	*tq;
	struct task		task;
	struct callout		no_frame;

	struct mtx		mtx;	/* Protects everything below */
	bool			running;	/* Registers can be used */
	bool			stopping;
	struct rp1_csi_buf	bufs[RP1_CSI_NBUFS];
	struct rp1_csi_buf	*current;
	struct rp1_csi_buf	*next;
	STAILQ_HEAD(, rp1_csi_buf) done;
	uint32_t		sequence;
	uint32_t		overflow;	/* Register at the last end */

	u_int			frames;		/* Passed to video(4) */
	u_int			damaged;	/* Passed as an error */
	u_int			unwanted;	/* Nobody was waiting */
	u_int			dropped;	/* There was no buffer */
	u_int			lost_ends;
	u_int			discards[nitems(rp1_csi_discards)];
};

static void	rp1_csi_no_frame(void *arg);

#define	RD4(sc, block, reg)						\
	bus_read_4((sc)->res[RP1_CSI_RES_##block], reg)
#define	WR4(sc, block, reg, val)					\
	bus_write_4((sc)->res[RP1_CSI_RES_##block], reg, val)

/*
 * D-PHY.
 */
static const struct rp1_csi_hsfreq {
	uint16_t	max;	/* Mbit/s per lane */
	uint8_t		code;
} rp1_csi_hsfreqs[] = {
	{ 89, 0x00 },	{ 99, 0x10 },	{ 109, 0x20 },	{ 129, 0x01 },
	{ 139, 0x11 },	{ 149, 0x21 },	{ 169, 0x02 },	{ 179, 0x12 },
	{ 199, 0x22 },	{ 219, 0x03 },	{ 239, 0x13 },	{ 249, 0x23 },
	{ 269, 0x04 },	{ 299, 0x14 },	{ 329, 0x05 },	{ 359, 0x15 },
	{ 399, 0x25 },	{ 449, 0x06 },	{ 499, 0x16 },	{ 549, 0x07 },
	{ 599, 0x17 },	{ 649, 0x08 },	{ 699, 0x18 },	{ 749, 0x09 },
	{ 799, 0x19 },	{ 849, 0x29 },	{ 899, 0x39 },	{ 949, 0x0a },
	{ 999, 0x1a },	{ 1049, 0x2a },	{ 1099, 0x3a },	{ 1149, 0x0b },
	{ 1199, 0x1b },	{ 1249, 0x2b },	{ 1299, 0x3b },	{ 1349, 0x0c },
	{ 1399, 0x1c },	{ 1449, 0x2c },	{ 1500, 0x3c },
};

#define	RP1_CSI_MIN_RATE	80

static int
rp1_csi_find_hsfreq(uint64_t link_freq, uint8_t *code)
{
	uint64_t rate;
	u_int i;

	/* Data is sent on both edges of the clock. */
	rate = link_freq * 2 / 1000000;
	if (rate < RP1_CSI_MIN_RATE)
		return (EINVAL);
	for (i = 0; i < nitems(rp1_csi_hsfreqs); i++) {
		if (rate <= rp1_csi_hsfreqs[i].max) {
			*code = rp1_csi_hsfreqs[i].code;
			return (0);
		}
	}
	return (EINVAL);
}

/* Writes are posted, so make sure that they arrived before waiting. */
static void
rp1_csi_dphy_delay(struct rp1_csi_softc *sc, int usec)
{
	(void)RD4(sc, DPHY, DPHY_VERSION);
	DELAY(usec);
}

/* The code is taken with a falling clock and the data with a rising one. */
static void
rp1_csi_dphy_test_write(struct rp1_csi_softc *sc, uint8_t code, uint8_t data)
{
	WR4(sc, DPHY, DPHY_TST_CTRL0, DPHY_TST_CTRL0_CLK);
	WR4(sc, DPHY, DPHY_TST_CTRL1, 0);
	WR4(sc, DPHY, DPHY_TST_CTRL1, code);
	WR4(sc, DPHY, DPHY_TST_CTRL1, DPHY_TST_CTRL1_EN | code);
	WR4(sc, DPHY, DPHY_TST_CTRL0, 0);
	WR4(sc, DPHY, DPHY_TST_CTRL1, code);
	WR4(sc, DPHY, DPHY_TST_CTRL1, data);
	WR4(sc, DPHY, DPHY_TST_CTRL0, DPHY_TST_CTRL0_CLK);
}

static void
rp1_csi_dphy_start(struct rp1_csi_softc *sc, u_int lanes, uint8_t hsfreq)
{
	WR4(sc, DPHY, DPHY_RESETN, 0);
	WR4(sc, DPHY, DPHY_N_LANES, lanes - 1);
	WR4(sc, DPHY, DPHY_RSTZ, 0);
	WR4(sc, DPHY, DPHY_SHUTDOWNZ, 0);
	WR4(sc, DPHY, DPHY_TST_CTRL0, DPHY_TST_CTRL0_CLK);
	WR4(sc, DPHY, DPHY_TST_CTRL1, 0);
	WR4(sc, DPHY, DPHY_TST_CTRL0, DPHY_TST_CTRL0_CLK |
	    DPHY_TST_CTRL0_CLR);
	rp1_csi_dphy_delay(sc, 15);
	WR4(sc, DPHY, DPHY_TST_CTRL0, DPHY_TST_CTRL0_CLK);
	rp1_csi_dphy_delay(sc, 15);
	rp1_csi_dphy_test_write(sc, DPHY_TST_HSFREQ, hsfreq << 1);
	rp1_csi_dphy_delay(sc, 5);
	WR4(sc, DPHY, DPHY_SHUTDOWNZ, 1);
	rp1_csi_dphy_delay(sc, 5);
	WR4(sc, DPHY, DPHY_RSTZ, 1);
	WR4(sc, DPHY, DPHY_RESETN, 0xffffffff);
	rp1_csi_dphy_delay(sc, 10);
}

/*
 * Buffers.  The hardware has a register set for the current frame and one for
 * the next one.  What it does with a frame if there is no new address is not
 * known, it may use the old one again.  Hence a buffer is only given away while
 * another one is programmed, so that it can't be written to anymore.
 */
static void
rp1_csi_program(struct rp1_csi_softc *sc, struct rp1_csi_buf *buf)
{
	uint64_t addr;

	mtx_assert(&sc->mtx, MA_OWNED);
	KASSERT(sc->next == NULL, ("%s: already programmed", __func__));

	buf->state = RP1_CSI_BUF_NEXT;
	buf->damaged = false;
	sc->next = buf;
	addr = buf->addr >> CSI2_UNIT_SHIFT;
	WR4(sc, CSI2, CSI2_CH_LENGTH, sc->format.sizeimage >> CSI2_UNIT_SHIFT);
	WR4(sc, CSI2, CSI2_CH_STRIDE,
	    sc->format.bytesperline >> CSI2_UNIT_SHIFT);
	WR4(sc, CSI2, CSI2_CH_ADDR1, addr >> 32);
	/* This one has to be last, it makes the others valid. */
	WR4(sc, CSI2, CSI2_CH_ADDR0, addr);
}

static void
rp1_csi_program_free(struct rp1_csi_softc *sc)
{
	u_int i;

	for (i = 0; i < RP1_CSI_NBUFS && sc->next == NULL; i++) {
		if (sc->bufs[i].state == RP1_CSI_BUF_FREE)
			rp1_csi_program(sc, &sc->bufs[i]);
	}
}

static void
rp1_csi_frame_start(struct rp1_csi_softc *sc)
{
	sc->sequence++;
	if (sc->current != NULL) {
		sc->lost_ends++;
		/* Without a new address it is still in use, see above. */
		if (sc->next == NULL) {
			sc->current->sequence = sc->sequence;
			rp1_csi_program_free(sc);
			return;
		}
		sc->current->state = RP1_CSI_BUF_FREE;
	}
	KASSERT(sc->next != NULL, ("%s: no buffer", __func__));
	sc->current = sc->next;
	sc->current->state = RP1_CSI_BUF_CURRENT;
	sc->current->sequence = sc->sequence;
	sc->next = NULL;
	rp1_csi_program_free(sc);
}

static void
rp1_csi_frame_end(struct rp1_csi_softc *sc)
{
	struct rp1_csi_buf *buf;

	/* The timer runs on, a stream may also stop later. */
	callout_reset(&sc->no_frame, RP1_CSI_NO_FRAME_SEC * hz,
	    rp1_csi_no_frame, sc);

	buf = sc->current;
	sc->current = NULL;
	if (sc->next == NULL) {
		sc->dropped++;
		rp1_csi_program(sc, buf);
		return;
	}
	buf->state = RP1_CSI_BUF_DONE;
	STAILQ_INSERT_TAIL(&sc->done, buf, link);
	taskqueue_enqueue(sc->tq, &sc->task);
}

static void
rp1_csi_intr(void *arg)
{
	struct rp1_csi_softc *sc;
	uint32_t ints, overflow, status;
	bool damaged;

	sc = arg;
	mtx_lock(&sc->mtx);
	if (!sc->running) {
		mtx_unlock(&sc->mtx);
		return;
	}
	ints = RD4(sc, MIPICFG, MIPICFG_INTS);
	/* Not expected, and nothing here could clear it. */
	if ((ints & MIPICFG_INT_PISP_FE) != 0)
		WR4(sc, MIPICFG, MIPICFG_INTE, MIPICFG_INT_CSI_DMA);
	if ((ints & MIPICFG_INT_CSI_DMA) == 0) {
		mtx_unlock(&sc->mtx);
		return;
	}
	/*
	 * If the memory is too slow then the hardware drops blocks of a line,
	 * and moves the rest of the line to their place.  Only this counter
	 * tells.  Read it before the status: without the start of a new frame
	 * there it can only be about the frame that ends.
	 */
	overflow = RD4(sc, CSI2, CSI2_DISCARDS(RP1_CSI_OVERFLOW));
	status = RD4(sc, CSI2, CSI2_STATUS);
	WR4(sc, CSI2, CSI2_STATUS, status);
	if (!sc->stopping) {
		damaged = false;
		if ((status & CSI2_STATUS_FE_ACK) != 0) {
			damaged = overflow != sc->overflow;
			sc->overflow = overflow;
			if (damaged && sc->current != NULL)
				sc->current->damaged = true;
		}
		/*
		 * If there is no current frame then both bits mean that this
		 * runs late: a frame started and ended.  Maybe the next one
		 * started as well, without a new address, and is being written
		 * to the same buffer.  So keep the buffer until the next event.
		 */
		if ((status & CSI2_STATUS_FE_ACK) != 0 && sc->current != NULL)
			rp1_csi_frame_end(sc);
		if ((status & CSI2_STATUS_FS) != 0)
			rp1_csi_frame_start(sc);
		/* It may as well be about the new frame. */
		if (damaged && sc->current != NULL)
			sc->current->damaged = true;
	}
	mtx_unlock(&sc->mtx);
}

/* Copy finished frames, as the buffers of video(4) are not contiguous. */
static void
rp1_csi_task(void *arg, int pending)
{
	struct rp1_csi_softc *sc;
	struct rp1_csi_buf *buf;
	int error;

	sc = arg;
	mtx_lock(&sc->mtx);
	while ((buf = STAILQ_FIRST(&sc->done)) != NULL) {
		STAILQ_REMOVE_HEAD(&sc->done, link);
		if (!sc->stopping) {
			mtx_unlock(&sc->mtx);
			error = 0;
			if (buf->damaged)
				video_frame_drop(sc->vd);
			else {
				bus_dmamap_sync(sc->tag, buf->map,
				    BUS_DMASYNC_POSTREAD);
				error = video_frame_put(sc->vd, buf->data,
				    sc->format.sizeimage, buf->sequence);
				bus_dmamap_sync(sc->tag, buf->map,
				    BUS_DMASYNC_PREREAD);
			}
			mtx_lock(&sc->mtx);
			if (buf->damaged)
				sc->damaged++;
			else if (error == 0)
				sc->frames++;
			else
				sc->unwanted++;
		}
		buf->state = RP1_CSI_BUF_FREE;
		/*
		 * If a frame started in the meantime then the interrupt handler
		 * has to see it first, a new address is only for the next one.
		 */
		if (!sc->stopping &&
		    (RD4(sc, CSI2, CSI2_STATUS) & CSI2_STATUS_FS) == 0)
			rp1_csi_program_free(sc);
	}
	mtx_unlock(&sc->mtx);
}

/*
 * Streaming.
 */
static void
rp1_csi_read_discards(struct rp1_csi_softc *sc)
{
	u_int i;

	mtx_assert(&sc->mtx, MA_OWNED);
	for (i = 0; i < nitems(rp1_csi_discards); i++)
		sc->discards[i] = RD4(sc, CSI2, CSI2_DISCARDS(i));
}

static void
rp1_csi_no_frame(void *arg)
{
	struct rp1_csi_softc *sc;
	u_int i;

	sc = arg;
	mtx_assert(&sc->mtx, MA_OWNED);
	if (!sc->running || sc->stopping)
		return;
	rp1_csi_read_discards(sc);
	device_printf(sc->dev, "no complete frame for %d s, %u started\n",
	    RP1_CSI_NO_FRAME_SEC, sc->sequence);
	device_printf(sc->dev, "D-PHY stop state 0x%x, status 0x%08x, "
	    "interrupts 0x%x\n", RD4(sc, DPHY, DPHY_STOPSTATE),
	    RD4(sc, CSI2, CSI2_STATUS), RD4(sc, MIPICFG, MIPICFG_INTS));
	for (i = 0; i < nitems(rp1_csi_discards); i++)
		device_printf(sc->dev, "discarded, %s: %u of type 0x%02x\n",
		    rp1_csi_discards[i], CSI2_DISCARDS_AMOUNT(sc->discards[i]),
		    CSI2_DISCARDS_DT(sc->discards[i]));
}

/* Undo rp1_csi_start_stream(), or as much of it as was done. */
static void
rp1_csi_shutdown(struct rp1_csi_softc *sc, bool sensor)
{
	mtx_lock(&sc->mtx);
	sc->stopping = true;
	WR4(sc, CSI2, CSI2_CH_CTRL, CSI2_CH_CTRL_FORCE);
	/*
	 * An address of 0 is that of memory which is in use, with the upper
	 * half as it is, so there should be nothing to write.  The second write
	 * is required by the hardware.
	 */
	WR4(sc, CSI2, CSI2_CH_LENGTH, 0);
	WR4(sc, CSI2, CSI2_CH_ADDR0, 0);
	WR4(sc, CSI2, CSI2_CH_ADDR0, 0);
	mtx_unlock(&sc->mtx);

	if (sensor)
		CAMSENSOR_STOP(sc->sensor);
	if (sc->lens != NULL)
		CAMLENS_STOP(sc->lens);

	mtx_lock(&sc->mtx);
	rp1_csi_read_discards(sc);
	WR4(sc, CSI2, CSI2_IRQ_MASK, 0);
	WR4(sc, MIPICFG, MIPICFG_INTE, 0);
	(void)RD4(sc, MIPICFG, MIPICFG_INTE);
	sc->running = false;
	mtx_unlock(&sc->mtx);

	taskqueue_drain(sc->tq, &sc->task);
	callout_drain(&sc->no_frame);
	clk_disable(sc->clk);
}

static int
rp1_csi_start_stream(device_t dev)
{
	struct rp1_csi_softc *sc;
	struct camsensor_mode mode;
	uint8_t hsfreq;
	int error;
	u_int i;

	sc = device_get_softc(dev);
	error = CAMSENSOR_GET_MODE(sc->sensor, sc->mode, &mode);
	if (error != 0)
		return (error);
	error = VIDEO_GET_FORMAT(dev, &sc->format);
	if (error != 0)
		return (error);
	if (mode.lanes != RP1_CSI_NLANES || sc->format.sizeimage > sc->buf_size)
		return (EINVAL);
	error = rp1_csi_find_hsfreq(mode.link_freq, &hsfreq);
	if (error != 0)
		return (error);
	error = clk_enable(sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot enable clock\n");
		return (error);
	}

	/* The task cleans up after itself, but a new buffer may be dirty. */
	for (i = 0; i < RP1_CSI_NBUFS; i++)
		bus_dmamap_sync(sc->tag, sc->bufs[i].map, BUS_DMASYNC_PREREAD);

	mtx_lock(&sc->mtx);
	sc->running = true;
	sc->stopping = false;
	sc->current = sc->next = NULL;
	STAILQ_INIT(&sc->done);
	for (i = 0; i < RP1_CSI_NBUFS; i++)
		sc->bufs[i].state = RP1_CSI_BUF_FREE;
	sc->sequence = 0;
	for (i = 0; i < nitems(rp1_csi_discards); i++)
		WR4(sc, CSI2, CSI2_DISCARDS(i), 0);
	sc->overflow = RD4(sc, CSI2, CSI2_DISCARDS(RP1_CSI_OVERFLOW));

	WR4(sc, CSI2, CSI2_CH_CTRL, 0);
	WR4(sc, CSI2, CSI2_CH_DEBUG, 0);
	WR4(sc, CSI2, CSI2_STATUS, CSI2_STATUS_CH0);
	WR4(sc, CSI2, CSI2_CH_FRAME_SIZE, mode.height << 16 | mode.width);
	/* Virtual channel 0, and pixels are stored as they are received. */
	WR4(sc, CSI2, CSI2_CH_CTRL, CSI2_CH_CTRL_DMA_EN |
	    CSI2_CH_CTRL_IRQ_FS | CSI2_CH_CTRL_IRQ_FE_ACK |
	    CSI2_CH_CTRL_PACK_LINE | mode.data_type << CSI2_CH_CTRL_DT_SHIFT);
	rp1_csi_program_free(sc);

	/* The front end does not run, but Linux enables both. */
	WR4(sc, MIPICFG, MIPICFG_CFG, MIPICFG_CFG_SEL_CSI);
	WR4(sc, MIPICFG, MIPICFG_INTE, MIPICFG_INT_CSI_DMA |
	    MIPICFG_INT_PISP_FE);

	/*
	 * No interrupts for errors.  There would be some for each frame, as the
	 * sensor also sends lines with other data that nobody takes.
	 */
	WR4(sc, CSI2, CSI2_IRQ_MASK, 0);
	rp1_csi_dphy_start(sc, mode.lanes, hsfreq);
	WR4(sc, CSI2, CSI2_CTRL, CSI2_CTRL_EOP_IS_EOL);
	callout_reset(&sc->no_frame, RP1_CSI_NO_FRAME_SEC * hz,
	    rp1_csi_no_frame, sc);
	mtx_unlock(&sc->mtx);

	/* A picture that is out of focus is better than none. */
	if (sc->lens != NULL)
		(void)CAMLENS_START(sc->lens);
	error = CAMSENSOR_START(sc->sensor, sc->mode);
	if (error != 0)
		rp1_csi_shutdown(sc, false);
	return (error);
}

static void
rp1_csi_stop_stream(device_t dev)
{
	rp1_csi_shutdown(device_get_softc(dev), true);
}

/*
 * The other methods of video(4).
 */
static int
rp1_csi_querycap(device_t dev, struct video_caps *caps)
{
	struct rp1_csi_softc *sc;

	sc = device_get_softc(dev);
	memset(caps, 0, sizeof(*caps));
	strlcpy(caps->driver, "rp1_csi", sizeof(caps->driver));
	strlcpy(caps->card, device_get_desc(sc->sensor), sizeof(caps->card));
	strlcpy(caps->bus_info, device_get_nameunit(dev),
	    sizeof(caps->bus_info));
	caps->version = 1 << 16;
	caps->capabilities = VIDEO_CAP_CAPTURE | VIDEO_CAP_READWRITE |
	    VIDEO_CAP_STREAMING;
	return (0);
}

static int
rp1_csi_enum_mode(device_t dev, uint32_t index, struct video_format *f)
{
	struct rp1_csi_softc *sc;
	struct camsensor_mode mode;
	int error;

	sc = device_get_softc(dev);
	error = CAMSENSOR_GET_MODE(sc->sensor, index, &mode);
	if (error != 0)
		return (error);
	memset(f, 0, sizeof(*f));
	f->pixelformat = mode.pixelformat;
	f->width = mode.width;
	f->height = mode.height;
	/* The hardware can only store full units. */
	f->bytesperline = roundup2(howmany(mode.width * mode.bits, NBBY),
	    1 << CSI2_UNIT_SHIFT);
	f->sizeimage = f->bytesperline * mode.height;
	f->field = V4L2_FIELD_NONE;
	f->colorspace = V4L2_COLORSPACE_RAW;
	return (0);
}

static int
rp1_csi_set_format(device_t dev, const struct video_format *f)
{
	struct rp1_csi_softc *sc;
	struct video_format wanted;
	uint32_t mode;
	int error;

	sc = device_get_softc(dev);
	wanted = *f;
	error = video_mode_find(dev, &wanted, &mode);
	if (error == 0)
		sc->mode = mode;
	return (error);
}

static int
rp1_csi_get_format(device_t dev, struct video_format *f)
{
	struct rp1_csi_softc *sc;

	sc = device_get_softc(dev);
	return (rp1_csi_enum_mode(dev, sc->mode, f));
}

static int
rp1_csi_get_parm(device_t dev, struct video_fract *fract)
{
	struct rp1_csi_softc *sc;
	struct camsensor_mode mode;
	int error;

	sc = device_get_softc(dev);
	error = CAMSENSOR_GET_MODE(sc->sensor, sc->mode, &mode);
	if (error == 0)
		*fract = mode.interval;
	return (error);
}

static int
rp1_csi_query_control(device_t dev, struct video_control_desc *desc)
{
	struct rp1_csi_softc *sc;
	int error;

	sc = device_get_softc(dev);
	error = CAMSENSOR_QUERY_CONTROL(sc->sensor, desc);
	if (error == EINVAL && sc->lens != NULL)
		error = CAMLENS_QUERY_CONTROL(sc->lens, desc);
	return (error);
}

static int
rp1_csi_get_control(device_t dev, struct video_control *control)
{
	struct rp1_csi_softc *sc;
	int error;

	sc = device_get_softc(dev);
	error = CAMSENSOR_GET_CONTROL(sc->sensor, control);
	if (error == EINVAL && sc->lens != NULL)
		error = CAMLENS_GET_CONTROL(sc->lens, control);
	return (error);
}

static int
rp1_csi_set_control(device_t dev, const struct video_control *control)
{
	struct rp1_csi_softc *sc;
	int error;

	sc = device_get_softc(dev);
	error = CAMSENSOR_SET_CONTROL(sc->sensor, control);
	if (error == EINVAL && sc->lens != NULL)
		error = CAMLENS_SET_CONTROL(sc->lens, control);
	return (error);
}

/*
 * Device interface.
 */

/* The address of a register block as the device tree has it. */
static int
rp1_csi_get_reg(phandle_t node, u_int block, pcell_t *addr, u_int *ncells)
{
	pcell_t *reg;
	ssize_t nreg;
	phandle_t parent;
	pcell_t acells, scells;
	int error;

	parent = OF_parent(node);
	if (OF_getencprop(parent, "#address-cells", &acells,
	    sizeof(acells)) <= 0 || acells == 0 || acells > *ncells ||
	    OF_getencprop(parent, "#size-cells", &scells, sizeof(scells)) <= 0)
		return (ENXIO);
	nreg = OF_getencprop_alloc_multi(node, "reg", sizeof(*reg),
	    (void **)&reg);
	if (nreg <= 0)
		return (ENXIO);
	error = ENXIO;
	if (nreg >= (block + 1) * (acells + scells)) {
		memcpy(addr, &reg[block * (acells + scells)],
		    acells * sizeof(*addr));
		*ncells = acells;
		error = 0;
	}
	OF_prop_free(reg);
	return (error);
}

/* A display on the same connector uses the same registers and interrupt. */
static bool
rp1_csi_dsi_enabled(phandle_t node)
{
	pcell_t addr[2], dsi_addr[2];
	phandle_t child;
	u_int dsi_ncells, ncells;

	ncells = nitems(addr);
	if (rp1_csi_get_reg(node, RP1_CSI_RES_MIPICFG, addr, &ncells) != 0)
		return (false);
	for (child = OF_child(OF_parent(node)); child > 0;
	    child = OF_peer(child)) {
		if (!ofw_bus_node_is_compatible(child, "raspberrypi,rp1dsi") ||
		    !ofw_bus_node_status_okay(child))
			continue;
		dsi_ncells = nitems(dsi_addr);
		if (rp1_csi_get_reg(child, RP1_CSI_RES_MIPICFG, dsi_addr,
		    &dsi_ncells) == 0 && dsi_ncells == ncells &&
		    memcmp(addr, dsi_addr, ncells * sizeof(addr[0])) == 0)
			return (true);
	}
	return (false);
}

/* Reordered lanes are not supported either. */
static bool
rp1_csi_lanes_ok(phandle_t node)
{
	pcell_t lanes[4];
	phandle_t endpoint, port;
	ssize_t len;

	port = ofw_graph_get_port_by_idx(node, 0);
	if (port == 0)
		return (false);
	endpoint = ofw_graph_get_endpoint_by_idx(port, 0);
	if (endpoint == 0)
		return (false);
	len = OF_getencprop(endpoint, "data-lanes", lanes, sizeof(lanes));
	return (len == RP1_CSI_NLANES * sizeof(lanes[0]) && lanes[0] == 1 &&
	    lanes[1] == 2);
}

static void
rp1_csi_dma_cb(void *arg, bus_dma_segment_t *segs, int nsegs, int error)
{
	if (error == 0)
		*(bus_addr_t *)arg = segs[0].ds_addr;
}

/*
 * The buffers are never freed, so that a late write of the hardware cannot do
 * any harm.
 */
static int
rp1_csi_alloc_bufs(struct rp1_csi_softc *sc)
{
	struct rp1_csi_buf *buf;
	struct video_format f;
	u_int i;
	int error;

	sc->buf_size = 0;
	for (i = 0; rp1_csi_enum_mode(sc->dev, i, &f) == 0; i++)
		sc->buf_size = MAX(sc->buf_size, f.sizeimage);
	if (sc->buf_size == 0)
		return (ENXIO);
	sc->buf_size = round_page(sc->buf_size);

	/* A frame needs a contiguous buffer. */
	error = bus_dma_tag_create(bus_get_dma_tag(sc->dev), PAGE_SIZE, 0,
	    BUS_SPACE_MAXADDR, BUS_SPACE_MAXADDR, NULL, NULL, sc->buf_size, 1,
	    sc->buf_size, 0, NULL, NULL, &sc->tag);
	for (i = 0; i < RP1_CSI_NBUFS && error == 0; i++) {
		buf = &sc->bufs[i];
		error = bus_dmamem_alloc(sc->tag, &buf->data,
		    BUS_DMA_WAITOK | BUS_DMA_ZERO, &buf->map);
		if (error != 0)
			break;
		error = bus_dmamap_load(sc->tag, buf->map, buf->data,
		    sc->buf_size, rp1_csi_dma_cb, &buf->addr, BUS_DMA_NOWAIT);
		if (error == 0 && buf->addr == 0)
			error = ENOMEM;
	}
	return (error);
}

/* The camera works without it, but cannot focus. */
static void
rp1_csi_find_lens(struct rp1_csi_softc *sc)
{
	device_t lens;
	pcell_t xref;

	if (OF_getencprop(ofw_bus_get_node(sc->sensor), "lens-focus", &xref,
	    sizeof(xref)) != sizeof(xref))
		return;
	lens = OF_device_from_xref(xref);
	if (lens == NULL) {
		device_printf(sc->dev, "no driver for the lens\n");
		return;
	}
	if (CAMLENS_PROBE_HW(lens) == 0)
		sc->lens = lens;
}

/* Regulators and I2C controllers work here, but not while attaching. */
static void
rp1_csi_find_sensor(void *arg)
{
	struct rp1_csi_softc *sc;
	int error;

	sc = arg;
	sc->sensor = ofw_graph_get_device_by_port_ep(ofw_bus_get_node(sc->dev),
	    0, 0);
	if (sc->sensor == NULL) {
		device_printf(sc->dev, "no driver for the sensor\n");
		return;
	}
	error = CAMSENSOR_PROBE_HW(sc->sensor);
	if (error != 0) {
		device_printf(sc->dev, "no camera: %s failed\n",
		    device_get_nameunit(sc->sensor));
		return;
	}
	rp1_csi_find_lens(sc);
	error = rp1_csi_alloc_bufs(sc);
	if (error != 0) {
		device_printf(sc->dev, "cannot allocate buffers: %d\n", error);
		return;
	}
	(void)video_register(sc->dev, &sc->vd);
}

static int
rp1_csi_discards_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct rp1_csi_softc *sc;
	u_int val;

	sc = arg1;
	mtx_lock(&sc->mtx);
	val = CSI2_DISCARDS_AMOUNT(sc->discards[arg2]);
	mtx_unlock(&sc->mtx);
	return (sysctl_handle_int(oidp, &val, 0, req));
}

/* These must not read registers, which may have no clock. */
static void
rp1_csi_add_sysctls(struct rp1_csi_softc *sc)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *tree;
	u_int i;

	ctx = device_get_sysctl_ctx(sc->dev);
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "dphy_version", CTLFLAG_RD,
	    &sc->version, 0, "Version register of the D-PHY");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "frames", CTLFLAG_RD,
	    &sc->frames, 0, "Frames passed on");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "damaged", CTLFLAG_RD,
	    &sc->damaged, 0, "Frames that lost data, passed on as errors");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "unwanted", CTLFLAG_RD,
	    &sc->unwanted, 0, "Frames that no program was waiting for");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "dropped", CTLFLAG_RD,
	    &sc->dropped, 0, "Frames dropped for lack of a buffer");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "lost_ends", CTLFLAG_RD,
	    &sc->lost_ends, 0, "Frames without an end");
	for (i = 0; i < nitems(rp1_csi_discards); i++)
		SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, rp1_csi_discards[i],
		    CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, i,
		    rp1_csi_discards_sysctl, "IU",
		    "Discarded data of the last stream");
}

static int
rp1_csi_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "raspberrypi,rp1-cfe"))
		return (ENXIO);

	device_set_desc(dev, "RP1 camera receiver");
	return (BUS_PROBE_DEFAULT);
}

static int
rp1_csi_attach(device_t dev)
{
	struct rp1_csi_softc *sc;
	phandle_t node;
	char ver[5];
	int error, i, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	node = ofw_bus_get_node(dev);

	if (rp1_csi_dsi_enabled(node)) {
		device_printf(dev, "the connector is used by a display\n");
		return (ENXIO);
	}
	if (!rp1_csi_lanes_ok(node)) {
		device_printf(dev, "only sensors with two lanes are "
		    "supported\n");
		return (ENXIO);
	}

	mtx_init(&sc->mtx, device_get_nameunit(dev), "rp1_csi buffers",
	    MTX_DEF);
	callout_init_mtx(&sc->no_frame, &sc->mtx, 0);
	STAILQ_INIT(&sc->done);
	TASK_INIT(&sc->task, 0, rp1_csi_task, sc);

	for (i = 0; i < RP1_CSI_NRES; i++) {
		rid = i;
		sc->res[i] = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
		    RF_ACTIVE);
		if (sc->res[i] == NULL) {
			device_printf(dev, "cannot allocate memory resource\n");
			error = ENXIO;
			goto fail;
		}
	}
	rid = 0;
	sc->irq_res = bus_alloc_resource_any(dev, SYS_RES_IRQ, &rid,
	    RF_ACTIVE);
	if (sc->irq_res == NULL) {
		device_printf(dev, "cannot allocate interrupt\n");
		error = ENXIO;
		goto fail;
	}

	error = clk_get_by_ofw_index(dev, 0, 0, &sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot get clock\n");
		sc->clk = NULL;
		goto fail;
	}
	error = clk_set_freq(sc->clk, RP1_CSI_CLOCK, 0);
	if (error == 0)
		error = clk_enable(sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot enable clock\n");
		goto fail;
	}

	/* The registers are only used while the clock runs. */
	sc->version = RD4(sc, DPHY, DPHY_VERSION);
	WR4(sc, MIPICFG, MIPICFG_INTE, 0);
	WR4(sc, CSI2, CSI2_IRQ_MASK, 0);
	(void)RD4(sc, CSI2, CSI2_IRQ_MASK);
	error = bus_setup_intr(dev, sc->irq_res, INTR_TYPE_AV | INTR_MPSAFE,
	    NULL, rp1_csi_intr, sc, &sc->irq_cookie);
	clk_disable(sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot set up interrupt\n");
		goto fail;
	}

	/* The version is in ASCII. */
	for (i = 0; i < 4; i++) {
		ver[i] = sc->version >> (24 - 8 * i);
		if (!isprint((u_char)ver[i]))
			ver[i] = '?';
	}
	ver[4] = '\0';
	device_printf(dev, "D-PHY version 0x%08x \"%s\"\n", sc->version, ver);

	sc->tq = taskqueue_create(device_get_nameunit(dev), M_WAITOK,
	    taskqueue_thread_enqueue, &sc->tq);
	taskqueue_start_threads(&sc->tq, 1, PWAIT, "%s taskq",
	    device_get_nameunit(dev));

	rp1_csi_add_sysctls(sc);
	config_intrhook_oneshot(rp1_csi_find_sensor, sc);
	return (0);

fail:
	if (sc->clk != NULL)
		clk_release(sc->clk);
	if (sc->irq_res != NULL)
		bus_release_resource(dev, SYS_RES_IRQ, 0, sc->irq_res);
	for (i = 0; i < RP1_CSI_NRES; i++) {
		if (sc->res[i] != NULL)
			bus_release_resource(dev, SYS_RES_MEMORY, i,
			    sc->res[i]);
	}
	mtx_destroy(&sc->mtx);
	return (error);
}

static int
rp1_csi_detach(device_t dev)
{
	return (EBUSY);
}

static device_method_t rp1_csi_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		rp1_csi_probe),
	DEVMETHOD(device_attach,	rp1_csi_attach),
	DEVMETHOD(device_detach,	rp1_csi_detach),

	/* Video interface */
	DEVMETHOD(video_querycap,	rp1_csi_querycap),
	DEVMETHOD(video_enum_mode,	rp1_csi_enum_mode),
	DEVMETHOD(video_set_format,	rp1_csi_set_format),
	DEVMETHOD(video_get_format,	rp1_csi_get_format),
	DEVMETHOD(video_get_parm,	rp1_csi_get_parm),
	DEVMETHOD(video_query_control,	rp1_csi_query_control),
	DEVMETHOD(video_get_control,	rp1_csi_get_control),
	DEVMETHOD(video_set_control,	rp1_csi_set_control),
	DEVMETHOD(video_start_stream,	rp1_csi_start_stream),
	DEVMETHOD(video_stop_stream,	rp1_csi_stop_stream),

	DEVMETHOD_END
};

DEFINE_CLASS_0(rp1_csi, rp1_csi_driver, rp1_csi_methods,
    sizeof(struct rp1_csi_softc));
DRIVER_MODULE(rp1_csi, simplebus, rp1_csi_driver, 0, 0);
MODULE_DEPEND(rp1_csi, video, 1, 1, 1);
