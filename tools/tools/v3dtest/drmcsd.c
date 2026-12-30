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
 * Test of CSD (V3D_DRM_SUBMIT_CSD) and multi_sync extensions on the render
 * node of v3d(4).  Needs hw.v3d.enable=1 and hw.v3d.render_node=1.
 *
 * usage: drmcsd [-d draws] [-r rounds] [node]
 *
 * Adapts to V3D_DRM_PARAM_CSD and V3D_DRM_PARAM_MULTISYNC automatically.
 * The MMU fault test writes to an unmapped address on purpose, so the console
 * shows a fault and a reset when CSD is enabled.
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysctl.h>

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
#include <unistd.h>

#include <arm64/broadcom/bcm2712/v3d_cl.h>
#include <arm64/broadcom/bcm2712/v3d_drm.h>
#include <arm64/broadcom/bcm2712/v3d_qpu.h>

/* Places in the CL command buffer */
#define	GENERIC		0x0000
#define	RENDERING	0x1000
#define	RECORD		0x2000
#define	UNIFORMS	0x2100
#define	COORD		0x3000
#define	VERTEX		0x4000
#define	FRAGMENT	0x5000
#define	VERTICES	0x6000
#define	BINNING		0x7000

#define	PIXELS		64
#define	LINES		64

#define	WG_SIZE		16
#define	CSD_WGS		16
#define	CSD_WORDS	(CSD_WGS * WG_SIZE)
#define	MAX_DRAWS	100000
#define	MAX_ROUNDS	10000
#define	TOO_MANY_SYNCS	65537

struct buf {
	uint32_t	handle;
	uint32_t	va;
	size_t		size;
	char		*p;
};

struct frame {
	int		fd;
	uint32_t	width;
	uint32_t	height;
	int32_t		corners[6];
	uint32_t	color;
	uint32_t	fill;
	struct buf	cmd;
	struct buf	tiles;
	struct buf	image;
	uint32_t	handles[3];
	struct v3d_drm_submit_cl submit;
};

struct csd_ctx {
	int		fd;
	u_int		wgs;
	struct buf	code;
	struct buf	uniforms;
	struct buf	out;
	uint32_t	handles[3];
	struct v3d_drm_submit_csd submit;
};

static const char *node = "/dev/dri/renderD128";
static int failures;
static int draws = 4000;
static int rounds = 100;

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

static u_int
counter(const char *name)
{
	char path[64];
	size_t len;
	u_int val;

	snprintf(path, sizeof(path), "dev.v3d.0.%s", name);
	len = sizeof(val);
	if (sysctlbyname(path, &val, &len, NULL, 0) == -1)
		err(1, "%s", path);
	return (val);
}

static void
buf_alloc(int fd, struct buf *b, size_t size)
{
	struct v3d_drm_create_bo bo = { .size = size };
	struct v3d_drm_mmap_bo map;

	if (req(fd, V3D_DRM_CREATE_BO, &bo) != 0)
		err(1, "buffer");
	memset(&map, 0, sizeof(map));
	map.handle = bo.handle;
	if (req(fd, V3D_DRM_MMAP_BO, &map) != 0)
		err(1, "address of the mapping");
	b->handle = bo.handle;
	b->va = bo.offset;
	b->size = roundup2(size, PAGE_SIZE);
	b->p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    map.offset);
	if (b->p == MAP_FAILED)
		err(1, "mapping");
}

static void
buf_free(int fd, struct buf *b)
{
	struct v3d_drm_gem_close arg = { .handle = b->handle };

	munmap(b->p, b->size);
	(void)req(fd, V3D_DRM_GEM_CLOSE, &arg);
}

static int
buf_wait(int fd, struct buf *b, uint64_t timeout)
{
	struct v3d_drm_wait_bo arg = {
		.handle = b->handle,
		.timeout_ns = timeout
	};

	return (req(fd, V3D_DRM_WAIT_BO, &arg));
}

static uint32_t
sync_create(int fd, uint32_t flags)
{
	struct v3d_drm_syncobj_create arg = { .flags = flags };

	if (req(fd, V3D_DRM_SYNCOBJ_CREATE, &arg) != 0 || arg.handle == 0)
		err(1, "syncobj");
	return (arg.handle);
}

static void
sync_destroy(int fd, uint32_t handle)
{
	struct v3d_drm_syncobj_destroy arg = { .handle = handle };

	(void)req(fd, V3D_DRM_SYNCOBJ_DESTROY, &arg);
}

