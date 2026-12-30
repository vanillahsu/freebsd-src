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
 * Test of the render node of v3d(4).  Needs hw.v3d.enable=1 and
 * hw.v3d.render_node=1.  usage: drmtest [node]
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arm64/broadcom/bcm2712/v3d_drm.h>

#define	NBUFS	3000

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

/* The result of an ioctl as an error number */
static int
req(int fd, u_long cmd, void *arg)
{
	return (ioctl(fd, cmd, arg) == -1 ? errno : 0);
}

static int
bo_create(int fd, uint32_t size, struct v3d_drm_create_bo *bo)
{
	memset(bo, 0, sizeof(*bo));
	bo->size = size;
	return (req(fd, V3D_DRM_CREATE_BO, bo));
}

static int
bo_close(int fd, uint32_t handle)
{
	struct v3d_drm_gem_close arg = { .handle = handle };

	return (req(fd, V3D_DRM_GEM_CLOSE, &arg));
}

static uint32_t *
bo_map(int fd, uint32_t handle, size_t size)
{
	struct v3d_drm_mmap_bo arg = { .handle = handle };
	void *p;

	if (req(fd, V3D_DRM_MMAP_BO, &arg) != 0)
		return (NULL);
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    arg.offset);
	return (p == MAP_FAILED ? NULL : p);
}

static int
get_param(int fd, uint32_t param, uint64_t *value)
{
	struct v3d_drm_get_param arg = { .param = param };
	int error;

	arg.value = ~0ull;
	error = req(fd, V3D_DRM_GET_PARAM, &arg);
	*value = arg.value;
	return (error);
}

static void
test_ident(int fd)
{
	struct v3d_drm_version v;
	struct v3d_drm_get_param p;
	struct v3d_drm_get_cap c;
	char name[16], desc[64], small[2];
	uint64_t val[V3D_DRM_PARAM_CONTEXT_RESETS + 1];
	int error, i;

	memset(&v, 0, sizeof(v));
	error = req(fd, V3D_DRM_VERSION, &v);
	check(error == 0 && v.name_len == 3 && v.desc_len < sizeof(desc),
	    "version, lengths only: %d", error);
	memset(name, 0, sizeof(name));
	memset(desc, 0, sizeof(desc));
	v.name = name;
	v.desc = desc;
	v.date_len = 0;
	error = req(fd, V3D_DRM_VERSION, &v);
	check(error == 0 && strcmp(name, "v3d") == 0 &&
	    strlen(desc) == v.desc_len, "driver \"%s\", \"%s\", %d.%d.%d", name,
	    desc, v.major, v.minor, v.patchlevel);
	small[1] = 'x';
	memset(&v, 0, sizeof(v));
	v.name = small;
	v.name_len = 1;
	error = req(fd, V3D_DRM_VERSION, &v);
	check(error == 0 && small[0] == 'v' && small[1] == 'x' &&
	    v.name_len == 3, "version with a short buffer");
	v.name = (char *)16;
	check(req(fd, V3D_DRM_VERSION, &v) == EFAULT,
	    "version with a wrong pointer");

	for (error = i = 0; i < (int)nitems(val) && error == 0; i++)
		error = get_param(fd, i, &val[i]);
	check(error == 0, "all parameters: %d", error);
	check((val[1] & 0xf) == 7 && ((val[1] >> 4) & 0xf) == 1 &&
	    (val[4] & 0xffffff) == 0x443356,
	    "V3D %ju.%ju.%ju, UIFCFG %#jx, IDENT %#jx %#jx %#jx, "
	    "%#jx %#jx %#jx", (uintmax_t)val[1] & 0xf,
	    (uintmax_t)(val[1] >> 4) & 0xf, (uintmax_t)(val[3] >> 8) & 0xff,
	    (uintmax_t)val[0], (uintmax_t)val[1], (uintmax_t)val[2],
	    (uintmax_t)val[3], (uintmax_t)val[4], (uintmax_t)val[5],
	    (uintmax_t)val[6]);
	for (i = V3D_DRM_PARAM_TFU; i <= V3D_DRM_PARAM_SUPER_PAGES; i++) {
		if (i == V3D_DRM_PARAM_CACHE_FLUSH)
			error |= val[i] != 1;
		else if (i == V3D_DRM_PARAM_TFU || i == V3D_DRM_PARAM_CSD ||
		    i == V3D_DRM_PARAM_MULTISYNC ||
		    i == V3D_DRM_PARAM_CPU_QUEUE)
			error |= val[i] > 1;
		else
			error |= val[i] != 0;
	}
	check(error == 0, "optional features match supported set");
	check(get_param(fd, nitems(val), &val[0]) == EINVAL,
	    "unknown parameter");
	memset(&p, 0, sizeof(p));
	p.pad = 1;
	check(req(fd, V3D_DRM_GET_PARAM, &p) == EINVAL, "padding not 0");

	c.cap = V3D_DRM_CAP_SYNCOBJ;
	c.value = 0;
	error = req(fd, V3D_DRM_GET_CAP, &c);
	check(error == 0 && c.value == 1, "syncobj: %d", error);
	c.cap = 1;
	check(req(fd, V3D_DRM_GET_CAP, &c) == EOPNOTSUPP,
	    "capability of displays");
	/* SUBMIT_TFU */
	check(req(fd, _IOW('d', 0x46, char[56]), desc) == EINVAL,
	    "unknown request");
}

