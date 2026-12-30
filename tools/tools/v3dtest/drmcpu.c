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
 * Test of V3D_DRM_SUBMIT_CPU timestamp queries and indirect CSD on the render
 * node of v3d(4).  Needs hw.v3d.enable=1 and hw.v3d.render_node=1.
 *
 * usage: drmcpu [node]
 *
 * Adapts to V3D_DRM_PARAM_CPU_QUEUE, V3D_DRM_PARAM_CSD, and
 * V3D_DRM_PARAM_MULTISYNC automatically.
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arm64/broadcom/bcm2712/v3d_drm.h>
#include <arm64/broadcom/bcm2712/v3d_qpu.h>

#define	TS_COUNT		2
#define	TS_SENTINEL		0xdeadbeefcafebabeULL
#define	COPY32_OFFSET		128
#define	COPY_UNAVAIL_OFFSET	256
#define	WAIT_TIMEOUT_NS		5000000000ULL	/* 5 seconds */
#define	WG_SIZE			16
#define	INDIRECT_OFFSET		0x100		/* Non-zero offset in wg BO */
/* Start uniforms away from offset 0 so cfg[6]-relative indexing fails. */
#define	UNIF_BASE_WORDS		16
#define	UNIF_BASE_BYTES		(UNIF_BASE_WORDS * sizeof(uint32_t))
#define	BAD_HANDLE		9999

/* Local definitions matching Linux drivers/gpu/drm/v3d/uapi/drm/v3d_drm.h */
struct v3d_drm_indirect_csd {
	struct v3d_drm_extension base;
	struct v3d_drm_submit_csd submit;
	uint32_t		indirect;
	uint32_t		offset;
	uint32_t		wg_size;
	uint32_t		wg_uniform_offsets[3];
};

struct v3d_drm_timestamp_query {
	struct v3d_drm_extension base;
	uint64_t		offsets;
	uint64_t		syncs;
	uint32_t		count;
	uint32_t		pad;
};

struct v3d_drm_reset_timestamp_query {
	struct v3d_drm_extension base;
	uint64_t		syncs;
	uint32_t		offset;
	uint32_t		count;
};

struct v3d_drm_copy_timestamp_query {
	struct v3d_drm_extension base;
	uint8_t			do_64bit;
	uint8_t			do_partial;
	uint8_t			availability_bit;
	uint8_t			pad;
	uint32_t		offset;
	uint32_t		stride;
	uint32_t		count;
	uint64_t		offsets;
	uint64_t		syncs;
};

struct v3d_drm_reset_performance_query {
	struct v3d_drm_extension base;
	uint64_t		syncs;
	uint32_t		count;
	uint32_t		nperfmons;
	uint64_t		kperfmon_ids;
};

struct v3d_drm_copy_performance_query {
	struct v3d_drm_extension base;
	uint8_t			do_64bit;
	uint8_t			do_partial;
	uint8_t			availability_bit;
	uint8_t			pad;
	uint32_t		offset;
	uint32_t		stride;
	uint32_t		nperfmons;
	uint32_t		ncounters;
	uint32_t		count;
	uint64_t		syncs;
	uint64_t		kperfmon_ids;
};

struct buf {
	uint32_t	handle;
	uint32_t	va;
	size_t		size;
	char		*p;
};

static const char *node = "/dev/dri/renderD128";
static int failures;

static void __printflike(2, 3)
check(bool ok, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("%s ", ok ? "PASS" : "FAIL");
	vprintf(fmt, ap);
	printf("\n");
	fflush(stdout);
	va_end(ap);
	if (!ok)
		failures++;
}

static int
node_open(void)
{
	int fd;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd == -1)
		err(1, "%s", node);
	return (fd);
}

static int
req(int fd, u_long cmd, void *arg)
{
	return (ioctl(fd, cmd, arg) == -1 ? errno : 0);
}

static uint64_t
param(int fd, uint32_t n)
{
	struct v3d_drm_get_param arg = { .param = n };

	if (req(fd, V3D_DRM_GET_PARAM, &arg) != 0)
		err(1, "parameter %u", n);
	return (arg.value);
}

