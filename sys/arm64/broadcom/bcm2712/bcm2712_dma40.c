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
 * 40-bit DMA channels of the BCM2712.  Cyclic transfers from memory to a device
 * and copies of memory are supported.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm64/broadcom/bcm2712/bcm2712_dma40.h>

#define	DMA40_CHAN_SIZE		0x100
#define	DMA40_NCHANS		16

#define	DMA40_CS		0x00
#define	 DMA40_CS_ACTIVE	(1 << 0)
#define	 DMA40_CS_END		(1 << 1)	/* Write 1 to clear */
#define	 DMA40_CS_INT		(1 << 2)	/* Write 1 to clear */
#define	 DMA40_CS_PROT		(3 << 8)
#define	 DMA40_CS_ERR		(1 << 10)
#define	 DMA40_CS_TRANSACTIONS	(1 << 25)	/* Some are outstanding */
#define	 DMA40_CS_WAIT_WRITES	(1 << 28)	/* At the end of a block */
#define	DMA40_CB		0x04
#define	DMA40_DEBUG		0x0c
#define	 DMA40_DEBUG_RESET	(1 << 23)
#define	DMA40_SRC		0x14

#define	DMA40_TI_INTEN		(1 << 0)
#define	DMA40_TI_WAIT_RESP	(1 << 2)
#define	DMA40_TI_PERMAP_SHIFT	9
#define	DMA40_TI_D_DREQ		(1 << 15)

/* Fields of srci and dsti, the low byte has the address bits 39:32. */
#define	DMA40_INFO_BURST(n)	(((n) - 1) << 8)
#define	DMA40_INFO_INC		(1 << 12)
#define	DMA40_INFO_SIZE_128	(2 << 13)

/* The specifier in the device tree, QoS is at the same place as in CS. */
#define	DMA40_SPEC_DREQ_MASK	0x1f
#define	DMA40_SPEC_QOS_MASK	0x00ff0000
#define	DMA40_SPEC_WIDE_SRC	(1 << 24)
#define	DMA40_SPEC_WIDE_DST	(1 << 25)
#define	DMA40_SPEC_NO_WAIT_RESP	(1 << 27)
#define	DMA40_SPEC_BURST	(1 << 30)

struct bcm_dma40_cb {
	uint32_t	ti;
	uint32_t	src;
	uint32_t	srci;
	uint32_t	dst;
	uint32_t	dsti;
	uint32_t	len;
	uint32_t	next;
	uint32_t	reserved;
};
CTASSERT(sizeof(struct bcm_dma40_cb) == 32);

/* The registers have the address of a control block without 5 zero bits. */
#define	DMA40_CB_SHIFT		5
#define	DMA40_MAXADDR		((1UL << (32 + DMA40_CB_SHIFT)) - 1)

#define	DMA40_STOP_TIMEOUT_US	1000

/* Adjacent blocks of a copy are combined up to this size. */
#define	DMA40_COPY_BLOCK	(32 * 1024)
#define	DMA40_COPY_INFO		(DMA40_INFO_INC | DMA40_INFO_SIZE_128 |	\
				    DMA40_INFO_BURST(16))

struct bcm_dma40_softc;

struct bcm_dma40_chan {
	struct bcm_dma40_softc	*sc;
	u_int			num;
	bool			used;
	bool			running;
	struct resource		*irq;
	int			irq_rid;
	void			*cookie;
	bcm_dma40_cb_t		*cb;
	void			*arg;
	uint32_t		cs;	/* Constant bits of the register */
	/* The ring, followed by the control blocks */
	bus_dma_tag_t		tag;
	bus_dmamap_t		map;
	void			*ring;
	bus_addr_t		busaddr;
	uint32_t		size;	/* Of the ring, 0 for copies */
	/* Copies: the last block is written when the next one is known. */
	u_int			maxblocks;	/* 0 if this is cyclic */
	u_int			nblocks;	/* With the last one */
	vm_paddr_t		last_src;
	vm_paddr_t		last_dst;
	uint32_t		last_len;
};

struct bcm_dma40_softc {
	device_t		dev;
	struct resource		*res;
	struct mtx		mtx;
	u_int			first;
	uint32_t		mask;	/* Channels that may be used */
	struct bcm_dma40_chan	chans[DMA40_NCHANS];
};

static uint32_t
bcm_dma40_read(struct bcm_dma40_chan *ch, bus_size_t reg)
{
	return (bus_read_4(ch->sc->res,
	    (ch->num - ch->sc->first) * DMA40_CHAN_SIZE + reg));
}

