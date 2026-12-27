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
 * Synopsys DesignWare I2S controller of the RP1 (Raspberry Pi 5).
 *
 * Stereo playback for DACs that need no setup of their own.  The transmit FIFO
 * is filled by the interrupt handler, DMA is not used.  The controller has to
 * generate the clocks of the bus, which only the first one of the RP1 does.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/priority.h>
#include <sys/rman.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>

#include <machine/bus.h>
#include <machine/resource.h>

#ifdef HAVE_KERNEL_OPTION_HEADERS
#include "opt_snd.h"
#endif

#include <dev/sound/pcm/sound.h>

#include <dev/clk/clk.h>
#include <dev/fdt/fdt_pinctrl.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include "mixer_if.h"

/* Common DesignWare I2S registers */
#define	I2S_IER			0x000
#define	 IER_IEN		(1U << 0)
#define	I2S_IRER		0x004
#define	I2S_ITER		0x008
#define	 I2S_EN			(1U << 0)
#define	I2S_CER			0x00c
#define	 CER_CLKEN		(1U << 0)
#define	I2S_CCR			0x010
#define	 CCR_WSS_SHIFT		3
#define	 CCR_WSS_16		(0U << CCR_WSS_SHIFT)
#define	 CCR_WSS_24		(1U << CCR_WSS_SHIFT)
#define	 CCR_WSS_32		(2U << CCR_WSS_SHIFT)
#define	 CCR_SCLKG_NONE		0U
#define	I2S_TXFFR		0x018
#define	 I2S_FFR_FLUSH		(1U << 0)

#define	I2S_NCHAN		4

/* Per-channel registers */
#define	I2S_LTHR(ch)		(0x020 + (ch) * 0x40)
#define	I2S_RTHR(ch)		(0x024 + (ch) * 0x40)
#define	I2S_RER(ch)		(0x028 + (ch) * 0x40)
#define	I2S_TER(ch)		(0x02c + (ch) * 0x40)
#define	I2S_TCR(ch)		(0x034 + (ch) * 0x40)
#define	 TCR_WLEN_16		2U
#define	 TCR_WLEN_24		4U
#define	 TCR_WLEN_32		5U
#define	I2S_ISR(ch)		(0x038 + (ch) * 0x40)
#define	 ISR_TXFE		(1U << 4)
#define	 ISR_TXFO		(1U << 5)
#define	I2S_IMR(ch)		(0x03c + (ch) * 0x40)
#define	 IMR_RXDAM		(1U << 0)
#define	 IMR_RXFOM		(1U << 1)
#define	 IMR_TXFEM		(1U << 4)
#define	 IMR_TXFOM		(1U << 5)
#define	I2S_TOR(ch)		(0x044 + (ch) * 0x40)
#define	I2S_TFCR(ch)		(0x04c + (ch) * 0x40)

/* Component parameter registers */
#define	I2S_COMP_PARAM_2	0x1f0
#define	I2S_COMP_PARAM_1	0x1f4
#define	 COMP1_FIFO_DEPTH(x)	(2U << (((x) >> 2) & 0x3))
#define	 COMP1_MODE_EN		(1U << 4)	/* Generates the clocks */
#define	 COMP1_TX_ENABLED	(1U << 5)
#define	I2S_COMP_VERSION	0x1f8

#define	RP1_I2S_NPERIODS	8
#define	RP1_I2S_PERIOD_SIZE	4096
#define	RP1_I2S_BUF_SIZE	(RP1_I2S_NPERIODS * RP1_I2S_PERIOD_SIZE)

/* The rates of which the driver rp1_clk can generate the exact bit clock */
static const uint32_t rp1_i2s_rates[] = { 32000, 44100, 48000, 88200, 96000 };

struct rp1_i2s_softc {
	device_t		dev;
	struct resource		*mem_res;
	struct resource		*irq_res;
	void			*intrhand;
	clk_t			clk;
	struct task		start_task;
	struct taskqueue	*tq;
	struct task		period_task;

	/* Used by the filter, too. */
	struct mtx		mtx;

