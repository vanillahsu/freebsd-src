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
 * Fences of v3d(4), and the two ways in which programs name them: syncobjs,
 * which belong to an open render node, and sync files, which are descriptors.
 */

#ifndef _V3D_SYNC_H_
#define	_V3D_SYNC_H_

/* Signalled once, at the end of a job.  Each fence is signalled some day. */
struct v3d_fence;
/* A place for a fence, which may be empty or get another one */
struct v3d_syncobj;
struct knote;

struct v3d_fence *v3d_fence_create(void);
struct v3d_fence *v3d_fence_ref(struct v3d_fence *fence);
void	v3d_fence_put(struct v3d_fence *fence);
void	v3d_fence_signal(struct v3d_fence *fence, int error);
bool	v3d_fence_done(struct v3d_fence *fence);
int	v3d_fence_wait(struct v3d_fence *fence, sbintime_t end);
/* Signalled when both are */
struct v3d_fence *v3d_fence_merge(struct v3d_fence *a, struct v3d_fence *b);
/* For descriptors: ready once the fence is signalled */
int	v3d_fence_poll(struct v3d_fence *fence, int events, struct thread *td);
void	v3d_fence_kqfilter(struct v3d_fence *fence, struct knote *kn);

struct v3d_syncobj *v3d_syncobj_create(bool signaled);
struct v3d_syncobj *v3d_syncobj_ref(struct v3d_syncobj *obj);
void	v3d_syncobj_put(struct v3d_syncobj *obj);
struct v3d_fence *v3d_syncobj_get(struct v3d_syncobj *obj);
void	v3d_syncobj_set(struct v3d_syncobj *obj, struct v3d_fence *fence);
void	v3d_syncobj_signal(struct v3d_syncobj *obj);
int	v3d_syncobj_wait(struct v3d_syncobj **objs, uint32_t n, bool all,
	    bool for_submit, sbintime_t end, uint32_t *first);

int	v3d_sync_file_create(struct thread *td, struct v3d_fence *fence,
	    const char *name, int *fdp);
int	v3d_sync_file_get(struct thread *td, int fd, struct v3d_fence **fencep);
int	v3d_syncobj_file_create(struct thread *td, struct v3d_syncobj *obj,
	    int *fdp);
int	v3d_syncobj_file_get(struct thread *td, int fd,
	    struct v3d_syncobj **objp);
bool	v3d_sync_file_open(void);

#endif /* !_V3D_SYNC_H_ */
