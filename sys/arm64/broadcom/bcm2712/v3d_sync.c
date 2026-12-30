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
 * Fences, syncobjs and sync files of v3d(4), see v3d_sync.h.
 *
 * One lock and one wait channel are enough for all of them: there are few
 * waiters, and few jobs end at the same time.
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
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/selinfo.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/user.h>

#include <arm64/broadcom/bcm2712/v3d_drm.h>
#include <arm64/broadcom/bcm2712/v3d_sync.h>

/* Lets a merged fence know that one of its two parts is done */
struct v3d_fence_link {
	TAILQ_ENTRY(v3d_fence_link) link;
	struct v3d_fence	*merged;
};

struct v3d_fence {
	u_int			refs;
	bool			done;
	int			error;
	struct timespec		time;	/* When it was signalled */
	struct selinfo		sel;	/* Of the sync files */
	TAILQ_HEAD(, v3d_fence_link) links;
	TAILQ_ENTRY(v3d_fence)	next;	/* While it is being signalled */
	/* Only for a merged one */
	struct v3d_fence_link	parts[2];
	u_int			pending;
};

struct v3d_syncobj {
	u_int			refs;
	struct v3d_fence	*fence;	/* NULL if there is none */
};

struct v3d_sync_file {
	struct v3d_fence	*fence;
	char			name[32];
};

TAILQ_HEAD(v3d_fence_list, v3d_fence);

static struct mtx v3d_sync_mtx;
MTX_SYSINIT(v3d_sync, &v3d_sync_mtx, "v3d sync", MTX_DEF);
static int v3d_sync_chan;
static u_int v3d_sync_files;

static MALLOC_DEFINE(M_V3DSYNC, "v3dsync", "V3D fences");

/*
 * Fences
 */
struct v3d_fence *
v3d_fence_create(void)
{
	struct v3d_fence *fence;

	fence = malloc(sizeof(*fence), M_V3DSYNC, M_WAITOK | M_ZERO);
	fence->refs = 1;
	TAILQ_INIT(&fence->links);
	knlist_init_mtx(&fence->sel.si_note, &v3d_sync_mtx);
	return (fence);
}

static void
v3d_fence_free(struct v3d_fence *fence)
{
	seldrain(&fence->sel);
	knlist_destroy(&fence->sel.si_note);
	free(fence, M_V3DSYNC);
}

struct v3d_fence *
v3d_fence_ref(struct v3d_fence *fence)
{
	if (fence != NULL) {
		mtx_lock(&v3d_sync_mtx);
		fence->refs++;
		mtx_unlock(&v3d_sync_mtx);
	}
	return (fence);
}

void
v3d_fence_put(struct v3d_fence *fence)
{
	bool last;

	if (fence == NULL)
		return;
	mtx_lock(&v3d_sync_mtx);
	KASSERT(fence->refs > 0, ("v3d: fence without references"));
	last = --fence->refs == 0;
	mtx_unlock(&v3d_sync_mtx);
	if (last)
		v3d_fence_free(fence);
}

/*
 * A merged fence may be a part of another one, and so on.  This is no
 * recursion, as programs decide how many there are.
 */
void
v3d_fence_signal(struct v3d_fence *fence, int error)
{
	struct v3d_fence_list list, unused;
	struct v3d_fence_link *part;
	struct v3d_fence *merged;

	TAILQ_INIT(&list);
	TAILQ_INIT(&unused);
	mtx_lock(&v3d_sync_mtx);
	KASSERT(!fence->done, ("v3d: fence signalled twice"));
	fence->error = error;
	fence->refs++;
	TAILQ_INSERT_TAIL(&list, fence, next);
	while ((fence = TAILQ_FIRST(&list)) != NULL) {
		TAILQ_REMOVE(&list, fence, next);
		nanouptime(&fence->time);
		fence->done = true;
		KNOTE_LOCKED(&fence->sel.si_note, 0);
		selwakeup(&fence->sel);
		/* Each link has a reference to the merged fence. */
		while ((part = TAILQ_FIRST(&fence->links)) != NULL) {
			TAILQ_REMOVE(&fence->links, part, link);
			merged = part->merged;
			if (merged->error == 0)
				merged->error = fence->error;
			if (--merged->pending == 0)
				TAILQ_INSERT_TAIL(&list, merged, next);
			else
				merged->refs--;
		}
		if (--fence->refs == 0)
			TAILQ_INSERT_TAIL(&unused, fence, next);
	}
	wakeup(&v3d_sync_chan);
	mtx_unlock(&v3d_sync_mtx);

	while ((fence = TAILQ_FIRST(&unused)) != NULL) {
		TAILQ_REMOVE(&unused, fence, next);
		v3d_fence_free(fence);
	}
}

