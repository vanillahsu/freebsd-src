/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The freebsd-rpi-bt authors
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHORS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHORS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/* Board questions: serial number, address, UART baud clock, see btboard.h. */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>

#include <dev/ofw/openfirmio.h>

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "btboard.h"

int
btBoardSerial(char *out, size_t outLen)
{
	size_t len = outLen - 1;

	if (sysctlbyname("hw.fdt.serial-number", out, &len, NULL, 0) != 0)
		return (-1);
	out[len] = '\0';
	/* No digit but 0 is no serial. */
	return (out[strspn(out, "0")] != '\0' ? 0 : -1);
}

/* Read property prop of the node at path; its length, or -1. */
static int
ofwProp(int fd, const char *path, const char *prop, void *buf, int len)
{
	struct ofiocdesc d;

	memset(&d, 0, sizeof(d));
	d.of_name = path;
	d.of_namelen = (int)strlen(path);
	if (ioctl(fd, OFIOCFINDDEVICE, &d) < 0)
		return (-1);
	d.of_name = prop;
	d.of_namelen = (int)strlen(prop);
	d.of_buf = buf;
	d.of_buflen = len;
	if (ioctl(fd, OFIOCGET, &d) < 0)
		return (-1);
	return (d.of_buflen);
}

int
btBoardAddress(struct btAddr *a)
{
	struct btAddr got;
	int fd, len;

	fd = open("/dev/openfirm", O_RDONLY);
	if (fd < 0)
		return (-1);
	/* The order of the property is the order of struct btAddr. */
	len = ofwProp(fd, BT_OFW_NODE, "local-bd-address", got.b,
	    sizeof(got.b));
	close(fd);
	if (len != (int)sizeof(got.b) || btAddrIsDefault(&got))
		return (-1);
	*a = got;
	return (0);
}

int
btTtyUnit(const char *path)
{
	const char *base = strrchr(path, '/');
	const char *p;
	long unit = 0;

	base = base != NULL ? base + 1 : path;
	if (strncmp(base, "cuau", 4) != 0 && strncmp(base, "ttyu", 4) != 0)
		return (-1);
	p = base + 4;
	if (!isdigit((unsigned char)*p))
		return (-1);
	for (; isdigit((unsigned char)*p); p++) {
		unit = unit * 10 + (*p - '0');
		if (unit > 999)
			return (-1);
	}
	return (*p == '\0' ? (int)unit : -1);
}

int
btUartRclk(const char *path, unsigned long *rclk)
{
	char name[40];
	unsigned int value;
	size_t len = sizeof(value);
	int unit = btTtyUnit(path);

	if (unit < 0)
		return (-1);
	snprintf(name, sizeof(name), "dev.uart.%d.rclk", unit);
	if (sysctlbyname(name, &value, &len, NULL, 0) != 0 ||
	    len != sizeof(value))
		return (-1);
	*rclk = value;
	return (0);
}

int
btSpeedNeedsClock(uint32_t speed, unsigned long rclk)
{

	return (speed > BT_START_SPEED && rclk == 0);
}
