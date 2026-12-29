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
 * Access to a camera with raw output through video(4), for rp1cam and rp1view.
 * Errors end the program.
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/videoio.h>

#include <err.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "convert.h"
#include "camera.h"

#define	TIMEOUT_SEC	5
#define	MAX_ERRORS	10

struct buffer {
	void	*data;
	size_t	len;
};

static struct buffer bufs[CAM_NBUFS];
static unsigned int nbufs;

int
cam_ioctl(int fd, unsigned long cmd, void *arg)
{
	int error;

	do {
		error = ioctl(fd, cmd, arg);
	} while (error == -1 && errno == EINTR);
	return (error);
}

void
cam_set_control(int fd, uint32_t id, const char *name, int val)
{
	struct v4l2_control ctrl;

	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.id = id;
	ctrl.value = val;
	if (cam_ioctl(fd, VIDIOC_S_CTRL, &ctrl) != 0)
		err(1, "cannot set %s to %d", name, val);
}

/* Returns whether the control exists. */
bool
cam_get_control(int fd, uint32_t id, int *min, int *max, int *val)
{
	struct v4l2_control ctrl;
	struct v4l2_queryctrl desc;

	memset(&desc, 0, sizeof(desc));
	desc.id = id;
	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.id = id;
	if (cam_ioctl(fd, VIDIOC_QUERYCTRL, &desc) != 0 ||
	    cam_ioctl(fd, VIDIOC_G_CTRL, &ctrl) != 0)
		return (false);
	*min = desc.minimum;
	*max = desc.maximum;
	*val = ctrl.value;
	return (true);
}

/* A flip changes the order of the colours, each has its own format. */
static const struct {
	unsigned int	bits;
	uint32_t	pixelformat;
	unsigned int	red_x;
	unsigned int	red_y;
} orders[] = {
	{ 8,	V4L2_PIX_FMT_SRGGB8,	0, 0 },
	{ 8,	V4L2_PIX_FMT_SGRBG8,	1, 0 },
	{ 8,	V4L2_PIX_FMT_SGBRG8,	0, 1 },
	{ 8,	V4L2_PIX_FMT_SBGGR8,	1, 1 },
	{ 10,	V4L2_PIX_FMT_SRGGB10P,	0, 0 },
	{ 10,	V4L2_PIX_FMT_SGRBG10P,	1, 0 },
	{ 10,	V4L2_PIX_FMT_SGBRG10P,	0, 1 },
	{ 10,	V4L2_PIX_FMT_SBGGR10P,	1, 1 },
};

/* Returns whether the camera has it. */
static bool
try_format(int fd, unsigned int width, unsigned int height, unsigned int bits,
    struct bayer_image *img, size_t *size)
{
	struct v4l2_format fmt;
	unsigned int i;

	/* The driver takes another format if it does not have this one. */
	for (i = 0; i < nitems(orders); i++) {
		if (orders[i].bits != bits)
			continue;
		memset(&fmt, 0, sizeof(fmt));
		fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		fmt.fmt.pix.width = width;
		fmt.fmt.pix.height = height;
		fmt.fmt.pix.pixelformat = orders[i].pixelformat;
		fmt.fmt.pix.field = V4L2_FIELD_NONE;
		if (cam_ioctl(fd, VIDIOC_S_FMT, &fmt) != 0)
			err(1, "cannot set the format");
		if (fmt.fmt.pix.pixelformat == orders[i].pixelformat &&
		    fmt.fmt.pix.width == width && fmt.fmt.pix.height == height)
			break;
	}
	if (i == nitems(orders))
		return (false);

	img->red_x = orders[i].red_x;
	img->red_y = orders[i].red_y;
	img->width = width;
	img->height = height;
	img->bits = bits;
	img->stride = fmt.fmt.pix.bytesperline;
	*size = (size_t)img->stride * height;
	if (bayer_check(img) != 0 || fmt.fmt.pix.sizeimage < *size)
		errx(1, "the driver gave a strange format");
	return (true);
}

