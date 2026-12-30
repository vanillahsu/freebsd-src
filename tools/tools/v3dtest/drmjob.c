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
 * Test of the jobs and fences of the render node of v3d(4).  Needs
 * hw.v3d.enable=1 and hw.v3d.render_node=1.
 *
 * usage: drmjob [-d draws] [-n jobs] [node]
 *
 * Some jobs hang or access wrong addresses on purpose, so the console shows
 * faults and resets.
 */

#include <sys/param.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arm64/broadcom/bcm2712/v3d_cl.h>
#include <arm64/broadcom/bcm2712/v3d_drm.h>
#include <arm64/broadcom/bcm2712/v3d_qpu.h>

/* Places in the buffer with the commands */
#define	GENERIC		0x0000
#define	RENDERING	0x1000
#define	RECORD		0x2000
#define	UNIFORMS	0x2100
#define	COORD		0x3000
#define	VERTEX		0x4000
#define	FRAGMENT	0x5000
#define	VERTICES	0x6000
#define	BINNING		0x7000
#define	MAX_DRAWS	100000

#define	PIXELS		128	/* In a line of the memory */
#define	LINES		128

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
	int32_t		corners[6];	/* In 1/64 of a pixel */
	uint32_t	color;
	uint32_t	fill;
	struct buf	cmd;
	struct buf	tiles;
	struct buf	image;
	uint32_t	handles[3];
	struct v3d_drm_submit_cl submit;
};

static const char *node = "/dev/dri/renderD128";
static int failures;
static int draws = 4000;
static int jobs = 40;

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

/* The result of an ioctl as an error number */
static int
req(int fd, u_long cmd, void *arg)
{
	return (ioctl(fd, cmd, arg) == -1 ? errno : 0);
}

static int64_t
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec * 1000000000ll + ts.tv_nsec);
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

