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
 * Capture frames of a camera with raw output, like the one of rp1_csi(4), and
 * convert them to something that can be looked at.  The image has half the
 * width and height of the frame.
 */

#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/videoio.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "convert.h"

#define	NBUFS		4
#define	TIMEOUT_SEC	5
#define	MAX_ERRORS	10

/* Number of tries to find the exposure, and frames until one has effect. */
#define	MAX_ADJUST	12
#define	ADJUST_DELAY	(NBUFS + 2)

/* Frames until one was exposed completely after the lens has moved. */
#define	FOCUS_DELAY	3

#define	DEF_BLACK	64
#define	DEF_GAMMA	2.2
#define	DEF_TARGET	0.18

struct buffer {
	void	*data;
	size_t	len;
};

static const char *device = "/dev/video0";
static struct buffer bufs[NBUFS];
static unsigned int nbufs;
static bool quiet;

static void
usage(void)
{
	fprintf(stderr, "usage: rp1cam [-alqr] [-B black] [-b bits] [-d device] "
	    "[-e lines] [-F flip]\n"
	    "              [-f focus] [-G gamma] [-g gain] [-n frames] [-o file]\n"
	    "              [-s widthxheight] [-t pattern] [-w red,blue]\n");
	exit(1);
}

static int
xioctl(int fd, unsigned long cmd, void *arg)
{
	int error;

	do {
		error = ioctl(fd, cmd, arg);
	} while (error == -1 && errno == EINTR);
	return (error);
}

static int
get_number(const char *arg, int min, int max)
{
	char *end;
	long val;

	errno = 0;
	val = strtol(arg, &end, 0);
	if (errno != 0 || *arg == '\0' || *end != '\0' || val < min ||
	    val > max)
		errx(1, "%s: not a number from %d to %d", arg, min, max);
	return (val);
}

static double
get_positive(const char *arg, char **endp)
{
	char *end;
	double val;

	val = strtod(arg, &end);
	if (end == arg || !(val > 0 && val < 1000) ||
	    (endp == NULL && *end != '\0'))
		errx(1, "%s: not a positive number", arg);
	if (endp != NULL)
		*endp = end;
	return (val);
}

static void
set_control(int fd, uint32_t id, const char *name, int val)
{
	struct v4l2_control ctrl;

	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.id = id;
	ctrl.value = val;
	if (xioctl(fd, VIDIOC_S_CTRL, &ctrl) != 0)
		err(1, "cannot set %s to %d", name, val);
}

/* Returns whether the control exists. */
static bool
get_control(int fd, uint32_t id, int *min, int *max, int *val)
{
	struct v4l2_control ctrl;
	struct v4l2_queryctrl desc;

	memset(&desc, 0, sizeof(desc));
	desc.id = id;
	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.id = id;
	if (xioctl(fd, VIDIOC_QUERYCTRL, &desc) != 0 ||
	    xioctl(fd, VIDIOC_G_CTRL, &ctrl) != 0)
		return (false);
	*min = desc.minimum;
	*max = desc.maximum;
	*val = ctrl.value;
	return (true);
}

static void
list_modes(int fd)
{
	struct v4l2_frmsizeenum size;
	struct v4l2_fmtdesc fmt;
	struct v4l2_queryctrl desc;

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	for (; xioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0; fmt.index++) {
		memset(&size, 0, sizeof(size));
		size.pixel_format = fmt.pixelformat;
		for (; xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &size) == 0 &&
		    size.type == V4L2_FRMSIZE_TYPE_DISCRETE; size.index++)
			printf("%.4s %ux%u\n", (const char *)&fmt.pixelformat,
			    size.discrete.width, size.discrete.height);
	}
	memset(&desc, 0, sizeof(desc));
	desc.id = V4L2_CTRL_FLAG_NEXT_CTRL;
	while (xioctl(fd, VIDIOC_QUERYCTRL, &desc) == 0) {
		printf("%s: %d to %d, default %d\n", (const char *)desc.name,
		    desc.minimum, desc.maximum, desc.default_value);
		desc.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
	}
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
		if (xioctl(fd, VIDIOC_S_FMT, &fmt) != 0)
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
static void
set_format(int fd, unsigned int width, unsigned int height, unsigned int bits,
    struct bayer_image *img, size_t *size)
{
	if (bits != 0) {
		if (!try_format(fd, width, height, bits, img, size))
			errx(1, "%ux%u with %u bits is not supported, see -l",
			    width, height, bits);
	} else if (!try_format(fd, width, height, 8, img, size) &&
	    !try_format(fd, width, height, 10, img, size))
		errx(1, "%ux%u is not supported, see -l", width, height);
}

