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
 * Memory that several DRM devices and programs share: a dma-buf, in terms of
 * Linux.  Programs name it by a descriptor, and in each open DRM device by a
 * handle.
 */

#ifndef _V3D_DMABUF_H_
#define	_V3D_DMABUF_H_

struct v3d_dmabuf;
struct v3d_fence;

/* The things of an open file that have a handle, which is never 0 */
struct v3d_handles {
	void			**table;
	uint32_t		size;
	uint32_t		hint;	/* No handle is free below it */
};

uint32_t v3d_handle_alloc(struct v3d_handles *handles, void *item);
void	*v3d_handle_find(struct v3d_handles *handles, uint32_t handle);
void	*v3d_handle_remove(struct v3d_handles *handles, uint32_t handle);
void	v3d_handles_free(struct v3d_handles *handles);

/* Not cached, as neither the V3D nor the display takes part in coherency */
int	v3d_mem_alloc(uint32_t npages, vm_object_t *objp);

/* Has its own reference to the object, which has all its pages. */
struct v3d_dmabuf *v3d_dmabuf_create(vm_object_t obj, uint32_t npages);
struct v3d_dmabuf *v3d_dmabuf_ref(struct v3d_dmabuf *db);
void	v3d_dmabuf_put(struct v3d_dmabuf *db);
vm_object_t v3d_dmabuf_object(struct v3d_dmabuf *db);
uint32_t v3d_dmabuf_npages(struct v3d_dmabuf *db);
/* The fence of the last job that uses it, with a new reference, or NULL */
struct v3d_fence *v3d_dmabuf_get_fence(struct v3d_dmabuf *db);
void	v3d_dmabuf_set_fence(struct v3d_dmabuf *db, struct v3d_fence *fence);
bool	v3d_dmabuf_idle(struct v3d_dmabuf *db);

int	v3d_dmabuf_file_create(struct thread *td, struct v3d_dmabuf *db,
	    int flags, int *fdp);
int	v3d_dmabuf_file_get(struct thread *td, int fd, struct v3d_dmabuf **dbp);
bool	v3d_dmabuf_file_open(void);

#endif /* !_V3D_DMABUF_H_ */
