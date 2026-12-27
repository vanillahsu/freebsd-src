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
 * Memory that DRM devices share, see v3d_dmabuf.h.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/filio.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mman.h>
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/unistd.h>
#include <sys/user.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <arm64/broadcom/bcm2712/v3d_dmabuf.h>
#include <arm64/broadcom/bcm2712/v3d_drm.h>
#include <arm64/broadcom/bcm2712/v3d_sync.h>

/* How long an allocation waits for a free page */
#define	V3D_ALLOC_DELAY		(50 * SBT_1MS)
#define	V3D_ALLOC_TRIES		100

struct v3d_dmabuf {
	u_int			refs;
	uint32_t		npages;
	vm_object_t		obj;
	struct v3d_fence	*fence;
	ino_t			ino;	/* Programs compare it. */
};

/* References, fences and the numbers below */
static struct mtx v3d_dmabuf_mtx;
MTX_SYSINIT(v3d_dmabuf, &v3d_dmabuf_mtx, "v3d dmabuf", MTX_DEF);
static u_int v3d_dmabuf_files;
static ino_t v3d_dmabuf_ino;

static MALLOC_DEFINE(M_V3DBUF, "v3dbuf", "V3D shared buffers");

/* Gives the item the lowest free handle. */
uint32_t
v3d_handle_alloc(struct v3d_handles *handles, void *item)
{
	void **table;
	uint32_t i, size;

	for (i = MAX(handles->hint, 1); i < handles->size; i++) {
		if (handles->table[i] == NULL)
			break;
	}
	if (i >= handles->size) {
		size = MAX(2 * handles->size, 64);
		table = malloc(size * sizeof(*table), M_V3DBUF,
		    M_WAITOK | M_ZERO);
		if (handles->table != NULL)
			memcpy(table, handles->table,
			    handles->size * sizeof(*table));
		free(handles->table, M_V3DBUF);
		handles->table = table;
		handles->size = size;
	}
	handles->table[i] = item;
	handles->hint = i + 1;
	return (i);
}

void *
v3d_handle_find(struct v3d_handles *handles, uint32_t handle)
{
	return (handle < handles->size ? handles->table[handle] : NULL);
}

void *
v3d_handle_remove(struct v3d_handles *handles, uint32_t handle)
{
	void *item;

	item = v3d_handle_find(handles, handle);
	if (item != NULL) {
		handles->table[handle] = NULL;
		handles->hint = MIN(handles->hint, handle);
	}
	return (item);
}

/* Frees the table, but not the things in it. */
void
v3d_handles_free(struct v3d_handles *handles)
{
	free(handles->table, M_V3DBUF);
	memset(handles, 0, sizeof(*handles));
}

/* Allocates all pages, filled with zeros. */
int
v3d_mem_alloc(uint32_t npages, vm_object_t *objp)
{
	vm_object_t obj;
	vm_page_t m;
	uint32_t i;
	int error, tries;

	obj = vm_pager_allocate(OBJT_PHYS, NULL, ptoa((vm_ooffset_t)npages),
	    VM_PROT_DEFAULT, 0, NULL);
	if (obj == NULL)
		return (ENOMEM);
	VM_OBJECT_WLOCK(obj);
	/* Applies to all mappings of its pages. */
	(void)vm_object_set_memattr(obj, VM_MEMATTR_UNCACHEABLE);
	tries = 0;
	for (i = 0; i < npages;) {
		m = vm_page_grab(obj, i, VM_ALLOC_NORMAL | VM_ALLOC_NOWAIT |
		    VM_ALLOC_ZERO);
		if (m != NULL) {
			vm_page_valid(m);
			vm_page_xunbusy(m);
			tries = 0;
			i++;
			continue;
		}
		/* The failure has woken up the page daemon. */
		VM_OBJECT_WUNLOCK(obj);
		if (++tries > V3D_ALLOC_TRIES)
			error = ENOMEM;
		else
			error = tsleep_sbt(obj, PCATCH, "v3dmem",
			    V3D_ALLOC_DELAY, 0, 0);
		if (error != EWOULDBLOCK) {
			vm_object_deallocate(obj);
			return (error != 0 ? error : EINTR);
		}
		VM_OBJECT_WLOCK(obj);
	}
	VM_OBJECT_WUNLOCK(obj);
	*objp = obj;
	return (0);
}

