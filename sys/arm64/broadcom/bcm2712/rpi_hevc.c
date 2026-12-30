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
 * BCM2712 HEVC / H.265 stateless decoder (Raspberry Pi 5).
 *
 * Safety default:
 * - Unless hw.rpi_hevc.enable is set to 1, no MMIO register of the decoder or
 *   its interrupt controller is mapped or accessed, and /dev/hevc0 is not
 *   created.
 * - When enabled, powers/enables BCM2835_FIRMWARE_CLOCK_ID_HEVC (ID 11) via
 *   bcm2835_firmware, maps "hevc" (0x1000800000) and "intc" (0x1000840000),
 *   attaches GIC_SPI 98, looks up bcm2712_iommu via OFW "iommus", creates
 *   /dev/hevc0 (mode 0660), and exposes sysctl dev.rpi_hevc.0.* counters.
 * - Hardware CABAC/DPB register programming and intc ACK bitmasks remain
 *   guarded by RPI_HEVC_HW_SUBMIT_VERIFIED until confirmed on real Pi 5
 *   silicon; HEVC_IOC_SUBMIT validates buffers/arguments, assigns a job_seq,
 *   and returns EOPNOTSUPP instead of writing unverified registers.
 *
 * Not yet tested on real Pi 5 hardware.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/queue.h>
#include <sys/refcount.h>
#include <sys/rman.h>
#include <sys/rwlock.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <machine/atomic.h>
#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm/broadcom/bcm2835/bcm2835_firmware.h>

#include <arm64/broadcom/bcm2712/bcm2712_iommu.h>
#include <arm64/broadcom/bcm2712/rpi_hevc_ioctl.h>
#include <arm64/broadcom/bcm2712/rpi_hevc_reg.h>

/* Set to 1 only after Phase 1/2 registers and intc bits are verified. */
#define	RPI_HEVC_HW_SUBMIT_VERIFIED	0

#define	RPI_HEVC_RES_MAIN		0	/* 0x1000800000, 0x10000 */
#define	RPI_HEVC_RES_INTC		1	/* 0x1000840000, 0x1000 */

#define	RPI_HEVC_MAX_BUFS		64	/* Per open file */
#define	RPI_HEVC_MAX_BUF_SIZE		(64ULL * 1024 * 1024)
#define	RPI_HEVC_MAX_TIMEOUT_MS		5000

SYSCTL_NODE(_hw, OID_AUTO, rpi_hevc, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "BCM2712 HEVC decoder");

static int rpi_hevc_enable = 0;
SYSCTL_INT(_hw_rpi_hevc, OID_AUTO, enable, CTLFLAG_RDTUN, &rpi_hevc_enable, 0,
    "Enable HEVC decoder bring-up (0 = do not map or touch hardware)");

struct rpi_hevc_buf {
	TAILQ_ENTRY(rpi_hevc_buf)	link;
	struct rpi_hevc_softc		*sc;
	u_int				refs;
	uint32_t			handle;
	uint32_t			type;
	uint32_t			flags;
	size_t				size;
	void				*kvaddr;
	vm_paddr_t			paddr;
	uint64_t			mmap_off;
};

struct rpi_hevc_client {
	struct rpi_hevc_softc		*sc;
	struct mtx			mtx;
	TAILQ_HEAD(, rpi_hevc_buf)	bufs;
	u_int				nbufs;
	uint32_t			next_handle;
	uint64_t			next_mmap_off;
};

struct rpi_hevc_softc {
	device_t		dev;
	device_t		iommu;
	struct resource		*hevc_res;
	struct resource		*intc_res;
	struct resource		*irq_res;
	void			*intrhand;
	struct cdev		*cdev;
	struct sysctl_ctx_list	sysctl_ctx;
	struct mtx		mtx;
	const char		*state;
	uint32_t		clock_hz;
	int			iommu_attached;
	bool			dying;
	bool			hw_busy;
	uint64_t		next_job_seq;
	uint64_t		last_completed_seq;
	uint64_t		reset_gen;
	uint64_t		irq_count;
	uint64_t		jobs_submitted;
	uint64_t		jobs_completed;
	uint64_t		timeouts;
	uint64_t		resets;
	u_int			open_count;
	u_int			active_maps;
};

static struct ofw_compat_data compat_data[] = {
	{ "brcm,bcm2712-hevc-dec",	1 },
	{ "raspberrypi,hevc-dec",	1 },
	{ NULL,				0 }
};