static void
test_buffer(int fd)
{
	struct v3d_drm_create_bo a, b;
	struct v3d_drm_get_bo_offset o;
	struct v3d_drm_mmap_bo m;
	struct v3d_drm_wait_bo w;
	uint32_t *p, *q;
	u_int bad, i;
	int error;

	error = bo_create(fd, 100000, &a);
	check(error == 0 && a.handle != 0 && a.offset != 0 &&
	    a.offset % PAGE_SIZE == 0, "buffer: %d, handle %u, address %#x",
	    error, a.handle, a.offset);
	error = bo_create(fd, 1, &b);
	check(error == 0 && b.handle != a.handle && b.offset != a.offset,
	    "second one: %d, handle %u, address %#x", error, b.handle,
	    b.offset);
	o.handle = a.handle;
	o.offset = 0;
	check(req(fd, V3D_DRM_GET_BO_OFFSET, &o) == 0 && o.offset == a.offset,
	    "address of the first one");

	p = bo_map(fd, a.handle, roundup2(100000, PAGE_SIZE));
	q = bo_map(fd, a.handle, roundup2(100000, PAGE_SIZE));
	if (p == NULL || q == NULL)
		err(1, "mapping");
	for (bad = i = 0; i < 25000; i++)
		bad += p[i] != 0;
	check(bad == 0, "new memory is empty: %u wrong", bad);
	for (i = 0; i < 25000; i++)
		p[i] = i * 0x10001;
	for (bad = i = 0; i < 25000; i++)
		bad += q[i] != i * 0x10001;
	check(bad == 0, "two mappings of the same memory: %u wrong", bad);

	memset(&w, 0, sizeof(w));
	w.handle = a.handle;
	w.timeout_ns = UINT64_MAX;
	check(req(fd, V3D_DRM_WAIT_BO, &w) == 0, "wait for an idle buffer");
	w.pad = 1;
	check(req(fd, V3D_DRM_WAIT_BO, &w) == EINVAL, "wait, padding not 0");
	memset(&m, 0, sizeof(m));
	m.handle = a.handle;
	m.flags = 1;
	check(req(fd, V3D_DRM_MMAP_BO, &m) == EINVAL, "map with a flag");
	m.flags = 0;
	error = req(fd, V3D_DRM_MMAP_BO, &m);
	check(error == 0 && mmap(NULL, 2 * roundup2(100000, PAGE_SIZE),
	    PROT_READ, MAP_SHARED, fd, m.offset) == MAP_FAILED &&
	    errno == EINVAL, "mapping beyond the end");
	check(mmap(NULL, PAGE_SIZE, PROT_READ | PROT_EXEC, MAP_SHARED, fd,
	    m.offset) == MAP_FAILED && errno == EACCES, "executable mapping");

	check(bo_close(fd, a.handle) == 0, "close");
	check(bo_close(fd, a.handle) == EINVAL, "second close");
	check(q[1] == 0x10001 && q[24999] == 24999 * 0x10001,
	    "memory after the close");
	munmap(p, roundup2(100000, PAGE_SIZE));
	munmap(q, roundup2(100000, PAGE_SIZE));
	w.pad = 0;
	check(req(fd, V3D_DRM_WAIT_BO, &w) == EINVAL &&
	    req(fd, V3D_DRM_MMAP_BO, &m) == ENOENT &&
	    req(fd, V3D_DRM_GET_BO_OFFSET, &o) == ENOENT,
	    "requests with a closed handle");
	check(bo_close(fd, 0) == EINVAL && bo_close(fd, UINT32_MAX) == EINVAL,
	    "close of handles that never existed");
	i = a.handle;
	error = bo_create(fd, 1, &a);
	check(error == 0 && a.handle == i, "the handle is used again");
	check(bo_close(fd, a.handle) == 0 && bo_close(fd, b.handle) == 0,
	    "close of all");

	check(bo_create(fd, 0, &a) == EINVAL, "buffer of size 0");
	check(bo_create(fd, UINT32_MAX, &a) == ENOMEM,
	    "buffer above the range of addresses");
	memset(&a, 0, sizeof(a));
	a.size = 1;
	a.flags = 1;
	check(req(fd, V3D_DRM_CREATE_BO, &a) == EINVAL, "unknown flag");
}