static int
buf_close(int fd, struct buf *b)
{
	struct v3d_drm_gem_close arg = { .handle = b->handle };

	return (req(fd, V3D_DRM_GEM_CLOSE, &arg));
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

static int
buf_export(int fd, struct buf *b)
{
	struct v3d_drm_prime_handle arg = {
		.handle = b->handle,
		.flags = O_CLOEXEC | O_RDWR
	};

	if (req(fd, V3D_DRM_PRIME_TO_FD, &arg) != 0)
		err(1, "export of a buffer");
	return (arg.fd);
}

/* The buffer of another file, mapped through its descriptor */
static void
buf_import(int fd, struct buf *b, int file)
{
	struct v3d_drm_get_bo_offset offset;
	struct v3d_drm_prime_handle arg = { .fd = file };

	if (req(fd, V3D_DRM_PRIME_FROM_FD, &arg) != 0)
		err(1, "import of a buffer");
	memset(&offset, 0, sizeof(offset));
	offset.handle = arg.handle;
	if (req(fd, V3D_DRM_GET_BO_OFFSET, &offset) != 0)
		err(1, "address of a buffer");
	b->handle = arg.handle;
	b->va = offset.offset;
	b->size = lseek(file, 0, SEEK_END);
	b->p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
	if (b->p == MAP_FAILED)
		err(1, "mapping of a descriptor");
}

/* 1 = in the triangle, 0 = not, -1 = exactly on an edge */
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

/* Shaders, vertices and the record that names them */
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

	/* This W makes all clip coordinates integers. */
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

/*
 * Prepares a job that draws the same triangle ndraws times.  The binner gets no
 * more memory for its lists than it needs to start.  The image may be in a
 * buffer of another file.
 */
static void
frame_init_shared(struct frame *f, int fd, uint32_t width, uint32_t height,
    int ndraws, int file)
{
	struct v3d_cl binning, generic, rendering;
	uint32_t *image;
	uint32_t alloc, i, tiles;

	memset(f, 0, sizeof(*f));
	f->fd = fd;
	f->width = width;
	f->height = height;
	f->color = arc4random();
	/* These differ from each other and from ~color in each byte. */
	f->fill = f->color ^ 0x55555555;
	random_corners(f);

	tiles = howmany(width, V3D_TILE_SIZE) * howmany(height, V3D_TILE_SIZE);
	alloc = roundup2(tiles * V3D_TILE_LIST_SIZE, 4096) + 8192;
	buf_alloc(fd, &f->cmd, BINNING + 512 + 10 * ndraws +
	    V3D_CL_READAHEAD);
	buf_alloc(fd, &f->tiles, PAGE_SIZE + alloc);
	if (file != -1)
		buf_import(fd, &f->image, file);
	else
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
	/* More triangles go before the end of the list. */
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

static void
frame_init(struct frame *f, int fd, uint32_t width, uint32_t height, int ndraws)
{
	frame_init_shared(f, fd, width, height, ndraws, -1);
}

/* Without its last command the binner never tells that it is done. */
static void
frame_hangs(struct frame *f)
{
	f->submit.bcl_end--;
}

static int
frame_submit(struct frame *f, uint32_t in, uint32_t out)
{
	f->submit.in_sync_bcl = in;
	f->submit.out_sync = out;
	return (req(f->fd, V3D_DRM_SUBMIT_CL, &f->submit));
}

/* The number of wrong pixels */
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

/* The handles, if they are still open, and the mappings */
static void
frame_free(struct frame *f, bool handles)
{
	if (handles) {
		buf_close(f->fd, &f->cmd);
		buf_close(f->fd, &f->tiles);
		buf_close(f->fd, &f->image);
	}
	munmap(f->cmd.p, f->cmd.size);
	munmap(f->tiles.p, f->tiles.size);
	munmap(f->image.p, f->image.size);
}

static uint32_t
sync_create(int fd, uint32_t flags)
{
	struct v3d_drm_syncobj_create arg = { .flags = flags };

	if (req(fd, V3D_DRM_SYNCOBJ_CREATE, &arg) != 0 || arg.handle == 0)
		err(1, "syncobj");
	return (arg.handle);
}

static int
sync_destroy(int fd, uint32_t handle)
{
	struct v3d_drm_syncobj_destroy arg = { .handle = handle };

	return (req(fd, V3D_DRM_SYNCOBJ_DESTROY, &arg));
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

/* 0 = not yet, 1 = done, or a negative error number */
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

static int
file_merge(int a, int b)
{
	struct v3d_drm_sync_merge arg;

	memset(&arg, 0, sizeof(arg));
	strlcpy(arg.name, "drmjob", sizeof(arg.name));
	arg.fd2 = b;
	if (ioctl(a, V3D_DRM_SYNC_MERGE, &arg) == -1)
		return (-1);
	return (arg.fence);
}

static void
test_sync(int fd)
{
	struct v3d_drm_syncobj_array array;
	struct v3d_drm_syncobj_create create;
	struct v3d_drm_syncobj_handle2 h2;
	uint32_t first, h[2], one;
	int64_t t;
	int a, b, c, error, none;

	h[0] = sync_create(fd, 0);
	h[1] = sync_create(fd, V3D_DRM_SYNCOBJ_SIGNALED);
	check(sync_wait(fd, &h[1], 1, 0, 0, NULL) == 0, "wait, signalled");
	check(sync_wait(fd, &h[0], 1, 0, 0, NULL) == EINVAL, "wait, no fence");
	error = sync_wait(fd, h, 2, INT64_MAX, V3D_DRM_SYNCOBJ_WAIT_SUBMIT,
	    &first);
	check(error == 0 && first == 1, "wait for any: %d, index %u", error,
	    first);
	t = now();
	error = sync_wait(fd, h, 2, t + 50000000, V3D_DRM_SYNCOBJ_WAIT_SUBMIT |
	    V3D_DRM_SYNCOBJ_WAIT_ALL, NULL);
	t = now() - t;
	check(error == ETIMEDOUT && t >= 50000000 && t < 5000000000,
	    "wait for all: %s after %jd ms", strerror(error),
	    (intmax_t)t / 1000000);
	check(sync_wait(fd, h, 1, 0, V3D_DRM_SYNCOBJ_WAIT_SUBMIT, NULL) ==
	    ETIMEDOUT, "no time to wait");

	memset(&array, 0, sizeof(array));
	array.handles = (uintptr_t)h;
	array.count_handles = 2;
	check(req(fd, V3D_DRM_SYNCOBJ_SIGNAL, &array) == 0 &&
	    sync_wait(fd, h, 2, 0, V3D_DRM_SYNCOBJ_WAIT_ALL, NULL) == 0,
	    "signal");
	a = b = c = -1;
	check(sync_export(fd, h[0], &a) == 0 && file_poll(a, 0) == POLLIN &&
	    file_status(a, NULL) == 1, "sync file, signalled");
	check((fcntl(a, F_GETFD) & FD_CLOEXEC) != 0, "closed on exec");
	memset(&h2, 0, sizeof(h2));
	h2.h.handle = h[1];
	h2.h.flags = V3D_DRM_SYNCOBJ_SYNC_FILE;
	error = req(fd, V3D_DRM_SYNCOBJ_TO_FD2, &h2);
	b = h2.h.fd;
	check(error == 0 && file_poll(b, 0) == POLLIN,
	    "sync file with the layout of libdrm");
	h2.point = 1;
	check(req(fd, V3D_DRM_SYNCOBJ_TO_FD2, &h2) == EINVAL,
	    "point of a timeline");
	c = file_merge(a, b);
	check(c != -1 && file_poll(c, 0) == POLLIN && file_status(c, NULL) == 1,
	    "merged file");
	check(file_merge(a, 0) == -1 && errno == EINVAL,
	    "merge with another kind of file");
	check(file_merge(a, 9999) == -1 && errno == ENOENT,
	    "merge without a file");

	check(req(fd, V3D_DRM_SYNCOBJ_RESET, &array) == 0 &&
	    sync_wait(fd, h, 2, 0, 0, NULL) == EINVAL, "reset");
	check(sync_export(fd, h[0], &none) == EINVAL, "export, no fence");
	check(sync_import(fd, h[0], c) == 0 &&
	    sync_wait(fd, h, 1, 0, 0, NULL) == 0, "import");
	check(sync_import(fd, h[0], 0) == EINVAL,
	    "import of another kind of file");
	close(a);
	close(b);
	close(c);

	memset(&create, 0, sizeof(create));
	create.flags = 2;
	check(req(fd, V3D_DRM_SYNCOBJ_CREATE, &create) == EINVAL,
	    "unknown flag");
	check(sync_destroy(fd, h[0]) == 0 && sync_destroy(fd, h[0]) == EINVAL &&
	    sync_destroy(fd, 0) == EINVAL, "destroy");
	check(sync_wait(fd, h, 2, 0, 0, NULL) == ENOENT &&
	    sync_import(fd, h[0], 0) == ENOENT &&
	    req(fd, V3D_DRM_SYNCOBJ_RESET, &array) == ENOENT,
	    "requests with a destroyed handle");
	one = h[0];
	h[0] = sync_create(fd, 0);
	check(h[0] == one, "the handle is used again");
	array.handles = 16;
	check(req(fd, V3D_DRM_SYNCOBJ_SIGNAL, &array) == EFAULT,
	    "wrong pointer");
	sync_destroy(fd, h[0]);
	sync_destroy(fd, h[1]);
}

static void
test_arguments(int fd)
{
	struct v3d_drm_submit_cl s;
	struct frame f;
	uint64_t multisync;
	uint32_t empty, out;
	u_int bad, done;
	int error;

	multisync = param(fd, V3D_DRM_PARAM_MULTISYNC);
	frame_init(&f, fd, 64, 64, 1);
	empty = sync_create(fd, 0);
	done = counter("jobs") + counter("failed_jobs");
#define	WRONG(field, val, want) do {					\
	s = f.submit;							\
	s.field = (val);						\
	check(req(fd, V3D_DRM_SUBMIT_CL, &s) == (want),			\
	    "job with a wrong " #field);				\
} while (0)
	if (multisync == 0)
		WRONG(flags, V3D_DRM_SUBMIT_EXTENSION, EINVAL);
	WRONG(flags, 4, EINVAL);
	WRONG(extensions, 16, EINVAL);
	WRONG(pad, 1, EINVAL);
	WRONG(perfmon_id, 1, EINVAL);
	WRONG(bcl_end, 0, EINVAL);
	WRONG(rcl_end, f.submit.rcl_start, EINVAL);
	WRONG(bo_handle_count, 0, EINVAL);
	WRONG(bo_handle_count, UINT32_MAX, EINVAL);
	WRONG(bo_handles, 16, EFAULT);
	WRONG(in_sync_bcl, 9999, ENOENT);
	WRONG(in_sync_rcl, empty, EINVAL);
	WRONG(out_sync, 9999, ENOENT);
	f.handles[1] = 9999;
	WRONG(qms, f.submit.qms, ENOENT);
#undef WRONG
	check(done == counter("jobs") + counter("failed_jobs") &&
	    buf_wait(fd, &f.image, 0) == 0, "none of them has run");
	if (multisync != 0) {
		f.handles[1] = f.tiles.handle;
		s = f.submit;
		s.flags = V3D_DRM_SUBMIT_EXTENSION;
		s.extensions = 0;
		out = sync_create(fd, 0);
		s.out_sync = out;
		error = req(fd, V3D_DRM_SUBMIT_CL, &s);
		if (error == 0)
			error = sync_wait(fd, &out, 1, INT64_MAX, 0, NULL);
		bad = frame_check(&f);
		check(error == 0 && bad == 0,
		    "job with extension flag and no extensions: %d, %u wrong",
		    error, bad);
		sync_destroy(fd, out);
	}
	sync_destroy(fd, empty);
	frame_free(&f, true);
}

/* Images of different sizes, one after the other */
static void
test_images(int fd)
{
	static const uint32_t sizes[][2] = {
		{ 64, 64 }, { 128, 128 }, { 117, 75 }, { 40, 30 }
	};
	struct frame f;
	uint32_t out;
	int64_t t;
	u_int bad, i;
	int error;

	out = sync_create(fd, 0);
	for (i = 0; i < nitems(sizes); i++) {
		frame_init(&f, fd, sizes[i][0], sizes[i][1], 1);
		t = now();
		error = frame_submit(&f, 0, out);
		if (error == 0)
			error = sync_wait(fd, &out, 1, INT64_MAX, 0, NULL);
		t = now() - t;
		bad = frame_check(&f);
		check(error == 0 && bad == 0, "%u x %u pixels: %d, %u wrong, "
		    "%jd us", f.width, f.height, error, bad,
		    (intmax_t)t / 1000);
		frame_free(&f, true);
	}
	sync_destroy(fd, out);
}

/* Many jobs are queued before the first is waited for. */
static void
test_queue(int fd)
{
	struct frame *f;
	struct kevent ev;
	struct timespec limit = { 60, 0 };
	uint32_t out;
	int64_t t, t2;
	uint64_t last, time;
	u_int bad, order;
	int error, *file, i, kq, merged, n;

	f = calloc(jobs, sizeof(*f));
	file = calloc(jobs, sizeof(*file));
	out = sync_create(fd, V3D_DRM_SYNCOBJ_SIGNALED);
	for (i = 0; i < jobs; i++)
		frame_init(&f[i], fd, 64, 64, 1);
	merged = -1;
	t = now();
	for (error = i = 0; i < jobs && error == 0; i++) {
		error = frame_submit(&f[i], out, out);
		if (error == 0)
			error = sync_export(fd, out, &file[i]);
	}
	t2 = now();
	check(error == 0, "%d jobs queued in %jd us: %d", i,
	    (intmax_t)(t2 - t) / 1000, error);
	if (error != 0)
		exit(1);
	for (i = 0; i < jobs; i++) {
		n = merged == -1 ? dup(file[i]) : file_merge(merged, file[i]);
		if (n == -1)
			err(1, "merge");
		if (merged != -1)
			close(merged);
		merged = n;
	}
	/* The buffers stay until the jobs are done, the mappings longer. */
	for (error = i = 0; i < jobs; i++) {
		error |= buf_close(fd, &f[i].cmd);
		error |= buf_close(fd, &f[i].tiles);
		error |= buf_close(fd, &f[i].image);
	}
	check(error == 0, "all buffers closed");

	kq = kqueue();
	EV_SET(&ev, file[jobs - 1], EVFILT_READ, EV_ADD, 0, 0, NULL);
	n = kevent(kq, &ev, 1, &ev, 1, &limit);
	check(n == 1 && (ev.flags & EV_ERROR) == 0 && ev.data == 1,
	    "kevent for the last one: %d", n);
	t2 = now();
	close(kq);
	check(file_poll(merged, 10000) == POLLIN &&
	    file_status(merged, NULL) == 1, "all of them merged");
	last = 0;
	for (bad = order = i = 0; i < jobs; i++) {
		if (file_poll(file[i], 0) != POLLIN ||
		    file_status(file[i], &time) != 1)
			bad++;
		else if (time < last)
			order++;
		last = time;
		bad += frame_check(&f[i]);
		close(file[i]);
		frame_free(&f[i], false);
	}
	check(bad == 0 && order == 0, "%u errors, %u in the wrong order, "
	    "%jd us per job", bad, order, (intmax_t)(t2 - t) / 1000 / jobs);
	close(merged);
	sync_destroy(fd, out);
	free(file);
	free(f);
}

/*
 * Two files draw into the same buffer, while the GPU still has a longer job.
 * The descriptor of the buffer tells when the last one is done.
 */
static void
test_shared(void)
{
	struct frame first, second, slow;
	uint32_t in, out;
	bool busy;
	int error, fd[3], file, i, sync = -1;

	for (i = 0; i < 3; i++)
		fd[i] = node_open();
	frame_init(&slow, fd[0], 64, 64, draws);
	frame_init(&first, fd[1], PIXELS, LINES, 1);
	file = buf_export(fd[1], &first.image);
	frame_init_shared(&second, fd[2], PIXELS, LINES, 1, file);
	out = sync_create(fd[0], 0);
	in = sync_create(fd[1], 0);
	error = frame_submit(&slow, 0, out);
	if (error == 0)
		error = sync_export(fd[0], out, &sync);
	if (error == 0)
		error = sync_import(fd[1], in, sync);
	if (error == 0)
		error = frame_submit(&first, in, 0);
	if (error == 0)
		error = frame_submit(&second, 0, 0);
	busy = file_poll(file, 0) == 0;
	check(error == 0 && busy, "jobs with a shared buffer: %d", error);
	check(file_poll(file, 60000) == POLLIN, "the shared buffer is idle");
	check(buf_wait(fd[1], &first.image, 0) == 0 &&
	    frame_check(&second) == 0 && frame_check(&first) != 0,
	    "they were done in the right order");
	close(sync);
	close(file);
	/* The other file still has the buffer. */
	close(fd[1]);
	error = frame_submit(&second, 0, 0);
	if (error == 0)
		error = buf_wait(fd[2], &second.image, 60000000000);
	check(error == 0 && frame_check(&second) == 0,
	    "the first file is closed: %d", error);
	frame_free(&slow, true);
	frame_free(&first, false);
	frame_free(&second, true);
	close(fd[0]);
	close(fd[2]);
}

/* More triangles than the binner has memory for */
static void
test_overflow(int fd)
{
	struct frame f;
	int64_t t;
	u_int bad, n;
	int error;

	frame_init(&f, fd, 128, 128, draws);
	n = counter("binner_overflows");
	t = now();
	error = frame_submit(&f, 0, 0);
	if (error == 0)
		error = buf_wait(fd, &f.image, UINT64_MAX);
	t = now() - t;
	n = counter("binner_overflows") - n;
	bad = frame_check(&f);
	check(error == 0 && bad == 0 && n > 0, "%d triangles: %d, %u wrong, "
	    "more memory %u times, %jd us", draws, error, bad, n,
	    (intmax_t)t / 1000);
	frame_free(&f, true);
}

/* A job that hangs, and others that wait for it */
static void
test_hang(int fd)
{
	struct frame f, g, h;
	uint32_t other, out;
	uint64_t context, resets, t1, t2;
	int64_t t;
	u_int bad;
	int a, b, c, error, fd2, m;

	fd2 = node_open();
	out = sync_create(fd, 0);
	other = sync_create(fd2, 0);
	frame_init(&f, fd, 64, 64, 1);
	frame_init(&g, fd2, 64, 64, 1);
	frame_init(&h, fd, 64, 64, 1);
	frame_hangs(&f);
	resets = param(fd, V3D_DRM_PARAM_GLOBAL_RESETS);
	context = param(fd, V3D_DRM_PARAM_CONTEXT_RESETS);
	a = b = c = -1;
	t = now();
	error = frame_submit(&f, 0, out);
	if (error == 0)
		error = sync_export(fd, out, &a);
	/* The second file waits for the job of the first one. */
	if (error == 0)
		error = sync_import(fd2, other, a);
	if (error == 0)
		error = frame_submit(&g, other, other);
	if (error == 0)
		error = sync_export(fd2, other, &b);
	if (error == 0)
		error = frame_submit(&h, 0, out);
	if (error == 0)
		error = sync_export(fd, out, &c);
	if (error != 0)
		errc(1, error, "jobs");
	m = file_merge(a, b);
	check(file_status(a, NULL) == 0 && file_poll(a, 0) == 0 &&
	    file_status(m, NULL) == 0, "a job that hangs is not done");
	check(buf_wait(fd, &f.image, 0) == ETIMEDOUT &&
	    buf_wait(fd, &f.image, 20000000) == ETIMEDOUT &&
	    sync_wait(fd, &out, 1, now() + 20000000, 0, NULL) == ETIMEDOUT &&
	    buf_wait(fd2, &g.image, 0) == ETIMEDOUT, "waits end in time");
	check(file_poll(m, 20000) == POLLIN && file_poll(c, 20000) == POLLIN,
	    "all are done after %jd ms", (intmax_t)(now() - t) / 1000000);
	check(file_status(a, &t1) == -ETIMEDOUT &&
	    file_status(m, NULL) == -ETIMEDOUT, "error of the job: %d",
	    file_status(a, NULL));
	bad = frame_check(&g) + frame_check(&h);
	check(file_status(b, &t2) == 1 && file_status(c, NULL) == 1 &&
	    t2 >= t1 && bad == 0, "the others are right: %u wrong", bad);
	check(param(fd, V3D_DRM_PARAM_GLOBAL_RESETS) == resets + 1 &&
	    param(fd, V3D_DRM_PARAM_CONTEXT_RESETS) == context + 1 &&
	    param(fd2, V3D_DRM_PARAM_CONTEXT_RESETS) == 0,
	    "one reset, counted for the first file");
	check(buf_wait(fd, &f.image, 0) == 0, "the buffer is not in use");
	close(a);
	close(b);
	close(c);
	close(m);
	frame_free(&f, true);
	frame_free(&g, true);
	frame_free(&h, true);
	sync_destroy(fd, out);
	close(fd2);
}

/* The renderer writes to an address without memory. */
static void
test_fault(int fd)
{
	struct v3d_cl generic;
	struct frame f;
	uint64_t context;
	uint32_t out;
	u_int bad;
	int a, error;

	frame_init(&f, fd, 64, 64, 1);
	generic.p = (uint8_t *)f.cmd.p + GENERIC;
	generic.va = f.cmd.va + GENERIC;
	generic.len = 0;
	v3d_cl_generic(&generic, 0x10000000, PIXELS * sizeof(uint32_t), true);
	context = param(fd, V3D_DRM_PARAM_CONTEXT_RESETS);
	out = sync_create(fd, 0);
	a = -1;
	error = frame_submit(&f, 0, out);
	if (error == 0)
		error = sync_export(fd, out, &a);
	if (error != 0)
		errc(1, error, "job");
	error = file_poll(a, 20000) == POLLIN ? file_status(a, NULL) : 0;
	check(error == -EFAULT, "wrong address: %d", error);
	check(sync_wait(fd, &out, 1, 0, 0, NULL) == 0,
	    "the syncobj is signalled, too");
	check(param(fd, V3D_DRM_PARAM_CONTEXT_RESETS) == context + 1,
	    "counted as a reset");
	close(a);

	generic.len = 0;
	v3d_cl_generic(&generic, f.image.va, PIXELS * sizeof(uint32_t), true);
	error = frame_submit(&f, 0, 0);
	if (error == 0)
		error = buf_wait(fd, &f.image, UINT64_MAX);
	bad = frame_check(&f);
	check(error == 0 && bad == 0, "the corrected job: %d, %u wrong", error,
	    bad);
	sync_destroy(fd, out);
	frame_free(&f, true);
}

static void
on_alarm(int sig __unused)
{
}

/* Signals during a wait, and files that are closed with jobs in the queue */
static void
test_end(int fd)
{
	struct itimerval timer = { { 0, 0 }, { 0, 50000 } };
	struct sigaction sa;
	struct frame f, g[20];
	uint32_t out;
	u_int bad;
	pid_t pid;
	int a, b, error, fd2, i, status;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_alarm;
	sigaction(SIGALRM, &sa, NULL);
	out = sync_create(fd, 0);
	setitimer(ITIMER_REAL, &timer, NULL);
	error = sync_wait(fd, &out, 1, INT64_MAX, V3D_DRM_SYNCOBJ_WAIT_SUBMIT,
	    NULL);
	check(error == EINTR, "a signal ends a wait: %s", strerror(error));

	/* The jobs end although nobody has the file open. */
	fd2 = node_open();
	i = sync_create(fd2, 0);
	frame_init(&f, fd2, 64, 64, 1);
	a = -1;
	error = frame_submit(&f, 0, i);
	if (error == 0)
		error = sync_export(fd2, i, &a);
	munmap(f.cmd.p, f.cmd.size);
	munmap(f.tiles.p, f.tiles.size);
	close(fd2);
	bad = frame_check(&f);
	check(error == 0 && file_poll(a, 0) == POLLIN &&
	    file_status(a, NULL) == 1 && bad == 0,
	    "file closed after the job was queued: %d, %u wrong", error, bad);
	munmap(f.image.p, f.image.size);
	close(a);

	/* These take longer than the close waits. */
	fd2 = node_open();
	i = sync_create(fd2, 0);
	a = b = -1;
	for (error = status = 0; status < 5 && error == 0; status++) {
		frame_init(&g[status], fd2, 64, 64, 1);
		frame_hangs(&g[status]);
		error = frame_submit(&g[status], 0, i);
		if (error == 0 && status == 0)
			error = sync_export(fd2, i, &a);
	}
	if (error == 0)
		error = sync_export(fd2, i, &b);
	close(fd2);
	check(error == 0 && file_poll(a, 0) == POLLIN &&
	    file_poll(b, 0) == POLLIN && file_status(a, NULL) == -ETIMEDOUT &&
	    file_status(b, NULL) == -ECANCELED,
	    "jobs that hang are cancelled: %d %d", file_status(a, NULL),
	    file_status(b, NULL));
	for (i = 0; i < 5; i++)
		frame_free(&g[i], false);
	close(a);
	close(b);

	pid = fork();
	if (pid == 0) {
		fd2 = node_open();
		out = sync_create(fd2, 0);
		for (i = 0; i < (int)nitems(g); i++) {
			frame_init(&g[i], fd2, 64, 64, 1);
			frame_submit(&g[i], 0, out);
		}
		out = sync_create(fd2, 0);
		sync_wait(fd2, &out, 1, INT64_MAX, V3D_DRM_SYNCOBJ_WAIT_SUBMIT,
		    NULL);
		_exit(0);
	}
	sleep(1);
	kill(pid, SIGKILL);
	waitpid(pid, &status, 0);
	check(WIFSIGNALED(status), "process killed while it waits");
	sync_destroy(fd, out);
}

/* Processes that render at the same time, one of them badly */
static void
test_processes(void)
{
	struct frame f;
	pid_t pid[5];
	int bad, error, fd, i, j, status;

	for (i = 0; i < (int)nitems(pid); i++) {
		pid[i] = fork();
		if (pid[i] == -1)
			err(1, "fork");
		if (pid[i] != 0)
			continue;
		fd = node_open();
		for (bad = j = 0; j < (i == 0 ? 2 : jobs / 4); j++) {
			frame_init(&f, fd, 64 + 13 * i, 64, 1);
			if (i == 0)
				frame_hangs(&f);
			error = frame_submit(&f, 0, 0);
			if (error == 0)
				error = buf_wait(fd, &f.image, UINT64_MAX);
			bad += error != 0;
			if (i != 0)
				bad += frame_check(&f) != 0;
			frame_free(&f, true);
		}
		if (i != 0)
			bad += param(fd, V3D_DRM_PARAM_CONTEXT_RESETS) != 0;
		_exit(bad != 0);
	}
	for (bad = i = 0; i < (int)nitems(pid); i++) {
		waitpid(pid[i], &status, 0);
		bad += status != 0;
	}
	check(bad == 0, "%zu processes, one of which hangs: %d failed",
	    nitems(pid), bad);
}

int
main(int argc, char **argv)
{
	int ch, fd;

	while ((ch = getopt(argc, argv, "d:n:")) != -1) {
		switch (ch) {
		case 'd':
			draws = atoi(optarg);
			break;
		case 'n':
			jobs = atoi(optarg);
			break;
		default:
			errx(1, "usage: drmjob [-d draws] [-n jobs] [node]");
		}
	}
	if (draws < 1 || draws > MAX_DRAWS || jobs < 4 || jobs > 1000)
		errx(1, "wrong number");
	if (optind < argc)
		node = argv[optind];
	fd = node_open();
	test_sync(fd);
	test_arguments(fd);
	test_images(fd);
	test_queue(fd);
	test_shared();
	test_overflow(fd);
	test_hang(fd);
	test_fault(fd);
	test_end(fd);
	test_processes();
	close(fd);
	printf("failures: %d\n", failures);
	return (failures != 0);
}
