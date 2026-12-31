/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Vanilla Hsu
 */

/*
 * DMA of the Hailo-8.
 *
 * A program lends pages to the driver, the driver writes their addresses into
 * lists of descriptors, and the DMA engine of the chip reads those.  There are
 * two kinds of transfers:
 *
 *  - The firmware runs some channels alone, to configure the chip and to keep
 *    intermediate results in the memory of the host.  It learns the addresses
 *    of the lists from HAILO_OP_NETWORK_CONTEXT.
 *  - Input and output of the network.  The firmware starts the channel, and
 *    HAILO_IOC_LAUNCH tells the chip how many descriptors are ready.
 *
 * A Raspberry Pi 5 has no IOMMU for the card: nothing but this driver stops the
 * chip from writing to a page that belongs to someone else by now.  So a list
 * or a page is only given back when no transfer uses it, no list that the
 * firmware knows points to it, or when the chip has really stopped.  What a
 * network does inside the chip cannot be checked, therefore the device node is
 * for root only.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/memdesc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/rman.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_param.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_page.h>

#include <machine/bus.h>
#include <machine/cpufunc.h>
#include <machine/resource.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <dev/hailo/hailo_ioctl.h>
#include <dev/hailo/hailoreg.h>
#include <dev/hailo/hailovar.h>

#define	HAILO_STOP_TIMEOUT	500	/* ms */
#define	HAILO_LIST_BYTES_MAX	(256ul * 1024 * 1024)
#define	HAILO_LISTS_MAX		4096
#define	HAILO_BINDINGS_MAX	4096	/* Of a list */
#define	HAILO_BINDINGS_TOTAL	65536
#define	HAILO_TRANSFERS		128	/* Of a channel, power of 2 */

static u_long hailo_max_pinned;
SYSCTL_ULONG(_hw_hailo, OID_AUTO, max_pinned, CTLFLAG_RWTUN, &hailo_max_pinned,
    0, "Limit for the memory of programs in use for DMA, in pages, 0: half of "
    "the memory");

/* Pages of a program */
struct hailo_buffer {
	LIST_ENTRY(hailo_buffer) link;
	uint64_t	handle;
	pid_t		pid;		/* The address belongs to that one */
	vm_offset_t	start;		/* In the program */
	vm_size_t	size;
	uint32_t	direction;
	u_int		refs;		/* Transfers and bindings */
	bool		released;	/* By the program */
	int		count;		/* Pages */
	vm_page_t	*pages;
	bus_addr_t	*addr;
	bus_dmamap_t	*map;
	uint16_t	*busy;		/* Transfers from the chip, for a page */
};

/* A list points to a buffer after HAILO_IOC_PROGRAM. */
struct hailo_binding {
	LIST_ENTRY(hailo_binding) link;
	struct hailo_buffer *buffer;
	uint64_t	offset;
	uint32_t	start;
	uint32_t	count;
	bool		whole;		/* All descriptors, one after the other */
};

struct hailo_list {
	LIST_ENTRY(hailo_list) link;
	uint64_t	handle;
	uint32_t	count;
	uint32_t	page_size;
	bool		circular;
	bool		loaded;		/* The firmware knows the address */
	bool		released;	/* By the program */
	bool		launched;	/* The program runs it, not the chip */
	u_int		refs;		/* Transfers */
	u_int		nbindings;
	LIST_HEAD(, hailo_binding) bindings;
	bus_size_t	bytes;
	bus_dma_tag_t	tag;
	bus_dmamap_t	map;
	bus_addr_t	addr;
	struct hailo_desc *desc;
};

struct hailo_transfer {
	struct hailo_list *list;
	uint32_t	first;
	uint32_t	last[HAILO_IF_BUFFERS];
	int		count;		/* Buffers */
	bool		debug;
	bool		bind;		/* Has written the addresses */
	bool		input;
	struct {
		struct hailo_buffer *buffer;
		uint64_t	offset;
		uint32_t	size;
	} part[HAILO_IF_BUFFERS];
};

struct hailo_channel {
	struct hailo_list *list;	/* Of the first transfer */
	uint32_t	ready;		/* Descriptors */
	uint32_t	done;
	u_int		tail, head;
	struct hailo_transfer ring[HAILO_TRANSFERS];
};

/* Not done when its channel was disabled: it may still run. */
struct hailo_orphan {
	LIST_ENTRY(hailo_orphan) link;
	int		channel;
	struct hailo_transfer transfer;
};

static inline uint32_t
vdma_read(struct hailo_softc *sc, int ch, bus_size_t reg)
{
	return (bus_read_4(sc->vdma, HAILO_CHANNEL_HOST(ch) + reg));
}

static inline struct hailo_transfer *
hailo_transfer(struct hailo_channel *c, u_int n)
{
	return (&c->ring[n % HAILO_TRANSFERS]);
}

static bool
hailo_channel_active(struct hailo_softc *sc, int ch)
{
	return ((vdma_read(sc, ch, HAILO_CHANNEL_CONTROL) &
	    HAILO_CHANNEL_ACTIVE) != 0);
}

/* True if no channel is active, and none of them moves. */
static bool
hailo_dma_quiet(struct hailo_softc *sc)
{
	uint32_t done[HAILO_CHANNELS];
	int ch, pass;

	if (!hailo_present(sc))
		return (false);
	for (pass = 0; pass < 2; pass++) {
		if (pass != 0)
			pause_sbt("hailoq", SBT_1MS, 0, 0);
		for (ch = 0; ch < HAILO_CHANNELS; ch++) {
			if (hailo_channel_active(sc, ch))
				return (false);
			if (pass == 0)
				done[ch] = vdma_read(sc, ch, HAILO_CHANNEL_DONE);
			else if (done[ch] != vdma_read(sc, ch,
			    HAILO_CHANNEL_DONE))
				return (false);
		}
	}
	return (true);
}

/* Which channels are active, a bit for each */
static uint32_t
hailo_active_channels(struct hailo_softc *sc)
{
	uint32_t active;
	int ch;

	active = 0;
	for (ch = 0; ch < HAILO_CHANNELS; ch++)
		if (hailo_channel_active(sc, ch))
			active |= 1u << ch;
	return (active);
}

/* For a look at the card: which channels are active */
static int
hailo_sysctl_channels(SYSCTL_HANDLER_ARGS)
{
	struct hailo_softc *sc = arg1;
	uint32_t active;

	/* Not while the DMA is stopped by force */
	sx_slock(&sc->dma_lock);
	if (!hailo_present(sc)) {
		sx_sunlock(&sc->dma_lock);
		return (ENXIO);
	}
	active = hailo_active_channels(sc);
	sx_sunlock(&sc->dma_lock);
	return (sysctl_handle_32(oidp, &active, 0, req));
}

void
hailo_dma_sysctls(struct hailo_softc *sc, struct sysctl_oid_list *top)
{
	struct sysctl_ctx_list *ctx = &sc->sysctl_ctx;

	SYSCTL_ADD_PROC(ctx, top, OID_AUTO, "channels",
	    CTLTYPE_U32 | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    hailo_sysctl_channels, "IU", "Active DMA channels, a bit for each");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "transfers", CTLFLAG_RD,
	    &sc->transfers, 0, "DMA transfers that programs have started");
	SYSCTL_ADD_ULONG(ctx, top, OID_AUTO, "pinned", CTLFLAG_RD,
	    &sc->pinned, "Memory of programs in use for DMA, in pages");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "buffers", CTLFLAG_RD,
	    &sc->buffer_count, 0, "Buffers of programs in use for DMA");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "lists", CTLFLAG_RD,
	    &sc->list_count, 0, "Lists of descriptors for DMA");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "network_resets", CTLFLAG_RD,
	    &sc->network_resets, 0,
	    "Second attempts to stop the DMA, by the firmware");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "forced_stops", CTLFLAG_RD,
	    &sc->forced_stops, 0, "Resets because the DMA did not stop");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "channel_stops", CTLFLAG_RD,
	    &sc->channel_stops, 0,
	    "Channels had to be stopped without the firmware");
}