static d_open_t rpi_hevc_dev_open;
static d_ioctl_t rpi_hevc_dev_ioctl;
static d_mmap_single_t rpi_hevc_dev_mmap_single;

static struct cdevsw rpi_hevc_cdevsw = {
	.d_version =		D_VERSION,
	.d_open =		rpi_hevc_dev_open,
	.d_ioctl =		rpi_hevc_dev_ioctl,
	.d_mmap_single =	rpi_hevc_dev_mmap_single,
	.d_name =		"hevc",
};

static void
rpi_hevc_buf_release(struct rpi_hevc_buf *buf)
{
	if (refcount_release(&buf->refs)) {
		if (buf->kvaddr != NULL)
			contigfree(buf->kvaddr, buf->size, M_DEVBUF);
		free(buf, M_DEVBUF);
	}
}

static int
rpi_hevc_pg_ctor(void *handle, vm_ooffset_t size, vm_prot_t prot,
    vm_ooffset_t foff, struct ucred *cred, u_short *color)
{
	struct rpi_hevc_buf *buf;

	buf = handle;
	refcount_acquire(&buf->refs);
	if (buf->sc != NULL)
		atomic_add_int(&buf->sc->active_maps, 1);
	*color = atop(buf->paddr);
	return (0);
}

static void
rpi_hevc_pg_dtor(void *handle)
{
	struct rpi_hevc_softc *sc;
	struct rpi_hevc_buf *buf;

	buf = handle;
	sc = buf->sc;
	/*
	 * Release the buffer (including potentially large contigfree) BEFORE
	 * decrementing active_maps, so kldunload cannot unmap module text
	 * while this destructor is still running.
	 */
	rpi_hevc_buf_release(buf);
	if (sc != NULL)
		atomic_subtract_int(&sc->active_maps, 1);
}

static int
rpi_hevc_pg_fault(vm_object_t vm_obj, vm_ooffset_t offset, int prot,
    vm_page_t *mres)
{
	struct rpi_hevc_buf *buf;
	vm_page_t old, page;
	vm_pindex_t pindex;
	vm_paddr_t pa;

	buf = vm_obj->handle;
	if (offset >= buf->size)
		return (VM_PAGER_FAIL);

	pa = buf->paddr + offset;
	if (((*mres)->flags & PG_FICTITIOUS) != 0) {
		page = *mres;
		vm_page_updatefake(page, pa, VM_MEMATTR_DEFAULT);
	} else {
		old = *mres;
		pindex = old->pindex;
		/*
		 * vm_page_getfake() may sleep/allocate; drop the object lock
		 * so WITNESS stays clean under debug kernels.
		 */
		VM_OBJECT_WUNLOCK(vm_obj);
		page = vm_page_getfake(pa, VM_MEMATTR_DEFAULT);
		VM_OBJECT_WLOCK(vm_obj);
		if (vm_page_lookup(vm_obj, pindex) != old) {
			vm_page_putfake(page);
			return (VM_PAGER_FAIL);
		}
		vm_page_replace(page, vm_obj, pindex, old);
		*mres = page;
	}
	vm_page_valid(page);
	return (VM_PAGER_OK);
}

static const struct cdev_pager_ops rpi_hevc_pager_ops = {
	.cdev_pg_fault =	rpi_hevc_pg_fault,
	.cdev_pg_ctor =		rpi_hevc_pg_ctor,
	.cdev_pg_dtor =		rpi_hevc_pg_dtor,
};

static struct rpi_hevc_buf *
rpi_hevc_buf_find_handle(struct rpi_hevc_client *client, uint32_t handle)
{
	struct rpi_hevc_buf *buf;

	mtx_assert(&client->mtx, MA_OWNED);
	if (handle == 0)
		return (NULL);
	TAILQ_FOREACH(buf, &client->bufs, link) {
		if (buf->handle == handle)
			return (buf);
	}
	return (NULL);
}

static struct rpi_hevc_buf *
rpi_hevc_buf_find_mmap(struct rpi_hevc_client *client, vm_ooffset_t offset,
    vm_size_t size)
{
	struct rpi_hevc_buf *buf;
	uint64_t uoff;

	mtx_assert(&client->mtx, MA_OWNED);
	if (offset < 0 || size == 0)
		return (NULL);
	uoff = (uint64_t)offset;
	TAILQ_FOREACH(buf, &client->bufs, link) {
		if (uoff >= buf->mmap_off &&
		    uoff < buf->mmap_off + buf->size &&
		    size <= (buf->mmap_off + buf->size) - uoff)
			return (buf);
	}
	return (NULL);
}

