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
 * Test of the device node of v3d(4), and an example of its use.  Needs
 * hw.v3d.enable=1 and hw.v3d.userdev=1.  usage: v3dtest [rounds]
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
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

#include <arm64/broadcom/bcm2712/v3d_ioctl.h>
#include <arm64/broadcom/bcm2712/v3d_qpu.h>

#define	DEVICE		"/dev/v3d0"
#define	WG_SIZE		16
#define	BIG_WGS		65535	/* Takes about 14 ms */

struct buf {
	uint32_t	va;
	size_t		size;
	volatile uint32_t *p;
};

/* What a job needs */
struct ctx {
	int		fd;
	struct buf	code, uniforms, in, out;
};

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
dev_open(void)
{
	int fd;

	fd = open(DEVICE, O_RDWR | O_CLOEXEC);
	if (fd == -1)
		err(1, "%s", DEVICE);
	return (fd);
}

static int
buf_alloc(int fd, struct buf *b, size_t size, uint32_t flags)
{
	struct v3d_alloc a = { .size = size, .flags = flags };

	if (ioctl(fd, V3DIOC_ALLOC, &a) == -1)
		return (errno);
	b->va = a.addr;
	b->size = a.size;
	b->p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    b->va);
	return (b->p == MAP_FAILED ? errno : 0);
}

static int
buf_free(int fd, struct buf *b, bool unmap)
{
	struct v3d_free f = { .addr = b->va };

	if (unmap)
		munmap(__DEVOLATILE(void *, b->p), b->size);
	return (ioctl(fd, V3DIOC_FREE, &f) == -1 ? errno : 0);
}

static void
ctx_open(struct ctx *c, u_int wgs, uint32_t out_flags)
{
	size_t size;
	int error;

	size = wgs * WG_SIZE * sizeof(uint32_t);
	c->fd = dev_open();
	error = buf_alloc(c->fd, &c->code, PAGE_SIZE, V3D_ALLOC_READONLY);
	if (error == 0)
		error = buf_alloc(c->fd, &c->uniforms, PAGE_SIZE,
		    V3D_ALLOC_READONLY);
	if (error == 0)
		error = buf_alloc(c->fd, &c->in, size, V3D_ALLOC_READONLY);
	if (error == 0)
		error = buf_alloc(c->fd, &c->out, size, out_flags);
	if (error != 0)
		errc(1, error, "cannot allocate the buffers");
}

static void
ctx_close(struct ctx *c)
{
	munmap(__DEVOLATILE(void *, c->code.p), c->code.size);
	munmap(__DEVOLATILE(void *, c->uniforms.p), c->uniforms.size);
	munmap(__DEVOLATILE(void *, c->in.p), c->in.size);
	munmap(__DEVOLATILE(void *, c->out.p), c->out.size);
	close(c->fd);
}

/* Runs one of the programs.  Returns the result of the job, or -1. */
static int
job(struct ctx *c, bool copy, uint32_t in, uint32_t out, uint32_t key,
    u_int wgs, u_int timeout, struct v3d_submit *s)
{
	volatile uint32_t *u;

	if (copy)
		memcpy(__DEVOLATILE(void *, c->code.p), v3d_prog_copy,
		    sizeof(v3d_prog_copy));
	else
		memcpy(__DEVOLATILE(void *, c->code.p), v3d_prog_fill,
		    sizeof(v3d_prog_fill));
	u = c->uniforms.p;
	if (copy)
		*u++ = in;
	*u++ = out;
	*u++ = key;

	memset(s, 0, sizeof(*s));
	s->cfg[0] = wgs << 16;		/* Workgroups in x, y and z */
	s->cfg[1] = 1 << 16;
	s->cfg[2] = 1 << 16;
	s->cfg[3] = 1 << 8 | WG_SIZE;	/* One workgroup per supergroup */
	s->cfg[4] = wgs;		/* Batches, for 7.1.6 and later */
	s->cfg[5] = c->code.va | 1 << 2;
	s->cfg[6] = c->uniforms.va;
	s->timeout_ms = timeout;
	return (ioctl(c->fd, V3DIOC_SUBMIT, s) == -1 ? -1 : s->error);
}

static uint32_t
want(struct ctx *c, bool copy, uint32_t key, u_int i)
{
	return ((copy ? c->in.p[i] + i : i * 257) ^ key);
}

/* Runs a job and compares each value.  Returns the number of wrong ones. */
static int
verify(struct ctx *c, bool copy, u_int wgs, struct v3d_submit *s)
{
	uint32_t key;
	u_int bad, i, n;
	int error;

	key = arc4random();
	n = c->out.size / sizeof(uint32_t);
	for (i = 0; i < n; i++) {
		if (copy)
			c->in.p[i] = arc4random();
		c->out.p[i] = ~want(c, copy, key, i);
	}
	error = job(c, copy, c->in.va, c->out.va, key, wgs, 0, s);
	if (error != 0) {
		printf("job: result %d, errno %d, status %#x, address %#jx\n",
		    error, errno, s->fault_status, (uintmax_t)s->fault_addr);
		return (-1);
	}
	bad = 0;
	for (i = 0; i < n; i++)
		bad += c->out.p[i] != (i < wgs * WG_SIZE ?
		    want(c, copy, key, i) : ~want(c, copy, key, i));
	return (bad);
}