static uint64_t
hailo_new_handle(struct hailo_softc *sc)
{
	return (++sc->last_handle);
}

/*
 * Buffers.  The chip does not see the caches of the CPU.  Every page has its
 * own map, so that a sync does not touch the pages next to a transfer: the CPU
 * can use those, and to invalidate them would lose what it wrote.  In the page
 * itself that can happen, see struct hailo_if_map.
 */

static void
hailo_page_addr(void *arg, bus_dma_segment_t *segs, int nseg, int error)
{
	if (error == 0)
		*(bus_addr_t *)arg = segs[0].ds_addr;
}

static void
hailo_buffer_to_cpu(struct hailo_softc *sc, struct hailo_buffer *b,
    uint64_t offset, uint64_t size)
{
	uint64_t i;

	MPASS(offset <= b->size && size <= b->size - offset);

	if (b->direction == HAILO_IF_TO_CHIP || size == 0)
		return;
	for (i = offset >> PAGE_SHIFT; i <= (offset + size - 1) >> PAGE_SHIFT;
	    i++)
		bus_dmamap_sync(sc->page_tag, b->map[i], BUS_DMASYNC_POSTREAD);
}

/*
 * Write back for both directions: PREREAD alone would throw away what is in the
 * cache, and a program could then see what the page contained before.  But not
 * if the chip is writing to the page: with a bounce page this would replace the
 * data that is there already.
 */
static void
hailo_buffer_to_chip(struct hailo_softc *sc, struct hailo_buffer *b,
    uint64_t offset, uint64_t size)
{
	uint64_t i;

	MPASS(offset <= b->size && size <= b->size - offset);

	if (size == 0)
		return;
	for (i = offset >> PAGE_SHIFT; i <= (offset + size - 1) >> PAGE_SHIFT;
	    i++)
		bus_dmamap_sync(sc->page_tag, b->map[i],
		    b->busy != NULL && b->busy[i] != 0 ? BUS_DMASYNC_PREREAD :
		    BUS_DMASYNC_PREREAD | BUS_DMASYNC_PREWRITE);
}

/* The chip starts, or has stopped, to write to that part. */
static void
hailo_buffer_busy(struct hailo_buffer *b, uint64_t offset, uint64_t size,
    int change)
{
	uint64_t i;

	for (i = offset >> PAGE_SHIFT; i <= (offset + size - 1) >> PAGE_SHIFT;
	    i++)
		b->busy[i] += change;
}

static void
hailo_buffer_free(struct hailo_softc *sc, struct hailo_buffer *b)
{
	int i;

	MPASS(b->refs == 0);

	for (i = 0; i < b->count; i++) {
		if (b->map[i] == NULL)
			break;
		if (b->addr[i] != 0)
			bus_dmamap_unload(sc->page_tag, b->map[i]);
		bus_dmamap_destroy(sc->page_tag, b->map[i]);
	}
	/* The VM system does not notice what the chip writes. */
	if (b->direction != HAILO_IF_TO_CHIP)
		for (i = 0; i < b->count; i++)
			if (vm_page_all_valid(b->pages[i]))	/* Truncated? */
				vm_page_dirty(b->pages[i]);
	vm_page_unhold_pages(b->pages, b->count);
	free(b->busy, M_HAILO);
	free(b->map, M_HAILO);
	free(b->addr, M_HAILO);
	free(b->pages, M_HAILO);
	free(b, M_HAILO);
}

static void
hailo_buffer_reap(struct hailo_softc *sc, struct hailo_buffer *b)
{
	sx_assert(&sc->dma_lock, SA_XLOCKED);

	if (!b->released || b->refs != 0)
		return;
	LIST_REMOVE(b, link);
	sc->pinned -= b->count;
	sc->buffer_count--;
	hailo_buffer_free(sc, b);
}

static void
hailo_buffer_rele(struct hailo_softc *sc, struct hailo_buffer *b)
{
	MPASS(b->refs > 0);
	b->refs--;
	hailo_buffer_reap(sc, b);
}

static struct hailo_buffer *
hailo_buffer_find(struct hailo_softc *sc, uint64_t handle)
{
	struct hailo_buffer *b;

	LIST_FOREACH(b, &sc->buffers, link)
		if (b->handle == handle && !b->released)
			return (b);
	return (NULL);
}

static int
hailo_buffer_load(struct hailo_softc *sc, struct hailo_buffer *b)
{
	struct memdesc mem;
	vm_size_t len;
	int error, i;

	for (i = 0; i < b->count; i++) {
		error = bus_dmamap_create(sc->page_tag, 0, &b->map[i]);
		if (error != 0) {
			b->map[i] = NULL;
			return (error);
		}
		/* Leave the rest of the last page to the program. */
		len = MIN(b->size - ptoa((vm_size_t)i), PAGE_SIZE);
		len = roundup2(len, (vm_size_t)dcache_line_size);
		mem = memdesc_vmpages(&b->pages[i], len, 0);
		error = bus_dmamap_load_mem(sc->page_tag, b->map[i], &mem,
		    hailo_page_addr, &b->addr[i], BUS_DMA_NOWAIT);
		if (error != 0)
			return (error);
		if (b->addr[i] == 0)
			return (EIO);
	}
	hailo_buffer_to_chip(sc, b, 0, b->size);
	return (0);
}

static int
hailo_buffer_pin(struct hailo_buffer *b)
{
	vm_map_t map = &curproc->p_vmspace->vm_map;
	int error, i, n;

	/*
	 * Ask for write access also for input: a page that is shared since a
	 * fork(2) gets its copy now and not after its address is known.
	 */
	error = vm_fault_hold_pages(map, b->start, b->size,
	    VM_PROT_READ | VM_PROT_WRITE, b->pages, b->count, &n);
	if (error != 0 && b->direction == HAILO_IF_TO_CHIP)
		error = vm_fault_hold_pages(map, b->start, b->size,
		    VM_PROT_READ, b->pages, b->count, &n);
	if (error != 0)
		return (EFAULT);
	MPASS(n == b->count);
	for (i = 0; i < n; i++) {
		if ((b->pages[i]->flags & PG_FICTITIOUS) != 0 ||
		    (b->pages[i]->oflags & VPO_UNMANAGED) != 0) {
			vm_page_unhold_pages(b->pages, n);
			return (EFAULT);
		}
	}
	return (0);
}

static int
hailo_ioctl_map(struct hailo_softc *sc, struct hailo_if_map *m)
{
	struct hailo_buffer *b;
	u_long limit;
	uint64_t count;
	int error;

	if (m->type != 0)
		return (EOPNOTSUPP);
	if (m->direction > HAILO_IF_FROM_CHIP || m->size == 0 ||
	    (m->addr & PAGE_MASK) != 0 || m->addr + m->size < m->addr)
		return (EINVAL);
	limit = hailo_max_pinned != 0 ? hailo_max_pinned :
	    (u_long)physmem / 2;
	count = howmany(m->size, PAGE_SIZE);
	/* The lengths of transfers have 32 bits. */
	if (sc->pinned >= limit || count > limit - sc->pinned ||
	    m->size > UINT32_MAX)
		return (ENOMEM);

	b = malloc(sizeof(*b), M_HAILO, M_WAITOK | M_ZERO);
	b->pid = curproc->p_pid;
	b->start = m->addr;
	b->size = m->size;
	b->direction = m->direction;
	b->count = count;
	b->pages = mallocarray(count, sizeof(*b->pages), M_HAILO,
	    M_WAITOK | M_ZERO);
	b->addr = mallocarray(count, sizeof(*b->addr), M_HAILO,
	    M_WAITOK | M_ZERO);
	b->map = mallocarray(count, sizeof(*b->map), M_HAILO,
	    M_WAITOK | M_ZERO);
	if (b->direction != HAILO_IF_TO_CHIP)
		b->busy = mallocarray(count, sizeof(*b->busy), M_HAILO,
		    M_WAITOK | M_ZERO);
	error = hailo_buffer_pin(b);
	if (error != 0) {
		b->count = 0;
		hailo_buffer_free(sc, b);
		return (error);
	}
	error = hailo_buffer_load(sc, b);
	if (error != 0) {
		hailo_buffer_free(sc, b);
		return (error);
	}
	b->handle = hailo_new_handle(sc);
	LIST_INSERT_HEAD(&sc->buffers, b, link);
	sc->pinned += count;
	sc->buffer_count++;
	m->handle = b->handle;
	return (0);
}

