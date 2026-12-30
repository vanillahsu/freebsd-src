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
 * Smoke test of the perfmon ioctl stub on the render node of v3d(4).
 * Needs hw.v3d.enable=1 and hw.v3d.render_node=1.
 *
 * usage: drmperf [node]
 *
 * Verifies that V3D_DRM_PARAM_PERFMON and V3D_DRM_PARAM_MAX_PERF_COUNTERS
 * report 0 and that the perfmon ioctls return EOPNOTSUPP while disabled.
 */

#include <sys/param.h>
#include <sys/ioctl.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <arm64/broadcom/bcm2712/v3d_drm.h>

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
test_perfmon_disabled(int fd)
{
	struct v3d_drm_perfmon_create create;
	struct v3d_drm_perfmon_destroy destroy;
	struct v3d_drm_perfmon_get_values get;
	uint64_t values[1];
	int error;

	memset(&create, 0, sizeof(create));
	create.ncounters = 1;
	error = req(fd, V3D_DRM_PERFMON_CREATE, &create);
	check(error == EOPNOTSUPP,
	    "PERFMON_CREATE returns EOPNOTSUPP: err=%d", error);

	memset(&destroy, 0, sizeof(destroy));
	destroy.id = 1;
	error = req(fd, V3D_DRM_PERFMON_DESTROY, &destroy);
	check(error == EOPNOTSUPP,
	    "PERFMON_DESTROY returns EOPNOTSUPP: err=%d", error);

	values[0] = 0;
	memset(&get, 0, sizeof(get));
	get.id = 1;
	get.values_ptr = (uintptr_t)values;
	error = req(fd, V3D_DRM_PERFMON_GET_VALUES, &get);
	check(error == EOPNOTSUPP,
	    "PERFMON_GET_VALUES returns EOPNOTSUPP: err=%d", error);
}

int
main(int argc, char **argv)
{
	uint64_t max_counters, perfmon;
	int fd;

	if (argc > 2) {
		fprintf(stderr, "usage: drmperf [node]\n");
		return (1);
	}
	if (argc == 2)
		node = argv[1];

	fd = node_open();
	perfmon = param(fd, V3D_DRM_PARAM_PERFMON);
	max_counters = param(fd, V3D_DRM_PARAM_MAX_PERF_COUNTERS);
	printf("PERFMON=%ju MAX_PERF_COUNTERS=%ju\n",
	    (uintmax_t)perfmon, (uintmax_t)max_counters);

	check(perfmon == 0,
	    "V3D_DRM_PARAM_PERFMON is 0: got %ju", (uintmax_t)perfmon);
	check(max_counters == 0,
	    "V3D_DRM_PARAM_MAX_PERF_COUNTERS is 0: got %ju",
	    (uintmax_t)max_counters);

	test_perfmon_disabled(fd);

	close(fd);
	printf("%d failures\n", failures);
	return (failures == 0 ? 0 : 1);
}