bool
v3d_fence_done(struct v3d_fence *fence)
{
	bool done;

	mtx_lock(&v3d_sync_mtx);
	done = fence->done;
	mtx_unlock(&v3d_sync_mtx);
	return (done);
}

/* A fence that is signalled when both are.  The error is that of the first. */
struct v3d_fence *
v3d_fence_merge(struct v3d_fence *a, struct v3d_fence *b)
{
	struct v3d_fence *merged, *parts[2] = { a, b };
	int i;

	merged = v3d_fence_create();
	mtx_lock(&v3d_sync_mtx);
	for (i = 0; i < 2; i++) {
		if (parts[i]->done) {
			if (merged->error == 0)
				merged->error = parts[i]->error;
			if (timespeccmp(&parts[i]->time, &merged->time, >))
				merged->time = parts[i]->time;
			continue;
		}
		merged->parts[i].merged = merged;
		TAILQ_INSERT_TAIL(&parts[i]->links, &merged->parts[i], link);
		merged->pending++;
		merged->refs++;
	}
	merged->done = merged->pending == 0;
	mtx_unlock(&v3d_sync_mtx);
	return (merged);
}

/* Waits for the next change.  The end is in terms of sbinuptime(). */
static int
v3d_sync_sleep(sbintime_t end)
{
	int error;

	mtx_assert(&v3d_sync_mtx, MA_OWNED);

	/* Something that ended in the past may still be asked for. */
	if (end <= sbinuptime())
		return (ETIMEDOUT);
	error = msleep_sbt(&v3d_sync_chan, &v3d_sync_mtx, PCATCH, "v3dsyn",
	    end == SBT_MAX ? 0 : end, 0, C_ABSOLUTE);
	/* After the end the caller checks once more. */
	return (error == EWOULDBLOCK ? 0 : error);
}

int
v3d_fence_wait(struct v3d_fence *fence, sbintime_t end)
{
	int error;

	error = 0;
	mtx_lock(&v3d_sync_mtx);
	while (!fence->done && error == 0)
		error = v3d_sync_sleep(end);
	mtx_unlock(&v3d_sync_mtx);
	return (error);
}

/*
 * Syncobjs
 */
struct v3d_syncobj *
v3d_syncobj_create(bool signaled)
{
	struct v3d_syncobj *obj;

	obj = malloc(sizeof(*obj), M_V3DSYNC, M_WAITOK | M_ZERO);
	obj->refs = 1;
	if (signaled)
		v3d_syncobj_signal(obj);
	return (obj);
}

struct v3d_syncobj *
v3d_syncobj_ref(struct v3d_syncobj *obj)
{
	mtx_lock(&v3d_sync_mtx);
	obj->refs++;
	mtx_unlock(&v3d_sync_mtx);
	return (obj);
}

void
v3d_syncobj_put(struct v3d_syncobj *obj)
{
	bool last;

	mtx_lock(&v3d_sync_mtx);
	last = --obj->refs == 0;
	mtx_unlock(&v3d_sync_mtx);
	if (last) {
		v3d_fence_put(obj->fence);
		free(obj, M_V3DSYNC);
	}
}

/* Returns its fence with a new reference, or NULL. */
struct v3d_fence *
v3d_syncobj_get(struct v3d_syncobj *obj)
{
	struct v3d_fence *fence;

	mtx_lock(&v3d_sync_mtx);
	fence = obj->fence;
	if (fence != NULL)
		fence->refs++;
	mtx_unlock(&v3d_sync_mtx);
	return (fence);
}