static int
hailo_ioctl_unmap(struct hailo_softc *sc, struct hailo_if_handle *h)
{
	struct hailo_buffer *b;

	b = hailo_buffer_find(sc, h->handle);
	if (b == NULL)
		return (EINVAL);
	/* It can be in use, then the pages stay for now. */
	b->released = true;
	hailo_buffer_reap(sc, b);
	return (0);
}

static int
hailo_ioctl_sync(struct hailo_softc *sc, struct hailo_if_sync *s)
{
	struct hailo_buffer *b;

	b = hailo_buffer_find(sc, s->handle);
	if (b == NULL || s->type > HAILO_IF_SYNC_CHIP || s->offset > b->size ||
	    s->size > b->size - s->offset)
		return (EINVAL);
	if (s->type == HAILO_IF_SYNC_CPU)
		hailo_buffer_to_cpu(sc, b, s->offset, s->size);
	else
		hailo_buffer_to_chip(sc, b, s->offset, s->size);
	return (0);
}

/*
 * Lists of descriptors.
 */

static void
hailo_unbind(struct hailo_softc *sc, struct hailo_list *l,
    struct hailo_binding *n)
{
	LIST_REMOVE(n, link);
	l->nbindings--;
	sc->binding_count--;
	hailo_buffer_rele(sc, n->buffer);
	free(n, M_HAILO);
}

static void
hailo_list_free(struct hailo_softc *sc, struct hailo_list *l)
{
	struct hailo_binding *n;
	int ch;

	MPASS(l->refs == 0);

	for (ch = 0; ch < HAILO_CHANNELS; ch++)
		if (sc->channels[ch] != NULL && sc->channels[ch]->list == l)
			sc->channels[ch]->list = NULL;
	while ((n = LIST_FIRST(&l->bindings)) != NULL)
		hailo_unbind(sc, l, n);
	if (l->addr != 0)
		bus_dmamap_unload(l->tag, l->map);
	if (l->desc != NULL)
		bus_dmamem_free(l->tag, l->desc, l->map);
	if (l->tag != NULL)
		bus_dma_tag_destroy(l->tag);
	free(l, M_HAILO);
}

static void
hailo_list_reap(struct hailo_softc *sc, struct hailo_list *l)
{
	sx_assert(&sc->dma_lock, SA_XLOCKED);

	if (!l->released || l->loaded || l->refs != 0)
		return;
	LIST_REMOVE(l, link);
	sc->list_bytes -= l->bytes;
	sc->list_count--;
	hailo_list_free(sc, l);
}

static struct hailo_list *
hailo_list_find(struct hailo_softc *sc, uint64_t handle)
{
	struct hailo_list *l;

	LIST_FOREACH(l, &sc->lists, link)
		if (l->handle == handle && !l->released)
			return (l);
	return (NULL);
}

static int
hailo_ioctl_list(struct hailo_softc *sc, struct hailo_if_list *p)
{
	struct hailo_list *l;
	int error;

	if (p->count < 2 || p->count > HAILO_DESC_MAX ||
	    p->page_size < HAILO_DESC_PAGE_MIN ||
	    p->page_size > sc->max_page_size || !powerof2(p->page_size) ||
	    p->circular > 1 || (p->circular != 0 && !powerof2(p->count)))
		return (EINVAL);

	l = malloc(sizeof(*l), M_HAILO, M_WAITOK | M_ZERO);
	LIST_INIT(&l->bindings);
	l->count = p->count;
	l->page_size = p->page_size;
	l->circular = p->circular != 0;
	l->bytes = roundup2(l->count * sizeof(struct hailo_desc),
	    HAILO_LIST_ALIGN);
	if (sc->list_count >= HAILO_LISTS_MAX ||
	    sc->list_bytes + l->bytes > HAILO_LIST_BYTES_MAX) {
		free(l, M_HAILO);
		return (ENOBUFS);
	}
	/*
	 * BUS_DMA_COHERENT belongs to the memory, not to the tag: a tag with it
	 * says that the bus is coherent, and the memory would be cached.
	 */
	error = bus_dma_tag_create(bus_get_dma_tag(sc->dev), HAILO_LIST_ALIGN,
	    0, BUS_SPACE_MAXADDR, BUS_SPACE_MAXADDR, NULL, NULL, l->bytes, 1,
	    l->bytes, 0, NULL, NULL, &l->tag);
	if (error == 0) {
		error = bus_dmamem_alloc(l->tag, (void **)&l->desc,
		    BUS_DMA_WAITOK | BUS_DMA_COHERENT | BUS_DMA_ZERO, &l->map);
		if (error != 0)
			l->desc = NULL;
	}
	if (error == 0)
		error = bus_dmamap_load(l->tag, l->map, l->desc, l->bytes,
		    hailo_page_addr, &l->addr, BUS_DMA_NOWAIT);
	if (error == 0 && (l->addr == 0 ||
	    (l->addr & (HAILO_LIST_ALIGN - 1)) != 0))
		error = EIO;
	if (error != 0) {
		hailo_list_free(sc, l);
		/* The library tries a shorter list then. */
		return (error == ENOMEM ? ENOBUFS : error);
	}
	bus_dmamap_sync(l->tag, l->map,
	    BUS_DMASYNC_PREREAD | BUS_DMASYNC_PREWRITE);
	l->handle = hailo_new_handle(sc);
	LIST_INSERT_HEAD(&sc->lists, l, link);
	sc->list_bytes += l->bytes;
	sc->list_count++;
	p->handle = l->handle;
	return (0);
}

static int
hailo_ioctl_list_free(struct hailo_softc *sc, struct hailo_if_handle *h)
{
	struct hailo_list *l;

	l = hailo_list_find(sc, h->handle);
	if (l == NULL)
		return (EINVAL);
	l->released = true;
	hailo_list_reap(sc, l);
	return (0);
}

/* Place of descriptor "d", counted from "start" on */
static inline uint32_t
hailo_distance(const struct hailo_list *l, uint32_t start, uint32_t d)
{
	return ((d + l->count - start) % l->count);
}

/* Descriptors [start, start + count) get new contents. */
static void
hailo_list_overwrite(struct hailo_softc *sc, struct hailo_list *l,
    uint32_t start, uint32_t count, const struct hailo_binding *except)
{
	struct hailo_binding *n, *next;
	uint32_t off;

	LIST_FOREACH_SAFE(n, &l->bindings, link, next) {
		if (n == except)
			continue;
		off = hailo_distance(l, start, n->start);
		if (off >= count &&
		    hailo_distance(l, n->start, start) >= n->count)
			continue;
		/*
		 * The firmware may have a list that it runs alone in use at
		 * any time, so keep the pages until it forgets the list.
		 */
		if (off + n->count <= count && (l->launched || !l->loaded))
			hailo_unbind(sc, l, n);
		else
			n->whole = false;
	}
}

/*
 * The buffer that [start, start + count) is still bound to, and the offset in
 * it.  All of the descriptors but the last one are for a full page.
 */
static struct hailo_buffer *
hailo_list_bound(struct hailo_list *l, uint32_t start, uint32_t count,
    uint64_t *offset)
{
	struct hailo_binding *n;
	uint32_t off;

	LIST_FOREACH(n, &l->bindings, link) {
		off = hailo_distance(l, n->start, start);
		if (n->whole && off < n->count && count <= n->count - off) {
			*offset = n->offset + (uint64_t)off * l->page_size;
			return (n->buffer);
		}
	}
	return (NULL);
}

static bool
hailo_transfer_uses(const struct hailo_transfer *t, const struct hailo_list *l,
    uint32_t start, uint32_t count)
{
	return (t->list == l && (hailo_distance(l, start, t->first) < count ||
	    hailo_distance(l, t->first, start) <=
	    hailo_distance(l, t->first, t->last[t->count - 1])));
}