static int
sync_wait(int fd, uint32_t *handles, uint32_t n, int64_t end, uint32_t flags,
    uint32_t *first)
{
	struct v3d_drm_syncobj_wait arg = {
		.handles = (uintptr_t)handles,
		.count_handles = n,
		.timeout_nsec = end,
		.flags = flags,
		.first_signaled = UINT32_MAX
	};
	int error;

	error = req(fd, V3D_DRM_SYNCOBJ_WAIT, &arg);
	if (first != NULL)
		*first = arg.first_signaled;
	return (error);
}

static int
sync_export(int fd, uint32_t handle, int *file)
{
	struct v3d_drm_syncobj_handle arg = {
		.handle = handle,
		.flags = V3D_DRM_SYNCOBJ_SYNC_FILE,
		.fd = -1
	};
	int error;

	error = req(fd, V3D_DRM_SYNCOBJ_TO_FD, &arg);
	*file = arg.fd;
	return (error);
}

static int
sync_import(int fd, uint32_t handle, int file)
{
	struct v3d_drm_syncobj_handle arg = {
		.handle = handle,
		.flags = V3D_DRM_SYNCOBJ_SYNC_FILE,
		.fd = file
	};

	return (req(fd, V3D_DRM_SYNCOBJ_FROM_FD, &arg));
}

static int
file_poll(int file, int ms)
{
	struct pollfd p = { .fd = file, .events = POLLIN };
	int n;

	n = poll(&p, 1, ms);
	return (n == 1 ? p.revents : n);
}

static int
file_status(int file, uint64_t *time)
{
	struct v3d_drm_sync_fence_info fence;
	struct v3d_drm_sync_file_info arg;

	memset(&arg, 0, sizeof(arg));
	arg.num_fences = 1;
	arg.sync_fence_info = (uintptr_t)&fence;
	if (ioctl(file, V3D_DRM_SYNC_FILE_INFO, &arg) == -1)
		err(1, "sync file");
	if (time != NULL)
		*time = fence.timestamp_ns;
	return (arg.status == fence.status ? arg.status : -9999);
}

/* CL frame helpers (same layout as drmjob.c) */
static int
covers(const int32_t c[6], int32_t x, int32_t y)
{
	int64_t e;
	int i, j, neg, pos;

	x = x * 64 + 32;
	y = y * 64 + 32;
	neg = pos = 0;
	for (i = 0; i < 3; i++) {
		j = (i + 1) % 3;
		e = (int64_t)(c[2 * j] - c[2 * i]) * (y - c[2 * i + 1]) -
		    (int64_t)(c[2 * j + 1] - c[2 * i + 1]) * (x - c[2 * i]);
		if (e < 0)
			neg++;
		else if (e > 0)
			pos++;
	}
	if (neg != 0 && pos != 0)
		return (0);
	return (neg == 3 || pos == 3 ? 1 : -1);
}

static void
random_corners(struct frame *f)
{
	int32_t *c = f->corners;
	int64_t area;
	int i;

	do {
		for (i = 0; i < 6; i++)
			c[i] = arc4random_uniform((i % 2 == 0 ? f->width :
			    f->height) * 64 + 1);
		area = (int64_t)(c[2] - c[0]) * (c[5] - c[1]) -
		    (int64_t)(c[3] - c[1]) * (c[4] - c[0]);
	} while (area < 400 * 64 * 64 && area > -400 * 64 * 64);
}

