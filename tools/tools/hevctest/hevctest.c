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
 * Userland smoke test for /dev/hevc0 (BCM2712 stateless HEVC decoder).
 *
 * Exercises HEVC_IOC_GET_CAPS, buffer create/mmap/readback/destroy,
 * HEVC_IOC_SUBMIT (accepting EOPNOTSUPP while hardware submit is unverified),
 * HEVC_IOC_WAIT timeout handling, HEVC_IOC_RESET, repeated open/close, and
 * child SIGKILL cleanup.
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

#include <arm64/broadcom/bcm2712/rpi_hevc_ioctl.h>

#define	DEFAULT_DEV_PATH	"/dev/hevc0"
#define	TEST_BUF_SIZE		(64 * 1024)
#define	OPEN_CLOSE_ITERS	5

static int
test_get_caps(int fd)
{
	struct hevc_caps caps;

	memset(&caps, 0, sizeof(caps));
	if (ioctl(fd, HEVC_IOC_GET_CAPS, &caps) != 0) {
		warn("HEVC_IOC_GET_CAPS");
		return (-1);
	}
	printf("PASS get_caps: hw_version=0x%x flags=0x%x max=%ux%u "
	    "depth=%u formats=0x%x max_timeout=%ums clock=%uHz\n",
	    caps.hw_version, caps.flags, caps.max_width, caps.max_height,
	    caps.max_bit_depth, caps.formats, caps.max_timeout_ms,
	    caps.clock_hz);
	return (0);
}

static int
test_buf_mmap_rw(int fd, uint32_t type, const char *label,
    uint32_t *out_handle, int keep_alive)
{
	struct hevc_create_buf cb;
	struct hevc_destroy_buf db;
	struct hevc_mmap_info mi;
	uint32_t *ptr;
	size_t i, nwords;
	uint32_t expected;
	int rc;

	memset(&cb, 0, sizeof(cb));
	cb.size = TEST_BUF_SIZE;
	cb.type = type;
	cb.flags = HEVC_BUF_FLAG_CONTIG;
	if (ioctl(fd, HEVC_IOC_CREATE_BUF, &cb) != 0) {
		warn("HEVC_IOC_CREATE_BUF(%s)", label);
		return (-1);
	}

	memset(&mi, 0, sizeof(mi));
	mi.handle = cb.handle;
	if (ioctl(fd, HEVC_IOC_MMAP_INFO, &mi) != 0) {
		warn("HEVC_IOC_MMAP_INFO(%s)", label);
		goto destroy;
	}

	ptr = mmap(NULL, (size_t)mi.size, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, (off_t)mi.offset);
	if (ptr == MAP_FAILED) {
		warn("mmap(%s, size=%" PRIu64 ", off=0x%" PRIx64 ")",
		    label, mi.size, mi.offset);
		goto destroy;
	}

	nwords = (size_t)(mi.size / sizeof(uint32_t));
	for (i = 0; i < nwords; i++)
		ptr[i] = (uint32_t)(0x5a000000u ^ (uint32_t)i ^ cb.handle);
	for (i = 0; i < nwords; i++) {
		expected = (uint32_t)(0x5a000000u ^ (uint32_t)i ^ cb.handle);
		if (ptr[i] != expected) {
			warnx("mmap verify mismatch(%s) word %zu: got 0x%x "
			    "want 0x%x", label, i, ptr[i], expected);
			munmap(ptr, (size_t)mi.size);
			goto destroy;
		}
	}

	if (munmap(ptr, (size_t)mi.size) != 0) {
		warn("munmap(%s)", label);
		goto destroy;
	}

	printf("PASS buf_mmap(%s): handle=%u alloc=%" PRIu64 " off=0x%" PRIx64
	    "\n", label, cb.handle, cb.alloc_size, mi.offset);

	if (keep_alive) {
		*out_handle = cb.handle;
		return (0);
	}

	memset(&db, 0, sizeof(db));
	db.handle = cb.handle;
	if (ioctl(fd, HEVC_IOC_DESTROY_BUF, &db) != 0) {
		warn("HEVC_IOC_DESTROY_BUF(%s)", label);
		return (-1);
	}
	return (0);

destroy:
	memset(&db, 0, sizeof(db));
	db.handle = cb.handle;
	rc = ioctl(fd, HEVC_IOC_DESTROY_BUF, &db);
	if (rc != 0)
		warn("HEVC_IOC_DESTROY_BUF(%s cleanup)", label);
	return (-1);
}