static void
bcm_dma40_write(struct bcm_dma40_chan *ch, bus_size_t reg, uint32_t val)
{
	bus_write_4(ch->sc->res,
	    (ch->num - ch->sc->first) * DMA40_CHAN_SIZE + reg, val);
}

static void
bcm_dma40_reset(struct bcm_dma40_chan *ch)
{
	int i;

	mtx_assert(&ch->sc->mtx, MA_OWNED);
	ch->running = false;

	bcm_dma40_write(ch, DMA40_CS,
	    bcm_dma40_read(ch, DMA40_CS) & ~(DMA40_CS_ACTIVE | DMA40_CS_INT));
	for (i = 0; i < DMA40_STOP_TIMEOUT_US; i++) {
		if ((bcm_dma40_read(ch, DMA40_CS) &
		    DMA40_CS_TRANSACTIONS) == 0)
			break;
		DELAY(1);
	}
	if (i == DMA40_STOP_TIMEOUT_US)
		device_printf(ch->sc->dev,
		    "channel %u: transfer does not end\n", ch->num);
	bcm_dma40_write(ch, DMA40_CS, DMA40_CS_PROT);
	bcm_dma40_write(ch, DMA40_DEBUG,
	    bcm_dma40_read(ch, DMA40_DEBUG) | DMA40_DEBUG_RESET);
}

static void
bcm_dma40_intr(void *arg)
{
	struct bcm_dma40_chan *ch;
	uint32_t cs, debug;

	ch = arg;
	mtx_lock(&ch->sc->mtx);
	cs = bcm_dma40_read(ch, DMA40_CS);
	if (!ch->running) {
		/* Raised before the stop.  ACTIVE would start it again. */
		bcm_dma40_write(ch, DMA40_CS, DMA40_CS_PROT | DMA40_CS_INT);
		mtx_unlock(&ch->sc->mtx);
		return;
	}
	if ((cs & DMA40_CS_ERR) != 0) {
		debug = bcm_dma40_read(ch, DMA40_DEBUG);
		bcm_dma40_write(ch, DMA40_CS, DMA40_CS_PROT | DMA40_CS_INT);
		bcm_dma40_reset(ch);
		mtx_unlock(&ch->sc->mtx);
		device_printf(ch->sc->dev,
		    "channel %u: error, cs %#x debug %#x\n", ch->num, cs,
		    debug);
		ch->cb(ch->arg, true);
		return;
	}
	if ((cs & DMA40_CS_INT) == 0) {
		mtx_unlock(&ch->sc->mtx);
		return;
	}
	if (ch->maxblocks != 0) {
		/* Only the last block has an interrupt. */
		ch->running = false;
		bcm_dma40_write(ch, DMA40_CS,
		    DMA40_CS_PROT | DMA40_CS_INT | DMA40_CS_END);
	} else
		bcm_dma40_write(ch, DMA40_CS,
		    ch->cs | DMA40_CS_ACTIVE | DMA40_CS_INT);
	mtx_unlock(&ch->sc->mtx);
	ch->cb(ch->arg, false);
}

static void
bcm_dma40_dmamap_cb(void *arg, bus_dma_segment_t *segs, int nseg, int error)
{
	if (error == 0)
		*(bus_addr_t *)arg = segs[0].ds_addr;
}

/* Memory for a ring of this size, and the control blocks */
static int
bcm_dma40_alloc_ring(struct bcm_dma40_chan *ch, uint32_t size, u_int ncbs)
{
	bus_size_t total;
	int error;

	ch->size = size;
	total = ch->size + ncbs * sizeof(struct bcm_dma40_cb);
	/* With the boundary the low half of an address gives the position. */
	error = bus_dma_tag_create(bus_get_dma_tag(ch->sc->dev), PAGE_SIZE,
	    1UL << 32, DMA40_MAXADDR, BUS_SPACE_MAXADDR, NULL, NULL, total, 1,
	    total, 0, NULL, NULL, &ch->tag);
	if (error != 0) {
		ch->tag = NULL;
		return (error);
	}
	error = bus_dmamem_alloc(ch->tag, &ch->ring,
	    BUS_DMA_WAITOK | BUS_DMA_COHERENT | BUS_DMA_ZERO, &ch->map);
	if (error != 0) {
		ch->ring = NULL;
		return (error);
	}
	ch->busaddr = 0;
	error = bus_dmamap_load(ch->tag, ch->map, ch->ring, total,
	    bcm_dma40_dmamap_cb, &ch->busaddr, BUS_DMA_NOWAIT);
	if (error == 0 && ch->busaddr == 0)
		error = ENOMEM;
	return (error);
}