static void
rpi_hevc_client_dtor(void *arg)
{
	struct rpi_hevc_client *client;
	struct rpi_hevc_buf *buf, *tmp;

	client = arg;
	mtx_lock(&client->mtx);
	TAILQ_FOREACH_SAFE(buf, &client->bufs, link, tmp) {
		TAILQ_REMOVE(&client->bufs, buf, link);
		client->nbufs--;
		rpi_hevc_buf_release(buf);
	}
	mtx_unlock(&client->mtx);
	mtx_destroy(&client->mtx);
	if (client->sc != NULL)
		atomic_subtract_int(&client->sc->open_count, 1);
	free(client, M_DEVBUF);
}

static int
rpi_hevc_dev_open(struct cdev *cdev, int oflags, int devtype, struct thread *td)
{
	struct rpi_hevc_softc *sc;
	struct rpi_hevc_client *client;
	int error;

	sc = cdev->si_drv1;
	mtx_lock(&sc->mtx);
	if (sc->dying) {
		mtx_unlock(&sc->mtx);
		return (ENXIO);
	}
	sc->open_count++;
	mtx_unlock(&sc->mtx);

	client = malloc(sizeof(*client), M_DEVBUF, M_WAITOK | M_ZERO);
	client->sc = sc;
	client->next_handle = 1;
	mtx_init(&client->mtx, "hevc_cli", NULL, MTX_DEF);
	TAILQ_INIT(&client->bufs);

	error = devfs_set_cdevpriv(client, rpi_hevc_client_dtor);
	if (error != 0)
		rpi_hevc_client_dtor(client);
	return (error);
}

static int
rpi_hevc_dev_mmap_single(struct cdev *cdev, vm_ooffset_t *offset,
    vm_size_t size, struct vm_object **objp, int nprot)
{
	struct rpi_hevc_client *client;
	struct rpi_hevc_buf *buf;
	vm_object_t obj;
	vm_ooffset_t boff;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	if ((nprot & VM_PROT_EXECUTE) != 0)
		return (EACCES);
	if (*offset < 0 || ((uint64_t)*offset & PAGE_MASK) != 0)
		return (EINVAL);

	mtx_lock(&client->mtx);
	buf = rpi_hevc_buf_find_mmap(client, *offset, size);
	if (buf == NULL) {
		mtx_unlock(&client->mtx);
		return (EINVAL);
	}
	refcount_acquire(&buf->refs);
	boff = (vm_ooffset_t)((uint64_t)*offset - buf->mmap_off);
	mtx_unlock(&client->mtx);

	obj = cdev_pager_allocate(buf, OBJT_DEVICE, &rpi_hevc_pager_ops,
	    buf->size, VM_PROT_READ | VM_PROT_WRITE, 0, NULL);
	if (obj == NULL) {
		rpi_hevc_buf_release(buf);
		return (ENOMEM);
	}
	/* The pager ctor acquired its own reference; drop our temporary one. */
	rpi_hevc_buf_release(buf);
	*objp = obj;
	*offset = boff;
	return (0);
}

static void
rpi_hevc_hw_reset(struct rpi_hevc_softc *sc)
{
	mtx_lock(&sc->mtx);
	atomic_add_64(&sc->resets, 1);
	sc->reset_gen++;
	sc->hw_busy = false;
	if (sc->next_job_seq > sc->last_completed_seq)
		sc->last_completed_seq = sc->next_job_seq;
#if RPI_HEVC_HW_SUBMIT_VERIFIED
	/* Placeholder for verified soft-reset register sequence on Pi 5. */
#endif
	wakeup(&sc->last_completed_seq);
	mtx_unlock(&sc->mtx);
}

static int
rpi_hevc_ioc_get_caps(struct rpi_hevc_softc *sc, struct hevc_caps *caps)
{
	memset(caps, 0, sizeof(*caps));
	caps->hw_version = 0;
	caps->flags = HEVC_CAP_TILED_OUT |
	    (sc->iommu != NULL ? HEVC_CAP_IOMMU : HEVC_CAP_CONTIG_MEM);
	caps->max_width = 4096;
	caps->max_height = 2160;
	caps->max_bit_depth = 8;
	caps->formats = HEVC_FMT_SAND128_8;
	caps->max_timeout_ms = RPI_HEVC_MAX_TIMEOUT_MS;
	caps->clock_hz = sc->clock_hz;
	return (0);
}