static void
frame_shaders(struct frame *f)
{
	struct v3d_shader_record record;
	uint32_t uniforms[5], v[3][8], w;
	int32_t x, y;
	int i;

	memcpy(f->cmd.p + COORD, v3d_prog_coord, sizeof(v3d_prog_coord));
	memcpy(f->cmd.p + VERTEX, v3d_prog_vertex, sizeof(v3d_prog_vertex));
	memcpy(f->cmd.p + FRAGMENT, v3d_prog_fragment,
	    sizeof(v3d_prog_fragment));

	w = 32 * f->width * f->height;
	for (i = 0; i < 3; i++) {
		x = f->corners[2 * i] - (int32_t)f->width * 32;
		y = f->corners[2 * i + 1] - (int32_t)f->height * 32;
		v[i][0] = v3d_float(1, -1);
		v[i][1] = v3d_float((1l << 40) / w, -40);
		v[i][2] = x;
		v[i][3] = y;
		v[i][4] = v3d_float((int64_t)x * f->height, 0);
		v[i][5] = v3d_float((int64_t)y * f->width, 0);
		v[i][6] = v3d_float(w, -1);
		v[i][7] = v3d_float(w, 0);
	}
	memcpy(f->cmd.p + VERTICES, v, sizeof(v));

	memset(&record, 0, sizeof(record));
	record.flags = V3D_SHADER_CLIPPING | V3D_SHADER_NO_POINT_LINE(
	    (param(f->fd, V3D_DRM_PARAM_HUB_IDENT3) >> 8) & 0xff);
	record.vpm = V3D_SHADER_CS_OUTPUT(1) | V3D_SHADER_VS_OUTPUT(1);
	record.fragment = (f->cmd.va + FRAGMENT) | V3D_SHADER_4_THREADS;
	record.vertex = (f->cmd.va + VERTEX) | V3D_SHADER_4_THREADS |
	    V3D_SHADER_SINGLE_SEG;
	record.coord = (f->cmd.va + COORD) | V3D_SHADER_4_THREADS |
	    V3D_SHADER_SINGLE_SEG;
	record.fragment_uniforms = record.vertex_uniforms =
	    record.coord_uniforms = f->cmd.va + UNIFORMS;
	for (i = 0; i < 2; i++) {
		record.attr[i].address = f->cmd.va + VERTICES + 16 * i;
		record.attr[i].format = V3D_ATTR_RAW4;
		record.attr[i].stride = sizeof(v[0]);
		record.attr[i].max_index = nitems(v);
	}
	memcpy(f->cmd.p + RECORD, &record, sizeof(record));
	for (i = 0; i < 4; i++)
		uniforms[i] = f->fill >> (8 * i) & 0xff;
	uniforms[4] = V3D_TLB_CONFIG;
	memcpy(f->cmd.p + UNIFORMS, uniforms, sizeof(uniforms));
}

static void
frame_init(struct frame *f, int fd, uint32_t width, uint32_t height, int ndraws)
{
	struct v3d_cl binning, generic, rendering;
	uint32_t *image;
	uint32_t alloc, i, tiles;

	memset(f, 0, sizeof(*f));
	f->fd = fd;
	f->width = width;
	f->height = height;
	f->color = arc4random();
	f->fill = f->color ^ 0x55555555;
	random_corners(f);

	tiles = howmany(width, V3D_TILE_SIZE) * howmany(height, V3D_TILE_SIZE);
	alloc = roundup2(tiles * V3D_TILE_LIST_SIZE, 4096) + 8192;
	buf_alloc(fd, &f->cmd, BINNING + 512 + 10 * ndraws +
	    V3D_CL_READAHEAD);
	buf_alloc(fd, &f->tiles, PAGE_SIZE + alloc);
	buf_alloc(fd, &f->image, PIXELS * LINES * sizeof(uint32_t));
	image = (uint32_t *)f->image.p;
	for (i = 0; i < PIXELS * LINES; i++)
		image[i] = ~f->color;
	frame_shaders(f);

	binning.p = (uint8_t *)f->cmd.p + BINNING;
	binning.va = f->cmd.va + BINNING;
	generic.p = (uint8_t *)f->cmd.p + GENERIC;
	generic.va = f->cmd.va + GENERIC;
	rendering.p = (uint8_t *)f->cmd.p + RENDERING;
	rendering.va = f->cmd.va + RENDERING;
	binning.len = generic.len = rendering.len = 0;
	v3d_cl_binning(&binning, width, height, f->cmd.va + RECORD);
	binning.len--;
	for (i = 1; i < (uint32_t)ndraws; i++) {
		v3d_cl_add(&binning, CL_TRIANGLES_ARRAY, CL_TRIANGLES |
		    3ul << 8, 8);
		binning.p[binning.len++] = 0;
	}
	v3d_cl_add(&binning, CL_FLUSH, 0, 0);
	v3d_cl_generic(&generic, f->image.va, PIXELS * sizeof(uint32_t), true);
	v3d_cl_rendering(&rendering, &generic, f->tiles.va + PAGE_SIZE, width,
	    height, f->color);

	f->handles[0] = f->cmd.handle;
	f->handles[1] = f->tiles.handle;
	f->handles[2] = f->image.handle;
	f->submit.bcl_start = binning.va;
	f->submit.bcl_end = binning.va + binning.len;
	f->submit.rcl_start = rendering.va;
	f->submit.rcl_end = rendering.va + rendering.len;
	f->submit.qma = f->tiles.va + PAGE_SIZE;
	f->submit.qms = alloc;
	f->submit.qts = f->tiles.va;
	f->submit.bo_handles = (uintptr_t)f->handles;
	f->submit.bo_handle_count = nitems(f->handles);
}