static void
set_flip(int fd, const char *arg)
{
	int h, v;

	h = strcmp(arg, "h") == 0 || strcmp(arg, "hv") == 0;
	v = strcmp(arg, "v") == 0 || strcmp(arg, "hv") == 0;
	if (!h && !v && strcmp(arg, "none") != 0)
		errx(1, "%s: not one of none, h, v or hv", arg);
	set_control(fd, V4L2_CID_HFLIP, "the horizontal flip", h);
	set_control(fd, V4L2_CID_VFLIP, "the vertical flip", v);
}

static void
queue_buffer(int fd, unsigned int idx)
{
	struct v4l2_buffer buf;

	memset(&buf, 0, sizeof(buf));
	buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	buf.memory = V4L2_MEMORY_MMAP;
	buf.index = idx;
	if (xioctl(fd, VIDIOC_QBUF, &buf) != 0)
		err(1, "cannot queue a buffer");
}

static void
start_stream(int fd)
{
	struct v4l2_requestbuffers req;
	struct v4l2_buffer buf;
	unsigned int i;
	int type;

	memset(&req, 0, sizeof(req));
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	req.memory = V4L2_MEMORY_MMAP;
	req.count = NBUFS;
	if (xioctl(fd, VIDIOC_REQBUFS, &req) != 0)
		err(1, "cannot get buffers");
	if (req.count == 0)
		errx(1, "no buffers");
	nbufs = MIN(req.count, NBUFS);
	for (i = 0; i < nbufs; i++) {
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		if (xioctl(fd, VIDIOC_QUERYBUF, &buf) != 0)
			err(1, "cannot query a buffer");
		bufs[i].len = buf.length;
		bufs[i].data = mmap(NULL, buf.length, PROT_READ, MAP_SHARED,
		    fd, buf.m.offset);
		if (bufs[i].data == MAP_FAILED)
			err(1, "cannot map a buffer");
		queue_buffer(fd, i);
	}
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(fd, VIDIOC_STREAMON, &type) != 0)
		err(1, "cannot start the camera");
}

/* Wait for a frame and return the index of its buffer. */
static unsigned int
get_frame(int fd, size_t size)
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
		if (xioctl(fd, VIDIOC_DQBUF, &buf) != 0)
			err(1, "cannot get a frame");
		if (buf.index >= nbufs)
			errx(1, "unknown buffer %u", buf.index);
		if ((buf.flags & V4L2_BUF_FLAG_ERROR) == 0 &&
		    buf.bytesused >= size && bufs[buf.index].len >= size)
			return (buf.index);
		errors++;
		queue_buffer(fd, buf.index);
	}
	errx(1, "only broken frames");
}

static void
skip_frames(int fd, size_t size, int count)
{
	while (count-- > 0)
		queue_buffer(fd, get_frame(fd, size));
}

static void
find_exposure(int fd, struct bayer_image *img, size_t size, unsigned int black)
{
	struct exposure_limits lim;
	struct exposure exp;
	struct bayer_stats st;
	unsigned int idx;
	int again, i;

	if (!get_control(fd, V4L2_CID_EXPOSURE, &lim.min_lines, &lim.max_lines,
	    &exp.lines) ||
	    !get_control(fd, V4L2_CID_GAIN, &lim.min_gain, &lim.max_gain,
	    &exp.gain)) {
		warnx("the exposure cannot be controlled");
		return;
	}
	lim.max_gain = MIN(lim.max_gain, 255);
	for (i = 0; i < MAX_ADJUST; i++) {
		idx = get_frame(fd, size);
		img->data = bufs[idx].data;
		bayer_measure(img, black, &st);
		queue_buffer(fd, idx);
		again = exposure_adjust(&st, black, DEF_TARGET, &lim, &exp);
		if (!again)
			break;
		set_control(fd, V4L2_CID_EXPOSURE, "the exposure", exp.lines);
		set_control(fd, V4L2_CID_GAIN, "the gain", exp.gain);
		/* Some frames with the old values are already there. */
		skip_frames(fd, size, ADJUST_DELAY);
	}
	if (!quiet)
		fprintf(stderr, "exposure %d lines, gain %d\n", exp.lines,
		    exp.gain);
}