static int
rpi_hevc_ioc_create_buf(struct rpi_hevc_client *client,
    struct hevc_create_buf *req)
{
	struct rpi_hevc_buf *buf;
	size_t size;
	void *kv;

	if (req->size == 0)
		return (EINVAL);
	if (req->type < HEVC_BUF_TYPE_BITSTREAM ||
	    req->type > HEVC_BUF_TYPE_INTERNAL)
		return (EINVAL);
	if ((req->flags & ~HEVC_BUF_FLAG_CONTIG) != 0)
		return (EINVAL);
	if (req->size > RPI_HEVC_MAX_BUF_SIZE)
		return (ENOMEM);

	size = round_page((size_t)req->size);
	if (size == 0 || size > RPI_HEVC_MAX_BUF_SIZE)
		return (ENOMEM);

	mtx_lock(&client->mtx);
	if (client->nbufs >= RPI_HEVC_MAX_BUFS) {
		mtx_unlock(&client->mtx);
		return (ENOSPC);
	}
	mtx_unlock(&client->mtx);

	kv = contigmalloc(size, M_DEVBUF, M_WAITOK | M_ZERO, 0,
	    BUS_SPACE_MAXADDR_32BIT, PAGE_SIZE, 0);
	if (kv == NULL)
		return (ENOMEM);

	buf = malloc(sizeof(*buf), M_DEVBUF, M_WAITOK | M_ZERO);
	buf->sc = client->sc;
	refcount_init(&buf->refs, 1);
	buf->type = req->type;
	buf->flags = req->flags | HEVC_BUF_FLAG_CONTIG;
	buf->size = size;
	buf->kvaddr = kv;
	buf->paddr = vtophys(kv);

	mtx_lock(&client->mtx);
	if (client->nbufs >= RPI_HEVC_MAX_BUFS) {
		mtx_unlock(&client->mtx);
		rpi_hevc_buf_release(buf);
		return (ENOSPC);
	}
	buf->handle = client->next_handle++;
	if (client->next_handle == 0)
		client->next_handle = 1;
	buf->mmap_off = client->next_mmap_off;
	client->next_mmap_off += size;
	TAILQ_INSERT_TAIL(&client->bufs, buf, link);
	client->nbufs++;
	mtx_unlock(&client->mtx);

	req->handle = buf->handle;
	req->alloc_size = size;
	return (0);
}

static int
rpi_hevc_ioc_destroy_buf(struct rpi_hevc_client *client,
    struct hevc_destroy_buf *req)
{
	struct rpi_hevc_buf *buf;

	if (req->reserved != 0)
		return (EINVAL);

	mtx_lock(&client->mtx);
	buf = rpi_hevc_buf_find_handle(client, req->handle);
	if (buf == NULL) {
		mtx_unlock(&client->mtx);
		return (ENOENT);
	}
	TAILQ_REMOVE(&client->bufs, buf, link);
	client->nbufs--;
	mtx_unlock(&client->mtx);

	rpi_hevc_buf_release(buf);
	return (0);
}

static int
rpi_hevc_ioc_mmap_info(struct rpi_hevc_client *client,
    struct hevc_mmap_info *req)
{
	struct rpi_hevc_buf *buf;

	if (req->reserved != 0)
		return (EINVAL);

	mtx_lock(&client->mtx);
	buf = rpi_hevc_buf_find_handle(client, req->handle);
	if (buf == NULL) {
		mtx_unlock(&client->mtx);
		return (ENOENT);
	}
	req->offset = buf->mmap_off;
	req->size = buf->size;
	mtx_unlock(&client->mtx);
	return (0);
}

static bool
rpi_hevc_buf_dma_ok(struct rpi_hevc_softc *sc, const struct rpi_hevc_buf *buf)
{
	/*
	 * Without BCM2712 IOMMU active, the decoder's DMA window is limited
	 * to the low 4 GiB (critical on 8/16 GB Raspberry Pi 5 boards).
	 */
	if (sc->iommu != NULL)
		return (true);
	return (buf->paddr < (1ULL << 32) &&
	    buf->size <= (1ULL << 32) - buf->paddr);
}