static void
bcm_dma40_fill_cbs(struct bcm_dma40_chan *ch, uint32_t spec, vm_paddr_t dst,
    uint32_t period, u_int nperiods)
{
	struct bcm_dma40_cb *cb;
	bus_addr_t cbaddr, src;
	uint32_t dsti, srci, ti;
	u_int i;

	ti = DMA40_TI_INTEN | DMA40_TI_D_DREQ |
	    (spec & DMA40_SPEC_DREQ_MASK) << DMA40_TI_PERMAP_SHIFT;
	if ((spec & DMA40_SPEC_NO_WAIT_RESP) == 0)
		ti |= DMA40_TI_WAIT_RESP;
	srci = DMA40_INFO_INC;
	dsti = dst >> 32 & 0xff;
	if ((spec & DMA40_SPEC_WIDE_SRC) != 0)
		srci |= DMA40_INFO_SIZE_128;
	if ((spec & DMA40_SPEC_WIDE_DST) != 0)
		dsti |= DMA40_INFO_SIZE_128;
	if ((spec & DMA40_SPEC_BURST) != 0) {
		srci |= DMA40_INFO_BURST(4);
		dsti |= DMA40_INFO_BURST(4);
	}

	cb = (struct bcm_dma40_cb *)((char *)ch->ring + ch->size);
	cbaddr = ch->busaddr + ch->size;
	for (i = 0; i < nperiods; i++) {
		src = ch->busaddr + i * period;
		cb[i].ti = ti;
		cb[i].src = (uint32_t)src;
		cb[i].srci = srci | (src >> 32 & 0xff);
		cb[i].dst = (uint32_t)dst;
		cb[i].dsti = dsti;
		cb[i].len = period;
		cb[i].next = (cbaddr + (i + 1) % nperiods * sizeof(*cb)) >>
		    DMA40_CB_SHIFT;
		cb[i].reserved = 0;
	}
}

static struct bcm_dma40_chan *
bcm_dma40_get_chan(struct bcm_dma40_softc *sc, bcm_dma40_cb_t *cb, void *arg)
{
	struct bcm_dma40_chan *ch;
	u_int i;

	ch = NULL;
	mtx_lock(&sc->mtx);
	for (i = 0; i < DMA40_NCHANS; i++) {
		if ((sc->mask & 1U << i) != 0 && !sc->chans[i].used) {
			ch = &sc->chans[i];
			ch->used = true;
			break;
		}
	}
	mtx_unlock(&sc->mtx);
	if (ch != NULL) {
		ch->cb = cb;
		ch->arg = arg;
		ch->maxblocks = 0;
	}
	return (ch);
}

static int
bcm_dma40_init_chan(struct bcm_dma40_chan *ch)
{
	struct bcm_dma40_softc *sc;
	int error;

	sc = ch->sc;
	mtx_lock(&sc->mtx);
	bcm_dma40_reset(ch);
	mtx_unlock(&sc->mtx);

	ch->irq_rid = ch->num - sc->first;
	ch->irq = bus_alloc_resource_any(sc->dev, SYS_RES_IRQ, &ch->irq_rid,
	    RF_ACTIVE);
	if (ch->irq == NULL)
		return (ENXIO);
	error = bus_setup_intr(sc->dev, ch->irq, INTR_TYPE_AV | INTR_MPSAFE,
	    NULL, bcm_dma40_intr, ch, &ch->cookie);
	if (error != 0)
		ch->cookie = NULL;
	return (error);
}

int
bcm_dma40_alloc_cyclic(device_t dev, uint32_t spec, vm_paddr_t dst,
    uint32_t period, u_int nperiods, bcm_dma40_cb_t *cb, void *arg,
    struct bcm_dma40_chan **chp)
{
	struct bcm_dma40_chan *ch;
	int error;

	KASSERT(period % sizeof(struct bcm_dma40_cb) == 0 && nperiods > 1,
	    ("%s: bad ring %u * %u", __func__, nperiods, period));

	ch = bcm_dma40_get_chan(device_get_softc(dev), cb, arg);
	if (ch == NULL)
		return (EBUSY);
	ch->cs = DMA40_CS_PROT | (spec & DMA40_SPEC_QOS_MASK);

	error = bcm_dma40_alloc_ring(ch, period * nperiods, nperiods);
	if (error != 0)
		goto fail;
	bcm_dma40_fill_cbs(ch, spec, dst, period, nperiods);
	error = bcm_dma40_init_chan(ch);
	if (error != 0)
		goto fail;
	*chp = ch;
	return (0);

fail:
	bcm_dma40_free(ch);
	return (error);
}