	struct pcm_channel	*chan;
	struct snd_dbuf		*buf;
	uint8_t			*ring;
	uint32_t		ring_size;
	uint32_t		ring_pos;
	uint32_t		period_pos;
	uint32_t		period_size;
	uint32_t		rate;
	uint32_t		format;
	uint32_t		fifo_depth;
	uint32_t		comp_version;
	uint32_t		comp_param1;
	u_int			start_seq;	/* Changes with each trigger */
	bool			starting;
	bool			running;

	uint64_t		irq_count;
	uint64_t		overruns;
};

static inline uint32_t
rp1_i2s_read(struct rp1_i2s_softc *sc, bus_size_t reg)
{
	return (bus_read_4(sc->mem_res, reg));
}

static inline void
rp1_i2s_write(struct rp1_i2s_softc *sc, bus_size_t reg, uint32_t val)
{
	bus_write_4(sc->mem_res, reg, val);
}

static void
rp1_i2s_fill_fifo(struct rp1_i2s_softc *sc, u_int nframes)
{
	uint32_t left, right;
	u_int i;

	for (i = 0; i < nframes; i++) {
		if (sc->format == SND_FORMAT(AFMT_S16_LE, 2, 0)) {
			const int16_t *p = (const int16_t *)(sc->ring +
			    sc->ring_pos);

			left = (uint32_t)(int32_t)p[0];
			right = (uint32_t)(int32_t)p[1];
			sc->ring_pos += 4;
			sc->period_pos += 4;
		} else {
			const uint32_t *p = (const uint32_t *)(sc->ring +
			    sc->ring_pos);

			left = p[0];
			right = p[1];
			sc->ring_pos += 8;
			sc->period_pos += 8;
		}
		if (sc->ring_pos >= sc->ring_size)
			sc->ring_pos = 0;
		rp1_i2s_write(sc, I2S_LTHR(0), left);
		rp1_i2s_write(sc, I2S_RTHR(0), right);
	}
}

static int
rp1_i2s_filter(void *arg)
{
	struct rp1_i2s_softc *sc;
	uint32_t isr;
	bool notify;

	sc = arg;
	notify = false;
	mtx_lock_spin(&sc->mtx);
	if (!sc->running) {
		mtx_unlock_spin(&sc->mtx);
		return (FILTER_HANDLED);
	}
	isr = rp1_i2s_read(sc, I2S_ISR(0));
	sc->irq_count++;
	if ((isr & ISR_TXFO) != 0) {
		(void)rp1_i2s_read(sc, I2S_TOR(0));
		sc->overruns++;
	}
	if ((isr & ISR_TXFE) != 0) {
		rp1_i2s_fill_fifo(sc, sc->fifo_depth / 2);
		if (sc->period_pos >= sc->period_size) {
			sc->period_pos %= sc->period_size;
			notify = true;
		}
	}
	mtx_unlock_spin(&sc->mtx);

	/*
	 * An interrupt thread would mask the interrupt for as long as sound(4)
	 * needs to prepare the next samples, which is longer than the FIFO
	 * lasts.
	 */
	if (notify)
		taskqueue_enqueue(sc->tq, &sc->period_task);
	return (FILTER_HANDLED);
}

static void
rp1_i2s_period_task(void *arg, int pending __unused)
{
	struct rp1_i2s_softc *sc;

	sc = arg;
	chn_intr(sc->chan);
}

/* Stop everything, including the channels that are not used. */
static void
rp1_i2s_hw_stop(struct rp1_i2s_softc *sc)
{
	int i;

	rp1_i2s_write(sc, I2S_CER, 0);
	rp1_i2s_write(sc, I2S_ITER, 0);
	rp1_i2s_write(sc, I2S_IRER, 0);
	for (i = 0; i < I2S_NCHAN; i++) {
		rp1_i2s_write(sc, I2S_IMR(i),
		    IMR_RXDAM | IMR_RXFOM | IMR_TXFEM | IMR_TXFOM);
		rp1_i2s_write(sc, I2S_TER(i), 0);
		rp1_i2s_write(sc, I2S_RER(i), 0);
	}
	rp1_i2s_write(sc, I2S_IER, 0);
}

/*
 * The clock framework sleeps, but the channel is started with a mutex held.
 */