/* Does a transfer use one of [start, start + count)? */
static bool
hailo_list_busy(struct hailo_softc *sc, struct hailo_list *l, uint32_t start,
    uint32_t count)
{
	struct hailo_channel *c;
	struct hailo_orphan *o;
	u_int i;
	int ch;

	if (l->refs == 0)
		return (false);
	LIST_FOREACH(o, &sc->orphans, link)
		if (hailo_transfer_uses(&o->transfer, l, start, count))
			return (true);
	for (ch = 0; ch < HAILO_CHANNELS; ch++) {
		c = sc->channels[ch];
		if (c == NULL)
			continue;
		for (i = c->tail; i != c->head; i++)
			if (hailo_transfer_uses(hailo_transfer(c, i), l, start,
			    count))
				return (true);
	}
	return (false);
}

static uint32_t
hailo_int_flags(uint32_t who, bool debug)
{
	uint32_t flags;

	flags = debug ? HAILO_DESC_STATUS : 0;
	if (who == 0)
		return (flags);
	flags |= HAILO_DESC_INT_DONE | HAILO_DESC_INT_ERR;
	if ((who & HAILO_IF_INT_CHIP) != 0)
		flags |= HAILO_DESC_INT_CHIP;
	if ((who & HAILO_IF_INT_HOST) != 0)
		flags |= HAILO_DESC_INT_HOST;
	return (flags);
}

static inline uint32_t
hailo_desc_control(uint32_t size, uint32_t flags)
{
	return (htole32(size << HAILO_DESC_SIZE_S | HAILO_DESC_VALID | flags));
}

/*
 * Write the descriptors for a part of a buffer.  The caller has checked that it
 * fits.  A page of a descriptor never crosses a page of memory: both the start
 * and the size of it are aligned.
 */
static void
hailo_program(struct hailo_list *l, uint32_t start, struct hailo_buffer *b,
    uint64_t offset, uint32_t size, uint32_t stride, uint32_t flags)
{
	struct hailo_desc *d;
	bus_addr_t addr;
	uint32_t i;

	for (i = start; size > 0; i = (i + 1) % l->count) {
		d = &l->desc[i];
		addr = b->addr[offset >> PAGE_SHIFT] + (offset & PAGE_MASK);
		d->addr_lo = htole32((uint32_t)addr);
		d->addr_hi = htole32(addr >> 32);
		d->status = 0;
		if (size > l->page_size) {
			d->control = hailo_desc_control(stride, 0);
			offset += l->page_size;
			size -= l->page_size;
		} else {
			d->control = hailo_desc_control(size == l->page_size ?
			    stride : size, flags);
			size = 0;
		}
	}
}

/* Only the sizes and the interrupts.  "last" is the last descriptor. */
static void
hailo_program_last(struct hailo_list *l, uint32_t last, uint32_t size,
    uint32_t flags)
{
	l->desc[last].status = 0;
	l->desc[last].control = hailo_desc_control(
	    size - rounddown2(size - 1, l->page_size), flags);
}

static int
hailo_ioctl_program(struct hailo_softc *sc, struct hailo_if_program *p)
{
	struct hailo_binding *n;
	struct hailo_buffer *b;
	struct hailo_list *l;
	uint64_t count, offset;
	uint32_t descs, flags, i, j, start, stride;

	b = hailo_buffer_find(sc, p->buffer);
	l = hailo_list_find(sc, p->list);
	if (b == NULL || l == NULL || p->channel >= HAILO_CHANNELS ||
	    p->start >= l->count || p->batch == 0 || p->size == 0 ||
	    p->offset % l->page_size != 0 || p->last_int > 3)
		return (EINVAL);
	if (b->direction == (p->channel < HAILO_CHANNELS_IN ?
	    HAILO_IF_FROM_CHIP : HAILO_IF_TO_CHIP))
		return (EINVAL);
	stride = p->stride == 0 ? l->page_size : p->stride;
	if (stride > l->page_size ||
	    (stride != l->page_size && p->size % l->page_size != 0))
		return (EINVAL);
	if (p->offset > b->size || p->size > b->size - p->offset)
		return (EFAULT);

	/* All of these are below 2^32 now. */
	descs = howmany(p->size, l->page_size);
	count = (uint64_t)descs * p->batch;
	if (count > (l->circular ? l->count : l->count - p->start))
		return (ERANGE);
	offset = p->offset + (count - descs) * l->page_size;
	if (offset > b->size || p->size > b->size - offset)
		return (EFAULT);
	if (hailo_list_busy(sc, l, p->start, count))
		return (EBUSY);

	if (p->bind != 0) {
		/* The same again?  Then it needs no other reference. */
		LIST_FOREACH(n, &l->bindings, link)
			if (n->buffer == b && n->start == p->start &&
			    n->count == count && n->offset == p->offset)
				break;
		if (n == NULL) {
			if (l->nbindings >= HAILO_BINDINGS_MAX ||
			    sc->binding_count >= HAILO_BINDINGS_TOTAL)
				return (ENOMEM);
			n = malloc(sizeof(*n), M_HAILO, M_WAITOK | M_ZERO);
			n->buffer = b;
			n->start = p->start;
			n->count = count;
			n->offset = p->offset;
			b->refs++;
			LIST_INSERT_HEAD(&l->bindings, n, link);
			l->nbindings++;
			sc->binding_count++;
		}
		hailo_list_overwrite(sc, l, p->start, count, n);
		/* Without gaps, or the next one cannot change the size. */
		n->whole = stride == l->page_size &&
		    (p->batch == 1 || p->size % l->page_size == 0);
	} else {
		/* The addresses stay, and the library gives no offset. */
		if (hailo_list_bound(l, p->start, count, &offset) != b)
			return (EINVAL);
		offset += (count - descs) * l->page_size;
		if (offset > b->size || p->size > b->size - offset)
			return (EFAULT);
	}

	start = p->start;
	offset = p->offset;
	for (i = 0; i < p->batch; i++) {
		flags = i == p->batch - 1 ?
		    hailo_int_flags(p->last_int, p->debug != 0) : 0;
		if (p->bind != 0)
			hailo_program(l, start, b, offset, p->size, stride,
			    flags);
		else {
			for (j = 0; j < descs - 1; j++)
				l->desc[(start + j) % l->count].control =
				    hailo_desc_control(l->page_size, 0);
			hailo_program_last(l, (start + descs - 1) % l->count,
			    p->size, flags);
		}
		start = (start + descs) % l->count;
		offset += (uint64_t)descs * l->page_size;
	}
	bus_dmamap_sync(l->tag, l->map,
	    BUS_DMASYNC_PREREAD | BUS_DMASYNC_PREWRITE);
	return (0);
}

/*
 * Transfers.
 */

/*
 * Back to a full page without interrupts, for the next use of the list.  The
 * chip can still have the list, but soon the program can take its buffer back,
 * so nothing may point there any more.  The transfer has to be over.
 */
static void
hailo_transfer_reset(struct hailo_softc *sc, struct hailo_transfer *t)
{
	struct hailo_list *l = t->list;
	uint32_t d, n;
	int i;

	if (t->bind) {
		n = hailo_distance(l, t->first, t->last[t->count - 1]) + 1;
		for (d = t->first; n > 0; n--, d = (d + 1) % l->count) {
			l->desc[d].addr_lo = htole32((uint32_t)sc->spare_addr);
			l->desc[d].addr_hi = htole32(sc->spare_addr >> 32);
		}
	}
	l->desc[t->first].control = hailo_desc_control(l->page_size, 0);
	for (i = 0; i < t->count; i++)
		l->desc[t->last[i]].control = hailo_desc_control(l->page_size,
		    0);
	bus_dmamap_sync(l->tag, l->map,
	    BUS_DMASYNC_PREREAD | BUS_DMASYNC_PREWRITE);
}