static void
buf_alloc(int fd, struct buf *b, size_t size)
{
	struct v3d_drm_create_bo bo = { .size = size };
	struct v3d_drm_mmap_bo map;

	if (req(fd, V3D_DRM_CREATE_BO, &bo) != 0)
		err(1, "create bo");
	memset(&map, 0, sizeof(map));
	map.handle = bo.handle;
	if (req(fd, V3D_DRM_MMAP_BO, &map) != 0)
		err(1, "mmap bo ioctl");
	b->handle = bo.handle;
	b->va = bo.offset;
	b->size = roundup2(size, PAGE_SIZE);
	b->p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    map.offset);
	if (b->p == MAP_FAILED)
		err(1, "mmap");
}

static void
buf_close_handle(int fd, struct buf *b)
{
	struct v3d_drm_gem_close arg = { .handle = b->handle };

	(void)req(fd, V3D_DRM_GEM_CLOSE, &arg);
}

static void
buf_free(int fd, struct buf *b)
{
	munmap(b->p, b->size);
	buf_close_handle(fd, b);
}

static int
buf_wait(int fd, uint32_t handle, uint64_t timeout_ns)
{
	struct v3d_drm_wait_bo arg = {
		.handle = handle,
		.timeout_ns = timeout_ns,
	};

	return (req(fd, V3D_DRM_WAIT_BO, &arg));
}

static uint32_t
sync_create(int fd, uint32_t flags)
{
	struct v3d_drm_syncobj_create arg = { .flags = flags };

	if (req(fd, V3D_DRM_SYNCOBJ_CREATE, &arg) != 0 || arg.handle == 0)
		err(1, "syncobj create");
	return (arg.handle);
}

static void
sync_destroy(int fd, uint32_t handle)
{
	struct v3d_drm_syncobj_destroy arg = { .handle = handle };

	(void)req(fd, V3D_DRM_SYNCOBJ_DESTROY, &arg);
}

static int
sync_wait_flags(int fd, const uint32_t *handles, uint32_t n,
    int64_t timeout_ns, uint32_t flags)
{
	struct v3d_drm_syncobj_wait arg = {
		.handles = (uintptr_t)handles,
		.count_handles = n,
		.timeout_nsec = timeout_ns,
		.flags = flags,
	};

	return (req(fd, V3D_DRM_SYNCOBJ_WAIT, &arg));
}

static int
sync_export(int fd, uint32_t handle, int *file)
{
	struct v3d_drm_syncobj_handle arg = {
		.handle = handle,
		.flags = V3D_DRM_SYNCOBJ_SYNC_FILE,
		.fd = -1,
	};
	int error;

	error = req(fd, V3D_DRM_SYNCOBJ_TO_FD, &arg);
	*file = arg.fd;
	return (error);
}

static int
file_status_wait(int file, int ms)
{
	struct pollfd p = { .fd = file, .events = POLLIN };
	struct v3d_drm_sync_fence_info fence;
	struct v3d_drm_sync_file_info arg;

	if (poll(&p, 1, ms) != 1)
		return (-ETIMEDOUT);
	memset(&arg, 0, sizeof(arg));
	arg.num_fences = 1;
	arg.sync_fence_info = (uintptr_t)&fence;
	if (ioctl(file, V3D_DRM_SYNC_FILE_INFO, &arg) == -1)
		return (-errno);
	return (arg.status);
}

static uint64_t
mono_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		err(1, "clock_gettime");
	return ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec);
}

static int
submit_cpu_ext(int fd, const uint32_t *handles, uint32_t n, void *ext)
{
	struct v3d_drm_submit_cpu s = {
		.bo_handles = (uintptr_t)handles,
		.bo_handle_count = n,
		.flags = V3D_DRM_SUBMIT_EXTENSION,
		.extensions = (uintptr_t)ext,
	};

	return (req(fd, V3D_DRM_SUBMIT_CPU, &s));
}

static uint32_t
fill_want(uint32_t key, uint32_t i)
{
	return ((i * 257u) ^ key);
}

