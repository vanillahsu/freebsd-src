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
 * The part of the DRM interface that the render node of v3d(4) has.  Numbers,
 * layouts and meanings are those of Linux, so that Mesa can use them.  Programs
 * take the definitions from libdrm and Mesa, and not from this file.
 *
 * Buffers are named by handles, which belong to the open file.  All pointers
 * and sizes have 64 bits.
 */

#ifndef _BCM2712_V3D_DRM_H_
#define	_BCM2712_V3D_DRM_H_

#include <sys/types.h>
#include <sys/ioccom.h>

/* Requests of all DRM drivers */

/* The kernel fills the strings, without a 0 at the end, and sets the lengths. */
struct v3d_drm_version {
	int32_t		major;
	int32_t		minor;
	int32_t		patchlevel;
	uint64_t	name_len;	/* Size of the buffer, then the length */
	char		*name;
	uint64_t	date_len;
	char		*date;
	uint64_t	desc_len;
	char		*desc;
};

struct v3d_drm_gem_close {
	uint32_t	handle;
	uint32_t	pad;
};

struct v3d_drm_get_cap {
	uint64_t	cap;
#define	V3D_DRM_CAP_PRIME		0x05
#define	V3D_DRM_CAP_TIMESTAMP_MONOTONIC	0x06
#define	V3D_DRM_CAP_SYNCOBJ		0x13
#define	V3D_DRM_CAP_SYNCOBJ_TIMELINE	0x14
	uint64_t	value;		/* Returned */
#define	V3D_DRM_PRIME_IMPORT		0x01	/* Of the value */
#define	V3D_DRM_PRIME_EXPORT		0x02
};

/* Between a handle and the descriptor of a buffer that can be shared */
struct v3d_drm_prime_handle {
	uint32_t	handle;
	uint32_t	flags;		/* O_CLOEXEC, O_RDWR; only to a file */
	int32_t		fd;
};

/*
 * A syncobj holds the fence of a job, or none.  It is named by a handle of its
 * own kind.  A sync file is a descriptor for one fence, which never changes.
 */
struct v3d_drm_syncobj_create {
	uint32_t	handle;		/* Returned, never 0 */
	uint32_t	flags;
#define	V3D_DRM_SYNCOBJ_SIGNALED	0x01
};

struct v3d_drm_syncobj_destroy {
	uint32_t	handle;
	uint32_t	pad;		/* 0 */
};

/* Between a syncobj that exists and a sync file */
struct v3d_drm_syncobj_handle {
	uint32_t	handle;
	uint32_t	flags;
#define	V3D_DRM_SYNCOBJ_SYNC_FILE	0x01	/* 0 = syncobj fd, 1 = sync file */
	int32_t		fd;
	uint32_t	pad;		/* 0 */
};

/* Newer headers, like those of libdrm 2.4.134, have one more field. */
struct v3d_drm_syncobj_handle2 {
	struct v3d_drm_syncobj_handle h;
	uint64_t	point;		/* 0 */
};

struct v3d_drm_syncobj_wait {
	uint64_t	handles;	/* Pointer to an array */
	int64_t		timeout_nsec;	/* Time of CLOCK_MONOTONIC */
	uint32_t	count_handles;
	uint32_t	flags;
#define	V3D_DRM_SYNCOBJ_WAIT_ALL	0x01
#define	V3D_DRM_SYNCOBJ_WAIT_SUBMIT	0x02	/* May have no fence yet */
#define	V3D_DRM_SYNCOBJ_WAIT_DEADLINE	0x08	/* Only a hint, not used */
	uint32_t	first_signaled;	/* Returned, index of one that is */
	uint32_t	pad;		/* 0 */
	uint64_t	deadline_nsec;
};

/* To remove the fences, or to replace them with one that is signalled */
struct v3d_drm_syncobj_array {
	uint64_t	handles;	/* Pointer to an array */
	uint32_t	count_handles;
	uint32_t	pad;		/* 0 */
};

/* Requests of sync files */

/* Returns a new file for both fences. */
struct v3d_drm_sync_merge {
	char		name[32];
	int32_t		fd2;
	int32_t		fence;		/* Returned */
	uint32_t	flags;		/* 0 */
	uint32_t	pad;		/* 0 */
};

struct v3d_drm_sync_fence_info {
	char		obj_name[32];
	char		driver_name[32];
	int32_t		status;
	uint32_t	flags;
	uint64_t	timestamp_ns;	/* CLOCK_MONOTONIC */
};