static void
hailo_transfer_rele(struct hailo_softc *sc, struct hailo_transfer *t)
{
	int i;

	for (i = 0; i < t->count; i++) {
		if (!t->input)
			hailo_buffer_busy(t->part[i].buffer, t->part[i].offset,
			    t->part[i].size, -1);
		hailo_buffer_rele(sc, t->part[i].buffer);
	}
	MPASS(t->list->refs > 0);
	t->list->refs--;
	hailo_list_reap(sc, t->list);
	memset(t, 0, sizeof(*t));
}

/* Is "d" one of [begin, end)? */
static inline bool
hailo_between(uint32_t begin, uint32_t end, uint32_t d)
{
	if (begin <= end)
		return (begin <= d && d < end);
	return (begin <= d || d < end);
}

/* Finish the transfers that are done. */
static uint8_t
hailo_channel_done(struct hailo_softc *sc, int ch)
{
	struct hailo_channel *c = sc->channels[ch];
	struct hailo_transfer *t;
	uint32_t control, done, status;
	uint8_t count;
	bool failed;
	int i;

	count = 0;
	failed = false;
	/* The chip counts from 1 to the size of the list. */
	done = vdma_read(sc, ch, HAILO_CHANNEL_DONE) & 0xffff &
	    (c->list->count - 1);
	/* After a stop the count means nothing, so look at this one last. */
	control = vdma_read(sc, ch, HAILO_CHANNEL_CONTROL);
	if ((control & HAILO_CHANNEL_ACTIVE) == 0 ||
	    (control == 0xffffffff && !hailo_present(sc)))
		return (HAILO_IF_CHANNEL_INACTIVE);
	while (c->tail != c->head) {
		t = hailo_transfer(c, c->tail);
		if (done != c->ready && !hailo_between(c->done, done,
		    t->last[t->count - 1]))
			break;
		if (t->debug) {
			bus_dmamap_sync(t->list->tag, t->list->map,
			    BUS_DMASYNC_POSTREAD | BUS_DMASYNC_POSTWRITE);
			status = le32toh(
			    t->list->desc[t->last[t->count - 1]].status);
			if ((status & (HAILO_DESC_ST_DONE |
			    HAILO_DESC_ST_ERROR)) != HAILO_DESC_ST_DONE)
				failed = true;
		}
		for (i = 0; i < t->count && !t->input; i++)
			hailo_buffer_to_cpu(sc, t->part[i].buffer,
			    t->part[i].offset, t->part[i].size);
		c->done = (t->last[t->count - 1] + 1) % c->list->count;
		hailo_transfer_reset(sc, t);
		hailo_transfer_rele(sc, t);
		c->tail++;
		count++;
	}
	return (failed ? HAILO_IF_CHANNEL_ERROR : count);
}

/* Can a transfer use that address with the buffer? */
static bool
hailo_buffer_fits(const struct hailo_buffer *b, uint64_t addr, uint32_t size,
    uint32_t direction)
{
	return (!b->released && b->pid == curproc->p_pid &&
	    (b->direction == HAILO_IF_BOTH || b->direction == direction) &&
	    addr >= b->start && addr - b->start <= b->size &&
	    size <= b->size - (addr - b->start));
}

static struct hailo_buffer *
hailo_buffer_at(struct hailo_softc *sc, uint64_t addr, uint32_t size,
    uint32_t direction)
{
	struct hailo_buffer *b;

	/* The newest one first */
	LIST_FOREACH(b, &sc->buffers, link)
		if (hailo_buffer_fits(b, addr, size, direction))
			return (b);
	return (NULL);
}

static int
hailo_ioctl_launch(struct hailo_softc *sc, struct hailo_if_launch *p)
{
	struct hailo_buffer *b[HAILO_IF_BUFFERS];
	struct hailo_channel *c;
	struct hailo_list *l;
	struct hailo_transfer *t;
	uint64_t offset[HAILO_IF_BUFFERS], total;
	uint32_t count, direction, flags, start, val;
	int ch, i;

	ch = p->channel;
	if (p->engine != 0 || ch >= HAILO_CHANNELS || p->count == 0 ||
	    p->count > HAILO_IF_BUFFERS || p->first_int > 3 || p->last_int > 3)
		return (EINVAL);
	/* What the library expects when the channel is not enabled any more */
	if ((sc->enabled & (1u << ch)) == 0)
		return (ECONNRESET);
	c = sc->channels[ch];
	l = hailo_list_find(sc, p->list);
	if (l == NULL || !l->circular || (c->list != NULL && c->list != l) ||
	    p->start >= l->count || p->start != c->ready)
		return (EINVAL);

	direction = ch < HAILO_CHANNELS_IN ? HAILO_IF_TO_CHIP :
	    HAILO_IF_FROM_CHIP;
	total = 0;
	for (i = 0; i < p->count; i++) {
		if (p->buffer[i].type != 0)
			return (EOPNOTSUPP);
		if (p->buffer[i].size == 0)
			return (EINVAL);
		b[i] = hailo_buffer_at(sc, p->buffer[i].addr, p->buffer[i].size,
		    direction);
		if (b[i] == NULL)
			return (EFAULT);
		offset[i] = p->buffer[i].addr - b[i]->start;
		if (offset[i] % l->page_size != 0)
			return (EINVAL);
		count = howmany((uint64_t)p->buffer[i].size, l->page_size);
		if (p->bind == 0) {
			/* There can be other mappings of that address. */
			if (count > l->count || (b[i] = hailo_list_bound(l,
			    (p->start + total) % l->count, count,
			    &offset[i])) == NULL ||
			    !hailo_buffer_fits(b[i], p->buffer[i].addr,
			    p->buffer[i].size, direction) ||
			    p->buffer[i].addr - b[i]->start != offset[i])
				return (EINVAL);
		}
		total += count;
	}
	/* A full list would look like an empty one. */
	if (total + hailo_distance(l, c->done, c->ready) > l->count - 1)
		return (ENOSPC);
	if (c->head - c->tail >= HAILO_TRANSFERS - 1)
		return (ENOSPC);
	/* Another channel, or one that was disabled */
	if (l->refs != 0 && (c->list == NULL ||
	    hailo_list_busy(sc, l, p->start, total)))
		return (EBUSY);

	val = vdma_read(sc, ch, HAILO_CHANNEL_CONTROL);
	if (val == 0xffffffff && !hailo_present(sc))
		return (ENXIO);
	if ((val & HAILO_CHANNEL_ACTIVE) == 0)
		return (ECONNRESET);
	/* Then the channel runs another one. */
	if (!l->loaded)
		return (EINVAL);
	if (HAILO_CHANNEL_READY(val) != c->ready) {
		if (hailo_may_print(sc))
			device_printf(sc->dev, "channel %d is at descriptor %u, "
			    "expected %u\n", ch, HAILO_CHANNEL_READY(val),
			    c->ready);
		return (EFAULT);
	}

	t = hailo_transfer(c, c->head);
	t->list = l;
	t->first = p->start;
	t->count = p->count;
	t->debug = p->debug != 0;
	t->bind = p->bind != 0;
	t->input = ch < HAILO_CHANNELS_IN;
	if (p->bind != 0)
		hailo_list_overwrite(sc, l, p->start, total, NULL);
	start = p->start;
	for (i = 0; i < p->count; i++) {
		b[i]->refs++;
		t->part[i].buffer = b[i];
		t->part[i].offset = offset[i];
		t->part[i].size = p->buffer[i].size;
		hailo_buffer_to_chip(sc, b[i], offset[i], p->buffer[i].size);
		if (!t->input)
			hailo_buffer_busy(b[i], offset[i], p->buffer[i].size,
			    1);

		count = howmany((uint64_t)p->buffer[i].size, l->page_size);
		t->last[i] = (start + count - 1) % l->count;
		flags = i == p->count - 1 ?
		    hailo_int_flags(p->last_int, t->debug) : 0;
		if (p->bind != 0)
			hailo_program(l, start, b[i], offset[i],
			    p->buffer[i].size, l->page_size, flags);
		else
			hailo_program_last(l, t->last[i], p->buffer[i].size,
			    flags);
		start = (start + count) % l->count;
	}
	l->desc[t->first].control |= htole32(hailo_int_flags(p->first_int,
	    t->debug));
	l->refs++;
	l->launched = true;
	c->list = l;
	c->head++;
	c->ready = start;
	sc->used = true;
	sc->transfers++;

	/* The chip must see the descriptors before it hears of them. */
	bus_dmamap_sync(l->tag, l->map,
	    BUS_DMASYNC_PREREAD | BUS_DMASYNC_PREWRITE);
	bus_write_4(sc->vdma, HAILO_CHANNEL_HOST(ch) + HAILO_CHANNEL_CONTROL,
	    (val & 0xffff) | c->ready << HAILO_CHANNEL_READY_S);
	return (0);
}