static void
test_jobs(void)
{
	struct ctx c;
	struct v3d_submit s;
	int bad;

	ctx_open(&c, 1024, 0);
	bad = verify(&c, false, 1, &s);
	check(bad == 0, "one workgroup: %d wrong, %ju us", bad,
	    (uintmax_t)s.time_ns / 1000);
	bad = verify(&c, false, 1024, &s);
	check(bad == 0, "1024 workgroups: %d wrong, %ju us", bad,
	    (uintmax_t)s.time_ns / 1000);
	bad = verify(&c, true, 1024, &s);
	check(bad == 0, "reading memory: %d wrong, %ju us", bad,
	    (uintmax_t)s.time_ns / 1000);
	ctx_close(&c);
}

/* A job must not reach anything but the buffers of its own file. */
static void
test_isolation(void)
{
	struct ctx a, b, ro;
	struct buf extra;
	struct v3d_submit s;
	u_int bad, i;
	int error;

	ctx_open(&a, 1024, 0);
	ctx_open(&b, 16, 0);
	ctx_open(&ro, 16, V3D_ALLOC_READONLY);

	/* An address that only the other file uses */
	error = buf_alloc(a.fd, &extra, PAGE_SIZE, 0);
	if (error != 0)
		errc(1, error, "buffer");
	for (i = 0; i < PAGE_SIZE / 4; i++)
		extra.p[i] = 0x5a5a5a5a;
	check(verify(&a, false, 1024, &s) == 0, "first file");
	error = job(&b, false, 0, extra.va, 0, 1, 0, &s);
	check(error == EFAULT && trunc_page(s.fault_addr) == extra.va,
	    "write to a buffer of another file: result %d, address %#jx", error,
	    (uintmax_t)s.fault_addr);
	for (bad = i = 0; i < PAGE_SIZE / 4; i++)
		bad += extra.p[i] != 0x5a5a5a5a;
	check(bad == 0, "the buffer is unchanged: %u wrong", bad);
	check(verify(&b, true, 16, &s) == 0, "job after the fault");
	error = job(&b, true, extra.va, b.out.va, 0, 1, 0, &s);
	check(error == EFAULT, "read from a buffer of another file: result %d",
	    error);
	/* The interrupts of the fault and of the end come in any order. */
	for (bad = i = 0; i < 50; i++) {
		error = job(&b, true, extra.va, b.out.va, 0, 1, 0, &s);
		bad += error != EFAULT;
	}
	check(bad == 0, "50 of them: %u without an error", bad);
	check(verify(&a, true, 1024, &s) == 0, "first file again");

	/* The addresses of the test in the kernel */
	error = job(&b, false, 0, 0x04000000, 0, 1, 0, &s);
	check(error == EFAULT, "write to the kernel's test: result %d", error);

	for (i = 0; i < 256; i++)
		ro.out.p[i] = i;
	error = job(&ro, false, 0, ro.out.va, 1, 1, 0, &s);
	for (bad = i = 0; i < 256; i++)
		bad += ro.out.p[i] != i;
	check(error == EFAULT && bad == 0,
	    "write to a read-only buffer: result %d, %u wrong", error, bad);

	/* After it has been freed, only the CPU can still use the memory. */
	error = job(&a, false, 0, extra.va, 0, 1, 0, &s);
	check(error == 0, "write to the buffer by its owner: result %d", error);
	error = buf_free(a.fd, &extra, false);
	check(error == 0, "free: %d", error);
	extra.p[0] = 0x12345678;
	error = job(&a, false, 0, extra.va, 0, 1, 0, &s);
	check(error == EFAULT && extra.p[0] == 0x12345678 &&
	    extra.p[1] == 257, "write to a freed buffer: result %d", error);
	munmap(__DEVOLATILE(void *, extra.p), extra.size);

	ctx_close(&ro);
	ctx_close(&b);
	close(a.fd);
	a.out.p[0] = 7;
	check(a.out.p[0] == 7, "memory after the close");
}

static void
test_timeout(void)
{
	struct ctx c;
	struct v3d_submit s;
	int error;

	ctx_open(&c, BIG_WGS, 0);
	error = verify(&c, false, BIG_WGS, &s);
	check(error == 0, "65535 workgroups: %d wrong, %ju us", error,
	    (uintmax_t)s.time_ns / 1000);
	error = job(&c, false, 0, c.out.va, 0, BIG_WGS, 1, &s);
	check(error == ETIMEDOUT, "time limit of 1 ms: result %d, %ju us",
	    error, (uintmax_t)s.time_ns / 1000);
	error = verify(&c, true, 1024, &s);
	check(error == 0, "job after the time limit: %d wrong", error);
	ctx_close(&c);
}