struct v3d_dmabuf *
v3d_dmabuf_create(vm_object_t obj, uint32_t npages)
{
	struct v3d_dmabuf *db;

	db = malloc(sizeof(*db), M_V3DBUF, M_WAITOK | M_ZERO);
	db->refs = 1;
	db->npages = npages;
	vm_object_reference(obj);
	db->obj = obj;
	mtx_lock(&v3d_dmabuf_mtx);
	db->ino = ++v3d_dmabuf_ino;
	mtx_unlock(&v3d_dmabuf_mtx);
	return (db);
}

struct v3d_dmabuf *
v3d_dmabuf_ref(struct v3d_dmabuf *db)
{
	mtx_lock(&v3d_dmabuf_mtx);
	db->refs++;
	mtx_unlock(&v3d_dmabuf_mtx);
	return (db);
}

void
v3d_dmabuf_put(struct v3d_dmabuf *db)
{
	bool last;

	mtx_lock(&v3d_dmabuf_mtx);
	KASSERT(db->refs > 0, ("v3d: shared buffer without references"));
	last = --db->refs == 0;
	mtx_unlock(&v3d_dmabuf_mtx);
	if (last) {
		vm_object_deallocate(db->obj);
		v3d_fence_put(db->fence);
		free(db, M_V3DBUF);
	}
}

vm_object_t
v3d_dmabuf_object(struct v3d_dmabuf *db)
{
	return (db->obj);
}

uint32_t
v3d_dmabuf_npages(struct v3d_dmabuf *db)
{
	return (db->npages);
}

struct v3d_fence *
v3d_dmabuf_get_fence(struct v3d_dmabuf *db)
{
	struct v3d_fence *fence;

	mtx_lock(&v3d_dmabuf_mtx);
	fence = v3d_fence_ref(db->fence);
	mtx_unlock(&v3d_dmabuf_mtx);
	return (fence);
}

/*
 * The new fence replaces the old one, so it must not be signalled before that:
 * the job has to wait for it.
 */
void
v3d_dmabuf_set_fence(struct v3d_dmabuf *db, struct v3d_fence *fence)
{
	struct v3d_fence *old;

	mtx_lock(&v3d_dmabuf_mtx);
	old = db->fence;
	db->fence = v3d_fence_ref(fence);
	mtx_unlock(&v3d_dmabuf_mtx);
	v3d_fence_put(old);
}

bool
v3d_dmabuf_idle(struct v3d_dmabuf *db)
{
	bool idle;

	mtx_lock(&v3d_dmabuf_mtx);
	idle = db->fence == NULL || v3d_fence_done(db->fence);
	mtx_unlock(&v3d_dmabuf_mtx);
	return (idle);
}

/* Always a fence, which may be a new one that is signalled */
static struct v3d_fence *
v3d_dmabuf_any_fence(struct v3d_dmabuf *db)
{
	struct v3d_fence *fence;

	fence = v3d_dmabuf_get_fence(db);
	if (fence == NULL) {
		fence = v3d_fence_create();
		v3d_fence_signal(fence, 0);
	}
	return (fence);
}

/*
 * Descriptors.  They can be read from and written to, in terms of poll(2) and
 * kevent(2), when no job uses the memory.
 */
static fo_ioctl_t	v3d_dmabuf_ioctl;
static fo_poll_t	v3d_dmabuf_poll;
static fo_kqfilter_t	v3d_dmabuf_kqfilter;
static fo_stat_t	v3d_dmabuf_stat;
static fo_close_t	v3d_dmabuf_close;
static fo_seek_t	v3d_dmabuf_seek;
static fo_mmap_t	v3d_dmabuf_mmap;
static fo_fill_kinfo_t	v3d_dmabuf_fill_kinfo;

static const struct fileops v3d_dmabuf_fileops = {
	.fo_read =	invfo_rdwr,
	.fo_write =	invfo_rdwr,
	.fo_truncate =	invfo_truncate,
	.fo_ioctl =	v3d_dmabuf_ioctl,
	.fo_poll =	v3d_dmabuf_poll,
	.fo_kqfilter =	v3d_dmabuf_kqfilter,
	.fo_stat =	v3d_dmabuf_stat,
	.fo_close =	v3d_dmabuf_close,
	.fo_chmod =	invfo_chmod,
	.fo_chown =	invfo_chown,
	.fo_sendfile =	invfo_sendfile,
	.fo_seek =	v3d_dmabuf_seek,
	.fo_mmap =	v3d_dmabuf_mmap,
	.fo_fill_kinfo = v3d_dmabuf_fill_kinfo,
	.fo_cmp =	file_kcmp_generic,
	.fo_flags =	DFLAG_PASSABLE | DFLAG_SEEKABLE,
};