/* Without a choice of the user take 8 bits if the sensor has them, or 10. */
void
cam_set_format(int fd, unsigned int width, unsigned int height,
    unsigned int bits, struct bayer_image *img, size_t *size)
{
	if (bits != 0) {
		if (!try_format(fd, width, height, bits, img, size))
			errx(1, "%ux%u with %u bits is not supported, see rp1cam -l",
			    width, height, bits);
	} else if (!try_format(fd, width, height, 8, img, size) &&
	    !try_format(fd, width, height, 10, img, size))
		errx(1, "%ux%u is not supported, see rp1cam -l", width, height);
}

void
cam_set_flip(int fd, const char *arg)
{
	int h, v;

	h = strcmp(arg, "h") == 0 || strcmp(arg, "hv") == 0;
	v = strcmp(arg, "v") == 0 || strcmp(arg, "hv") == 0;
	if (!h && !v && strcmp(arg, "none") != 0)
		errx(1, "%s: not one of none, h, v or hv", arg);
	cam_set_control(fd, V4L2_CID_HFLIP, "the horizontal flip", h);
	cam_set_control(fd, V4L2_CID_VFLIP, "the vertical flip", v);
}

void
cam_queue(int fd, unsigned int idx)
{
	struct v4l2_buffer buf;

	memset(&buf, 0, sizeof(buf));
	buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	buf.memory = V4L2_MEMORY_MMAP;
	buf.index = idx;
	if (cam_ioctl(fd, VIDIOC_QBUF, &buf) != 0)
		err(1, "cannot queue a buffer");
}

void
cam_start(int fd)
{
	struct v4l2_requestbuffers req;
	struct v4l2_buffer buf;
	unsigned int i;
	int type;

	memset(&req, 0, sizeof(req));
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	req.memory = V4L2_MEMORY_MMAP;
	req.count = CAM_NBUFS;
	if (cam_ioctl(fd, VIDIOC_REQBUFS, &req) != 0)
		err(1, "cannot get buffers");
	if (req.count == 0)
		errx(1, "no buffers");
	nbufs = MIN(req.count, CAM_NBUFS);
	for (i = 0; i < nbufs; i++) {
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		if (cam_ioctl(fd, VIDIOC_QUERYBUF, &buf) != 0)
			err(1, "cannot query a buffer");
		bufs[i].len = buf.length;
		bufs[i].data = mmap(NULL, buf.length, PROT_READ, MAP_SHARED,
		    fd, buf.m.offset);
		if (bufs[i].data == MAP_FAILED)
			err(1, "cannot map a buffer");
		cam_queue(fd, i);
	}
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (cam_ioctl(fd, VIDIOC_STREAMON, &type) != 0)
		err(1, "cannot start the camera");
}

/* Wait for a frame and return the index of its buffer. */
unsigned int
cam_get_frame(int fd, size_t size)
{
	struct v4l2_buffer buf;
	struct pollfd pfd;
	int errors, n;

	for (errors = 0; errors < MAX_ERRORS;) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		n = poll(&pfd, 1, TIMEOUT_SEC * 1000);
		if (n == -1 && errno == EINTR)
			continue;
		if (n == -1)
			err(1, "poll");
		if (n == 0)
			errx(1, "no frame within %d seconds, see dmesg(8)",
			    TIMEOUT_SEC);
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buf.memory = V4L2_MEMORY_MMAP;
		if (cam_ioctl(fd, VIDIOC_DQBUF, &buf) != 0)
			err(1, "cannot get a frame");
		if (buf.index >= nbufs)
			errx(1, "unknown buffer %u", buf.index);
		if ((buf.flags & V4L2_BUF_FLAG_ERROR) == 0 &&
		    buf.bytesused >= size && bufs[buf.index].len >= size)
			return (buf.index);
		errors++;
		cam_queue(fd, buf.index);
	}
	errx(1, "only broken frames");
}

void
cam_skip(int fd, size_t size, int count)
{
	while (count-- > 0)
		cam_queue(fd, cam_get_frame(fd, size));
}

/* Throw away the frames that are already there. */
void
cam_drop_old(int fd, size_t size)
{
	struct pollfd pfd;
	unsigned int i;

	for (i = 0; i < nbufs; i++) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 0) != 1)
			break;
		cam_skip(fd, size, 1);
	}
}

const uint8_t *
cam_data(unsigned int idx)
{
	return (bufs[idx].data);
}