static u_int
frame_check(struct frame *f)
{
	volatile uint32_t *image;
	uint32_t want, x, y;
	u_int bad;
	int in;

	image = (volatile uint32_t *)f->image.p;
	bad = 0;
	for (y = 0; y < LINES; y++) {
		for (x = 0; x < PIXELS; x++, image++) {
			want = ~f->color;
			if (x < f->width && y < f->height) {
				in = covers(f->corners, x, y);
				want = in == 1 || (in == -1 &&
				    *image == f->fill) ? f->fill : f->color;
			}
			bad += *image != want;
		}
	}
	return (bad);
}

static u_int
frame_check_untouched(struct frame *f)
{
	volatile uint32_t *image;
	uint32_t i;
	u_int bad;

	image = (volatile uint32_t *)f->image.p;
	bad = 0;
	for (i = 0; i < PIXELS * LINES; i++)
		bad += image[i] != ~f->color;
	return (bad);
}

static void
frame_free(struct frame *f)
{
	buf_free(f->fd, &f->cmd);
	buf_free(f->fd, &f->tiles);
	buf_free(f->fd, &f->image);
}

/* CSD helpers */
static uint32_t
csd_want(uint32_t key, uint32_t i)
{
	return ((i * 257) ^ key);
}

static void
csd_init(struct csd_ctx *c, int fd, u_int wgs)
{
	size_t size;

	memset(c, 0, sizeof(*c));
	c->fd = fd;
	c->wgs = wgs;
	size = wgs * WG_SIZE * sizeof(uint32_t);
	buf_alloc(fd, &c->code, PAGE_SIZE);
	buf_alloc(fd, &c->uniforms, PAGE_SIZE);
	buf_alloc(fd, &c->out, size);
	memcpy(c->code.p, v3d_prog_fill, sizeof(v3d_prog_fill));

	c->handles[0] = c->code.handle;
	c->handles[1] = c->uniforms.handle;
	c->handles[2] = c->out.handle;

	c->submit.cfg[0] = wgs << 16;
	c->submit.cfg[1] = 1 << 16;
	c->submit.cfg[2] = 1 << 16;
	c->submit.cfg[3] = (1 << 8) | WG_SIZE;
	c->submit.cfg[4] = wgs;
	c->submit.cfg[5] = c->code.va | (1 << 2);
	c->submit.cfg[6] = c->uniforms.va;
	c->submit.bo_handles = (uintptr_t)c->handles;
	c->submit.bo_handle_count = nitems(c->handles);
}

static void
csd_prepare(struct csd_ctx *c, uint32_t out_va, uint32_t key)
{
	volatile uint32_t *u, *out;
	uint32_t i, n;

	u = (volatile uint32_t *)c->uniforms.p;
	u[0] = out_va;
	u[1] = key;

	out = (volatile uint32_t *)c->out.p;
	n = c->out.size / sizeof(uint32_t);
	for (i = 0; i < n; i++)
		out[i] = ~csd_want(key, i);
}

static u_int
csd_check(struct csd_ctx *c, uint32_t key)
{
	volatile uint32_t *out;
	uint32_t i, n, used, want;
	u_int bad;

	out = (volatile uint32_t *)c->out.p;
	n = c->out.size / sizeof(uint32_t);
	used = c->wgs * WG_SIZE;
	bad = 0;
	for (i = 0; i < n; i++) {
		want = i < used ? csd_want(key, i) : ~csd_want(key, i);
		bad += out[i] != want;
	}
	return (bad);
}

static u_int
csd_check_untouched(struct csd_ctx *c, uint32_t key)
{
	volatile uint32_t *out;
	uint32_t i, n;
	u_int bad;

	out = (volatile uint32_t *)c->out.p;
	n = c->out.size / sizeof(uint32_t);
	bad = 0;
	for (i = 0; i < n; i++)
		bad += out[i] != ~csd_want(key, i);
	return (bad);
}

static void
csd_free(struct csd_ctx *c)
{
	buf_free(c->fd, &c->code);
	buf_free(c->fd, &c->uniforms);
	buf_free(c->fd, &c->out);
}