int
bcm_dma40_alloc_copy(device_t dev, u_int maxblocks, bcm_dma40_cb_t *cb,
    void *arg, struct bcm_dma40_chan **chp)
{
	struct bcm_dma40_chan *ch;
	int error;

	KASSERT(maxblocks != 0, ("%s: no blocks", __func__));

	ch = bcm_dma40_get_chan(device_get_softc(dev), cb, arg);
	if (ch == NULL)
		return (EBUSY);
	/* With the lowest priority on the bus */
	ch->cs = DMA40_CS_PROT | DMA40_CS_WAIT_WRITES;
	ch->maxblocks = maxblocks;
	ch->nblocks = 0;

	error = bcm_dma40_alloc_ring(ch, 0, maxblocks);
	if (error != 0)
		goto fail;
	error = bcm_dma40_init_chan(ch);
	if (error != 0)
		goto fail;
	*chp = ch;
	return (0);

fail:
	bcm_dma40_free(ch);
	return (error);
}

void
bcm_dma40_free(struct bcm_dma40_chan *ch)
{
	struct bcm_dma40_softc *sc;

	sc = ch->sc;
	bcm_dma40_stop(ch);
	if (ch->cookie != NULL) {
		bus_teardown_intr(sc->dev, ch->irq, ch->cookie);
		ch->cookie = NULL;
	}
	if (ch->irq != NULL) {
		bus_release_resource(sc->dev, SYS_RES_IRQ, ch->irq_rid,
		    ch->irq);
		ch->irq = NULL;
	}
	if (ch->busaddr != 0) {
		bus_dmamap_unload(ch->tag, ch->map);
		ch->busaddr = 0;
	}
	if (ch->ring != NULL) {
		bus_dmamem_free(ch->tag, ch->ring, ch->map);
		ch->ring = NULL;
	}
	if (ch->tag != NULL) {
		bus_dma_tag_destroy(ch->tag);
		ch->tag = NULL;
	}
	mtx_lock(&sc->mtx);
	ch->used = false;
	mtx_unlock(&sc->mtx);
}

void *
bcm_dma40_ring(struct bcm_dma40_chan *ch)
{
	return (ch->ring);
}

void
bcm_dma40_sync(struct bcm_dma40_chan *ch)
{
	bus_dmamap_sync(ch->tag, ch->map, BUS_DMASYNC_PREWRITE);
}

void
bcm_dma40_start(struct bcm_dma40_chan *ch)
{
	bcm_dma40_sync(ch);
	mtx_lock(&ch->sc->mtx);
	KASSERT(!ch->running, ("%s: channel %u is running", __func__, ch->num));
	ch->running = true;
	bcm_dma40_write(ch, DMA40_CB,
	    (ch->busaddr + ch->size) >> DMA40_CB_SHIFT);
	bcm_dma40_write(ch, DMA40_CS, ch->cs | DMA40_CS_ACTIVE);
	mtx_unlock(&ch->sc->mtx);
}

void
bcm_dma40_stop(struct bcm_dma40_chan *ch)
{
	mtx_lock(&ch->sc->mtx);
	if (ch->running)
		bcm_dma40_reset(ch);
	mtx_unlock(&ch->sc->mtx);
}

uint32_t
bcm_dma40_position(struct bcm_dma40_chan *ch)
{
	uint32_t pos;

	pos = 0;
	mtx_lock(&ch->sc->mtx);
	if (ch->running) {
		pos = bcm_dma40_read(ch, DMA40_SRC) - (uint32_t)ch->busaddr;
		/*
		 * It may be the end of the ring, or anything before the first
		 * control block has been read.
		 */
		if (pos >= ch->size)
			pos = 0;
	}
	mtx_unlock(&ch->sc->mtx);
	return (pos);
}

void
bcm_dma40_copy_reset(struct bcm_dma40_chan *ch)
{
	KASSERT(ch->maxblocks != 0 && !ch->running,
	    ("%s: channel %u is cyclic or running", __func__, ch->num));
	ch->nblocks = 0;
}

