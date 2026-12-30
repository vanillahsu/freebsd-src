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
 * Userland smoke test for /dev/pisp0 (BCM2712 PiSP Back End ISP).
 */

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arm64/broadcom/bcm2712/rpi_pisp_ioctl.h>

static int
create_buf(int fd, uint64_t size, uint32_t type, struct pisp_create_buf *cb)
{
	memset(cb, 0, sizeof(*cb));
	cb->size = size;
	cb->type = type;
	return (ioctl(fd, PISP_IOC_CREATE_BUF, cb));
}

static int
test_basic(const char *path)
{
	struct pisp_caps caps;
	struct pisp_create_buf cb_in, cb_out, cb_cfg;
	struct pisp_mmap_info mi;
	struct pisp_destroy_buf db;
	struct pisp_submit sub;
	struct pisp_wait wt;
	uint8_t *map;
	size_t i;
	int fd, rc;

	rc = 1;
	map = MAP_FAILED;
	memset(&cb_in, 0, sizeof(cb_in));
	memset(&cb_out, 0, sizeof(cb_out));
	memset(&cb_cfg, 0, sizeof(cb_cfg));
	memset(&mi, 0, sizeof(mi));
	fd = open(path, O_RDWR);
	if (fd < 0) {
		warn("open %s", path);
		return (1);
	}

	memset(&caps, 0, sizeof(caps));
	if (ioctl(fd, PISP_IOC_GET_CAPS, &caps) != 0) {
		warn("PISP_IOC_GET_CAPS");
		goto out;
	}
	printf("PASS caps: flags=0x%x max=%ux%u clock=%uHz timeout=%ums\n",
	    caps.flags, caps.max_width, caps.max_height, caps.clock_hz,
	    caps.max_timeout_ms);

	memset(&cb_in, 0, sizeof(cb_in));
	memset(&cb_out, 0, sizeof(cb_out));
	memset(&cb_cfg, 0, sizeof(cb_cfg));
	if (create_buf(fd, 4096, PISP_BUF_TYPE_INPUT, &cb_in) != 0 ||
	    create_buf(fd, 4096, PISP_BUF_TYPE_OUTPUT, &cb_out) != 0 ||
	    create_buf(fd, 4096, PISP_BUF_TYPE_CONFIG, &cb_cfg) != 0) {
		warn("PISP_IOC_CREATE_BUF");
		goto out;
	}

	memset(&mi, 0, sizeof(mi));
	mi.handle = cb_in.handle;
	if (ioctl(fd, PISP_IOC_MMAP_INFO, &mi) != 0) {
		warn("PISP_IOC_MMAP_INFO");
		goto out;
	}
	map = mmap(NULL, (size_t)mi.size, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, (off_t)mi.offset);
	if (map == MAP_FAILED) {
		warn("mmap");
		goto out;
	}
	for (i = 0; i < (size_t)mi.size; i++)
		map[i] = (uint8_t)(i ^ 0x5a);
	for (i = 0; i < (size_t)mi.size; i++) {
		if (map[i] != (uint8_t)(i ^ 0x5a)) {
			warnx("mmap readback mismatch at %zu", i);
			goto out;
		}
	}
	if (munmap(map, (size_t)mi.size) != 0) {
		warn("munmap");
		map = MAP_FAILED;
		goto out;
	}
	map = MAP_FAILED;
	printf("PASS mmap write/readback (%ju bytes)\n", (uintmax_t)mi.size);

	/* Reject oversized frame dimensions cleanly. */
	memset(&sub, 0, sizeof(sub));
	sub.input_buf = cb_in.handle;
	sub.input_fmt = PISP_FMT_RAW10;
	sub.output_buf = cb_out.handle;
	sub.output_fmt = PISP_FMT_RGB888;
	sub.config_buf = cb_cfg.handle;
	sub.config_size = 64;
	sub.width = 100000;
	sub.height = 100000;
	if (ioctl(fd, PISP_IOC_SUBMIT, &sub) == 0 || errno != EINVAL) {
		warnx("oversized SUBMIT did not return EINVAL (errno=%d)",
		    errno);
		goto out;
	}
	printf("PASS submit bounds check (EINVAL)\n");

	/* Valid submit: expect error == EOPNOTSUPP while unverified. */
	sub.width = 640;
	sub.height = 480;
	if (ioctl(fd, PISP_IOC_SUBMIT, &sub) != 0) {
		warn("PISP_IOC_SUBMIT");
		goto out;
	}
	if (sub.job_seq == 0 || (sub.error != 0 && sub.error != EOPNOTSUPP)) {
		warnx("unexpected submit result: seq=%" PRIu64 " err=%d",
		    sub.job_seq, sub.error);
		goto out;
	}
	printf("PASS submit: seq=%" PRIu64 " error=%d\n", sub.job_seq,
	    sub.error);

	memset(&wt, 0, sizeof(wt));
	wt.job_seq = sub.job_seq;
	wt.timeout_ms = 50;
	if (ioctl(fd, PISP_IOC_WAIT, &wt) != 0) {
		warn("PISP_IOC_WAIT");
		goto out;
	}
	if (sub.error == EOPNOTSUPP &&
	    (wt.error != EOPNOTSUPP || (wt.status & PISP_JOB_STATUS_DONE) != 0)) {
		warnx("WAIT misreported rejected job: status=0x%x error=%d",
		    wt.status, wt.error);
		goto out;
	}
	printf("PASS wait: seq=%" PRIu64 " status=0x%x error=%d elapsed=%"
	    PRIu64 "ns\n", wt.job_seq, wt.status, wt.error, wt.elapsed_ns);

	if (ioctl(fd, PISP_IOC_RESET) != 0) {
		warn("PISP_IOC_RESET");
		goto out;
	}
	printf("PASS reset\n");
	rc = 0;

out:
	if (map != MAP_FAILED)
		(void)munmap(map, (size_t)mi.size);
	memset(&db, 0, sizeof(db));
	if (cb_cfg.handle != 0) {
		db.handle = cb_cfg.handle;
		(void)ioctl(fd, PISP_IOC_DESTROY_BUF, &db);
	}
	if (cb_out.handle != 0) {
		db.handle = cb_out.handle;
		(void)ioctl(fd, PISP_IOC_DESTROY_BUF, &db);
	}
	if (cb_in.handle != 0) {
		db.handle = cb_in.handle;
		(void)ioctl(fd, PISP_IOC_DESTROY_BUF, &db);
	}
	close(fd);
	return (rc);
}