static void
test_timestamp_queries(int fd)
{
	struct v3d_drm_timestamp_query ts_q;
	struct v3d_drm_copy_timestamp_query copy_q;
	struct v3d_drm_reset_timestamp_query reset_q;
	struct v3d_drm_reset_performance_query rperf_q;
	struct v3d_drm_copy_performance_query cperf_q;
	struct buf ts_bo, dst_bo;
	uint32_t offsets[TS_COUNT], syncs[TS_COUNT], bad_sync[1];
	uint32_t ts_handles[1], copy_handles[2], bad_handles[1];
	uint32_t perfmon_id, perfmon_ids_arr[1], bad_offsets[1];
	uint64_t perfmon_ptr, t0, t1, val[TS_COUNT];
	volatile uint64_t *ts_p, *dst64, *unav64;
	volatile uint32_t *dst32;
	int err, i;

	buf_alloc(fd, &ts_bo, PAGE_SIZE);
	buf_alloc(fd, &dst_bo, PAGE_SIZE);
	ts_handles[0] = ts_bo.handle;
	copy_handles[0] = dst_bo.handle;
	copy_handles[1] = ts_bo.handle;
	ts_p = (volatile uint64_t *)ts_bo.p;
	dst64 = (volatile uint64_t *)dst_bo.p;
	dst32 = (volatile uint32_t *)((char *)dst_bo.p + COPY32_OFFSET);
	unav64 = (volatile uint64_t *)((char *)dst_bo.p + COPY_UNAVAIL_OFFSET);

	for (i = 0; i < TS_COUNT; i++) {
		offsets[i] = (uint32_t)i * sizeof(uint64_t);
		syncs[i] = sync_create(fd, 0);
		ts_p[i] = TS_SENTINEL;
	}

	/* 1. TIMESTAMP_QUERY (must wait with WAIT_SUBMIT first). */
	memset(&ts_q, 0, sizeof(ts_q));
	ts_q.base.id = V3D_DRM_EXT_ID_CPU_TIMESTAMP_QUERY;
	ts_q.offsets = (uintptr_t)offsets;
	ts_q.syncs = (uintptr_t)syncs;
	ts_q.count = TS_COUNT;

	t0 = mono_ns();
	err = submit_cpu_ext(fd, ts_handles, nitems(ts_handles), &ts_q);
	if (err == 0)
		err = sync_wait_flags(fd, syncs, nitems(syncs),
		    (int64_t)(t0 + WAIT_TIMEOUT_NS),
		    V3D_DRM_SYNCOBJ_WAIT_ALL | V3D_DRM_SYNCOBJ_WAIT_SUBMIT);
	t1 = mono_ns();
	val[0] = ts_p[0];
	val[1] = ts_p[1];
	check(err == 0 &&
	    sync_wait_flags(fd, syncs, nitems(syncs), 0,
	    V3D_DRM_SYNCOBJ_WAIT_ALL) == 0,
	    "TIMESTAMP_QUERY signaled output syncobjs: err=%d", err);
	check(val[0] != 0 && val[0] != TS_SENTINEL &&
	    val[1] != 0 && val[1] != TS_SENTINEL &&
	    val[0] <= val[1],
	    "TIMESTAMP_QUERY wrote non-zero monotonic values: %ju %ju",
	    (uintmax_t)val[0], (uintmax_t)val[1]);
	check(val[0] >= t0 && val[1] <= t1,
	    "TIMESTAMP_QUERY within CLOCK_MONOTONIC [%ju, %ju]: %ju %ju",
	    (uintmax_t)t0, (uintmax_t)t1, (uintmax_t)val[0], (uintmax_t)val[1]);

	/* 2a. COPY_TIMESTAMP_QUERY (do_64bit=1, availability_bit=4, do_partial=8). */
	memset(dst_bo.p, 0xa5, PAGE_SIZE);
	memset(&copy_q, 0, sizeof(copy_q));
	copy_q.base.id = V3D_DRM_EXT_ID_CPU_COPY_TIMESTAMP_QUERY;
	copy_q.do_64bit = 1;
	copy_q.do_partial = 8;
	copy_q.availability_bit = 4;
	copy_q.offset = 0;
	copy_q.stride = 2 * sizeof(uint64_t);
	copy_q.count = TS_COUNT;
	copy_q.offsets = (uintptr_t)offsets;
	copy_q.syncs = (uintptr_t)syncs;

	err = submit_cpu_ext(fd, copy_handles, nitems(copy_handles), &copy_q);
	if (err == 0)
		err = buf_wait(fd, dst_bo.handle, WAIT_TIMEOUT_NS);
	check(err == 0 &&
	    dst64[0] == val[0] && dst64[1] == 1 &&
	    dst64[2] == val[1] && dst64[3] == 1,
	    "COPY_TIMESTAMP_QUERY 64-bit + avail=4 partial=8: err=%d "
	    "[0]=(%ju,%ju) [1]=(%ju,%ju)",
	    err,
	    (uintmax_t)dst64[0], (uintmax_t)dst64[1],
	    (uintmax_t)dst64[2], (uintmax_t)dst64[3]);

	/* 2b. COPY_TIMESTAMP_QUERY (do_64bit=0, availability_bit=4). */
	memset((char *)dst_bo.p + COPY32_OFFSET, 0x5a, 64);
	copy_q.do_64bit = 0;
	copy_q.do_partial = 0;
	copy_q.availability_bit = 4;
	copy_q.offset = COPY32_OFFSET;
	copy_q.stride = 2 * sizeof(uint32_t);

	err = submit_cpu_ext(fd, copy_handles, nitems(copy_handles), &copy_q);
	if (err == 0)
		err = buf_wait(fd, dst_bo.handle, WAIT_TIMEOUT_NS);
	check(err == 0 &&
	    dst32[0] == (uint32_t)val[0] && dst32[1] == 1 &&
	    dst32[2] == (uint32_t)val[1] && dst32[3] == 1,
	    "COPY_TIMESTAMP_QUERY 32-bit + avail=4: err=%d "
	    "[0]=(%#x,%u) [1]=(%#x,%u)",
	    err, dst32[0], dst32[1], dst32[2], dst32[3]);

	/* 3. RESET_TIMESTAMP_QUERY */
	memset(&reset_q, 0, sizeof(reset_q));
	reset_q.base.id = V3D_DRM_EXT_ID_CPU_RESET_TIMESTAMP_QUERY;
	reset_q.syncs = (uintptr_t)syncs;
	reset_q.offset = 0;
	reset_q.count = TS_COUNT;

	err = submit_cpu_ext(fd, ts_handles, nitems(ts_handles), &reset_q);
	if (err == 0)
		err = buf_wait(fd, ts_bo.handle, WAIT_TIMEOUT_NS);
	check(err == 0 && ts_p[0] == 0 && ts_p[1] == 0,
	    "RESET_TIMESTAMP_QUERY zeroed BO slots: err=%d vals=%ju %ju",
	    err, (uintmax_t)ts_p[0], (uintmax_t)ts_p[1]);
	/* Do NOT pass WAIT_SUBMIT here: reset syncobj has no fence. */
	check(sync_wait_flags(fd, &syncs[0], 1, 0,
	    V3D_DRM_SYNCOBJ_WAIT_ALL) == EINVAL &&
	    sync_wait_flags(fd, &syncs[1], 1, 0,
	    V3D_DRM_SYNCOBJ_WAIT_ALL) == EINVAL,
	    "RESET_TIMESTAMP_QUERY reset syncobjs (wait returns EINVAL)");

	/* 4. Copy unavailable queries after reset (no partial vs partial=8). */
	unav64[0] = TS_SENTINEL;
	unav64[1] = 99;
	copy_q.do_64bit = 1;
	copy_q.do_partial = 0;
	copy_q.availability_bit = 4;
	copy_q.offset = COPY_UNAVAIL_OFFSET;
	copy_q.stride = 2 * sizeof(uint64_t);
	copy_q.count = 1;

	err = submit_cpu_ext(fd, copy_handles, nitems(copy_handles), &copy_q);
	if (err == 0)
		err = buf_wait(fd, dst_bo.handle, WAIT_TIMEOUT_NS);
	check(err == 0 && unav64[0] == TS_SENTINEL && unav64[1] == 0,
	    "COPY unavailable no-partial preserves value, avail=0: err=%d (%#jx,%ju)",
	    err, (uintmax_t)unav64[0], (uintmax_t)unav64[1]);

	unav64[0] = TS_SENTINEL;
	unav64[1] = 99;
	copy_q.do_partial = 8;
	err = submit_cpu_ext(fd, copy_handles, nitems(copy_handles), &copy_q);
	if (err == 0)
		err = buf_wait(fd, dst_bo.handle, WAIT_TIMEOUT_NS);
	check(err == 0 && unav64[0] == 0 && unav64[1] == 0,
	    "COPY unavailable partial=8 zeros value, avail=0: err=%d (%#jx,%ju)",
	    err, (uintmax_t)unav64[0], (uintmax_t)unav64[1]);

	/* 5. Bad arguments: out-of-bounds offset, bad syncobj/BO handles. */
	bad_offsets[0] = PAGE_SIZE + 64;
	ts_q.offsets = (uintptr_t)bad_offsets;
	ts_q.count = 1;
	err = submit_cpu_ext(fd, ts_handles, nitems(ts_handles), &ts_q);
	if (err == 0) {
		(void)buf_wait(fd, ts_bo.handle, WAIT_TIMEOUT_NS);
		/* The job failed, so the syncobj still has no fence. */
		err = sync_wait_flags(fd, syncs, 1, 0,
		    V3D_DRM_SYNCOBJ_WAIT_ALL);
	}
	check(err == EINVAL, "TIMESTAMP_QUERY out-of-bounds offset: err=%d",
	    err);

	ts_q.offsets = (uintptr_t)offsets;
	bad_sync[0] = BAD_HANDLE;
	ts_q.syncs = (uintptr_t)bad_sync;
	check(submit_cpu_ext(fd, ts_handles, nitems(ts_handles), &ts_q) ==
	    ENOENT, "TIMESTAMP_QUERY bad syncobj handle returns ENOENT");

	ts_q.syncs = (uintptr_t)syncs;
	bad_handles[0] = BAD_HANDLE;
	check(submit_cpu_ext(fd, bad_handles, 1, &ts_q) == ENOENT,
	    "TIMESTAMP_QUERY bad BO handle returns ENOENT");

	/* 6. Performance queries must return EOPNOTSUPP. */
	perfmon_id = 1;
	perfmon_ids_arr[0] = perfmon_id;
	perfmon_ptr = (uintptr_t)perfmon_ids_arr;

	memset(&rperf_q, 0, sizeof(rperf_q));
	rperf_q.base.id = V3D_DRM_EXT_ID_CPU_RESET_PERFORMANCE_QUERY;
	rperf_q.syncs = (uintptr_t)syncs;
	rperf_q.count = 1;
	rperf_q.nperfmons = 1;
	rperf_q.kperfmon_ids = (uintptr_t)&perfmon_ptr;
	check(submit_cpu_ext(fd, ts_handles, nitems(ts_handles), &rperf_q) ==
	    EOPNOTSUPP,
	    "RESET_PERFORMANCE_QUERY returns EOPNOTSUPP");

	memset(&cperf_q, 0, sizeof(cperf_q));
	cperf_q.base.id = V3D_DRM_EXT_ID_CPU_COPY_PERFORMANCE_QUERY;
	cperf_q.do_64bit = 1;
	cperf_q.availability_bit = 4;
	cperf_q.do_partial = 8;
	cperf_q.stride = 16;
	cperf_q.nperfmons = 1;
	cperf_q.ncounters = 1;
	cperf_q.count = 1;
	cperf_q.syncs = (uintptr_t)syncs;
	cperf_q.kperfmon_ids = (uintptr_t)&perfmon_ptr;
	check(submit_cpu_ext(fd, copy_handles, nitems(copy_handles), &cperf_q) ==
	    EOPNOTSUPP,
	    "COPY_PERFORMANCE_QUERY returns EOPNOTSUPP");

	for (i = 0; i < TS_COUNT; i++)
		sync_destroy(fd, syncs[i]);
	buf_free(fd, &dst_bo);
	buf_free(fd, &ts_bo);
}