static int
rpi_hevc_ioc_submit(struct rpi_hevc_client *client, struct hevc_submit *req)
{
	struct rpi_hevc_softc *sc;
	struct rpi_hevc_buf *bs_buf, *params_buf, *out_buf;
	uint32_t i;

	sc = client->sc;
	if (req->flags != 0 || req->out_fmt == 0)
		return (EINVAL);
	if (req->dpb_count > HEVC_MAX_DPB_REFS)
		return (EINVAL);

	mtx_lock(&client->mtx);
	bs_buf = rpi_hevc_buf_find_handle(client, req->bitstream_buf);
	params_buf = rpi_hevc_buf_find_handle(client, req->params_buf);
	out_buf = rpi_hevc_buf_find_handle(client, req->output_buf);
	if (bs_buf == NULL || params_buf == NULL || out_buf == NULL) {
		mtx_unlock(&client->mtx);
		return (ENOENT);
	}
	if (req->bitstream_off > bs_buf->size ||
	    req->bitstream_size > bs_buf->size - req->bitstream_off ||
	    req->params_size > params_buf->size) {
		mtx_unlock(&client->mtx);
		return (EINVAL);
	}
	if (!rpi_hevc_buf_dma_ok(sc, bs_buf) ||
	    !rpi_hevc_buf_dma_ok(sc, params_buf) ||
	    !rpi_hevc_buf_dma_ok(sc, out_buf)) {
		mtx_unlock(&client->mtx);
		return (EFBIG);
	}
	for (i = 0; i < req->dpb_count; i++) {
		struct rpi_hevc_buf *dpb;

		dpb = rpi_hevc_buf_find_handle(client, req->dpb_bufs[i]);
		if (dpb == NULL) {
			mtx_unlock(&client->mtx);
			return (ENOENT);
		}
		if (!rpi_hevc_buf_dma_ok(sc, dpb)) {
			mtx_unlock(&client->mtx);
			return (EFBIG);
		}
	}
	mtx_unlock(&client->mtx);

	mtx_lock(&sc->mtx);
	if (sc->dying) {
		mtx_unlock(&sc->mtx);
		return (ENXIO);
	}
	req->job_seq = ++sc->next_job_seq;
	atomic_add_64(&sc->jobs_submitted, 1);
#if !RPI_HEVC_HW_SUBMIT_VERIFIED
	/*
	 * Full Phase 1/2 CABAC/DPB register offsets are not yet verified on
	 * real Pi 5 silicon.  Do not advance last_completed_seq so
	 * HEVC_IOC_WAIT reports EOPNOTSUPP instead of HEVC_JOB_STATUS_DONE,
	 * and return 0 so ioctl copies job_seq and error back to userland.
	 */
	req->error = EOPNOTSUPP;
	mtx_unlock(&sc->mtx);
	return (0);
#else
	sc->hw_busy = true;
	req->error = 0;
	mtx_unlock(&sc->mtx);
	return (0);
#endif
}