static void
rp1_i2s_start_task(void *arg, int pending __unused)
{
	struct rp1_i2s_softc *sc;
	uint64_t bclk;
	uint32_t ccr, wlen;
	u_int seq;
	int error;

	sc = arg;
again:
	mtx_lock_spin(&sc->mtx);
	if (!sc->starting) {
		mtx_unlock_spin(&sc->mtx);
		return;
	}
	seq = sc->start_seq;
	if (sc->format == SND_FORMAT(AFMT_S16_LE, 2, 0)) {
		bclk = (uint64_t)sc->rate * 32;
		wlen = TCR_WLEN_16;
		ccr = CCR_WSS_16 | CCR_SCLKG_NONE;
	} else {
		bclk = (uint64_t)sc->rate * 64;
		wlen = TCR_WLEN_32;
		ccr = CCR_WSS_32 | CCR_SCLKG_NONE;
	}
	mtx_unlock_spin(&sc->mtx);

	error = clk_set_freq(sc->clk, bclk, CLK_SET_ROUND_ANY);
	if (error != 0)
		device_printf(sc->dev, "cannot set the bit clock to %ju: %d\n",
		    (uintmax_t)bclk, error);

	mtx_lock_spin(&sc->mtx);
	if (!sc->starting) {
		mtx_unlock_spin(&sc->mtx);
		return;
	}
	if (seq != sc->start_seq) {
		/* Stopped and started again, maybe with another format */
		mtx_unlock_spin(&sc->mtx);
		goto again;
	}
	sc->starting = false;
	if (error != 0) {
		mtx_unlock_spin(&sc->mtx);
		return;
	}

	/* The FIFO is only usable with IER set. */
	rp1_i2s_write(sc, I2S_IER, IER_IEN);
	rp1_i2s_write(sc, I2S_TXFFR, I2S_FFR_FLUSH);
	rp1_i2s_write(sc, I2S_CCR, ccr);
	rp1_i2s_write(sc, I2S_TCR(0), wlen);
	/* Interrupt when at least half of the FIFO is free */
	rp1_i2s_write(sc, I2S_TFCR(0), sc->fifo_depth / 2 - 1);
	rp1_i2s_write(sc, I2S_TER(0), I2S_EN);
	rp1_i2s_fill_fifo(sc, sc->fifo_depth);
	sc->running = true;
	rp1_i2s_write(sc, I2S_IMR(0), IMR_RXDAM | IMR_RXFOM);
	rp1_i2s_write(sc, I2S_ITER, I2S_EN);
	rp1_i2s_write(sc, I2S_CER, CER_CLKEN);
	mtx_unlock_spin(&sc->mtx);
}

static void
rp1_i2s_start(struct rp1_i2s_softc *sc)
{
	mtx_lock_spin(&sc->mtx);
	sc->ring = sc->buf->buf;
	sc->ring_size = sc->buf->bufsize;
	sc->period_size = sc->buf->blksz;
	sc->ring_pos = 0;
	sc->period_pos = 0;
	sc->start_seq++;
	sc->starting = true;
	mtx_unlock_spin(&sc->mtx);
	taskqueue_enqueue(taskqueue_thread, &sc->start_task);
}

static void
rp1_i2s_stop(struct rp1_i2s_softc *sc)
{
	mtx_lock_spin(&sc->mtx);
	sc->start_seq++;
	sc->starting = false;
	sc->running = false;
	rp1_i2s_hw_stop(sc);
	mtx_unlock_spin(&sc->mtx);
}

static void *
rp1_i2s_chan_init(kobj_t obj, void *devinfo, struct snd_dbuf *b,
    struct pcm_channel *c, int dir)
{
	struct rp1_i2s_softc *sc;
	void *buf;

	if (dir != PCMDIR_PLAY)
		return (NULL);
	sc = devinfo;
	sc->chan = c;
	sc->buf = b;
	sc->rate = 48000;
	sc->format = SND_FORMAT(AFMT_S16_LE, 2, 0);

	/* This is read by the CPU, no DMA tag is needed. */
	buf = malloc(RP1_I2S_BUF_SIZE, M_DEVBUF, M_WAITOK | M_ZERO);
	if (sndbuf_setup(b, buf, RP1_I2S_BUF_SIZE) != 0) {
		free(buf, M_DEVBUF);
		return (NULL);
	}
	return (sc);
}