static void
setup_indirect_csd(struct v3d_drm_indirect_csd *ic, struct buf *code,
    struct buf *unif, struct buf *out, uint32_t *csd_handles,
    uint32_t key, uint32_t out_sync)
{
	volatile uint32_t *u = (volatile uint32_t *)unif->p + UNIF_BASE_WORDS;
	volatile uint32_t *o = (volatile uint32_t *)out->p;
	uint32_t i;

	memcpy(code->p, v3d_prog_fill, sizeof(v3d_prog_fill));
	u[0] = out->va;
	u[1] = key;
	u[2] = 0x11111111u;
	u[3] = 0x22222222u;
	u[4] = 0x33333333u;
	for (i = 0; i < out->size / sizeof(uint32_t); i++)
		o[i] = ~fill_want(key, i);

	csd_handles[0] = code->handle;
	csd_handles[1] = unif->handle;
	csd_handles[2] = out->handle;

	memset(ic, 0, sizeof(*ic));
	ic->base.id = V3D_DRM_EXT_ID_CPU_INDIRECT_CSD;
	ic->submit.cfg[0] = 1u << 16;
	ic->submit.cfg[1] = 1u << 16;
	ic->submit.cfg[2] = 1u << 16;
	ic->submit.cfg[3] = (1u << 8) | WG_SIZE;
	/* Initial cfg[4] is only 1 workgroup; driver must recompute. */
	ic->submit.cfg[4] = 1u;
	ic->submit.cfg[5] = code->va | (1u << 2);
	ic->submit.cfg[6] = unif->va + UNIF_BASE_BYTES;
	ic->submit.bo_handles = (uintptr_t)csd_handles;
	ic->submit.bo_handle_count = 3;
	ic->submit.out_sync = out_sync;
	ic->indirect = unif->handle;
	ic->offset = INDIRECT_OFFSET;
	ic->wg_size = WG_SIZE;
	ic->wg_uniform_offsets[0] = UNIF_BASE_WORDS + 2;
	ic->wg_uniform_offsets[1] = UNIF_BASE_WORDS + 3;
	ic->wg_uniform_offsets[2] = UNIF_BASE_WORDS + 4;
}