static uint64_t
rpi_hevc_elapsed_ns(const struct timespec *start)
{
	struct timespec now;

	getnanouptime(&now);
	timespecsub(&now, start, &now);
	if (now.tv_sec < 0)
		return (0);
	return ((uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec);
}

static int
rpi_hevc_ioc_wait(struct rpi_hevc_softc *sc, struct hevc_wait *req)
{
	struct timespec start;

	if (req->job_seq == 0)
		return (EINVAL);

	getnanouptime(&start);
	req->status = 0;
	req->error = 0;

	mtx_lock(&sc->mtx);
	if (req->job_seq > sc->next_job_seq) {
		mtx_unlock(&sc->mtx);
		return (EINVAL);
	}
#if !RPI_HEVC_HW_SUBMIT_VERIFIED
	/*
	 * While hardware submit is disabled, every issued job_seq is rejected
	 * with EOPNOTSUPP (never HEVC_JOB_STATUS_DONE).
	 */
	req->error = EOPNOTSUPP;
	mtx_unlock(&sc->mtx);
	req->elapsed_ns = rpi_hevc_elapsed_ns(&start);
	return (0);
#else
	{
		uint64_t reset_gen;
		uint32_t timeout_ms;
		int error, ticks;

		timeout_ms = req->timeout_ms;
		if (timeout_ms == 0)
			timeout_ms = HEVC_DEFAULT_TIMEOUT_MS;
		if (timeout_ms > RPI_HEVC_MAX_TIMEOUT_MS)
			timeout_ms = RPI_HEVC_MAX_TIMEOUT_MS;

		ticks = (int)(((uint64_t)timeout_ms * hz + 999) / 1000);
		if (ticks < 1)
			ticks = 1;

		reset_gen = sc->reset_gen;
		while (req->job_seq > sc->last_completed_seq && !sc->dying) {
			error = mtx_sleep(&sc->last_completed_seq, &sc->mtx,
			    PCATCH, "hevcwait", ticks);
			if (sc->reset_gen != reset_gen) {
				req->status |= HEVC_JOB_STATUS_RESET;
				req->error = ECANCELED;
				break;
			}
			if (error == EWOULDBLOCK) {
				atomic_add_64(&sc->timeouts, 1);
				req->status |= HEVC_JOB_STATUS_TIMEOUT;
				req->error = ETIMEDOUT;
				break;
			}
			if (error != 0) {
				req->error = error;
				mtx_unlock(&sc->mtx);
				req->elapsed_ns = rpi_hevc_elapsed_ns(&start);
				return (error);
			}
		}
		if (sc->dying && req->error == 0) {
			req->error = ENXIO;
		} else if (req->error == 0 &&
		    req->job_seq <= sc->last_completed_seq) {
			req->status |= HEVC_JOB_STATUS_DONE;
		}
		mtx_unlock(&sc->mtx);
	}

	req->elapsed_ns = rpi_hevc_elapsed_ns(&start);
	/*
	 * Return 0 when status/error is populated so ioctl copies the struct
	 * (including HEVC_JOB_STATUS_TIMEOUT / RESET / error) back to caller.
	 */
	if ((req->status & (HEVC_JOB_STATUS_DONE | HEVC_JOB_STATUS_TIMEOUT |
	    HEVC_JOB_STATUS_RESET)) != 0)
		return (0);
	return (req->error);
#endif
}

static int
rpi_hevc_dev_ioctl(struct cdev *cdev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct rpi_hevc_client *client;
	struct rpi_hevc_softc *sc;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	sc = client->sc;

	switch (cmd) {
	case HEVC_IOC_GET_CAPS:
		return (rpi_hevc_ioc_get_caps(sc, (struct hevc_caps *)data));
	case HEVC_IOC_CREATE_BUF:
		return (rpi_hevc_ioc_create_buf(client,
		    (struct hevc_create_buf *)data));
	case HEVC_IOC_DESTROY_BUF:
		return (rpi_hevc_ioc_destroy_buf(client,
		    (struct hevc_destroy_buf *)data));
	case HEVC_IOC_MMAP_INFO:
		return (rpi_hevc_ioc_mmap_info(client,
		    (struct hevc_mmap_info *)data));
	case HEVC_IOC_SUBMIT:
		return (rpi_hevc_ioc_submit(client,
		    (struct hevc_submit *)data));
	case HEVC_IOC_WAIT:
		return (rpi_hevc_ioc_wait(sc, (struct hevc_wait *)data));
	case HEVC_IOC_RESET:
		rpi_hevc_hw_reset(sc);
		return (0);
	default:
		return (ENOTTY);
	}
}

static int
rpi_hevc_clk_enable(device_t dev, uint32_t *measured_hz)
{
	union msg_clock_state_body state;
	union msg_get_clock_rate_body rate;
	device_t firmware;
	int error;

	firmware = devclass_get_device(devclass_find("bcm2835_firmware"), 0);
	if (firmware == NULL) {
		device_printf(dev, "bcm2835_firmware device not found\n");
		return (ENXIO);
	}

	memset(&state, 0, sizeof(state));
	state.req.clock_id = BCM2835_FIRMWARE_CLOCK_ID_HEVC;
	state.req.state = BCM2835_FIRMWARE_CLOCK_STATE_ON;
	error = bcm2835_firmware_property_quiet(firmware,
	    BCM2835_FIRMWARE_TAG_SET_CLOCK_STATE, &state, sizeof(state));
	if (error != 0) {
		device_printf(dev, "SET_CLOCK_STATE(HEVC) failed: %d\n", error);
		return (error);
	}
	if ((state.resp.state & BCM2835_FIRMWARE_CLOCK_STATE_NO_CLOCK) != 0) {
		device_printf(dev, "firmware reports no HEVC clock\n");
		return (ENXIO);
	}

	memset(&rate, 0, sizeof(rate));
	rate.req.clock_id = BCM2835_FIRMWARE_CLOCK_ID_HEVC;
	error = bcm2835_firmware_property_quiet(firmware,
	    BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED, &rate, sizeof(rate));
	if (error == 0)
		*measured_hz = rate.resp.rate_hz;
	else
		*measured_hz = 0;

	return (0);
}

#if RPI_HEVC_HW_SUBMIT_VERIFIED
static int
rpi_hevc_intr(void *arg)
{
	struct rpi_hevc_softc *sc;
	uint32_t ictrl;

	sc = arg;
	atomic_add_64(&sc->irq_count, 1);

	if (sc->intc_res == NULL)
		return (FILTER_STRAY);
	ictrl = bus_read_4(sc->intc_res, RPI_HEVC_INTC_ICTRL);
	if ((ictrl & ARG_IC_ICTRL_ALL_INT_MASK) == 0)
		return (FILTER_STRAY);
	/*
	 * Acknowledge only the pending interrupt status bits (never write back
	 * unrelated EDGE/EN/reserved bits).  Confirm exact W1C vs. clear-bit
	 * semantics on real Pi 5 silicon before setting
	 * RPI_HEVC_HW_SUBMIT_VERIFIED to 1.
	 */
	bus_write_4(sc->intc_res, RPI_HEVC_INTC_ICTRL,
	    ictrl & ARG_IC_ICTRL_ALL_INT_MASK);
	if ((ictrl & RPI_HEVC_INTC_PHASE2_INT) != 0) {
		/*
		 * Note: sc->mtx is MTX_DEF and cannot be acquired in a fast
		 * interrupt filter.  Switch completion state protection to a
		 * dedicated MTX_SPIN or move handling to a threaded ithread
		 * before enabling RPI_HEVC_HW_SUBMIT_VERIFIED.
		 */
		sc->hw_busy = false;
		sc->last_completed_seq = sc->next_job_seq;
		atomic_add_64(&sc->jobs_completed, 1);
		wakeup(&sc->last_completed_seq);
	}
	return (FILTER_HANDLED);
}
#endif

static int
rpi_hevc_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "BCM2712 HEVC decoder");
	return (BUS_PROBE_DEFAULT);
}