static int
rp1_i2s_chan_free(kobj_t obj, void *data)
{
	struct rp1_i2s_softc *sc;

	sc = data;
	rp1_i2s_stop(sc);
	taskqueue_drain(taskqueue_thread, &sc->start_task);
	if (sc->intrhand != NULL) {
		bus_teardown_intr(sc->dev, sc->irq_res, sc->intrhand);
		sc->intrhand = NULL;
	}
	taskqueue_drain(sc->tq, &sc->period_task);
	free(sc->buf->buf, M_DEVBUF);
	return (0);
}

static int
rp1_i2s_chan_setformat(kobj_t obj, void *data, uint32_t format)
{
	struct rp1_i2s_softc *sc;

	sc = data;
	if (format != SND_FORMAT(AFMT_S16_LE, 2, 0) &&
	    format != SND_FORMAT(AFMT_S32_LE, 2, 0))
		return (EINVAL);
	sc->format = format;
	return (0);
}

static uint32_t
rp1_i2s_chan_setspeed(kobj_t obj, void *data, uint32_t speed)
{
	struct rp1_i2s_softc *sc;
	u_int i;

	sc = data;
	for (i = 0; i < nitems(rp1_i2s_rates) - 1; i++) {
		if (speed <= rp1_i2s_rates[i])
			break;
	}
	sc->rate = rp1_i2s_rates[i];
	return (sc->rate);
}

static uint32_t
rp1_i2s_chan_setblocksize(kobj_t obj, void *data, uint32_t blocksize)
{
	struct rp1_i2s_softc *sc;
	uint32_t sz;

	/* Periods are a multiple of a frame with either format. */
	sc = data;
	sz = MIN(MAX(roundup2(blocksize, 64), 1024), RP1_I2S_PERIOD_SIZE);
	if (sndbuf_resize(sc->buf, RP1_I2S_NPERIODS, sz) != 0)
		return (0);
	return (sc->buf->blksz);
}

static int
rp1_i2s_chan_trigger(kobj_t obj, void *data, int go)
{
	struct rp1_i2s_softc *sc;

	sc = data;
	switch (go) {
	case PCMTRIG_START:
		rp1_i2s_start(sc);
		break;
	case PCMTRIG_STOP:
	case PCMTRIG_ABORT:
		rp1_i2s_stop(sc);
		break;
	}
	return (0);
}

static uint32_t
rp1_i2s_chan_getptr(kobj_t obj, void *data)
{
	struct rp1_i2s_softc *sc;
	uint32_t pos;

	sc = data;
	mtx_lock_spin(&sc->mtx);
	pos = sc->ring_pos;
	mtx_unlock_spin(&sc->mtx);
	return (pos);
}

static struct pcmchan_caps *
rp1_i2s_chan_getcaps(kobj_t obj, void *data)
{
	static uint32_t formats[] = {
		SND_FORMAT(AFMT_S16_LE, 2, 0),
		SND_FORMAT(AFMT_S32_LE, 2, 0),
		0
	};
	static struct pcmchan_caps caps = { 32000, 96000, formats, 0 };

	return (&caps);
}

static kobj_method_t rp1_i2s_chan_methods[] = {
	KOBJMETHOD(channel_init,		rp1_i2s_chan_init),
	KOBJMETHOD(channel_free,		rp1_i2s_chan_free),
	KOBJMETHOD(channel_setformat,		rp1_i2s_chan_setformat),
	KOBJMETHOD(channel_setspeed,		rp1_i2s_chan_setspeed),
	KOBJMETHOD(channel_setblocksize,	rp1_i2s_chan_setblocksize),
	KOBJMETHOD(channel_trigger,		rp1_i2s_chan_trigger),
	KOBJMETHOD(channel_getptr,		rp1_i2s_chan_getptr),
	KOBJMETHOD(channel_getcaps,		rp1_i2s_chan_getcaps),
	KOBJMETHOD_END
};
CHANNEL_DECLARE(rp1_i2s_chan);