struct v3d_drm_sync_file_info {
	char		name[32];
	int32_t		status;		/* 0: not yet, 1: done, < 0: -errno */
	uint32_t	flags;		/* 0 */
	uint32_t	num_fences;	/* Not 0 to have sync_fence_info filled */
	uint32_t	pad;		/* 0 */
	uint64_t	sync_fence_info; /* Pointer */
};

/* Requests of the descriptors of buffers */

/* To get the fence of the buffer as a sync file, or to add one */
struct v3d_drm_dmabuf_sync_file {
	uint32_t	flags;
/* These are also the flags, in 64 bits, of V3D_DRM_DMABUF_SYNC. */
#define	V3D_DRM_DMABUF_SYNC_RW		0x03
#define	V3D_DRM_DMABUF_SYNC_END		0x04	/* The CPU is done. */
	int32_t		fd;
};

/* Requests of this driver */

/*
 * Queues a job: the binner, unless its list is empty, and then the renderer.
 * The jobs of a file run in their order.
 */
struct v3d_drm_submit_cl {
	uint32_t	bcl_start;	/* Command list of the binner */
	uint32_t	bcl_end;
	uint32_t	rcl_start;	/* That of the renderer */
	uint32_t	rcl_end;
	uint32_t	in_sync_bcl;	/* Syncobjs to wait for, or 0 */
	uint32_t	in_sync_rcl;
	uint32_t	out_sync;	/* Gets the fence of the job, or 0 */
	uint32_t	qma;		/* Memory for the tile lists */
	uint32_t	qms;		/* Its size */
	uint32_t	qts;		/* Tile state */
	uint64_t	bo_handles;	/* Array of the buffers that it uses */
	uint32_t	bo_handle_count;
	uint32_t	flags;
#define	V3D_DRM_SUBMIT_FLUSH_CACHE	0x01	/* This is always done. */
#define	V3D_DRM_SUBMIT_EXTENSION	0x02	/* Has extensions chain. */
	uint32_t	perfmon_id;	/* 0 */
	uint32_t	pad;		/* 0 */
	uint64_t	extensions;	/* 0 */
};

struct v3d_drm_extension {
	uint64_t	next;
	uint32_t	id;
#define	V3D_DRM_EXT_ID_MULTI_SYNC			0x01
#define	V3D_DRM_EXT_ID_CPU_INDIRECT_CSD			0x02
#define	V3D_DRM_EXT_ID_CPU_TIMESTAMP_QUERY		0x03
#define	V3D_DRM_EXT_ID_CPU_RESET_TIMESTAMP_QUERY	0x04
#define	V3D_DRM_EXT_ID_CPU_COPY_TIMESTAMP_QUERY		0x05
#define	V3D_DRM_EXT_ID_CPU_RESET_PERFORMANCE_QUERY	0x06
#define	V3D_DRM_EXT_ID_CPU_COPY_PERFORMANCE_QUERY	0x07
	uint32_t	flags;		/* Must be zero */
};

struct v3d_drm_sem {
	uint32_t	handle;		/* Syncobj */
	uint32_t	flags;		/* Reserved */
	uint64_t	point;		/* For timeline syncobjs */
	uint64_t	mbz[2];		/* Must be zero */
};

enum v3d_drm_queue {
	V3D_DRM_QUEUE_BIN = 0,
	V3D_DRM_QUEUE_RENDER = 1,
	V3D_DRM_QUEUE_TFU = 2,
	V3D_DRM_QUEUE_CSD = 3,
	V3D_DRM_QUEUE_CACHE_CLEAN = 4,
	V3D_DRM_QUEUE_CPU = 5
};

struct v3d_drm_multi_sync {
	struct v3d_drm_extension base;
	uint64_t	in_syncs;	/* Array of struct v3d_drm_sem */
	uint64_t	out_syncs;	/* Array of struct v3d_drm_sem */
	uint32_t	in_sync_count;
	uint32_t	out_sync_count;
	uint32_t	wait_stage;	/* enum v3d_drm_queue */
	uint32_t	pad;		/* Must be zero */
};

/* Queues a job to the Texture Formatting Unit (TFU). */
struct v3d_drm_submit_tfu {
	uint32_t	icfg;
	uint32_t	iia;
	uint32_t	iis;
	uint32_t	ica;
	uint32_t	iua;
	uint32_t	ioa;
	uint32_t	ios;
	uint32_t	coef[4];
	uint32_t	bo_handles[4];	/* First is output, 0 for unused */
	uint32_t	in_sync;
	uint32_t	out_sync;
	uint32_t	flags;
	uint64_t	extensions;	/* 0 */
	struct {
		uint32_t	ioc;
		uint32_t	pad;
	} v71;
};