/* The flags are O_CLOEXEC, and O_RDWR to allow writing through mmap(2). */
int
v3d_dmabuf_file_create(struct thread *td, struct v3d_dmabuf *db, int flags,
    int *fdp)
{
	struct file *fp;
	int error;

	error = falloc(td, &fp, fdp, flags & O_CLOEXEC);
	if (error != 0)
		return (error);
	mtx_lock(&v3d_dmabuf_mtx);
	db->refs++;
	v3d_dmabuf_files++;
	mtx_unlock(&v3d_dmabuf_mtx);
	finit(fp, (flags & O_ACCMODE) == O_RDWR ? FREAD | FWRITE : FREAD,
	    DTYPE_DEV, db, &v3d_dmabuf_fileops);
	fdrop(fp, td);
	return (0);
}

/* The memory of the descriptor, with a new reference */
int
v3d_dmabuf_file_get(struct thread *td, int fd, struct v3d_dmabuf **dbp)
{
	struct file *fp;
	int error;

	error = fget(td, fd, &cap_no_rights, &fp);
	if (error != 0)
		return (error);
	if (fp->f_ops == &v3d_dmabuf_fileops)
		*dbp = v3d_dmabuf_ref(fp->f_data);
	else
		error = EINVAL;
	fdrop(fp, td);
	return (error);
}

/* As long as there is one, this code is needed. */
bool
v3d_dmabuf_file_open(void)
{
	bool open;

	mtx_lock(&v3d_dmabuf_mtx);
	open = v3d_dmabuf_files != 0;
	mtx_unlock(&v3d_dmabuf_mtx);
	return (open);
}

static int
v3d_dmabuf_export_fence(struct v3d_dmabuf *db,
    struct v3d_drm_dmabuf_sync_file *arg, struct thread *td)
{
	struct v3d_fence *fence;
	int error;

	if ((arg->flags & ~V3D_DRM_DMABUF_SYNC_RW) != 0 || arg->flags == 0)
		return (EINVAL);
	fence = v3d_dmabuf_any_fence(db);
	error = v3d_sync_file_create(td, fence, "dmabuf", &arg->fd);
	v3d_fence_put(fence);
	return (error);
}

static int
v3d_dmabuf_import_fence(struct v3d_dmabuf *db,
    struct v3d_drm_dmabuf_sync_file *arg, struct thread *td)
{
	struct v3d_fence *fence, *merged, *old;
	bool done;
	int error;

	if ((arg->flags & ~V3D_DRM_DMABUF_SYNC_RW) != 0 || arg->flags == 0)
		return (EINVAL);
	error = v3d_sync_file_get(td, arg->fd, &fence);
	if (error != 0)
		return (error);
	/* Repeats it if a job was queued meanwhile. */
	do {
		old = v3d_dmabuf_any_fence(db);
		merged = v3d_fence_merge(old, fence);
		mtx_lock(&v3d_dmabuf_mtx);
		done = db->fence == old || db->fence == NULL;
		if (done) {
			v3d_fence_ref(merged);
			if (db->fence == NULL)
				v3d_fence_ref(old);
			db->fence = merged;
		}
		mtx_unlock(&v3d_dmabuf_mtx);
		if (done)
			v3d_fence_put(old);
		v3d_fence_put(old);
		v3d_fence_put(merged);
	} while (!done);
	v3d_fence_put(fence);
	return (0);
}

static int
v3d_dmabuf_ioctl(struct file *fp, u_long cmd, void *data, struct ucred *cred,
    struct thread *td)
{
	struct v3d_dmabuf *db;
	struct v3d_fence *fence;
	uint64_t flags;
	int error;