static void
test_csd_disabled(int fd)
{
	struct csd_ctx c;

	csd_init(&c, fd, CSD_WGS);
	csd_prepare(&c, c.out.va, 0x12345678);
	check(req(fd, V3D_DRM_SUBMIT_CSD, &c.submit) == EOPNOTSUPP,
	    "CSD disabled: submit returns EOPNOTSUPP");
	csd_free(&c);
}

static void
test_csd(int fd, uint64_t multisync)
{
	struct csd_ctx c;
	struct v3d_drm_submit_csd s;
	uint64_t context;
	uint32_t key, out;
	u_int bad, done, i, total_bad;
	int a, error;

	csd_init(&c, fd, CSD_WGS);
	out = sync_create(fd, 0);

	/* 100+ rounds of v3d_prog_fill with distinct keys and pre-filled output */
	total_bad = 0;
	for (i = 0; i < (u_int)rounds; i++) {
		key = 0xa5000000u ^ (i * 0x9e3779b1u) ^ arc4random();
		csd_prepare(&c, c.out.va, key);
		s = c.submit;
		s.out_sync = out;
		error = req(fd, V3D_DRM_SUBMIT_CSD, &s);
		if (error == 0)
			error = sync_wait(fd, &out, 1, INT64_MAX, 0, NULL);
		bad = csd_check(&c, key);
		if (error != 0 || bad != 0) {
			printf("  CSD round %u: error=%d bad=%u\n", i, error,
			    bad);
			total_bad += bad != 0 ? bad : 1;
			if (error != 0)
				break;
		}
	}
	check(total_bad == 0, "CSD fill %d rounds: %u wrong", rounds,
	    total_bad);

	/* Bad arguments */
	done = counter("jobs") + counter("failed_jobs");
	key = 0x55aa1234u;
	csd_prepare(&c, c.out.va, key);
#define	WRONG_CSD(field, val, want) do {				\
	s = c.submit;							\
	s.field = (val);						\
	check(req(fd, V3D_DRM_SUBMIT_CSD, &s) == (want),		\
	    "CSD bad " #field);						\
} while (0)
	WRONG_CSD(cfg[4], 0, EINVAL);
	WRONG_CSD(cfg[0], 0, EINVAL);
	WRONG_CSD(cfg[1], 0, EINVAL);
	WRONG_CSD(cfg[2], 0, EINVAL);
	WRONG_CSD(bo_handle_count, 0, EINVAL);
	WRONG_CSD(bo_handles, 16, EFAULT);
	WRONG_CSD(pad, 1, EINVAL);
	WRONG_CSD(perfmon_id, 1, EINVAL);
	WRONG_CSD(flags, 1, EINVAL);
	WRONG_CSD(flags, 4, EINVAL);
	WRONG_CSD(extensions, 16, EINVAL);
	if (multisync == 0)
		WRONG_CSD(flags, V3D_DRM_SUBMIT_EXTENSION, EINVAL);
	c.handles[2] = 9999;
	WRONG_CSD(cfg[4], c.submit.cfg[4], ENOENT);
	c.handles[2] = c.out.handle;
#undef WRONG_CSD
	check(done == counter("jobs") + counter("failed_jobs") &&
	    buf_wait(fd, &c.out, 0) == 0 &&
	    csd_check_untouched(&c, key) == 0,
	    "CSD rejected jobs did not run");

	/* MMU fault: write to unmapped VA, then verify subsequent job */
	context = param(fd, V3D_DRM_PARAM_CONTEXT_RESETS);
	csd_prepare(&c, 0x10000000u, 0xdeadbeefu);
	s = c.submit;
	s.out_sync = out;
	a = -1;
	error = req(fd, V3D_DRM_SUBMIT_CSD, &s);
	if (error == 0)
		error = sync_export(fd, out, &a);
	if (error != 0)
		errc(1, error, "CSD fault submit");
	error = file_poll(a, 20000) == POLLIN ? file_status(a, NULL) : 0;
	check(error == -EFAULT, "CSD MMU fault status: %d", error);
	check(sync_wait(fd, &out, 1, 0, 0, NULL) == 0,
	    "CSD MMU fault signalled syncobj");
	check(param(fd, V3D_DRM_PARAM_CONTEXT_RESETS) == context + 1,
	    "CSD MMU fault counted as reset");
	close(a);

	key = 0xcafe0001u;
	csd_prepare(&c, c.out.va, key);
	s = c.submit;
	s.out_sync = out;
	error = req(fd, V3D_DRM_SUBMIT_CSD, &s);
	if (error == 0)
		error = sync_wait(fd, &out, 1, INT64_MAX, 0, NULL);
	bad = csd_check(&c, key);
	check(error == 0 && bad == 0, "CSD after MMU fault: %d, %u wrong",
	    error, bad);

	sync_destroy(fd, out);
	csd_free(&c);
}

