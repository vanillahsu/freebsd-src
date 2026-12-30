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
 * Test of TFU (V3D_DRM_SUBMIT_TFU), CPU (V3D_DRM_SUBMIT_CPU), and CSD coef[4]
 * validation on the render node of v3d(4).  Needs hw.v3d.enable=1 and
 * hw.v3d.render_node=1.
 *
 * usage: drmtfu [node]
 *
 * Adapts to V3D_DRM_PARAM_TFU, V3D_DRM_PARAM_CPU_QUEUE, V3D_DRM_PARAM_CSD, and
 * V3D_DRM_PARAM_MULTISYNC automatically.
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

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

#define	TOO_MANY_BO_HANDLES	65537
#define	BAD_BO_HANDLE		9999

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

static uint32_t
bo_create(int fd, uint32_t size)
{
	struct v3d_drm_create_bo bo = { .size = size };

	if (req(fd, V3D_DRM_CREATE_BO, &bo) != 0)
		err(1, "create bo");
	return (bo.handle);
}

static void
bo_close(int fd, uint32_t handle)
{
	struct v3d_drm_gem_close arg = { .handle = handle };

	(void)req(fd, V3D_DRM_GEM_CLOSE, &arg);
}

static uint32_t
sync_create(int fd, uint32_t flags)
{
	struct v3d_drm_syncobj_create arg = { .flags = flags };

	if (req(fd, V3D_DRM_SYNCOBJ_CREATE, &arg) != 0 || arg.handle == 0)
		err(1, "syncobj create");
	return (arg.handle);
}

static int
sync_destroy(int fd, uint32_t handle)
{
	struct v3d_drm_syncobj_destroy arg = { .handle = handle };

	return (req(fd, V3D_DRM_SYNCOBJ_DESTROY, &arg));
}

static int
sync_wait(int fd, uint32_t handle, int64_t timeout_ns)
{
	struct v3d_drm_syncobj_wait arg = {
		.handles = (uintptr_t)&handle,
		.count_handles = 1,
		.timeout_nsec = timeout_ns,
		.flags = V3D_DRM_SYNCOBJ_WAIT_ALL,
	};

	return (req(fd, V3D_DRM_SYNCOBJ_WAIT, &arg));
}

static void
test_syncobj_opaque_fd(int fd)
{
	struct v3d_drm_syncobj_handle h;
	uint32_t a, b, c;
	int err, fd2, sfd, i;

	a = sync_create(fd, V3D_DRM_SYNCOBJ_SIGNALED);
	memset(&h, 0, sizeof(h));
	h.handle = a;
	h.flags = 0;
	h.fd = -1;
	err = req(fd, V3D_DRM_SYNCOBJ_TO_FD, &h);
	sfd = h.fd;
	check(err == 0 && sfd >= 0, "syncobj opaque export: err=%d fd=%d",
	    err, sfd);
	if (err != 0 || sfd < 0) {
		(void)sync_destroy(fd, a);
		return;
	}

	/* Importing into the same client must allocate a new handle. */
	memset(&h, 0, sizeof(h));
	h.flags = 0;
	h.fd = sfd;
	err = req(fd, V3D_DRM_SYNCOBJ_FROM_FD, &h);
	b = h.handle;
	check(err == 0 && b != 0 && b != a,
	    "syncobj opaque re-import allocates distinct handle: A=%u B=%u err=%d",
	    a, b, err);
	check(sync_destroy(fd, b) == 0, "destroy imported handle B");
	check(sync_wait(fd, a, 0) == 0,
	    "original handle A still signaled after destroying B");

	/* Importing into a second client and closing it must keep A valid. */
	fd2 = node_open();
	memset(&h, 0, sizeof(h));
	h.flags = 0;
	h.fd = sfd;
	err = req(fd2, V3D_DRM_SYNCOBJ_FROM_FD, &h);
	c = h.handle;
	check(err == 0 && c != 0 && sync_wait(fd2, c, 0) == 0,
	    "second client opaque import usable: err=%d C=%u", err, c);
	close(fd2);
	check(sync_wait(fd, a, 0) == 0,
	    "handle A still usable after second client closes");

	/* Non-syncobj fd must fail with EINVAL. */
	memset(&h, 0, sizeof(h));
	h.flags = 0;
	h.fd = fd;
	check(req(fd, V3D_DRM_SYNCOBJ_FROM_FD, &h) == EINVAL,
	    "opaque import of non-syncobj fd returns EINVAL");

	/* Repeated import/destroy cycles must succeed cleanly. */
	for (i = 0; i < 16; i++) {
		memset(&h, 0, sizeof(h));
		h.flags = 0;
		h.fd = sfd;
		if (req(fd, V3D_DRM_SYNCOBJ_FROM_FD, &h) != 0 ||
		    sync_destroy(fd, h.handle) != 0)
			break;
	}
	check(i == 16, "repeated opaque import/destroy (%d/16)", i);

	close(sfd);
	(void)sync_destroy(fd, a);
}