/* Give back what disabled channels had in use, if they have stopped. */
static void
hailo_free_orphans(struct hailo_softc *sc)
{
	struct hailo_orphan *next, *o;

	if (LIST_EMPTY(&sc->orphans) || !hailo_present(sc))
		return;
	LIST_FOREACH_SAFE(o, &sc->orphans, link, next) {
		if (hailo_channel_active(sc, o->channel))
			continue;
		LIST_REMOVE(o, link);
		hailo_transfer_reset(sc, &o->transfer);
		hailo_transfer_rele(sc, &o->transfer);
		free(o, M_HAILO);
	}
}

static int
hailo_one_engine(const uint32_t *channels)
{
	int i;

	for (i = 1; i < HAILO_IF_ENGINES; i++)
		if (channels[i] != 0)
			return (EINVAL);
	return (0);
}

/* The firmware starts the channels, this only lets the program use them. */
static int
hailo_ioctl_enable(struct hailo_softc *sc, struct hailo_if_enable *p)
{
	struct hailo_channel *c;
	uint32_t channels;
	int ch;

	if (hailo_one_engine(p->channels) != 0)
		return (EINVAL);
	if (p->timestamps != 0)
		return (EOPNOTSUPP);
	channels = p->channels[0] & ~sc->enabled;
	for (ch = 0; ch < HAILO_CHANNELS; ch++) {
		if ((channels & (1u << ch)) == 0)
			continue;
		if (sc->channels[ch] == NULL)
			sc->channels[ch] = malloc(sizeof(*c), M_HAILO,
			    M_WAITOK | M_ZERO);
		c = sc->channels[ch];
		MPASS(c->head == c->tail);
		c->list = NULL;
		c->ready = c->done = 0;
	}
	mtx_lock(&sc->mtx);
	sc->channel_events &= ~channels;
	sc->enabled |= channels;
	mtx_unlock(&sc->mtx);
	return (0);
}

static void
hailo_disable(struct hailo_softc *sc, uint32_t channels)
{
	struct hailo_channel *c;
	struct hailo_orphan *o;
	struct hailo_transfer *t;
	int ch;

	channels &= sc->enabled;
	mtx_lock(&sc->mtx);
	sc->enabled &= ~channels;
	sc->channel_events &= ~channels;
	wakeup(&sc->channel_events);
	mtx_unlock(&sc->mtx);
	for (ch = 0; ch < HAILO_CHANNELS; ch++) {
		if ((channels & (1u << ch)) == 0)
			continue;
		c = sc->channels[ch];
		for (; c->tail != c->head; c->tail++) {
			/* The chip may still read the descriptors. */
			t = hailo_transfer(c, c->tail);
			o = malloc(sizeof(*o), M_HAILO, M_WAITOK);
			o->channel = ch;
			o->transfer = *t;
			memset(t, 0, sizeof(*t));
			LIST_INSERT_HEAD(&sc->orphans, o, link);
		}
		c->list = NULL;
	}
	if (sc->was_reset)
		hailo_free_orphans(sc);
}

/* Called with the interrupts of the DMA engine */
void
hailo_dma_intr(struct hailo_softc *sc, uint32_t status)
{
	uint32_t bits, channels;

	mtx_assert(&sc->mtx, MA_OWNED);

	channels = 0;
	if ((status & HAILO_INT_DMA_IN) != 0) {
		bits = bus_read_4(sc->bridge, HAILO_BRIDGE_DMA_IN);
		bus_write_4(sc->bridge, HAILO_BRIDGE_DMA_IN, bits);
		channels |= bits;
	}
	if ((status & HAILO_INT_DMA_OUT) != 0) {
		bits = bus_read_4(sc->bridge, HAILO_BRIDGE_DMA_OUT);
		bus_write_4(sc->bridge, HAILO_BRIDGE_DMA_OUT, bits);
		channels |= bits;
	}
	channels &= sc->enabled;
	if (channels != 0) {
		sc->channel_events |= channels;
		wakeup(&sc->channel_events);
	}
}

/* Without the lock, because this can take forever */
static int
hailo_ioctl_wait(struct hailo_file *f, struct hailo_if_wait *w)
{
	struct hailo_softc *sc = f->sc;
	uint32_t channels, events;
	int ch, error;

	channels = w->channels[0];
	memset(w->data, 0, sizeof(w->data));
	w->count = 0;
	if (channels == 0)
		return (EINVAL);

	events = 0;
	mtx_lock(&sc->mtx);
	while (sc->owner == f && (channels & ~sc->enabled) == 0 &&
	    (events = sc->channel_events & channels) == 0) {
		error = msleep(&sc->channel_events, &sc->mtx, PCATCH, "hailoch",
		    hz);
		if (error == EWOULDBLOCK) {
			/* Look if an interrupt got lost. */
			if ((sc->channel_events & channels) == 0 &&
			    hailo_collect(sc) &&
			    (sc->channel_events & channels) != 0)
				sc->lost_msi++;
			/* No interrupt will come, the channels are inactive. */
			if (!hailo_present(sc)) {
				events = channels;
				break;
			}
		} else if (error != 0) {
			mtx_unlock(&sc->mtx);
			return (error);
		}
	}
	error = sc->owner == f ? 0 : EPERM;
	sc->channel_events &= ~events;
	mtx_unlock(&sc->mtx);
	if (error != 0)
		return (error);

	sx_xlock(&sc->dma_lock);
	for (ch = 0; ch < HAILO_CHANNELS; ch++) {
		if ((events & sc->enabled & (1u << ch)) == 0 ||
		    sc->channels[ch]->list == NULL)
			continue;
		w->data[w->count].channel = ch;
		w->data[w->count].done = hailo_channel_done(sc, ch);
		w->count++;
	}
	sx_xunlock(&sc->dma_lock);
	return (0);
}

/*
 * Control requests that belong to DMA.
 */

/*
 * The firmware gets the addresses of the lists from here.  It keeps them until
 * HAILO_OP_NETWORK_CLEAR, and it also knows the number of descriptors, but from
 * the program: that and the rest of the data are not checked.
 */
static int
hailo_context_request(struct hailo_softc *sc, uint8_t *request, uint32_t len)
{
	struct hailo_network_context *r = (void *)request;
	struct hailo_list *l[HAILO_CONTEXT_LISTS];
	int i;

	if (len < sizeof(*r) || r->lists > HAILO_CONTEXT_LISTS ||
	    le32toh(r->data_len) > HAILO_CONTEXT_DATA ||
	    len != sizeof(*r) + le32toh(r->data_len))
		return (EINVAL);
	for (i = 0; i < r->lists; i++) {
		l[i] = hailo_list_find(sc, le64toh(r->handle[i]));
		if (l[i] == NULL)
			return (EINVAL);
	}
	memset(r->addr, 0, sizeof(r->addr));
	for (; i < HAILO_CONTEXT_LISTS; i++)
		r->handle[i] = 0;
	for (i = 0; i < r->lists; i++) {
		r->addr[i] = htole64(l[i]->addr);
		l[i]->loaded = true;
	}
	return (0);
}