static int
test_submit_wait_reset(int fd)
{
	struct hevc_destroy_buf db;
	struct hevc_submit sub;
	struct hevc_wait wt;
	uint32_t bs_handle, out_handle, param_handle;
	int bs_ok, out_ok, param_ok, rc;

	bs_handle = out_handle = param_handle = 0;
	bs_ok = out_ok = param_ok = 0;
	rc = -1;

	if (test_buf_mmap_rw(fd, HEVC_BUF_TYPE_BITSTREAM, "bitstream",
	    &bs_handle, 1) != 0)
		goto out;
	bs_ok = 1;

	if (test_buf_mmap_rw(fd, HEVC_BUF_TYPE_FRAME, "frame",
	    &out_handle, 1) != 0)
		goto out;
	out_ok = 1;

	if (test_buf_mmap_rw(fd, HEVC_BUF_TYPE_INTERNAL, "params",
	    &param_handle, 1) != 0)
		goto out;
	param_ok = 1;

	memset(&sub, 0, sizeof(sub));
	sub.bitstream_buf = bs_handle;
	sub.bitstream_off = 0;
	sub.bitstream_size = 256;
	sub.params_buf = param_handle;
	sub.params_size = 64;
	sub.output_buf = out_handle;
	sub.out_fmt = HEVC_FMT_SAND128_8;
	sub.timeout_ms = 50;

	if (ioctl(fd, HEVC_IOC_SUBMIT, &sub) == 0) {
		printf("PASS submit: job_seq=%" PRIu64 " error=%d\n",
		    sub.job_seq, sub.error);
	} else if (errno == EOPNOTSUPP) {
		printf("PASS submit: EOPNOTSUPP (expected while hardware "
		    "submit is unverified)\n");
	} else {
		warn("HEVC_IOC_SUBMIT");
		goto out;
	}

	memset(&wt, 0, sizeof(wt));
	wt.job_seq = (sub.job_seq != 0) ? sub.job_seq : 1;
	wt.timeout_ms = 50;
	if (ioctl(fd, HEVC_IOC_WAIT, &wt) == 0) {
		if (wt.status == HEVC_JOB_STATUS_TIMEOUT) {
			printf("PASS wait: timeout status=0x%x error=%d "
			    "elapsed=%" PRIu64 "ns\n", wt.status, wt.error,
			    wt.elapsed_ns);
		} else {
			printf("PASS wait: seq=%" PRIu64 " error=%d status=0x%x "
			    "elapsed=%" PRIu64 "ns\n", wt.job_seq, wt.error,
			    wt.status, wt.elapsed_ns);
		}
	} else if (errno == ETIMEDOUT || errno == EOPNOTSUPP) {
		printf("PASS wait: errno=%d (%s) on short timeout probe\n",
		    errno, strerror(errno));
	} else {
		warn("HEVC_IOC_WAIT");
		goto out;
	}

	if (ioctl(fd, HEVC_IOC_RESET) != 0) {
		warn("HEVC_IOC_RESET");
		goto out;
	}
	printf("PASS reset\n");
	rc = 0;

out:
	memset(&db, 0, sizeof(db));
	if (param_ok) {
		db.handle = param_handle;
		if (ioctl(fd, HEVC_IOC_DESTROY_BUF, &db) != 0)
			warn("HEVC_IOC_DESTROY_BUF(params)");
	}
	if (out_ok) {
		db.handle = out_handle;
		if (ioctl(fd, HEVC_IOC_DESTROY_BUF, &db) != 0)
			warn("HEVC_IOC_DESTROY_BUF(frame)");
	}
	if (bs_ok) {
		db.handle = bs_handle;
		if (ioctl(fd, HEVC_IOC_DESTROY_BUF, &db) != 0)
			warn("HEVC_IOC_DESTROY_BUF(bitstream)");
	}
	return (rc);
}