/* Replaces the fence, with NULL to have none. */
void
v3d_syncobj_set(struct v3d_syncobj *obj, struct v3d_fence *fence)
{
	struct v3d_fence *old;

	mtx_lock(&v3d_sync_mtx);
	if (fence != NULL)
		fence->refs++;
	old = obj->fence;
	obj->fence = fence;
	wakeup(&v3d_sync_chan);
	mtx_unlock(&v3d_sync_mtx);
	v3d_fence_put(old);
}

/* Gives it a fence that is already signalled. */
void
v3d_syncobj_signal(struct v3d_syncobj *obj)
{
	struct v3d_fence *fence;

	fence = v3d_fence_create();
	v3d_fence_signal(fence, 0);
	v3d_syncobj_set(obj, fence);
	v3d_fence_put(fence);
}

/*
 * Waits for the fences that the syncobjs have now, or that they get if
 * (for_submit) is set.  A fence that replaces one of them does not count.
 */
int
v3d_syncobj_wait(struct v3d_syncobj **objs, uint32_t n, bool all,
    bool for_submit, sbintime_t end, uint32_t *first)
{
	struct v3d_fence **fences;
	uint32_t i, ndone;
	int error;

	fences = mallocarray(n, sizeof(*fences), M_V3DSYNC, M_WAITOK | M_ZERO);
	error = 0;
	mtx_lock(&v3d_sync_mtx);
	for (;;) {
		ndone = 0;
		for (i = 0; i < n; i++) {
			if (fences[i] == NULL && objs[i]->fence != NULL) {
				fences[i] = objs[i]->fence;
				fences[i]->refs++;
			}
			if (fences[i] == NULL) {
				if (!for_submit)
					error = EINVAL;
			} else if (fences[i]->done && ndone++ == 0)
				*first = i;
		}
		if (error != 0 || ndone == n || (!all && ndone != 0))
			break;
		error = v3d_sync_sleep(end);
		if (error != 0)
			break;
	}
	mtx_unlock(&v3d_sync_mtx);
	for (i = 0; i < n; i++)
		v3d_fence_put(fences[i]);
	free(fences, M_V3DSYNC);
	return (error);
}

/*
 * Sync files.  They can be read from, in terms of poll(2) and kevent(2), once
 * the fence is signalled.
 */
static fo_ioctl_t	v3d_sync_ioctl;
static fo_poll_t	v3d_sync_poll;
static fo_kqfilter_t	v3d_sync_kqfilter;
static fo_stat_t	v3d_sync_stat;
static fo_close_t	v3d_sync_close;
static fo_fill_kinfo_t	v3d_sync_fill_kinfo;

static const struct fileops v3d_sync_fileops = {
	.fo_read =	invfo_rdwr,
	.fo_write =	invfo_rdwr,
	.fo_truncate =	invfo_truncate,
	.fo_ioctl =	v3d_sync_ioctl,
	.fo_poll =	v3d_sync_poll,
	.fo_kqfilter =	v3d_sync_kqfilter,
	.fo_stat =	v3d_sync_stat,
	.fo_close =	v3d_sync_close,
	.fo_chmod =	invfo_chmod,
	.fo_chown =	invfo_chown,
	.fo_sendfile =	invfo_sendfile,
	.fo_fill_kinfo = v3d_sync_fill_kinfo,
	.fo_cmp =	file_kcmp_generic,
	.fo_flags =	DFLAG_PASSABLE,
};

static void	v3d_sync_filt_detach(struct knote *kn);
static int	v3d_sync_filt_event(struct knote *kn, long hint);

static const struct filterops v3d_sync_filterops = {
	.f_isfd =	1,
	.f_detach =	v3d_sync_filt_detach,
	.f_event =	v3d_sync_filt_event,
	.f_copy =	knote_triv_copy,
};

int
v3d_sync_file_create(struct thread *td, struct v3d_fence *fence,
    const char *name, int *fdp)
{
	struct v3d_sync_file *sf;
	struct file *fp;
	int error;

	error = falloc(td, &fp, fdp, O_CLOEXEC);
	if (error != 0)
		return (error);
	sf = malloc(sizeof(*sf), M_V3DSYNC, M_WAITOK | M_ZERO);
	sf->fence = v3d_fence_ref(fence);
	strlcpy(sf->name, name, sizeof(sf->name));
	mtx_lock(&v3d_sync_mtx);
	v3d_sync_files++;
	mtx_unlock(&v3d_sync_mtx);
	finit(fp, FREAD | FWRITE, DTYPE_DEV, sf, &v3d_sync_fileops);
	fdrop(fp, td);
	return (0);
}