int
hailo_dma_request(struct hailo_file *f, uint32_t opcode, uint8_t *request,
    uint32_t len)
{
	struct hailo_softc *sc = f->sc;
	struct hailo_network_header *header;
	struct hailo_network_state *state;
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);

	switch (opcode) {
	case HAILO_OP_NETWORK_CONSTS:
		return (len == sizeof(opcode) ? 0 : EINVAL);
	case HAILO_OP_NETWORK_HEADER:
	case HAILO_OP_NETWORK_CONTEXT:
	case HAILO_OP_NETWORK_STATE:
	case HAILO_OP_NETWORK_CLEAR:
		break;
	default:
		return (0);
	}

	error = 0;
	sx_xlock(&sc->dma_lock);
	if (sc->owner != f)
		error = EPERM;
	else switch (opcode) {
	case HAILO_OP_NETWORK_HEADER:
		header = (void *)request;
		if (len != sizeof(*header) || header->host_list != 0 ||
		    header->channels > HAILO_NETWORK_CHANNELS)
			error = EINVAL;
		else if (!sc->cleared)
			error = EBUSY;
		break;
	case HAILO_OP_NETWORK_CONTEXT:
		if (!sc->cleared)
			error = EBUSY;
		else
			error = hailo_context_request(sc, request, len);
		if (error == 0)
			sc->used = true;
		break;
	case HAILO_OP_NETWORK_STATE:
		state = (void *)request;
		if (len != sizeof(*state) ||
		    state->state > HAILO_NETWORK_ENABLED)
			error = EINVAL;
		else if (state->state == HAILO_NETWORK_ENABLED) {
			/* Networks of an earlier program have to go first. */
			if (sc->cleared) {
				if (sc->was_reset)
					hailo_free_orphans(sc);
				sc->was_reset = false;
				sc->used = true;
			} else
				error = EBUSY;
		}
		break;
	case HAILO_OP_NETWORK_CLEAR:
		if (len != sizeof(opcode))
			error = EINVAL;
		else if (!sc->was_reset)
			error = EBUSY;
		break;
	}
	sx_xunlock(&sc->dma_lock);
	return (error);
}

/* The firmware has answered. */
void
hailo_dma_response(struct hailo_softc *sc, uint32_t opcode, uint8_t *request,
    bool good)
{
	struct hailo_network_context *context;
	struct hailo_network_state *state;
	struct hailo_list *l, *next;
	int i;

	sx_assert(&sc->lock, SA_XLOCKED);

	switch (opcode) {
	case HAILO_OP_NETWORK_CONTEXT:
		/* The addresses are not for the program. */
		context = (void *)request;
		memset(context->addr, 0, sizeof(context->addr));
		break;
	case HAILO_OP_NETWORK_STATE:
		state = (void *)request;
		if (!good || state->state != HAILO_NETWORK_RESET)
			break;
		sx_xlock(&sc->dma_lock);
		sc->was_reset = true;
		/* The channels should have stopped by now. */
		for (i = 0; i < 20; i++) {
			hailo_free_orphans(sc);
			if (LIST_EMPTY(&sc->orphans))
				break;
			pause_sbt("hailoor", 5 * SBT_1MS, 0, 0);
		}
		if (!LIST_EMPTY(&sc->orphans) && hailo_may_print(sc))
			device_printf(sc->dev, "a channel runs after the reset "
			    "of the network\n");
		sx_xunlock(&sc->dma_lock);
		break;
	case HAILO_OP_NETWORK_CLEAR:
		if (!good)
			break;
		sx_xlock(&sc->dma_lock);
		sc->cleared = true;
		hailo_free_orphans(sc);
		/* If a channel still runs, hailo_dma_close() deals with it. */
		if (LIST_EMPTY(&sc->orphans) && hailo_dma_quiet(sc)) {
			LIST_FOREACH_SAFE(l, &sc->lists, link, next) {
				l->loaded = l->launched = false;
				hailo_list_reap(sc, l);
			}
			sc->used = false;
		}
		sx_xunlock(&sc->dma_lock);
		break;
	}
}

/*
 * The one that uses the DMA.
 */

/* Make the open file the owner, if there is none. */
static int
hailo_own(struct hailo_file *f)
{
	struct hailo_softc *sc = f->sc;

	sx_assert(&sc->dma_lock, SA_XLOCKED);

	if (sc->owner == f)
		return (0);
	if (sc->lost || sc->suspended)
		return (ENXIO);
	/* The firmware comes back soon after a reset. */
	if (sc->owner != NULL || sc->reload)
		return (EBUSY);
	mtx_lock(&sc->mtx);
	sc->owner = f;
	mtx_unlock(&sc->mtx);
	sc->was_reset = sc->cleared = false;
	return (0);
}

int
hailo_dma_ioctl(struct hailo_file *f, u_long cmd, caddr_t data)
{
	struct hailo_softc *sc = f->sc;
	int error;

	if (cmd == HAILO_IOC_WAIT)
		return (hailo_ioctl_wait(f, (struct hailo_if_wait *)data));

	sx_xlock(&sc->dma_lock);
	switch (cmd) {
	case HAILO_IOC_USE:
		error = hailo_own(f);
		*(uint8_t *)data = error == EBUSY;
		if (error == EBUSY)
			error = 0;
		goto out;
	/* A program can prepare its memory before it says that. */
	case HAILO_IOC_MAP:
	case HAILO_IOC_LIST:
		error = hailo_own(f);
		break;
	case HAILO_IOC_ENABLE:
	case HAILO_IOC_DISABLE:
	case HAILO_IOC_UNMAP:
	case HAILO_IOC_SYNC:
	case HAILO_IOC_LIST_FREE:
	case HAILO_IOC_PROGRAM:
	case HAILO_IOC_LAUNCH:
		error = sc->owner == f ? 0 : EPERM;
		break;
	default:
		error = ENOTTY;
		break;
	}
	if (error != 0)
		goto out;

	switch (cmd) {
	case HAILO_IOC_ENABLE:
		error = hailo_ioctl_enable(sc, (struct hailo_if_enable *)data);
		break;
	case HAILO_IOC_DISABLE:
		error = hailo_one_engine(
		    ((struct hailo_if_disable *)data)->channels);
		if (error == 0)
			hailo_disable(sc,
			    ((struct hailo_if_disable *)data)->channels[0]);
		break;
	case HAILO_IOC_MAP:
		error = hailo_ioctl_map(sc, (struct hailo_if_map *)data);
		break;
	case HAILO_IOC_UNMAP:
		error = hailo_ioctl_unmap(sc, (struct hailo_if_handle *)data);
		break;
	case HAILO_IOC_SYNC:
		error = hailo_ioctl_sync(sc, (struct hailo_if_sync *)data);
		break;
	case HAILO_IOC_LIST:
		error = hailo_ioctl_list(sc, (struct hailo_if_list *)data);
		break;
	case HAILO_IOC_LIST_FREE:
		error = hailo_ioctl_list_free(sc,
		    (struct hailo_if_handle *)data);
		break;
	case HAILO_IOC_PROGRAM:
		error = hailo_ioctl_program(sc,
		    (struct hailo_if_program *)data);
		break;
	case HAILO_IOC_LAUNCH:
		error = hailo_ioctl_launch(sc, (struct hailo_if_launch *)data);
		break;
	}
out:
	sx_xunlock(&sc->dma_lock);
	return (error);
}

/*
 * One side of a channel, "off" is where its registers are.  False if a transfer
 * that it has started did not end.
 */
static bool
hailo_side_stop(struct hailo_softc *sc, bus_size_t off)
{
	uint32_t control, done, started;
	bool ended;
	int i;

	control = bus_read_4(sc->vdma, off + HAILO_CHANNEL_CONTROL);
	if ((control & HAILO_CHANNEL_ACTIVE) == 0)
		return (true);
	/* Start nothing new, and let it finish what it has started. */
	bus_write_4(sc->vdma, off + HAILO_CHANNEL_CONTROL,
	    control | HAILO_CHANNEL_PAUSE);
	for (i = 0;; i++) {
		done = bus_read_4(sc->vdma, off + HAILO_CHANNEL_DONE);
		started = done >> 16;
		/*
		 * At the end of the list the count of the started ones may be
		 * at 0 again.  Not the other way round: none done and as many
		 * started as the list has can be a whole list on its way.
		 */
		ended = (done & 0xffff) == started || (started == 0 &&
		    (done & 0xffff) == HAILO_CHANNEL_SIZE(control));
		if (ended || i == 20)
			break;
		pause_sbt("hailosd", SBT_1MS, 0, 0);
	}
	bus_write_4(sc->vdma, off + HAILO_CHANNEL_CONTROL,
	    (control & ~HAILO_CHANNEL_ACTIVE) | HAILO_CHANNEL_PAUSE);
	device_printf(sc->dev, "stop at %#jx: control %#x, now %#x, done %#x"
	    "%s\n", (uintmax_t)off, control,
	    bus_read_4(sc->vdma, off + HAILO_CHANNEL_CONTROL), done,
	    ended ? "" : ", a transfer did not end");
	return (ended);
}