static int
test_reopen(const char *path)
{
	int fd, i;

	for (i = 0; i < OPEN_CLOSE_ITERS; i++) {
		fd = open(path, O_RDWR);
		if (fd < 0) {
			warn("open(%s) iter %d", path, i);
			return (-1);
		}
		if (test_get_caps(fd) != 0) {
			close(fd);
			return (-1);
		}
		close(fd);
	}
	printf("PASS reopen: %d open/close cycles\n", OPEN_CLOSE_ITERS);
	return (0);
}

static int
test_sigkill_cleanup(const char *path)
{
	int pfd[2], status, fd;
	pid_t pid;
	char ready;
	ssize_t n;

	if (pipe(pfd) != 0) {
		warn("pipe");
		return (-1);
	}

	pid = fork();
	if (pid < 0) {
		warn("fork");
		close(pfd[0]);
		close(pfd[1]);
		return (-1);
	}

	if (pid == 0) {
		struct hevc_create_buf cb;
		struct hevc_mmap_info mi;
		void *ptr;

		close(pfd[0]);
		fd = open(path, O_RDWR);
		if (fd < 0)
			_exit(2);

		memset(&cb, 0, sizeof(cb));
		cb.size = TEST_BUF_SIZE;
		cb.type = HEVC_BUF_TYPE_FRAME;
		if (ioctl(fd, HEVC_IOC_CREATE_BUF, &cb) != 0)
			_exit(3);

		memset(&mi, 0, sizeof(mi));
		mi.handle = cb.handle;
		if (ioctl(fd, HEVC_IOC_MMAP_INFO, &mi) != 0)
			_exit(4);

		ptr = mmap(NULL, (size_t)mi.size, PROT_READ | PROT_WRITE,
		    MAP_SHARED, fd, (off_t)mi.offset);
		if (ptr == MAP_FAILED)
			_exit(5);

		memset(ptr, 0xaa, 4096);
		ready = 'R';
		if (write(pfd[1], &ready, 1) != 1)
			_exit(6);
		for (;;)
			pause();
	}

	close(pfd[1]);
	n = read(pfd[0], &ready, 1);
	close(pfd[0]);
	if (n != 1 || ready != 'R') {
		kill(pid, SIGKILL);
		waitpid(pid, &status, 0);
		warnx("sigkill_cleanup: child failed to signal ready");
		return (-1);
	}

	if (kill(pid, SIGKILL) != 0) {
		warn("kill(%d, SIGKILL)", (int)pid);
		waitpid(pid, &status, 0);
		return (-1);
	}
	if (waitpid(pid, &status, 0) < 0) {
		warn("waitpid(%d)", (int)pid);
		return (-1);
	}

	fd = open(path, O_RDWR);
	if (fd < 0) {
		warn("open(%s) after SIGKILL", path);
		return (-1);
	}
	if (test_get_caps(fd) != 0) {
		close(fd);
		return (-1);
	}
	close(fd);

	printf("PASS sigkill_cleanup: child=%d term=%d device healthy\n",
	    (int)pid, WIFSIGNALED(status) ? WTERMSIG(status) : -1);
	return (0);
}

static void
usage(void)
{
	fprintf(stderr, "usage: hevctest [-d device]\n");
	exit(1);
}

int
main(int argc, char *argv[])
{
	const char *path;
	int ch, fd, failed;

	path = DEFAULT_DEV_PATH;
	while ((ch = getopt(argc, argv, "d:")) != -1) {
		switch (ch) {
		case 'd':
			path = optarg;
			break;
		default:
			usage();
		}
	}

	argc -= optind;
	if (argc != 0)
		usage();

	failed = 0;
	fd = open(path, O_RDWR);
	if (fd < 0)
		err(1, "open %s", path);

	if (test_get_caps(fd) != 0)
		failed++;
	if (test_submit_wait_reset(fd) != 0)
		failed++;
	close(fd);

	if (test_reopen(path) != 0)
		failed++;
	if (test_sigkill_cleanup(path) != 0)
		failed++;

	if (failed != 0) {
		fprintf(stderr, "FAILED: %d check(s) failed\n", failed);
		return (1);
	}
	printf("ALL HEVC SMOKE TESTS PASSED\n");
	return (0);
}
