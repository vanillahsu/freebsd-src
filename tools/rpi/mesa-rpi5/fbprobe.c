/*
 * Asks the firmware of the Raspberry Pi about its framebuffer, with
 * /dev/vcio.  It only reads: no request here changes anything.
 */
#include <sys/types.h>
#include <sys/ioctl.h>

#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define	VCIO_PROPERTY	_IOWR(100, 0, char *)

int
main(void)
{
	static const struct {
		uint32_t	tag;
		const char	*name;
	} tags[] = {
		{ 0x00040003, "physical size" },
		{ 0x00040004, "virtual size" },
		{ 0x00040005, "depth" },
		{ 0x00040006, "pixel order (0 = BGR, 1 = RGB)" },
		{ 0x00040008, "pitch" },
		{ 0x00040009, "virtual offset" },
		{ 0x0004000a, "overscan (top, bottom, left, right)" },
		{ 0x00040013, "number of displays" },
	};
	/* Size, code, tag, its size, its code, four values, the end */
	uint32_t msg[12], len;
	void *p;
	int fd;
	size_t i;

	fd = open("/dev/vcio", O_RDWR);
	if (fd == -1)
		err(1, "/dev/vcio");
	for (i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
		memset(msg, 0, sizeof(msg));
		msg[0] = sizeof(msg);
		msg[2] = tags[i].tag;
		msg[3] = 16;
		p = msg;
		if (ioctl(fd, VCIO_PROPERTY, &p) == -1) {
			warn("%s", tags[i].name);
			continue;
		}
		/* The kernel checks and clears the bit of an answer. */
		len = msg[4] & 0x7fffffff;
		printf("%-36s %u %u %u %u (%u bytes)\n", tags[i].name,
		    msg[5], msg[6], msg[7], msg[8], len);
	}
	return (0);
}