/*
 * Stop the channels that are still active, without the firmware.  Only after a
 * reset of the chip: a firmware that runs could start them again, and it reads
 * lists that no channel shows.  The side of the host is the one that reaches
 * the memory, so it goes first.  If it holds a transfer that did not end, that
 * one could go on when bus mastering is back: not stopped.
 */
static bool
hailo_channels_stop(struct hailo_softc *sc)
{
	bool ended;
	int ch;

	if (!hailo_present(sc))
		return (false);
	sc->channel_stops++;
	ended = true;
	for (ch = 0; ch < HAILO_CHANNELS; ch++) {
		if (!hailo_channel_active(sc, ch))
			continue;
		if (!hailo_side_stop(sc, HAILO_CHANNEL_HOST(ch)))
			ended = false;
		(void)hailo_side_stop(sc, HAILO_CHANNEL_CHIP(ch));
	}
	return (hailo_dma_quiet(sc) && ended);
}

/* Tell the firmware that the program is gone.  EBUSY: a channel still runs. */
static int
hailo_dma_ask(struct hailo_softc *sc)
{
	int error, i;

	hailo_arm(sc, false);
	bus_write_4(sc->fw, HAILO_FW_DOORBELL, HAILO_BELL_HOST_DOWN);
	error = hailo_wait(sc, HAILO_FW_INT_DOWN, HAILO_STOP_TIMEOUT,
	    "stop of the DMA");
	if (error != 0)
		return (error);
	for (i = 0; i < 20; i++) {
		if (hailo_dma_quiet(sc))
			return (0);
		pause_sbt("hailost", 5 * SBT_1MS, 0, 0);
	}
	return (EBUSY);
}

/*
 * Stop all DMA of the chip, false if that is not certain.  The normal way is to
 * tell the firmware that the program is gone.  It starts the channels, so
 * without its answer they mean nothing: the next one could start any time.
 */
static bool
hailo_dma_stop(struct hailo_softc *sc)
{
	device_t dev = sc->dev;
	bool stopped;
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);
	sx_assert(&sc->dma_lock, SA_XLOCKED);

	if (sc->running) {
		error = hailo_dma_ask(sc);
		if (error == 0)
			return (true);
		if (error == EBUSY && hailo_present(sc)) {
			/*
			 * Seen when a program was killed soon after its start:
			 * the firmware says that all has stopped, and two
			 * channels are active without a transfer.
			 */
			device_printf(dev, "channels %#x are active after the "
			    "stop, resetting the network\n",
			    hailo_active_channels(sc));
			sc->network_resets++;
			if (hailo_network_reset(sc) == 0 &&
			    hailo_dma_ask(sc) == 0)
				return (true);
		}
	}

	/* Without bus mastering nothing gets out, no interrupt either. */
	device_printf(dev, "the DMA does not stop, resetting the chip\n");
	sc->forced_stops++;
	sc->running = false;
	pci_disable_busmaster(dev);
	stopped = pcie_wait_for_pending_transactions(dev, 1000);
	if (hailo_present(sc)) {
		sc->polling = true;
		/*
		 * The reset ends the firmware, but not a channel.  One of the
		 * PCIe function is no way out: after it the card did not
		 * answer any more, until the next boot.
		 */
		if (hailo_soft_reset(sc, true) != 0 ||
		    (!hailo_dma_quiet(sc) && !hailo_channels_stop(sc)))
			stopped = false;
		sc->polling = false;
	} else
		stopped = false;
	if (!stopped) {
		device_printf(dev, "the DMA of the chip cannot be stopped, the "
		    "card stays off until the next boot\n");
		return (false);
	}
	pci_enable_busmaster(dev);
	sc->reload = true;
	return (true);
}

/*
 * The last thing of an open file, no other request of it runs.  True if the
 * chip needs its firmware again.
 */
bool
hailo_dma_close(struct hailo_file *f)
{
	struct hailo_softc *sc = f->sc;
	struct hailo_buffer *b;
	struct hailo_list *l;
	struct hailo_orphan *o;
	bool reload;

	sx_xlock(&sc->dma_lock);
	if (sc->owner != f) {
		sx_xunlock(&sc->dma_lock);
		return (false);
	}
	sx_xunlock(&sc->dma_lock);

	/* Nobody else can become the owner before this is done. */
	sx_xlock(&sc->lock);
	sx_xlock(&sc->dma_lock);
	hailo_disable(sc, ~0u);
	if (sc->used && !hailo_dma_stop(sc)) {
		/* The pages stay where they are, for good. */
		sc->lost = true;
		goto out;
	}
	sc->used = false;
	while ((o = LIST_FIRST(&sc->orphans)) != NULL) {
		LIST_REMOVE(o, link);
		hailo_transfer_rele(sc, &o->transfer);
		free(o, M_HAILO);
	}
	while ((l = LIST_FIRST(&sc->lists)) != NULL) {
		l->released = true;
		l->loaded = false;
		hailo_list_reap(sc, l);
	}
	while ((b = LIST_FIRST(&sc->buffers)) != NULL) {
		b->released = true;
		hailo_buffer_reap(sc, b);
	}
	MPASS(sc->pinned == 0 && sc->list_bytes == 0);
out:
	mtx_lock(&sc->mtx);
	sc->owner = NULL;
	mtx_unlock(&sc->mtx);
	reload = sc->reload;
	sx_xunlock(&sc->dma_lock);
	sx_xunlock(&sc->lock);
	return (reload);
}

int
hailo_dma_attach(struct hailo_softc *sc)
{
	int error, size;

	/*
	 * Hailo's driver says that the chip has a bug if requests for memory
	 * are shorter than 512 bytes, and smaller descriptors avoid it.
	 */
	size = pci_get_max_read_req(sc->dev);
	sc->max_page_size = size == 128 || size == 256 ? size :
	    HAILO_DESC_PAGE_MAX;
	error = bus_dma_tag_create(bus_get_dma_tag(sc->dev), 1, 0,
	    BUS_SPACE_MAXADDR, BUS_SPACE_MAXADDR, NULL, NULL, PAGE_SIZE, 1,
	    PAGE_SIZE, 0, NULL, NULL, &sc->page_tag);
	if (error == 0) {
		error = bus_dmamem_alloc(sc->page_tag, &sc->spare,
		    BUS_DMA_WAITOK | BUS_DMA_COHERENT | BUS_DMA_ZERO,
		    &sc->spare_map);
		if (error != 0)
			sc->spare = NULL;
	}
	if (error == 0)
		error = bus_dmamap_load(sc->page_tag, sc->spare_map, sc->spare,
		    PAGE_SIZE, hailo_page_addr, &sc->spare_addr,
		    BUS_DMA_NOWAIT);
	if (error == 0 && (sc->spare_addr & PAGE_MASK) != 0)
		error = EIO;
	if (error != 0)
		device_printf(sc->dev, "cannot set up the DMA, error %d\n",
		    error);
	return (error);
}

void
hailo_dma_detach(struct hailo_softc *sc)
{
	int ch;

	MPASS(sc->owner == NULL && !sc->lost);
	for (ch = 0; ch < HAILO_CHANNELS; ch++)
		free(sc->channels[ch], M_HAILO);
	if (sc->spare_addr != 0)
		bus_dmamap_unload(sc->page_tag, sc->spare_map);
	if (sc->spare != NULL)
		bus_dmamem_free(sc->page_tag, sc->spare, sc->spare_map);
	if (sc->page_tag != NULL)
		bus_dma_tag_destroy(sc->page_tag);
}
