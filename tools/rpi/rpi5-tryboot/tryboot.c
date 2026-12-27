/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Reads and sets the flag "tryboot" of the Raspberry Pi firmware: the next
 * start, and only that one, reads tryboot.txt instead of config.txt.
 *
 * usage: tryboot get | set | clear
 */
#include <sys/types.h>
#include <sys/ioccom.h>
#include <sys/ioctl.h>

#include <err.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* As in sys/arm/broadcom/bcm2835/bcm2835_vcio.c */
#define	IOCTL_MBOX_PROPERTY	_IOWR(100, 0, char *)

#define	TAG_GET_REBOOT_FLAGS	0x00030064
#define	TAG_SET_REBOOT_FLAGS	0x00038064
#define	REBOOT_FLAG_TRYBOOT	0x1
#define	RESP_SUCCESS		0x80000000

struct msg {
	uint32_t	size;
	uint32_t	code;
	uint32_t	tag;
	uint32_t	val_size;
	uint32_t	val_len;
	uint32_t	flags;
	uint32_t	end;
	uint32_t	pad;		/* the firmware wants 16 bytes */
};
_Static_assert(sizeof(struct msg) == 32, "size of the message");

#ifdef FAKE
/* A firmware for "make check", which needs no board. */
static uint32_t fake_flags;
static int fake_error;

static int
transfer(int fd, struct msg *m)
{
	(void)fd;
	if (m->size != sizeof(*m) || m->code != 0 || m->val_size != 4 ||
	    m->val_len != 4 || m->end != 0)
		errx(1, "bad message");
	if (fake_error)
		return (-1);
	if (m->tag == TAG_SET_REBOOT_FLAGS)
		fake_flags = m->flags;
	else if (m->tag != TAG_GET_REBOOT_FLAGS)
		errx(1, "bad tag");
	m->flags = fake_flags;
	m->code = RESP_SUCCESS;
	return (0);
}
#else
static int
transfer(int fd, struct msg *m)
{
	char *p = (char *)m;

	return (ioctl(fd, IOCTL_MBOX_PROPERTY, &p));
}
#endif

static int
property(int fd, uint32_t tag, uint32_t *flags)
{
	struct msg m;

	memset(&m, 0, sizeof(m));
	m.size = sizeof(m);
	m.tag = tag;
	m.val_size = m.val_len = sizeof(m.flags);
	m.flags = *flags;
	if (transfer(fd, &m) != 0)
		return (-1);
	if (m.code != RESP_SUCCESS)
		return (-1);
	*flags = m.flags;
	return (0);
}

/* Changes this flag only, and reads it back. */
static int
change(int fd, int on)
{
	uint32_t flags, want;

	flags = 0;
	if (property(fd, TAG_GET_REBOOT_FLAGS, &flags) != 0) {
		warn("the firmware does not report its reboot flags");
		return (1);
	}
	want = on ? flags | REBOOT_FLAG_TRYBOOT : flags & ~REBOOT_FLAG_TRYBOOT;
	flags = want;
	if (property(fd, TAG_SET_REBOOT_FLAGS, &flags) != 0) {
		warn("the firmware does not set its reboot flags");
		return (1);
	}
	flags = 0;
	if (property(fd, TAG_GET_REBOOT_FLAGS, &flags) != 0 || flags != want) {
		warnx("the flags are 0x%" PRIx32 " and not 0x%" PRIx32, flags,
		    want);
		return (1);
	}
	return (0);
}

#ifdef FAKE
int
main(void)
{
	uint32_t f;

	fake_flags = 0x4;
	if (change(-1, 1) != 0 || fake_flags != 0x5)
		errx(1, "set");
	if (change(-1, 0) != 0 || fake_flags != 0x4)
		errx(1, "clear");
	f = 0;
	if (property(-1, TAG_GET_REBOOT_FLAGS, &f) != 0 || f != 0x4)
		errx(1, "get");
	fake_error = 1;
	if (change(-1, 1) != 1 || fake_flags != 0x4)
		errx(1, "error");
	printf("ok\n");
	return (0);
}
#else
int
main(int argc, char **argv)
{
	uint32_t flags;
	int error, fd;

	if (argc != 2 || (strcmp(argv[1], "get") != 0 &&
	    strcmp(argv[1], "set") != 0 && strcmp(argv[1], "clear") != 0)) {
		fprintf(stderr, "usage: tryboot get | set | clear\n");
		return (2);
	}
	if ((fd = open("/dev/vcio", O_RDWR)) < 0)
		err(1, "/dev/vcio");
	error = 0;
	if (strcmp(argv[1], "get") != 0)
		error = change(fd, strcmp(argv[1], "set") == 0);
	flags = 0;
	if (property(fd, TAG_GET_REBOOT_FLAGS, &flags) != 0)
		err(1, "the firmware does not report its reboot flags");
	printf("reboot flags 0x%" PRIx32 ": the next start is %s\n", flags,
	    (flags & REBOOT_FLAG_TRYBOOT) != 0 ? "a tryboot" : "normal");
	close(fd);
	return (error);
}
#endif