static void
test_tfu(int fd, uint32_t handle, uint64_t tfu, uint64_t multisync)
{
	struct v3d_drm_submit_tfu base, s;
	struct v3d_drm_create_bo in_bo, out_bo;
	struct v3d_drm_mmap_bo map;
	volatile uint32_t *outp;
	uint32_t out_sync;
	void *inp, *outm;
	int error;

	memset(&base, 0, sizeof(base));
	base.bo_handles[0] = handle;

	if (tfu == 0) {
		check(req(fd, V3D_DRM_SUBMIT_TFU, &base) == EOPNOTSUPP,
		    "TFU disabled: submit returns EOPNOTSUPP");
		return;
	}

#define	WRONG_TFU(field, val, want) do {				\
	s = base;							\
	s.field = (val);						\
	check(req(fd, V3D_DRM_SUBMIT_TFU, &s) == (want),		\
	    "TFU bad " #field " returns " #want);			\
} while (0)
	WRONG_TFU(bo_handles[0], 0, EINVAL);
	WRONG_TFU(bo_handles[0], BAD_BO_HANDLE, ENOENT);
	WRONG_TFU(v71.pad, 1, EINVAL);
	WRONG_TFU(flags, 1, EINVAL);
	WRONG_TFU(flags, 4, EINVAL);
	WRONG_TFU(extensions, 16, EINVAL);
	if (multisync == 0)
		WRONG_TFU(flags, V3D_DRM_SUBMIT_EXTENSION, EINVAL);
#undef WRONG_TFU

	/*
	 * Executable TFU job (16x16 R8/RGBA linear->linear copy smoke test).
	 * Actual hardware TFU pixel output must be verified on real Pi 5 silicon.
	 */
	memset(&in_bo, 0, sizeof(in_bo));
	in_bo.size = PAGE_SIZE;
	memset(&out_bo, 0, sizeof(out_bo));
	out_bo.size = PAGE_SIZE;
	if (req(fd, V3D_DRM_CREATE_BO, &in_bo) != 0 ||
	    req(fd, V3D_DRM_CREATE_BO, &out_bo) != 0)
		err(1, "create TFU BOs");
	memset(&map, 0, sizeof(map));
	map.handle = in_bo.handle;
	if (req(fd, V3D_DRM_MMAP_BO, &map) != 0)
		err(1, "mmap TFU in BO");
	inp = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    map.offset);
	memset(&map, 0, sizeof(map));
	map.handle = out_bo.handle;
	if (req(fd, V3D_DRM_MMAP_BO, &map) != 0)
		err(1, "mmap TFU out BO");
	outm = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    map.offset);
	if (inp == MAP_FAILED || outm == MAP_FAILED)
		err(1, "mmap TFU");
	memset(inp, 0x5a, PAGE_SIZE);
	memset(outm, 0xa5, PAGE_SIZE);
	outp = (volatile uint32_t *)outm;

	out_sync = sync_create(fd, 0);
	memset(&s, 0, sizeof(s));
	s.iia = in_bo.offset;
	s.ioa = out_bo.offset;
	s.iis = 16;
	s.ios = 16;
	s.bo_handles[0] = out_bo.handle;
	s.bo_handles[1] = in_bo.handle;
	s.out_sync = out_sync;
	error = req(fd, V3D_DRM_SUBMIT_TFU, &s);
	if (error == 0)
		error = sync_wait(fd, out_sync, INT64_MAX);
	check(error == 0,
	    "TFU job completes (pixel output requires Pi 5 silicon): err=%d out0=%#x",
	    error, outp[0]);

	(void)sync_destroy(fd, out_sync);
	munmap(inp, PAGE_SIZE);
	munmap(outm, PAGE_SIZE);
	bo_close(fd, in_bo.handle);
	bo_close(fd, out_bo.handle);
}