static int
test_reopen_and_kill(const char *path)
{
	struct pisp_create_buf cb;
	struct pisp_mmap_info mi;
	pid_t pid;
	int fd, i, status;

	for (i = 0; i < 5; i++) {
		fd = open(path, O_RDWR);
		if (fd < 0) {
			warn("reopen %d", i);
			return (1);
		}
		close(fd);
	}
	printf("PASS reopen x5\n");

	pid = fork();
	if (pid < 0) {
		warn("fork");
		return (1);
	}
	if (pid == 0) {
		fd = open(path, O_RDWR);
		if (fd < 0)
			_exit(2);
		if (create_buf(fd, 8192, PISP_BUF_TYPE_INPUT, &cb) != 0)
			_exit(3);
		memset(&mi, 0, sizeof(mi));
		mi.handle = cb.handle;
		if (ioctl(fd, PISP_IOC_MMAP_INFO, &mi) != 0)
			_exit(4);
		if (mmap(NULL, (size_t)mi.size, PROT_READ | PROT_WRITE,
		    MAP_SHARED, fd, (off_t)mi.offset) == MAP_FAILED)
			_exit(5);
		kill(getpid(), SIGKILL);
		_exit(6);
	}
	if (waitpid(pid, &status, 0) < 0) {
		warn("waitpid");
		return (1);
	}
	if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
		warnx("unexpected child status: 0x%x", status);
		return (1);
	}
	printf("PASS SIGKILL cleanup\n");
	return (0);
}

int
main(int argc, char **argv)
{
	const char *path = "/dev/pisp0";
	int ch;

	while ((ch = getopt(argc, argv, "d:")) != -1) {
		switch (ch) {
		case 'd':
			path = optarg;
			break;
		default:
			fprintf(stderr, "usage: %s [-d /dev/pisp0]\n",
			    getprogname());
			return (2);
		}
	}

	if (test_basic(path) != 0 || test_reopen_and_kill(path) != 0)
		return (1);
	printf("ALL PASSED\n");
	return (0);
}