static void
test_indirect_csd(int fd, uint64_t csd, uint64_t multisync)
{
	struct v3d_drm_indirect_csd ic;
	struct v3d_drm_multi_sync ms;
	struct v3d_drm_sem out_sem;
	struct buf wg_bo, code, unif, out;
	uint32_t csd_handles[3], cpu_handles[1], out_sync;
	volatile uint32_t *wg, *u, *o;
	uint32_t bad, i, key, used;
	int err, sfd;

	if (csd == 0 || multisync == 0) {
		printf("SKIP indirect CSD tests (CSD=%ju MULTISYNC=%ju)\n",
		    (uintmax_t)csd, (uintmax_t)multisync);
		return;
	}

	buf_alloc(fd, &wg_bo, PAGE_SIZE);
	buf_alloc(fd, &code, PAGE_SIZE);
	buf_alloc(fd, &unif, PAGE_SIZE);
	buf_alloc(fd, &out, PAGE_SIZE);
	cpu_handles[0] = wg_bo.handle;
	wg = (volatile uint32_t *)((char *)wg_bo.p + INDIRECT_OFFSET);
	u = (volatile uint32_t *)unif.p + UNIF_BASE_WORDS;
	o = (volatile uint32_t *)out.p;

	/* 1. Valid indirect dispatch (4 x 1 x 1 workgroups) */
	memset(wg_bo.p, 0xdd, PAGE_SIZE);
	wg[0] = 4;
	wg[1] = 1;
	wg[2] = 1;
	key = 0x13572468u;
	out_sync = sync_create(fd, 0);
	memset(&out_sem, 0, sizeof(out_sem));
	out_sem.handle = out_sync;
	memset(&ms, 0, sizeof(ms));
	ms.base.id = V3D_DRM_EXT_ID_MULTI_SYNC;
	ms.out_syncs = (uintptr_t)&out_sem;
	ms.out_sync_count = 1;
	ms.wait_stage = V3D_DRM_QUEUE_CSD;

	setup_indirect_csd(&ic, &code, &unif, &out, csd_handles, key, 0);
	ic.base.next = (uintptr_t)&ms;
	err = submit_cpu_ext(fd, cpu_handles, 1, &ic);
	if (err == 0)
		err = sync_wait_flags(fd, &out_sync, 1,
		    (int64_t)(mono_ns() + WAIT_TIMEOUT_NS),
		    V3D_DRM_SYNCOBJ_WAIT_ALL | V3D_DRM_SYNCOBJ_WAIT_SUBMIT);
	used = 4 * WG_SIZE;
	for (bad = i = 0; i < out.size / sizeof(uint32_t); i++)
		bad += o[i] != (i < used ? fill_want(key, i) :
		    ~fill_want(key, i));
	check(err == 0 && bad == 0,
	    "INDIRECT_CSD 4x1x1 output matches: err=%d bad=%u", err, bad);
	check(u[2] == 4 && u[3] == 1 && u[4] == 1,
	    "INDIRECT_CSD rewrote uniform counts: (%u,%u,%u)",
	    u[2], u[3], u[4]);

	/* 2. Zero workgroup count: must succeed and leave output unchanged. */
	wg[0] = 0;
	wg[1] = 1;
	wg[2] = 1;
	key = 0x24681357u;
	setup_indirect_csd(&ic, &code, &unif, &out, csd_handles, key, 0);
	ic.base.next = (uintptr_t)&ms;
	err = submit_cpu_ext(fd, cpu_handles, 1, &ic);
	if (err == 0)
		err = sync_wait_flags(fd, &out_sync, 1,
		    (int64_t)(mono_ns() + WAIT_TIMEOUT_NS),
		    V3D_DRM_SYNCOBJ_WAIT_ALL | V3D_DRM_SYNCOBJ_WAIT_SUBMIT);
	for (bad = i = 0; i < out.size / sizeof(uint32_t); i++)
		bad += o[i] != ~fill_want(key, i);
	check(err == 0 && bad == 0,
	    "INDIRECT_CSD zero count skipped cleanly: err=%d bad=%u", err, bad);

	/* 3. Oversized workgroup count (> 65535) must fail without uniform write. */
	wg[0] = 65536;
	wg[1] = 1;
	wg[2] = 1;
	key = 0x99887766u;
	setup_indirect_csd(&ic, &code, &unif, &out, csd_handles, key, 0);
	ic.base.next = (uintptr_t)&ms;
	sfd = -1;
	err = submit_cpu_ext(fd, cpu_handles, 1, &ic);
	if (err == 0) {
		if (sync_export(fd, out_sync, &sfd) == 0) {
			err = -file_status_wait(sfd, 5000);
			close(sfd);
		}
	}
	check(err == EINVAL && u[2] == 0x11111111u,
	    "INDIRECT_CSD count > 65535 rejected before uniform write: err=%d u2=%#x",
	    err, u[2]);

	/* 4. Missing BO handles on submit must fail with ENOENT. */
	setup_indirect_csd(&ic, &code, &unif, &out, csd_handles, key, 0);
	csd_handles[2] = BAD_HANDLE;
	check(submit_cpu_ext(fd, cpu_handles, 1, &ic) == ENOENT,
	    "INDIRECT_CSD bad CSD BO handle returns ENOENT");

	/* 5. Closing BO handles immediately after submit must still succeed. */
	wg[0] = 2;
	wg[1] = 1;
	wg[2] = 1;
	key = 0x55667788u;
	setup_indirect_csd(&ic, &code, &unif, &out, csd_handles, key, 0);
	ic.base.next = (uintptr_t)&ms;
	err = submit_cpu_ext(fd, cpu_handles, 1, &ic);
	buf_close_handle(fd, &wg_bo);
	buf_close_handle(fd, &code);
	buf_close_handle(fd, &unif);
	buf_close_handle(fd, &out);
	if (err == 0)
		err = sync_wait_flags(fd, &out_sync, 1,
		    (int64_t)(mono_ns() + WAIT_TIMEOUT_NS),
		    V3D_DRM_SYNCOBJ_WAIT_ALL | V3D_DRM_SYNCOBJ_WAIT_SUBMIT);
	used = 2 * WG_SIZE;
	for (bad = i = 0; i < out.size / sizeof(uint32_t); i++)
		bad += o[i] != (i < used ? fill_want(key, i) :
		    ~fill_want(key, i));
	check(err == 0 && bad == 0,
	    "INDIRECT_CSD succeeds after closing BO handles: err=%d bad=%u",
	    err, bad);

	sync_destroy(fd, out_sync);
	munmap(wg_bo.p, wg_bo.size);
	munmap(code.p, code.size);
	munmap(unif.p, unif.size);
	munmap(out.p, out.size);
}

int
main(int argc, char **argv)
{
	struct v3d_drm_submit_cpu s;
	uint64_t cpu_queue, csd, multisync;
	int fd;

	if (argc > 2) {
		fprintf(stderr, "usage: drmcpu [node]\n");
		return (1);
	}
	if (argc == 2)
		node = argv[1];

	fd = node_open();
	cpu_queue = param(fd, V3D_DRM_PARAM_CPU_QUEUE);
	csd = param(fd, V3D_DRM_PARAM_CSD);
	multisync = param(fd, V3D_DRM_PARAM_MULTISYNC);
	printf("CPU_QUEUE=%ju CSD=%ju MULTISYNC=%ju\n",
	    (uintmax_t)cpu_queue, (uintmax_t)csd, (uintmax_t)multisync);

	if (cpu_queue == 0) {
		memset(&s, 0, sizeof(s));
		check(req(fd, V3D_DRM_SUBMIT_CPU, &s) == EOPNOTSUPP,
		    "CPU disabled: submit returns EOPNOTSUPP");
	} else {
		test_timestamp_queries(fd);
		test_indirect_csd(fd, csd, multisync);
	}

	close(fd);
	printf("%d failures\n", failures);
	return (failures == 0 ? 0 : 1);
}