static int
rp1_i2s_mixer_init(struct snd_mixer *m)
{
	mix_setparentchild(m, SOUND_MIXER_VOLUME, SOUND_MASK_PCM);
	mix_setrealdev(m, SOUND_MIXER_VOLUME, SOUND_MIXER_NONE);
	mix_setdevs(m, SOUND_MASK_VOLUME | SOUND_MASK_PCM);
	return (0);
}

static int
rp1_i2s_mixer_set(struct snd_mixer *m, unsigned dev, unsigned left,
    unsigned right)
{
	return (0);
}

static uint32_t
rp1_i2s_mixer_setrecsrc(struct snd_mixer *m, uint32_t src)
{
	return (0);
}

static kobj_method_t rp1_i2s_mixer_methods[] = {
	KOBJMETHOD(mixer_init,		rp1_i2s_mixer_init),
	KOBJMETHOD(mixer_set,		rp1_i2s_mixer_set),
	KOBJMETHOD(mixer_setrecsrc,	rp1_i2s_mixer_setrecsrc),
	KOBJMETHOD_END
};
MIXER_DECLARE(rp1_i2s_mixer);

static int
rp1_i2s_pcm_probe(device_t dev)
{
	device_set_desc(dev, "RP1 DesignWare I2S audio");
	return (BUS_PROBE_DEFAULT);
}

static int
rp1_i2s_pcm_attach(device_t dev)
{
	struct rp1_i2s_softc *sc;
	char status[SND_STATUSLEN];
	int error;

	sc = device_get_softc(device_get_parent(dev));
	pcm_init(dev, sc);
	pcm_setflags(dev, pcm_getflags(dev) | SD_F_MPSAFE | SD_F_SOFTPCMVOL);
	snprintf(status, sizeof(status), "on %s",
	    device_get_nameunit(sc->dev));
	if (mixer_init(dev, &rp1_i2s_mixer_class, sc) != 0 ||
	    pcm_addchan(dev, PCMDIR_PLAY, &rp1_i2s_chan_class, sc) != 0 ||
	    pcm_register(dev, status) != 0) {
		pcm_unregister(dev);
		return (ENXIO);
	}

	error = bus_setup_intr(sc->dev, sc->irq_res,
	    INTR_TYPE_AV | INTR_MPSAFE, rp1_i2s_filter, NULL, sc,
	    &sc->intrhand);
	if (error != 0) {
		device_printf(dev, "cannot setup interrupt: %d\n", error);
		pcm_unregister(dev);
		return (error);
	}
	return (0);
}

static int
rp1_i2s_pcm_detach(device_t dev)
{
	return (pcm_unregister(dev));
}

static device_method_t rp1_i2s_pcm_methods[] = {
	DEVMETHOD(device_probe,		rp1_i2s_pcm_probe),
	DEVMETHOD(device_attach,	rp1_i2s_pcm_attach),
	DEVMETHOD(device_detach,	rp1_i2s_pcm_detach),
	DEVMETHOD_END
};

static driver_t rp1_i2s_pcm_driver = {
	"pcm",
	rp1_i2s_pcm_methods,
	PCM_SOFTC_SIZE,
};
DRIVER_MODULE(rp1_i2s_pcm, rp1_i2s, rp1_i2s_pcm_driver, 0, 0);
MODULE_DEPEND(rp1_i2s_pcm, sound, 1, 1, 1);

static int
rp1_i2s_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "snps,designware-i2s"))
		return (ENXIO);

	device_set_desc(dev, "RP1 DesignWare I2S controller");
	return (BUS_PROBE_DEFAULT);
}

static void
rp1_i2s_release(struct rp1_i2s_softc *sc)
{
	taskqueue_free(sc->tq);
	if (sc->clk != NULL) {
		clk_disable(sc->clk);
		clk_release(sc->clk);
	}
	if (sc->irq_res != NULL)
		bus_release_resource(sc->dev, SYS_RES_IRQ, 0, sc->irq_res);
	if (sc->mem_res != NULL)
		bus_release_resource(sc->dev, SYS_RES_MEMORY, 0, sc->mem_res);
	mtx_destroy(&sc->mtx);
}