/* Queues a Compute Shader Dispatch (CSD) job. */
struct v3d_drm_submit_csd {
	uint32_t	cfg[7];
	uint32_t	coef[4];
	uint64_t	bo_handles;	/* Array of the buffers that it uses */
	uint32_t	bo_handle_count;
	uint32_t	in_sync;
	uint32_t	out_sync;
	uint32_t	perfmon_id;	/* 0 */
	uint64_t	extensions;	/* Offset 72, matches Mesa/Linux UAPI */
	uint32_t	flags;
	uint32_t	pad;		/* 0 */
};

/* Queues a CPU-side job described by chained v3d_drm_extension entries. */
struct v3d_drm_submit_cpu {
	uint64_t	bo_handles;	/* Array of the buffers that it uses */
	uint32_t	bo_handle_count;
	uint32_t	flags;
	uint64_t	extensions;	/* 0; total 24 bytes */
};

_Static_assert(__offsetof(struct v3d_drm_submit_csd, extensions) == 72,
    "v3d_drm_submit_csd.extensions must be at offset 72");
_Static_assert(sizeof(struct v3d_drm_submit_csd) == 88,
    "v3d_drm_submit_csd must be 88 bytes");
_Static_assert(sizeof(struct v3d_drm_submit_cpu) == 24,
    "v3d_drm_submit_cpu must be 24 bytes");

#define	V3D_DRM_MAX_PERF_COUNTERS	32

struct v3d_drm_perfmon_create {
	uint32_t	id;		/* Returned */
	uint32_t	ncounters;
	uint8_t		counters[V3D_DRM_MAX_PERF_COUNTERS];
};

struct v3d_drm_perfmon_destroy {
	uint32_t	id;
};

struct v3d_drm_perfmon_get_values {
	uint32_t	id;
	uint32_t	pad;		/* 0 */
	uint64_t	values_ptr;	/* Array of ncounters uint64_t values */
};

_Static_assert(sizeof(struct v3d_drm_perfmon_create) == 40,
    "v3d_drm_perfmon_create must be 40 bytes");
_Static_assert(sizeof(struct v3d_drm_perfmon_destroy) == 4,
    "v3d_drm_perfmon_destroy must be 4 bytes");
_Static_assert(sizeof(struct v3d_drm_perfmon_get_values) == 16,
    "v3d_drm_perfmon_get_values must be 16 bytes");

/* Waits until no job uses the buffer. */
struct v3d_drm_wait_bo {
	uint32_t	handle;
	uint32_t	pad;		/* 0 */
	uint64_t	timeout_ns;
};

struct v3d_drm_create_bo {
	uint32_t	size;		/* Rounded up to whole pages */
	uint32_t	flags;		/* 0 */
	uint32_t	handle;		/* Returned, never 0 */
	uint32_t	offset;		/* Returned, address in the V3D */
};

struct v3d_drm_mmap_bo {
	uint32_t	handle;
	uint32_t	flags;		/* 0 */
	uint64_t	offset;		/* Returned, for mmap(2) */
};

struct v3d_drm_get_param {
	uint32_t	param;
	uint32_t	pad;		/* 0 */
	uint64_t	value;		/* Returned */
};

enum v3d_drm_param {
	V3D_DRM_PARAM_UIFCFG = 0,
	V3D_DRM_PARAM_HUB_IDENT1 = 1,
	V3D_DRM_PARAM_HUB_IDENT2 = 2,
	V3D_DRM_PARAM_HUB_IDENT3 = 3,
	V3D_DRM_PARAM_CORE0_IDENT0 = 4,
	V3D_DRM_PARAM_CORE0_IDENT1 = 5,
	V3D_DRM_PARAM_CORE0_IDENT2 = 6,
	V3D_DRM_PARAM_TFU = 7,
	V3D_DRM_PARAM_CSD = 8,
	V3D_DRM_PARAM_CACHE_FLUSH = 9,
	V3D_DRM_PARAM_PERFMON = 10,
	V3D_DRM_PARAM_MULTISYNC = 11,
	V3D_DRM_PARAM_CPU_QUEUE = 12,
	V3D_DRM_PARAM_MAX_PERF_COUNTERS = 13,
	V3D_DRM_PARAM_SUPER_PAGES = 14,
	V3D_DRM_PARAM_GLOBAL_RESETS = 15,
	V3D_DRM_PARAM_CONTEXT_RESETS = 16
};