/* The fence of the descriptor, with a new reference */
int
v3d_sync_file_get(struct thread *td, int fd, struct v3d_fence **fencep)
{
	struct v3d_sync_file *sf;
	struct file *fp;
	int error;

	error = fget(td, fd, &cap_no_rights, &fp);
	if (error != 0)
		return (error);
	if (fp->f_ops == &v3d_sync_fileops) {
		sf = fp->f_data;
		*fencep = v3d_fence_ref(sf->fence);
	} else
		error = EINVAL;
	fdrop(fp, td);
	return (error);
}

static fo_close_t	v3d_syncobj_file_close;

static const struct fileops v3d_syncobj_fileops = {
	.fo_read =	invfo_rdwr,
	.fo_write =	invfo_rdwr,
	.fo_truncate =	invfo_truncate,
	.fo_ioctl =	invfo_ioctl,
	.fo_poll =	invfo_poll,
	.fo_kqfilter =	invfo_kqfilter,
	.fo_stat =	v3d_sync_stat,
	.fo_close =	v3d_syncobj_file_close,
	.fo_chmod =	invfo_chmod,
	.fo_chown =	invfo_chown,
	.fo_sendfile =	invfo_sendfile,
	.fo_fill_kinfo = v3d_sync_fill_kinfo,
	.fo_cmp =	file_kcmp_generic,
	.fo_flags =	DFLAG_PASSABLE,
};

int
v3d_syncobj_file_create(struct thread *td, struct v3d_syncobj *obj, int *fdp)
{
	struct file *fp;
	int error;

	error = falloc(td, &fp, fdp, O_CLOEXEC);
	if (error != 0)
		return (error);
	v3d_syncobj_ref(obj);
	mtx_lock(&v3d_sync_mtx);
	v3d_sync_files++;
	mtx_unlock(&v3d_sync_mtx);
	finit(fp, FREAD | FWRITE, DTYPE_DEV, obj, &v3d_syncobj_fileops);
	fdrop(fp, td);
	return (0);
}

/* The syncobj of the descriptor, with a new reference */
int
v3d_syncobj_file_get(struct thread *td, int fd, struct v3d_syncobj **objp)
{
	struct file *fp;
	int error;

	error = fget(td, fd, &cap_no_rights, &fp);
	if (error != 0)
		return (error);
	if (fp->f_ops == &v3d_syncobj_fileops)
		*objp = v3d_syncobj_ref(fp->f_data);
	else
		error = EINVAL;
	fdrop(fp, td);
	return (error);
}

static int
v3d_syncobj_file_close(struct file *fp, struct thread *td)
{
	struct v3d_syncobj *obj;

	obj = fp->f_data;
	v3d_syncobj_put(obj);
	mtx_lock(&v3d_sync_mtx);
	v3d_sync_files--;
	mtx_unlock(&v3d_sync_mtx);
	return (0);
}

/* As long as there is one, this code is needed. */
bool
v3d_sync_file_open(void)
{
	bool open;

	mtx_lock(&v3d_sync_mtx);
	open = v3d_sync_files != 0;
	mtx_unlock(&v3d_sync_mtx);
	return (open);
}

static int
v3d_sync_merge(struct v3d_sync_file *sf, struct v3d_drm_sync_merge *arg,
    struct thread *td)
{
	struct v3d_fence *merged, *other;
	char name[sizeof(arg->name) + 1];
	int error;

	if (arg->flags != 0 || arg->pad != 0)
		return (EINVAL);
	error = v3d_sync_file_get(td, arg->fd2, &other);
	if (error != 0)
		return (error == EBADF ? ENOENT : error);
	merged = v3d_fence_merge(sf->fence, other);
	memcpy(name, arg->name, sizeof(arg->name));
	name[sizeof(arg->name)] = '\0';
	error = v3d_sync_file_create(td, merged, name, &arg->fence);
	v3d_fence_put(merged);
	v3d_fence_put(other);
	return (error);
}