static int
rp1_i2s_attach(device_t dev)
{
	struct rp1_i2s_softc *sc;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid *tree;
	int error, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	mtx_init(&sc->mtx, device_get_nameunit(dev), NULL, MTX_SPIN);
	TASK_INIT(&sc->start_task, 0, rp1_i2s_start_task, sc);
	TASK_INIT(&sc->period_task, 0, rp1_i2s_period_task, sc);
	sc->tq = taskqueue_create_fast("rp1_i2s", M_WAITOK,
	    taskqueue_thread_enqueue, &sc->tq);
	error = taskqueue_start_threads(&sc->tq, 1, PI_AV, "%s taskq",
	    device_get_nameunit(dev));
	if (error != 0)
		goto fail;

	rid = 0;
	sc->mem_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (sc->mem_res == NULL) {
		device_printf(dev, "cannot allocate memory resource\n");
		error = ENXIO;
		goto fail;
	}

	rid = 0;
	sc->irq_res = bus_alloc_resource_any(dev, SYS_RES_IRQ, &rid, RF_ACTIVE);
	if (sc->irq_res == NULL) {
		device_printf(dev, "cannot allocate interrupt resource\n");
		error = ENXIO;
		goto fail;
	}

	error = clk_get_by_ofw_index(dev, 0, 0, &sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot get clock: %d\n", error);
		sc->clk = NULL;
		goto fail;
	}
	error = clk_enable(sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot enable clock: %d\n", error);
		clk_release(sc->clk);
		sc->clk = NULL;
		goto fail;
	}

	sc->comp_version = rp1_i2s_read(sc, I2S_COMP_VERSION);
	sc->comp_param1 = rp1_i2s_read(sc, I2S_COMP_PARAM_1);
	sc->fifo_depth = COMP1_FIFO_DEPTH(sc->comp_param1);
	if ((sc->comp_param1 & COMP1_MODE_EN) == 0 ||
	    (sc->comp_param1 & COMP1_TX_ENABLED) == 0) {
		device_printf(dev, "only playback with the clocks of this "
		    "controller is supported\n");
		error = ENXIO;
		goto fail;
	}
	rp1_i2s_hw_stop(sc);

	error = fdt_pinctrl_configure_by_name(dev, "default");
	if (error != 0 && error != ENOENT)
		device_printf(dev, "cannot configure the pins: %d\n", error);

	if (device_add_child(dev, "pcm", DEVICE_UNIT_ANY) == NULL) {
		error = ENXIO;
		goto fail;
	}

	ctx = device_get_sysctl_ctx(dev);
	tree = device_get_sysctl_tree(dev);
	SYSCTL_ADD_U32(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "fifo_depth",
	    CTLFLAG_RD, &sc->fifo_depth, 0, "TX FIFO depth (frames)");
	SYSCTL_ADD_U32(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "comp_version",
	    CTLFLAG_RD, &sc->comp_version, 0, "Version of the controller");
	SYSCTL_ADD_U32(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "comp_param1",
	    CTLFLAG_RD, &sc->comp_param1, 0, "Features of the controller");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "irq_count",
	    CTLFLAG_RD, &sc->irq_count, 0, "Number of interrupts");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "overruns",
	    CTLFLAG_RD, &sc->overruns, 0, "Number of TX FIFO overruns");

	bus_attach_children(dev);
	return (0);

fail:
	rp1_i2s_release(sc);
	return (error);
}

static int
rp1_i2s_detach(device_t dev)
{
	struct rp1_i2s_softc *sc;
	int error;

	/* This fails while the device is in use.  It stops the channel. */
	error = bus_generic_detach(dev);
	if (error != 0)
		return (error);
	sc = device_get_softc(dev);
	rp1_i2s_release(sc);
	return (0);
}

static device_method_t rp1_i2s_methods[] = {
	DEVMETHOD(device_probe,		rp1_i2s_probe),
	DEVMETHOD(device_attach,	rp1_i2s_attach),
	DEVMETHOD(device_detach,	rp1_i2s_detach),
	DEVMETHOD_END
};

DEFINE_CLASS_0(rp1_i2s, rp1_i2s_driver, rp1_i2s_methods,
    sizeof(struct rp1_i2s_softc));
DRIVER_MODULE(rp1_i2s, simplebus, rp1_i2s_driver, 0, 0);
MODULE_VERSION(rp1_i2s, 1);