static int
rpi_hevc_sysctl_state(SYSCTL_HANDLER_ARGS)
{
	struct rpi_hevc_softc *sc;
	const char *state;

	sc = arg1;
	/* Lockless read: sc->mtx may be destroyed before sysctl teardown. */
	state = sc->state != NULL ? sc->state : "unknown";
	return (sysctl_handle_string(oidp, __DECONST(char *, state), 0, req));
}

static int
rpi_hevc_attach(device_t dev)
{
	struct rpi_hevc_softc *sc;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid *tree;
	struct make_dev_args args;
	int error, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->state = "disabled";
	mtx_init(&sc->mtx, device_get_nameunit(dev), NULL, MTX_DEF);

	sysctl_ctx_init(&sc->sysctl_ctx);
	ctx = &sc->sysctl_ctx;
	tree = device_get_sysctl_tree(dev);
	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "state",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    rpi_hevc_sysctl_state, "A", "Driver bring-up state");
	SYSCTL_ADD_U32(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "clock_hz",
	    CTLFLAG_RD, &sc->clock_hz, 0, "Measured HEVC clock (Hz)");
	SYSCTL_ADD_INT(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "iommu_attached",
	    CTLFLAG_RD, &sc->iommu_attached, 0,
	    "1 if bound to an enabled bcm2712_iommu instance");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "irq_count",
	    CTLFLAG_RD, &sc->irq_count, 0, "Observed HEVC interrupts");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "jobs_submitted",
	    CTLFLAG_RD, &sc->jobs_submitted, 0, "Submitted HEVC decode jobs");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "jobs_completed",
	    CTLFLAG_RD, &sc->jobs_completed, 0, "Completed HEVC decode jobs");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "timeouts",
	    CTLFLAG_RD, &sc->timeouts, 0, "Timed-out HEVC wait calls");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "resets",
	    CTLFLAG_RD, &sc->resets, 0, "HEVC soft resets");

	if (!rpi_hevc_enable) {
		device_printf(dev, "not enabled, see hw.rpi_hevc.enable\n");
		return (0);
	}

	error = rpi_hevc_clk_enable(dev, &sc->clock_hz);
	if (error != 0) {
		sc->state = "clock_failed";
		return (0);
	}

	rid = RPI_HEVC_RES_MAIN;
	sc->hevc_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (sc->hevc_res == NULL) {
		device_printf(dev, "cannot map HEVC register block\n");
		sc->state = "map_hevc_failed";
		goto fail;
	}

	rid = RPI_HEVC_RES_INTC;
	sc->intc_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (sc->intc_res == NULL) {
		device_printf(dev, "cannot map HEVC intc register block\n");
		sc->state = "map_intc_failed";
		goto fail;
	}

	rid = 0;
	sc->irq_res = bus_alloc_resource_any(dev, SYS_RES_IRQ, &rid, RF_ACTIVE);
	if (sc->irq_res == NULL) {
		device_printf(dev, "cannot allocate IRQ resource\n");
		sc->state = "irq_alloc_failed";
		goto fail;
	}