/* Handles of one file mean nothing in another one. */
static void
test_files(int fd)
{
	struct v3d_drm_create_bo a, b;
	uint32_t *p, *q;
	int fd2;

	fd2 = node_open();
	if (bo_create(fd, PAGE_SIZE, &a) != 0 ||
	    bo_create(fd2, PAGE_SIZE, &b) != 0)
		err(1, "buffer");
	p = bo_map(fd, a.handle, PAGE_SIZE);
	q = bo_map(fd2, b.handle, PAGE_SIZE);
	if (p == NULL || q == NULL)
		err(1, "mapping");
	p[0] = 1;
	q[0] = 2;
	check(p[0] == 1 && q[0] == 2 && a.handle == b.handle,
	    "same handle in two files, different memory");
	bo_close(fd, a.handle);
	check(bo_close(fd2, b.handle) == 0, "close in the second file");
	close(fd2);
	check(q[0] == 2, "memory after the close of the file");
	munmap(p, PAGE_SIZE);
	munmap(q, PAGE_SIZE);
}

/* Many buffers of random sizes, closed in random order */
static void
test_many(int fd)
{
	static struct v3d_drm_create_bo bo[NBUFS];
	struct v3d_drm_get_bo_offset o;
	uint32_t *p;
	u_int bad, i, j, k;
	int error;

	for (error = i = 0; i < NBUFS && error == 0; i++)
		error = bo_create(fd, 1 + arc4random_uniform(20000), &bo[i]);
	check(error == 0, "%u buffers: %d", i, error);
	if (error != 0)
		return;
	for (bad = k = 0; k < 20000; k++) {
		i = arc4random_uniform(NBUFS);
		error = bo_close(fd, bo[i].handle);
		if (error == 0)
			error = bo_create(fd, 1 + arc4random_uniform(20000),
			    &bo[i]);
		if (error != 0)
			break;
		if (k % 50 != 0)
			continue;
		p = bo_map(fd, bo[i].handle, PAGE_SIZE);
		if (p == NULL || p[0] != 0 || p[PAGE_SIZE / 4 - 1] != 0)
			bad++;
		else {
			memset(p, 0xff, PAGE_SIZE);
			munmap(p, PAGE_SIZE);
		}
	}
	check(error == 0 && bad == 0, "20000 replaced: %d, %u wrong", error,
	    bad);
	for (bad = i = 0; i < NBUFS; i++) {
		o.handle = bo[i].handle;
		if (req(fd, V3D_DRM_GET_BO_OFFSET, &o) != 0 ||
		    o.offset != bo[i].offset)
			bad++;
		for (j = 0; j < i; j++)
			bad += bo[i].handle == bo[j].handle ||
			    bo[i].offset == bo[j].offset;
	}
	check(bad == 0, "handles and addresses are unique: %u wrong", bad);
	for (error = i = 0; i < NBUFS; i++)
		error |= bo_close(fd, bo[i].handle);
	check(error == 0, "close of all: %d", error);
}

/* The limit applies to all files, and closing one frees its memory. */
static void
test_limit(void)
{
	struct v3d_drm_create_bo a;
	unsigned int limit;
	size_t len;
	u_int i, j;
	int error, fd;

	len = sizeof(limit);
	if (sysctlbyname("hw.v3d.render_mem", &limit, &len, NULL, 0) == -1 ||
	    limit == 0 || limit > 1024) {
		printf("SKIP limit of the memory, needs hw.v3d.render_mem\n");
		return;
	}
	for (j = 0; j < 2; j++) {
		fd = node_open();
		for (error = i = 0; error == 0; i++)
			error = bo_create(fd, 1 << 20, &a);
		check(error == ENOMEM && i - 1 == limit,
		    "limit of %u MB reached after %u: %s", limit, i - 1,
		    strerror(error));
		close(fd);
	}
}

/* Processes that allocate at the same time, some of which just end */
static void
test_processes(void)
{
	struct v3d_drm_create_bo bo[32];
	uint32_t *p;
	pid_t pid[8];
	int bad, fd, i, j, k, status;

	for (i = 0; i < 8; i++) {
		pid[i] = fork();
		if (pid[i] == -1)
			err(1, "fork");
		if (pid[i] != 0)
			continue;
		fd = node_open();
		for (bad = j = 0; j < 50; j++) {
			for (k = 0; k < 32; k++) {
				if (bo_create(fd, 1 + arc4random_uniform(60000),
				    &bo[k]) != 0)
					_exit(1);
				p = bo_map(fd, bo[k].handle, PAGE_SIZE);
				if (p == NULL)
					_exit(1);
				bad += p[0] != 0;
				p[0] = i + 1;
				bad += p[0] != (uint32_t)i + 1;
				munmap(p, PAGE_SIZE);
			}
			for (k = 0; k < 32 && (i < 4 || j != 49); k++)
				bad += bo_close(fd, bo[k].handle) != 0;
		}
		_exit(bad != 0);
	}
	for (bad = i = 0; i < 8; i++) {
		waitpid(pid[i], &status, 0);
		bad += status != 0;
	}
	check(bad == 0, "8 processes: %d failed", bad);
}

int
main(int argc, char **argv)
{
	int fd;

	if (argc > 1)
		node = argv[1];
	fd = open(node, O_RDONLY);
	check(fd == -1 && errno == EACCES, "open for reading only");
	fd = node_open();
	test_ident(fd);
	test_buffer(fd);
	test_files(fd);
	test_many(fd);
	test_processes();
	close(fd);
	test_limit();
	printf("failures: %d\n", failures);
	return (failures != 0);
}