static void
test_arguments(void)
{
	struct ctx c;
	struct buf b;
	struct v3d_info info;
	struct v3d_submit s;
	struct v3d_free f;
	void *p;
	uint32_t va;
	int error, fd, i;

	ctx_open(&c, 1, 0);
	check(ioctl(c.fd, V3DIOC_INFO, &info) == 0 && info.version == 71,
	    "version 7.1.%u, %ju of %ju MB used", info.revision,
	    (uintmax_t)info.mem_used >> 20, (uintmax_t)info.mem_limit >> 20);
	fd = open(DEVICE, O_RDONLY);
	check(fd == -1 && errno == EACCES, "open for reading only");
	check(buf_alloc(c.fd, &b, 0, 0) == EINVAL, "buffer of size 0");
	check(buf_alloc(c.fd, &b, 1, 2) == EINVAL, "unknown flag");
	check(buf_alloc(c.fd, &b, info.mem_limit + 1, 0) == ENOMEM,
	    "buffer above the limit");
	check(buf_alloc(c.fd, &b, SIZE_MAX, 0) == ENOMEM, "size of -1");
	f.addr = c.out.va + PAGE_SIZE;
	f.reserved = 0;
	check(ioctl(c.fd, V3DIOC_FREE, &f) == -1 && errno == EINVAL,
	    "free of an unknown address");
	job(&c, false, 0, c.out.va, 0, 0, 0, &s);
	check(job(&c, false, 0, c.out.va, 0, 0, 0, &s) == -1 &&
	    errno == EINVAL, "no workgroups");
	check(job(&c, false, 0, c.out.va, 0, 1, info.max_timeout_ms + 1, &s) ==
	    -1 && errno == EINVAL, "time limit above the maximum");
	p = mmap(NULL, 2 * PAGE_SIZE, PROT_READ, MAP_SHARED, c.fd, c.out.va);
	check(p == MAP_FAILED && errno == EINVAL, "mapping beyond the end");
	p = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_EXEC, MAP_SHARED, c.fd,
	    c.out.va);
	check(p == MAP_FAILED && errno == EACCES, "executable mapping");

	/* New buffers are empty, and addresses are used again. */
	for (va = i = error = 0; i < 200 && error == 0; i++) {
		error = buf_alloc(c.fd, &b, 300000, 0);
		if (error != 0)
			break;
		if ((va != 0 && b.va != va) || b.p[0] != 0 ||
		    b.p[b.size / 4 - 1] != 0)
			error = -1;
		va = b.va;
		memset(__DEVOLATILE(void *, b.p), 0xff, b.size);
		if (error == 0)
			error = buf_free(c.fd, &b, true);
	}
	check(error == 0, "200 buffers one after the other: %d", error);
	/* All of the memory, without a mapping */
	for (i = 0; i < 5000; i++) {
		struct v3d_alloc a = { .size = 1 << 20 };

		if (ioctl(c.fd, V3DIOC_ALLOC, &a) == -1)
			break;
	}
	check(errno == ENOMEM && (uint64_t)i == (info.mem_limit >> 20) - 1,
	    "limit reached after %d MB: %s", i, strerror(errno));
	check(verify(&c, true, 1, &s) == 0, "job with many buffers");
	ctx_close(&c);
}

/* Several processes at once, one of them with jobs that fail */
static void
test_processes(int rounds)
{
	struct ctx c;
	struct v3d_submit s;
	pid_t pid[4];
	int bad, i, j, status;

	for (i = 0; i < 4; i++) {
		pid[i] = fork();
		if (pid[i] == -1)
			err(1, "fork");
		if (pid[i] != 0)
			continue;
		ctx_open(&c, 64 << i, 0);
		for (bad = j = 0; j < rounds; j++) {
			bad += verify(&c, j & 1, 64 << i, &s) != 0;
			if (i == 0 && j % 8 == 0)
				bad += job(&c, false, 0, 0x1000, 0, 1, 0,
				    &s) != EFAULT;
		}
		_exit(bad != 0);
	}
	for (bad = i = 0; i < 4; i++) {
		waitpid(pid[i], &status, 0);
		bad += status != 0;
	}
	check(bad == 0, "4 processes, %d rounds: %d failed", rounds, bad);
}

int
main(int argc, char **argv)
{
	struct v3d_info info;
	int fd, rounds;

	rounds = argc > 1 ? atoi(argv[1]) : 50;
	test_jobs();
	test_isolation();
	test_timeout();
	test_arguments();
	test_processes(rounds);
	fd = dev_open();
	check(ioctl(fd, V3DIOC_INFO, &info) == 0 && info.mem_used == 0,
	    "all memory is free again: %ju bytes used",
	    (uintmax_t)info.mem_used);
	printf("failures: %d\n", failures);
	return (failures != 0);
}