static void
test_cpu(int fd, uint64_t cpu_queue)
{
	struct v3d_drm_submit_cpu base, s;

	memset(&base, 0, sizeof(base));

	if (cpu_queue == 0) {
		check(req(fd, V3D_DRM_SUBMIT_CPU, &base) == EOPNOTSUPP,
		    "CPU disabled: submit returns EOPNOTSUPP");
		return;
	}

#define	WRONG_CPU(field, val, want) do {				\
	s = base;							\
	s.field = (val);						\
	check(req(fd, V3D_DRM_SUBMIT_CPU, &s) == (want),		\
	    "CPU bad " #field " returns " #want);			\
} while (0)
	WRONG_CPU(flags, 1, EINVAL);
	WRONG_CPU(flags, 4, EINVAL);
	WRONG_CPU(extensions, 16, EINVAL);
	WRONG_CPU(bo_handle_count, TOO_MANY_BO_HANDLES, EINVAL);
#undef WRONG_CPU

	s = base;
	s.flags = V3D_DRM_SUBMIT_EXTENSION;
	s.extensions = 16;
	check(req(fd, V3D_DRM_SUBMIT_CPU, &s) == EFAULT,
	    "CPU bad extensions pointer returns EFAULT");
}

static void
test_csd_coef(int fd, uint32_t handle, uint64_t csd)
{
	struct v3d_drm_submit_csd base, s;
	uint32_t handles[1];
	u_int i;

	handles[0] = handle;
	memset(&base, 0, sizeof(base));
	base.cfg[0] = 1u << 16;
	base.cfg[1] = 1u << 16;
	base.cfg[2] = 1u << 16;
	base.cfg[3] = (1u << 8) | 16u;
	base.cfg[4] = 1u;
	base.bo_handles = (uintptr_t)handles;
	base.bo_handle_count = 1;

	if (csd == 0) {
		check(req(fd, V3D_DRM_SUBMIT_CSD, &base) == EOPNOTSUPP,
		    "CSD disabled: submit returns EOPNOTSUPP");
		return;
	}

	for (i = 0; i < nitems(base.coef); i++) {
		s = base;
		s.coef[i] = 1u;
		check(req(fd, V3D_DRM_SUBMIT_CSD, &s) == EINVAL,
		    "CSD non-zero coef[%u] returns EINVAL", i);
	}
}

int
main(int argc, char **argv)
{
	uint64_t csd, cpu_queue, multisync, tfu;
	uint32_t handle;
	int fd;

	if (argc > 2) {
		fprintf(stderr, "usage: drmtfu [node]\n");
		return (1);
	}
	if (argc == 2)
		node = argv[1];

	fd = node_open();
	tfu = param(fd, V3D_DRM_PARAM_TFU);
	cpu_queue = param(fd, V3D_DRM_PARAM_CPU_QUEUE);
	csd = param(fd, V3D_DRM_PARAM_CSD);
	multisync = param(fd, V3D_DRM_PARAM_MULTISYNC);

	printf("TFU=%ju CPU_QUEUE=%ju CSD=%ju MULTISYNC=%ju\n",
	    (uintmax_t)tfu, (uintmax_t)cpu_queue, (uintmax_t)csd,
	    (uintmax_t)multisync);

	handle = bo_create(fd, PAGE_SIZE);
	test_syncobj_opaque_fd(fd);
	test_tfu(fd, handle, tfu, multisync);
	test_cpu(fd, cpu_queue);
	test_csd_coef(fd, handle, csd);
	bo_close(fd, handle);
	close(fd);

	printf("%d failures\n", failures);
	return (failures == 0 ? 0 : 1);
}