struct v3d_drm_get_bo_offset {
	uint32_t	handle;
	uint32_t	offset;		/* Returned, address in the V3D */
};

#define	V3D_DRM_VERSION		_IOWR('d', 0x00, struct v3d_drm_version)
#define	V3D_DRM_GEM_CLOSE	_IOW('d', 0x09, struct v3d_drm_gem_close)
#define	V3D_DRM_GET_CAP		_IOWR('d', 0x0c, struct v3d_drm_get_cap)
#define	V3D_DRM_PRIME_TO_FD	_IOWR('d', 0x2d, struct v3d_drm_prime_handle)
#define	V3D_DRM_PRIME_FROM_FD	_IOWR('d', 0x2e, struct v3d_drm_prime_handle)
#define	V3D_DRM_SYNCOBJ_CREATE	_IOWR('d', 0xbf, struct v3d_drm_syncobj_create)
#define	V3D_DRM_SYNCOBJ_DESTROY						\
	_IOWR('d', 0xc0, struct v3d_drm_syncobj_destroy)
#define	V3D_DRM_SYNCOBJ_TO_FD	_IOWR('d', 0xc1, struct v3d_drm_syncobj_handle)
#define	V3D_DRM_SYNCOBJ_TO_FD2						\
	_IOWR('d', 0xc1, struct v3d_drm_syncobj_handle2)
#define	V3D_DRM_SYNCOBJ_FROM_FD	_IOWR('d', 0xc2, struct v3d_drm_syncobj_handle)
#define	V3D_DRM_SYNCOBJ_FROM_FD2					\
	_IOWR('d', 0xc2, struct v3d_drm_syncobj_handle2)
#define	V3D_DRM_SYNCOBJ_WAIT	_IOWR('d', 0xc3, struct v3d_drm_syncobj_wait)
#define	V3D_DRM_SYNCOBJ_RESET	_IOWR('d', 0xc4, struct v3d_drm_syncobj_array)
#define	V3D_DRM_SYNCOBJ_SIGNAL	_IOWR('d', 0xc5, struct v3d_drm_syncobj_array)
#define	V3D_DRM_SYNC_MERGE	_IOWR('>', 3, struct v3d_drm_sync_merge)
#define	V3D_DRM_SYNC_FILE_INFO	_IOWR('>', 4, struct v3d_drm_sync_file_info)
#define	V3D_DRM_DMABUF_SYNC	_IOW('b', 0, uint64_t)
#define	V3D_DRM_DMABUF_EXPORT_SYNC					\
	_IOWR('b', 2, struct v3d_drm_dmabuf_sync_file)
#define	V3D_DRM_DMABUF_IMPORT_SYNC					\
	_IOW('b', 3, struct v3d_drm_dmabuf_sync_file)
#define	V3D_DRM_SUBMIT_CL	_IOWR('d', 0x40, struct v3d_drm_submit_cl)
#define	V3D_DRM_WAIT_BO		_IOWR('d', 0x41, struct v3d_drm_wait_bo)
#define	V3D_DRM_CREATE_BO	_IOWR('d', 0x42, struct v3d_drm_create_bo)
#define	V3D_DRM_MMAP_BO		_IOWR('d', 0x43, struct v3d_drm_mmap_bo)
#define	V3D_DRM_GET_PARAM	_IOWR('d', 0x44, struct v3d_drm_get_param)
#define	V3D_DRM_GET_BO_OFFSET	_IOWR('d', 0x45, struct v3d_drm_get_bo_offset)
#define	V3D_DRM_SUBMIT_TFU	_IOW('d', 0x46, struct v3d_drm_submit_tfu)
#define	V3D_DRM_SUBMIT_CSD	_IOW('d', 0x47, struct v3d_drm_submit_csd)
#define	V3D_DRM_PERFMON_CREATE						\
	_IOWR('d', 0x48, struct v3d_drm_perfmon_create)
#define	V3D_DRM_PERFMON_DESTROY						\
	_IOWR('d', 0x49, struct v3d_drm_perfmon_destroy)
#define	V3D_DRM_PERFMON_GET_VALUES					\
	_IOWR('d', 0x4a, struct v3d_drm_perfmon_get_values)
#define	V3D_DRM_SUBMIT_CPU	_IOW('d', 0x4b, struct v3d_drm_submit_cpu)

#endif /* !_BCM2712_V3D_DRM_H_ */