/* Throw away the frames that are already there. */
static void
drop_old_frames(int fd, size_t size)
{
	struct pollfd pfd;
	unsigned int i;

	for (i = 0; i < nbufs; i++) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 0) != 1)
			break;
		skip_frames(fd, size, 1);
	}
}

struct focus_arg {
	int			fd;
	struct bayer_image	*img;
	size_t			size;
	unsigned int		black;
};

static void
move_lens(const struct focus_arg *arg, int position)
{
	set_control(arg->fd, V4L2_CID_FOCUS_ABSOLUTE, "the focus", position);
	drop_old_frames(arg->fd, arg->size);
	skip_frames(arg->fd, arg->size, FOCUS_DELAY);
}

static double
measure_focus(void *xarg, int position)
{
	struct focus_arg *arg;
	double val;
	unsigned int idx;

	arg = xarg;
	move_lens(arg, position);
	idx = get_frame(arg->fd, arg->size);
	arg->img->data = bufs[idx].data;
	val = bayer_sharpness(arg->img, arg->black);
	queue_buffer(arg->fd, idx);
	return (val);
}

static void
find_focus(int fd, struct bayer_image *img, size_t size, unsigned int black)
{
	struct focus_arg arg = { fd, img, size, black };
	struct focus_result res;
	int max, min, old;

	if (!get_control(fd, V4L2_CID_FOCUS_ABSOLUTE, &min, &max, &old))
		errx(1, "the camera has no lens that can be moved");
	if (focus_search(min, max, measure_focus, &arg, &res) != 0) {
		warnx("nothing in the middle of the image to focus on");
		move_lens(&arg, old);
		return;
	}
	/* Come from the same side as in the search. */
	move_lens(&arg, MAX(min, res.position - (max - min) / 16));
	move_lens(&arg, res.position);
	if (!quiet)
		fprintf(stderr, "focus %d\n", res.position);
}