	db = fp->f_data;
	switch (cmd) {
	case V3D_DRM_DMABUF_SYNC:
		/* There are no caches to flush. */
		flags = *(uint64_t *)data;
		if ((flags & ~(V3D_DRM_DMABUF_SYNC_RW |
		    V3D_DRM_DMABUF_SYNC_END)) != 0)
			return (EINVAL);
		if ((flags & V3D_DRM_DMABUF_SYNC_END) != 0)
			return (0);
		fence = v3d_dmabuf_any_fence(db);
		error = v3d_fence_wait(fence, SBT_MAX);
		v3d_fence_put(fence);
		return (error);
	case V3D_DRM_DMABUF_EXPORT_SYNC:
		return (v3d_dmabuf_export_fence(db, data, td));
	case V3D_DRM_DMABUF_IMPORT_SYNC:
		return (v3d_dmabuf_import_fence(db, data, td));
	case FIONBIO:
	case FIOASYNC:
		return (0);
	default:
		return (ENOTTY);
	}
}

static int
v3d_dmabuf_poll(struct file *fp, int events, struct ucred *cred,
    struct thread *td)
{
	struct v3d_fence *fence;
	int revents;

	fence = v3d_dmabuf_any_fence(fp->f_data);
	revents = v3d_fence_poll(fence, events &
	    (POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM), td);
	/* If this was the last reference, poll(2) looks again. */
	v3d_fence_put(fence);
	return (revents);
}

static int
v3d_dmabuf_kqfilter(struct file *fp, struct knote *kn)
{
	struct v3d_fence *fence;

	if (kn->kn_filter != EVFILT_READ && kn->kn_filter != EVFILT_WRITE)
		return (EINVAL);
	fence = v3d_dmabuf_any_fence(fp->f_data);
	v3d_fence_kqfilter(fence, kn);
	v3d_fence_put(fence);
	return (0);
}

static int
v3d_dmabuf_stat(struct file *fp, struct stat *st, struct ucred *cred)
{
	struct v3d_dmabuf *db;

	db = fp->f_data;
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFREG | S_IRUSR | S_IWUSR;
	st->st_nlink = 1;
	st->st_ino = db->ino;
	st->st_size = ptoa((off_t)db->npages);
	st->st_blksize = PAGE_SIZE;
	st->st_blocks = st->st_size / S_BLKSIZE;
	return (0);
}

static int
v3d_dmabuf_close(struct file *fp, struct thread *td)
{
	v3d_dmabuf_put(fp->f_data);
	mtx_lock(&v3d_dmabuf_mtx);
	v3d_dmabuf_files--;
	mtx_unlock(&v3d_dmabuf_mtx);
	return (0);
}

/* Only to find out the size */
static int
v3d_dmabuf_seek(struct file *fp, off_t offset, int whence, struct thread *td)
{
	struct v3d_dmabuf *db;

	db = fp->f_data;
	if (offset != 0)
		return (EINVAL);
	if (whence == L_XTND)
		td->td_uretoff.tdu_off = ptoa((off_t)db->npages);
	else if (whence == L_SET)
		td->td_uretoff.tdu_off = 0;
	else
		return (EINVAL);
	return (0);
}

static int
v3d_dmabuf_mmap(struct file *fp, vm_map_t map, vm_offset_t *addr,
    vm_size_t size, vm_prot_t prot, vm_prot_t cap_maxprot, int flags,
    vm_ooffset_t foff, struct thread *td)
{
	struct v3d_dmabuf *db;
	vm_ooffset_t len;
	vm_prot_t maxprot;
	int error;

	db = fp->f_data;
	len = ptoa((vm_ooffset_t)db->npages);
	maxprot = VM_PROT_READ;
	if ((fp->f_flag & FWRITE) != 0)
		maxprot |= VM_PROT_WRITE;
	maxprot &= cap_maxprot;
	if ((prot & ~maxprot) != 0)
		return (EACCES);
	if ((flags & MAP_SHARED) == 0 || foff > len || size > len - foff)
		return (EINVAL);

	vm_object_reference(db->obj);
	error = vm_mmap_object(map, addr, size, prot, maxprot, flags, db->obj,
	    foff, FALSE, td);
	if (error != 0)
		vm_object_deallocate(db->obj);
	return (error);
}

static int
v3d_dmabuf_fill_kinfo(struct file *fp, struct kinfo_file *kif,
    struct filedesc *fdp)
{
	kif->kf_type = KF_TYPE_UNKNOWN;
	return (0);
}