/* A merged fence is shown as one, too. */
static int
v3d_sync_info(struct v3d_sync_file *sf, struct v3d_drm_sync_file_info *arg)
{
	struct v3d_drm_sync_fence_info info;
	int error;

	if (arg->flags != 0 || arg->pad != 0)
		return (EINVAL);
	memset(&info, 0, sizeof(info));
	strlcpy(info.obj_name, "v3d", sizeof(info.obj_name));
	strlcpy(info.driver_name, "v3d", sizeof(info.driver_name));
	mtx_lock(&v3d_sync_mtx);
	if (sf->fence->done) {
		info.status = sf->fence->error != 0 ? -sf->fence->error : 1;
		info.timestamp_ns = sf->fence->time.tv_sec * 1000000000ull +
		    sf->fence->time.tv_nsec;
	}
	mtx_unlock(&v3d_sync_mtx);

	error = 0;
	if (arg->num_fences != 0)
		error = copyout(&info, (void *)(uintptr_t)arg->sync_fence_info,
		    sizeof(info));
	memcpy(arg->name, sf->name, sizeof(arg->name));
	arg->status = info.status;
	arg->num_fences = 1;
	return (error);
}

static int
v3d_sync_ioctl(struct file *fp, u_long cmd, void *data, struct ucred *cred,
    struct thread *td)
{
	switch (cmd) {
	case V3D_DRM_SYNC_MERGE:
		return (v3d_sync_merge(fp->f_data, data, td));
	case V3D_DRM_SYNC_FILE_INFO:
		return (v3d_sync_info(fp->f_data, data));
	case FIONBIO:
	case FIOASYNC:
		return (0);
	default:
		return (ENOTTY);
	}
}

static int
v3d_sync_poll(struct file *fp, int events, struct ucred *cred,
    struct thread *td)
{
	struct v3d_sync_file *sf;

	sf = fp->f_data;
	return (v3d_fence_poll(sf->fence, events & (POLLIN | POLLRDNORM), td));
}

static int
v3d_sync_kqfilter(struct file *fp, struct knote *kn)
{
	struct v3d_sync_file *sf;

	if (kn->kn_filter != EVFILT_READ)
		return (EINVAL);
	sf = fp->f_data;
	v3d_fence_kqfilter(sf->fence, kn);
	return (0);
}

/* All of these events become ready together. */
int
v3d_fence_poll(struct v3d_fence *fence, int events, struct thread *td)
{
	bool done;

	mtx_lock(&v3d_sync_mtx);
	done = fence->done;
	if (!done && events != 0)
		selrecord(td, &fence->sel);
	mtx_unlock(&v3d_sync_mtx);
	return (done ? events : 0);
}

/* The knote has its own reference to the fence. */
void
v3d_fence_kqfilter(struct v3d_fence *fence, struct knote *kn)
{
	kn->kn_fop = &v3d_sync_filterops;
	kn->kn_hook = v3d_fence_ref(fence);
	knlist_add(&fence->sel.si_note, kn, 0);
}

static void
v3d_sync_filt_detach(struct knote *kn)
{
	struct v3d_fence *fence;

	fence = kn->kn_hook;
	knlist_remove(&fence->sel.si_note, kn, 0);
	v3d_fence_put(fence);
}

static int
v3d_sync_filt_event(struct knote *kn, long hint)
{
	struct v3d_fence *fence;

	mtx_assert(&v3d_sync_mtx, MA_OWNED);
	fence = kn->kn_hook;
	kn->kn_data = fence->done;
	return (fence->done);
}

static int
v3d_sync_stat(struct file *fp, struct stat *st, struct ucred *cred)
{
	memset(st, 0, sizeof(*st));
	return (0);
}

static int
v3d_sync_close(struct file *fp, struct thread *td)
{
	struct v3d_sync_file *sf;

	sf = fp->f_data;
	v3d_fence_put(sf->fence);
	free(sf, M_V3DSYNC);
	mtx_lock(&v3d_sync_mtx);
	v3d_sync_files--;
	mtx_unlock(&v3d_sync_mtx);
	return (0);
}

static int
v3d_sync_fill_kinfo(struct file *fp, struct kinfo_file *kif,
    struct filedesc *fdp)
{
	kif->kf_type = KF_TYPE_UNKNOWN;
	return (0);
}