/* Write the control block of the last block. */
static void
bcm_dma40_copy_flush(struct bcm_dma40_chan *ch, bool end)
{
	struct bcm_dma40_cb *cb;

	cb = (struct bcm_dma40_cb *)ch->ring + ch->nblocks - 1;
	cb->ti = end ? DMA40_TI_INTEN | DMA40_TI_WAIT_RESP : 0;
	cb->src = (uint32_t)ch->last_src;
	cb->srci = DMA40_COPY_INFO | (ch->last_src >> 32 & 0xff);
	cb->dst = (uint32_t)ch->last_dst;
	cb->dsti = DMA40_COPY_INFO | (ch->last_dst >> 32 & 0xff);
	cb->len = ch->last_len;
	cb->next = end ? 0 :
	    (ch->busaddr + ch->nblocks * sizeof(*cb)) >> DMA40_CB_SHIFT;
	cb->reserved = 0;
}

bool
bcm_dma40_copy_add(struct bcm_dma40_chan *ch, vm_paddr_t dst, vm_paddr_t src,
    uint32_t len)
{
	uint32_t n;

	while (len != 0) {
		/* The upper bits of an address do not change in a block. */
		n = MIN(len, DMA40_COPY_BLOCK);
		n = MIN(n, (1UL << 32) - (uint32_t)src);
		n = MIN(n, (1UL << 32) - (uint32_t)dst);
		if (ch->nblocks != 0 && (uint32_t)src != 0 &&
		    (uint32_t)dst != 0 &&
		    src == ch->last_src + ch->last_len &&
		    dst == ch->last_dst + ch->last_len &&
		    ch->last_len < DMA40_COPY_BLOCK) {
			n = MIN(n, DMA40_COPY_BLOCK - ch->last_len);
			ch->last_len += n;
		} else {
			if (ch->nblocks == ch->maxblocks)
				return (false);
			if (ch->nblocks != 0)
				bcm_dma40_copy_flush(ch, false);
			ch->nblocks++;
			ch->last_src = src;
			ch->last_dst = dst;
			ch->last_len = n;
		}
		src += n;
		dst += n;
		len -= n;
	}
	return (true);
}

void
bcm_dma40_copy_start(struct bcm_dma40_chan *ch)
{
	KASSERT(ch->nblocks != 0, ("%s: nothing to copy", __func__));
	bcm_dma40_copy_flush(ch, true);
	bcm_dma40_start(ch);
}

static int
bcm_dma40_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "brcm,bcm2712-dma"))
		return (ENXIO);
	/* The channels 0 to 5 are of an older type, but look the same here. */
	if ((bus_get_resource_start(dev, SYS_RES_MEMORY, 0) /
	    DMA40_CHAN_SIZE) % DMA40_NCHANS != 6)
		return (ENXIO);

	device_set_desc(dev, "BCM2712 40-bit DMA controller");
	return (BUS_PROBE_DEFAULT);
}

static int
bcm_dma40_attach(device_t dev)
{
	struct bcm_dma40_softc *sc;
	phandle_t node;
	u_int i, nchans;
	int rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	node = ofw_bus_get_node(dev);

	/* The firmware uses the other channels. */
	if (OF_getencprop(node, "brcm,dma-channel-mask", &sc->mask,
	    sizeof(sc->mask)) <= 0) {
		device_printf(dev, "cannot get channel mask\n");
		return (ENXIO);
	}
	rid = 0;
	sc->res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->res == NULL) {
		device_printf(dev, "cannot allocate memory resource\n");
		return (ENXIO);
	}
	sc->first = (rman_get_start(sc->res) / DMA40_CHAN_SIZE) % DMA40_NCHANS;
	nchans = MIN(rman_get_size(sc->res) / DMA40_CHAN_SIZE,
	    DMA40_NCHANS - sc->first);
	sc->mask &= ((1U << nchans) - 1) << sc->first;

	mtx_init(&sc->mtx, device_get_nameunit(dev), "bcm2712_dma40", MTX_DEF);
	for (i = 0; i < DMA40_NCHANS; i++) {
		sc->chans[i].sc = sc;
		sc->chans[i].num = i;
	}
	OF_device_register_xref(OF_xref_from_node(node), dev);
	return (0);
}

static device_method_t bcm_dma40_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		bcm_dma40_probe),
	DEVMETHOD(device_attach,	bcm_dma40_attach),

	DEVMETHOD_END
};

DEFINE_CLASS_0(bcm2712_dma40, bcm_dma40_driver, bcm_dma40_methods,
    sizeof(struct bcm_dma40_softc));
EARLY_DRIVER_MODULE(bcm2712_dma40, simplebus, bcm_dma40_driver, 0, 0,
    BUS_PASS_SUPPORTDEV + BUS_PASS_ORDER_MIDDLE);
MODULE_VERSION(bcm2712_dma40, 1);