int
main(int argc, char **argv)
{
	struct bayer_params par;
	struct bayer_image img;
	struct bayer_stats st;
	struct v4l2_capability cap;
	FILE *out;
	const char *flip, *outname;
	uint8_t *copy, *rgb;
	char *end;
	size_t rgb_size, size;
	unsigned int bits, height, idx, width;
	int ch, exposure, fd, focus, frames, gain, i, pattern, type;
	bool auto_focus, auto_wb, list, raw;

	bits = 0;
	width = 1920;
	height = 1080;
	exposure = focus = gain = -1;
	pattern = 0;
	frames = 1;
	flip = outname = NULL;
	auto_wb = true;
	auto_focus = list = raw = false;
	par.black = DEF_BLACK;
	par.red = par.blue = 1;
	par.gamma = DEF_GAMMA;
	while ((ch = getopt(argc, argv, "aB:b:d:e:F:f:G:g:ln:o:qrs:t:w:")) != -1) {
		switch (ch) {
		case 'a':
			auto_focus = true;
			break;
		case 'B':
			par.black = get_number(optarg, 0, BAYER_MAX - 1);
			break;
		case 'b':
			bits = get_number(optarg, 8, 10);
			if (bits == 9)
				errx(1, "either 8 or 10 bits");
			break;
		case 'd':
			device = optarg;
			break;
		case 'e':
			exposure = get_number(optarg, 0, INT32_MAX);
			break;
		case 'F':
			flip = optarg;
			break;
		case 'f':
			focus = get_number(optarg, 0, INT32_MAX);
			break;
		case 'G':
			par.gamma = get_positive(optarg, NULL);
			break;
		case 'g':
			gain = get_number(optarg, 0, INT32_MAX);
			break;
		case 'l':
			list = true;
			break;
		case 'n':
			frames = get_number(optarg, 1, INT32_MAX);
			break;
		case 'o':
			outname = optarg;
			break;
		case 'q':
			quiet = true;
			break;
		case 'r':
			raw = true;
			break;
		case 's':
			if (sscanf(optarg, "%ux%u", &width, &height) != 2)
				usage();
			break;
		case 't':
			pattern = get_number(optarg, 0, INT32_MAX);
			break;
		case 'w':
			auto_wb = false;
			par.red = get_positive(optarg, &end);
			if (*end != ',')
				usage();
			par.blue = get_positive(end + 1, NULL);
			break;
		default:
			usage();
		}
	}
	if (argc != optind)
		usage();
	if (auto_focus && (focus >= 0 || pattern != 0))
		errx(1, "-a cannot be used with -f or -t");

	fd = open(device, O_RDWR);
	if (fd == -1)
		err(1, "%s", device);
	if (xioctl(fd, VIDIOC_QUERYCAP, &cap) != 0)
		err(1, "%s", device);
	if ((cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) == 0 ||
	    (cap.capabilities & V4L2_CAP_STREAMING) == 0)
		errx(1, "%s: not a camera", device);
	if (list) {
		printf("%s\n", (const char *)cap.card);
		list_modes(fd);
		return (0);
	}
	if (outname == NULL && isatty(STDOUT_FILENO))
		errx(1, "will not write an image to the terminal, use -o");

	/* The driver remembers it.  It has an effect on the format. */
	if (flip != NULL)
		set_flip(fd, flip);
	set_format(fd, width, height, bits, &img, &size);
	rgb_size = (size_t)(width / 2) * (height / 2) * 3;
	rgb = malloc(rgb_size);
	copy = malloc(size);
	if (rgb == NULL || copy == NULL)
		err(1, "malloc");

	if (exposure >= 0)
		set_control(fd, V4L2_CID_EXPOSURE, "the exposure", exposure);
	if (gain >= 0)
		set_control(fd, V4L2_CID_GAIN, "the gain", gain);
	/* Without -a and -f the lens goes where it was the last time. */
	if (focus >= 0)
		set_control(fd, V4L2_CID_FOCUS_ABSOLUTE, "the focus", focus);
	/* The driver remembers the last one. */
	set_control(fd, V4L2_CID_PRIVATE_BASE, "the test pattern", pattern);

	out = stdout;
	if (outname != NULL) {
		out = fopen(outname, "w");
		if (out == NULL)
			err(1, "%s", outname);
	}

	start_stream(fd);
	/* The first ones may be incomplete. */
	skip_frames(fd, size, 2);
	if (exposure < 0 && gain < 0 && pattern == 0)
		find_exposure(fd, &img, size, par.black);
	if (auto_focus)
		find_focus(fd, &img, size, par.black);

	/* A test pattern has no black level, and its colours are right. */
	if (pattern != 0) {
		par.black = 0;
		auto_wb = false;
	}
	for (i = 0; i < frames; i++) {
		idx = get_frame(fd, size);
		img.data = bufs[idx].data;
		if (raw) {
			/*
			 * Writing memory of the driver that was not touched yet
			 * is very slow: with each part UFS notices that only in
			 * the middle, and truncates the file again.
			 */
			memcpy(copy, img.data, size);
			queue_buffer(fd, idx);
			if (fwrite(copy, 1, size, out) != size)
				err(1, "write");
			continue;
		}
		/* Do it once, so that the colours of a film don't change. */
		if (auto_wb && i == 0) {
			bayer_measure(&img, par.black, &st);
			bayer_white_balance(&st, &par.red, &par.blue);
			if (!quiet)
				fprintf(stderr, "white balance: red %.2f, "
				    "blue %.2f\n", par.red, par.blue);
		}
		if (bayer_to_rgb(&img, &par, rgb) != 0)
			errx(1, "cannot convert the frame");
		queue_buffer(fd, idx);
		fprintf(out, "P6\n%u %u\n255\n", width / 2, height / 2);
		if (fwrite(rgb, 1, rgb_size, out) != rgb_size)
			err(1, "write");
	}
	if (fflush(out) != 0)
		err(1, "write");

	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(fd, VIDIOC_STREAMOFF, &type) != 0)
		warn("cannot stop the camera");
	if (raw && !quiet)
		fprintf(stderr, "%ux%u, %u bits, %u bytes per line, "
		    "first red pixel at %u,%u\n", width, height, img.bits,
		    img.stride, img.red_x, img.red_y);
	return (0);
}