static void
ms_init(struct v3d_drm_multi_sync *ms, struct v3d_drm_sem *in, uint32_t nin,
    struct v3d_drm_sem *out, uint32_t nout, uint32_t stage)
{
	memset(ms, 0, sizeof(*ms));
	ms->base.id = V3D_DRM_EXT_ID_MULTI_SYNC;
	ms->in_syncs = (uintptr_t)in;
	ms->in_sync_count = nin;
	ms->out_syncs = (uintptr_t)out;
	ms->out_sync_count = nout;
	ms->wait_stage = stage;
}

static int
submit_with_ext(int fd, bool is_csd, struct frame *f, struct csd_ctx *c,
    uint64_t ext_ptr)
{
	if (is_csd) {
		struct v3d_drm_submit_csd s = c->submit;

		s.flags = V3D_DRM_SUBMIT_EXTENSION;
		s.extensions = ext_ptr;
		return (req(fd, V3D_DRM_SUBMIT_CSD, &s));
	} else {
		struct v3d_drm_submit_cl s = f->submit;

		s.flags = V3D_DRM_SUBMIT_EXTENSION;
		s.extensions = ext_ptr;
		return (req(fd, V3D_DRM_SUBMIT_CL, &s));
	}
}

static void
test_multisync_one(int fd, bool is_csd, uint64_t multisync)
{
	const char *tag = is_csd ? "CSD" : "CL";
	struct v3d_drm_multi_sync ms, ms2;
	struct v3d_drm_sem in_sems[3], out_sems[3], bad_sem, keep_sems[2];
	struct frame f, slow;
	struct csd_ctx c;
	uint64_t t_in[3], t_out[3];
	uint32_t empty, keep_sig, keep_empty;
	uint32_t in_h[3], out_h[3], key, slow_out;
	u_int bad, done;
	int error, fd2, i, j, in_fd[3], out_fd[3], slow_fd;
	bool order_ok, pre_busy;

	key = 0x7711aa22u;
	memset(&f, 0, sizeof(f));
	memset(&c, 0, sizeof(c));
	if (is_csd) {
		csd_init(&c, fd, CSD_WGS);
		csd_prepare(&c, c.out.va, key);
	} else {
		frame_init(&f, fd, PIXELS, LINES, 1);
	}

	keep_sig = sync_create(fd, V3D_DRM_SYNCOBJ_SIGNALED);
	keep_empty = sync_create(fd, 0);
	memset(keep_sems, 0, sizeof(keep_sems));
	keep_sems[0].handle = keep_sig;
	keep_sems[1].handle = keep_empty;

	if (multisync == 0) {
		done = counter("jobs") + counter("failed_jobs");
		ms_init(&ms, NULL, 0, keep_sems, nitems(keep_sems),
		    is_csd ? V3D_DRM_QUEUE_CSD : V3D_DRM_QUEUE_RENDER);
		error = submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms);
		check(error == EINVAL, "%s multi_sync disabled returns EINVAL",
		    tag);
		bad = is_csd ? csd_check_untouched(&c, key) :
		    frame_check_untouched(&f);
		check(done == counter("jobs") + counter("failed_jobs") &&
		    bad == 0 && sync_wait(fd, &keep_sig, 1, 0, 0, NULL) == 0 &&
		    sync_wait(fd, &keep_empty, 1, 0, 0, NULL) == EINVAL,
		    "%s multi_sync disabled did not run or touch out_syncs",
		    tag);
		sync_destroy(fd, keep_sig);
		sync_destroy(fd, keep_empty);
		if (is_csd)
			csd_free(&c);
		else
			frame_free(&f);
		return;
	}

	/* 1. Bad arguments and rejected-job invariants */
	empty = sync_create(fd, 0);
	done = counter("jobs") + counter("failed_jobs");
	uint32_t stage = is_csd ? V3D_DRM_QUEUE_CSD : V3D_DRM_QUEUE_RENDER;

	/* in_sync without fence */
	memset(&bad_sem, 0, sizeof(bad_sem));
	bad_sem.handle = empty;
	ms_init(&ms, &bad_sem, 1, keep_sems, 2, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync empty in_sync", tag);

	/* non-existent in_sync handle */
	memset(&bad_sem, 0, sizeof(bad_sem));
	bad_sem.handle = 9999;
	ms_init(&ms, &bad_sem, 1, keep_sems, 2, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == ENOENT,
	    "%s multi_sync bad in_sync handle", tag);

	/* non-existent out_sync handle */
	memset(&bad_sem, 0, sizeof(bad_sem));
	bad_sem.handle = 9999;
	ms_init(&ms, NULL, 0, &bad_sem, 1, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == ENOENT,
	    "%s multi_sync bad out_sync handle", tag);

	/* pad != 0 */
	ms_init(&ms, NULL, 0, keep_sems, 2, stage);
	ms.pad = 1;
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync non-zero pad", tag);

	/* ext.flags != 0 */
	ms_init(&ms, NULL, 0, keep_sems, 2, stage);
	ms.base.flags = 1;
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync non-zero ext.flags", tag);

	/* unknown ext.id */
	ms_init(&ms, NULL, 0, keep_sems, 2, stage);
	ms.base.id = 0x99;
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync unknown ext.id", tag);

	/* invalid wait_stage */
	ms_init(&ms, NULL, 0, keep_sems, 2, V3D_DRM_QUEUE_CPU + 1);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync invalid wait_stage", tag);

	/* duplicate MULTI_SYNC extension */
	ms_init(&ms, NULL, 0, keep_sems, 2, stage);
	ms_init(&ms2, NULL, 0, keep_sems, 2, stage);
	ms.base.next = (uintptr_t)&ms2;
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync duplicate extension", tag);

	/* next forming a cycle */
	ms_init(&ms, NULL, 0, keep_sems, 2, stage);
	ms.base.next = (uintptr_t)&ms;
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync cyclic next", tag);

	/* counts too large */
	ms_init(&ms, NULL, TOO_MANY_SYNCS, keep_sems, 2, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync in_sync_count too large", tag);
	ms_init(&ms, NULL, 0, keep_sems, TOO_MANY_SYNCS, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync out_sync_count too large", tag);

	/* bad pointers */
	check(submit_with_ext(fd, is_csd, &f, &c, 16) == EFAULT,
	    "%s multi_sync bad extensions pointer", tag);
	ms_init(&ms, (struct v3d_drm_sem *)16, 1, keep_sems, 2, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EFAULT,
	    "%s multi_sync bad in_syncs pointer", tag);
	ms_init(&ms, NULL, 0, (struct v3d_drm_sem *)16, 1, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EFAULT,
	    "%s multi_sync bad out_syncs pointer", tag);

	/* bad sem fields */
	memset(&bad_sem, 0, sizeof(bad_sem));
	bad_sem.handle = keep_sig;
	bad_sem.flags = 1;
	ms_init(&ms, &bad_sem, 1, keep_sems, 2, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync sem non-zero flags", tag);
	memset(&bad_sem, 0, sizeof(bad_sem));
	bad_sem.handle = keep_sig;
	bad_sem.point = 1;
	ms_init(&ms, &bad_sem, 1, keep_sems, 2, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync sem non-zero point", tag);
	memset(&bad_sem, 0, sizeof(bad_sem));
	bad_sem.handle = keep_sig;
	bad_sem.mbz[0] = 1;
	ms_init(&ms, &bad_sem, 1, keep_sems, 2, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync sem non-zero mbz", tag);
	memset(&bad_sem, 0, sizeof(bad_sem));
	ms_init(&ms, &bad_sem, 1, keep_sems, 2, stage);
	check(submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms) == EINVAL,
	    "%s multi_sync sem zero handle", tag);

	bad = is_csd ? csd_check_untouched(&c, key) : frame_check_untouched(&f);
	check(done == counter("jobs") + counter("failed_jobs") &&
	    bad == 0 && sync_wait(fd, &keep_sig, 1, 0, 0, NULL) == 0 &&
	    sync_wait(fd, &keep_empty, 1, 0, 0, NULL) == EINVAL,
	    "%s multi_sync rejected jobs did not run or touch out_syncs", tag);

	/* 2. Multiple in_syncs and out_syncs (cross-context dependency) */
	fd2 = node_open();
	frame_init(&slow, fd2, PIXELS, LINES, draws);
	slow_out = sync_create(fd2, 0);
	slow.submit.out_sync = slow_out;
	slow_fd = -1;
	error = req(fd2, V3D_DRM_SUBMIT_CL, &slow.submit);
	if (error == 0)
		error = sync_export(fd2, slow_out, &slow_fd);
	if (error != 0)
		errc(1, error, "slow CL job");

	memset(in_sems, 0, sizeof(in_sems));
	memset(out_sems, 0, sizeof(out_sems));
	for (i = 0; i < 3; i++) {
		in_h[i] = sync_create(fd, i == 2 ? 0 : V3D_DRM_SYNCOBJ_SIGNALED);
		out_h[i] = sync_create(fd, 0);
		in_sems[i].handle = in_h[i];
		out_sems[i].handle = out_h[i];
		in_fd[i] = out_fd[i] = -1;
	}
	if (sync_import(fd, in_h[2], slow_fd) != 0)
		err(1, "import slow fence");
	for (i = 0; i < 3; i++) {
		if (sync_export(fd, in_h[i], &in_fd[i]) != 0)
			err(1, "export in_sync %d", i);
	}

	ms_init(&ms, in_sems, nitems(in_sems), out_sems, nitems(out_sems),
	    stage);
	error = submit_with_ext(fd, is_csd, &f, &c, (uintptr_t)&ms);
	for (i = 0; i < 3 && error == 0; i++)
		error = sync_export(fd, out_h[i], &out_fd[i]);
	if (error != 0)
		err(1, "%s multi_sync submit/export", tag);

	pre_busy = file_poll(in_fd[2], 0) == 0;
	if (pre_busy) {
		bool out_early = false;

		for (i = 0; i < 3; i++) {
			if (file_poll(out_fd[i], 0) != 0)
				out_early = true;
		}
		check(!out_early,
		    "%s multi_sync waits for unsignaled in_sync", tag);
	}

	for (i = 0; i < 3; i++) {
		if (file_poll(in_fd[i], 20000) != POLLIN)
			error = ETIMEDOUT;
		t_in[i] = 0;
		(void)file_status(in_fd[i], &t_in[i]);
	}
	for (i = 0; i < 3; i++) {
		int st = file_poll(out_fd[i], 20000) == POLLIN ?
		    file_status(out_fd[i], &t_out[i]) : 0;

		if (st != 1)
			error = EIO;
	}
	order_ok = true;
	for (i = 0; i < 3; i++) {
		for (j = 0; j < 3; j++) {
			if (t_in[j] != 0 && t_out[i] != 0 &&
			    t_out[i] < t_in[j])
				order_ok = false;
		}
	}
	bad = is_csd ? csd_check(&c, key) : frame_check(&f);
	check(error == 0 && order_ok && bad == 0,
	    "%s multi_sync 3 in / 3 out: err=%d order=%d bad=%u", tag, error,
	    order_ok, bad);

	for (i = 0; i < 3; i++) {
		close(in_fd[i]);
		close(out_fd[i]);
		sync_destroy(fd, in_h[i]);
		sync_destroy(fd, out_h[i]);
	}
	close(slow_fd);
	sync_destroy(fd2, slow_out);
	frame_free(&slow);
	close(fd2);

	sync_destroy(fd, empty);
	sync_destroy(fd, keep_sig);
	sync_destroy(fd, keep_empty);
	if (is_csd)
		csd_free(&c);
	else
		frame_free(&f);
}

int
main(int argc, char **argv)
{
	uint64_t csd, multisync;
	int ch, fd;

	while ((ch = getopt(argc, argv, "d:r:")) != -1) {
		switch (ch) {
		case 'd':
			draws = atoi(optarg);
			break;
		case 'r':
			rounds = atoi(optarg);
			break;
		default:
			errx(1, "usage: drmcsd [-d draws] [-r rounds] [node]");
		}
	}
	if (draws < 1 || draws > MAX_DRAWS || rounds < 1 || rounds > MAX_ROUNDS)
		errx(1, "wrong number");
	if (optind < argc)
		node = argv[optind];

	fd = node_open();
	csd = param(fd, V3D_DRM_PARAM_CSD);
	multisync = param(fd, V3D_DRM_PARAM_MULTISYNC);
	printf("CSD=%ju MULTISYNC=%ju rounds=%d\n", (uintmax_t)csd,
	    (uintmax_t)multisync, rounds);

	if (csd == 0)
		test_csd_disabled(fd);
	else
		test_csd(fd, multisync);

	test_multisync_one(fd, false, multisync);
	if (csd != 0)
		test_multisync_one(fd, true, multisync);

	close(fd);
	printf("failures: %d\n", failures);
	return (failures != 0);
}