#if RPI_HEVC_HW_SUBMIT_VERIFIED
	error = bus_setup_intr(dev, sc->irq_res, INTR_TYPE_MISC | INTR_MPSAFE,
	    rpi_hevc_intr, NULL, sc, &sc->intrhand);
	if (error != 0) {
		device_printf(dev, "cannot setup interrupt: %d\n", error);
		sc->state = "irq_setup_failed";
		goto fail;
	}
#endif

	sc->iommu = bcm2712_iommu_find(dev);
	sc->iommu_attached = (sc->iommu != NULL) ? 1 : 0;

	make_dev_args_init(&args);
	args.mda_flags = MAKEDEV_CHECKNAME | MAKEDEV_WAITOK;
	args.mda_devsw = &rpi_hevc_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_WHEEL;
	args.mda_mode = 0660;
	args.mda_si_drv1 = sc;
	error = make_dev_s(&args, &sc->cdev, "hevc%d", device_get_unit(dev));
	if (error != 0) {
		device_printf(dev, "cannot create /dev/hevc%d: %d\n",
		    device_get_unit(dev), error);
		sc->state = "cdev_failed";
		goto fail;
	}

	sc->state = "ready";
	device_printf(dev,
	    "ready (clock %u Hz, iommu=%s, submit=%s)\n",
	    sc->clock_hz,
	    sc->iommu != NULL ? "attached" : "none",
	    RPI_HEVC_HW_SUBMIT_VERIFIED ? "enabled" : "stub");
	return (0);

fail:
	if (sc->cdev != NULL) {
		destroy_dev(sc->cdev);
		sc->cdev = NULL;
	}
	if (sc->intrhand != NULL) {
		bus_teardown_intr(dev, sc->irq_res, sc->intrhand);
		sc->intrhand = NULL;
	}
	if (sc->irq_res != NULL) {
		bus_release_resource(dev, SYS_RES_IRQ, 0, sc->irq_res);
		sc->irq_res = NULL;
	}
	if (sc->intc_res != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, RPI_HEVC_RES_INTC,
		    sc->intc_res);
		sc->intc_res = NULL;
	}
	if (sc->hevc_res != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, RPI_HEVC_RES_MAIN,
		    sc->hevc_res);
		sc->hevc_res = NULL;
	}
	return (0);
}

static int
rpi_hevc_detach(device_t dev)
{
	struct rpi_hevc_softc *sc;

	sc = device_get_softc(dev);
	mtx_lock(&sc->mtx);
	if (sc->open_count > 0 || atomic_load_int(&sc->active_maps) > 0) {
		mtx_unlock(&sc->mtx);
		return (EBUSY);
	}
	sc->dying = true;
	wakeup(&sc->last_completed_seq);
	mtx_unlock(&sc->mtx);

	sysctl_ctx_free(&sc->sysctl_ctx);

	if (sc->cdev != NULL) {
		destroy_dev(sc->cdev);
		sc->cdev = NULL;
	}
	if (sc->intrhand != NULL)
		bus_teardown_intr(dev, sc->irq_res, sc->intrhand);
	if (sc->irq_res != NULL)
		bus_release_resource(dev, SYS_RES_IRQ, 0, sc->irq_res);
	if (sc->intc_res != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, RPI_HEVC_RES_INTC,
		    sc->intc_res);
	if (sc->hevc_res != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, RPI_HEVC_RES_MAIN,
		    sc->hevc_res);
	mtx_destroy(&sc->mtx);
	return (0);
}

static device_method_t rpi_hevc_methods[] = {
	DEVMETHOD(device_probe,		rpi_hevc_probe),
	DEVMETHOD(device_attach,	rpi_hevc_attach),
	DEVMETHOD(device_detach,	rpi_hevc_detach),
	DEVMETHOD_END
};

DEFINE_CLASS_0(rpi_hevc, rpi_hevc_driver, rpi_hevc_methods,
    sizeof(struct rpi_hevc_softc));
DRIVER_MODULE(rpi_hevc, simplebus, rpi_hevc_driver, 0, 0);
MODULE_DEPEND(rpi_hevc, bcm2835_firmware, 1, 1, 1);
MODULE_DEPEND(rpi_hevc, bcm2712_iommu, 1, 1, 1);
MODULE_VERSION(rpi_hevc, 1);
