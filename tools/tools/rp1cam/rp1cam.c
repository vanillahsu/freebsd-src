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
#include <sys/videoio.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "camera.h"
#include "convert.h"

/* Number of tries to find the exposure, and frames until one has effect. */
#define	MAX_ADJUST	12
#define	ADJUST_DELAY	(CAM_NBUFS + 2)

/* Frames until one was exposed completely after the lens has moved. */
#define	FOCUS_DELAY	3

#define	DEF_BLACK	64
#define	DEF_GAMMA	2.2
#define	DEF_TARGET	0.18

static const char *device = "/dev/video0";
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
list_modes(int fd)
{
	struct v4l2_frmsizeenum size;
	struct v4l2_fmtdesc fmt;
	struct v4l2_queryctrl desc;

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	for (; cam_ioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0; fmt.index++) {
		memset(&size, 0, sizeof(size));
		size.pixel_format = fmt.pixelformat;
		for (; cam_ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &size) == 0 &&
		    size.type == V4L2_FRMSIZE_TYPE_DISCRETE; size.index++)
			printf("%.4s %ux%u\n", (const char *)&fmt.pixelformat,
			    size.discrete.width, size.discrete.height);
	}
	memset(&desc, 0, sizeof(desc));
	desc.id = V4L2_CTRL_FLAG_NEXT_CTRL;
	while (cam_ioctl(fd, VIDIOC_QUERYCTRL, &desc) == 0) {
		printf("%s: %d to %d, default %d\n", (const char *)desc.name,
		    desc.minimum, desc.maximum, desc.default_value);
		desc.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
	}
}

static void
find_exposure(int fd, struct bayer_image *img, size_t size, unsigned int black)
{
	struct exposure_limits lim;
	struct exposure exp;
	struct bayer_stats st;
	unsigned int idx;
	int again, i;

	if (!cam_get_control(fd, V4L2_CID_EXPOSURE, &lim.min_lines,
	    &lim.max_lines, &exp.lines) ||
	    !cam_get_control(fd, V4L2_CID_GAIN, &lim.min_gain, &lim.max_gain,
	    &exp.gain)) {
		warnx("the exposure cannot be controlled");
		return;
	}
	lim.max_gain = MIN(lim.max_gain, 255);
	for (i = 0; i < MAX_ADJUST; i++) {
		idx = cam_get_frame(fd, size);
		img->data = cam_data(idx);
		bayer_measure(img, black, &st);
		cam_queue(fd, idx);
		again = exposure_adjust(&st, black, DEF_TARGET, &lim, &exp);
		if (!again)
			break;
		cam_set_control(fd, V4L2_CID_EXPOSURE, "the exposure",
		    exp.lines);
		cam_set_control(fd, V4L2_CID_GAIN, "the gain", exp.gain);
		/* Some frames with the old values are already there. */
		cam_skip(fd, size, ADJUST_DELAY);
	}
	if (!quiet)
		fprintf(stderr, "exposure %d lines, gain %d\n", exp.lines,
		    exp.gain);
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
	cam_set_control(arg->fd, V4L2_CID_FOCUS_ABSOLUTE, "the focus",
	    position);
	cam_drop_old(arg->fd, arg->size);
	cam_skip(arg->fd, arg->size, FOCUS_DELAY);
}

static double
measure_focus(void *xarg, int position)
{
	struct focus_arg *arg;
	double val;
	unsigned int idx;

	arg = xarg;
	move_lens(arg, position);
	idx = cam_get_frame(arg->fd, arg->size);
	arg->img->data = cam_data(idx);
	val = bayer_sharpness(arg->img, arg->black);
	cam_queue(arg->fd, idx);
	return (val);
}

static void
find_focus(int fd, struct bayer_image *img, size_t size, unsigned int black)
{
	struct focus_arg arg = { fd, img, size, black };
	struct focus_result res;
	int max, min, old;

	if (!cam_get_control(fd, V4L2_CID_FOCUS_ABSOLUTE, &min, &max, &old))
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
	if (cam_ioctl(fd, VIDIOC_QUERYCAP, &cap) != 0)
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
		cam_set_flip(fd, flip);
	cam_set_format(fd, width, height, bits, &img, &size);
	rgb_size = (size_t)(width / 2) * (height / 2) * 3;
	rgb = malloc(rgb_size);
	copy = malloc(size);
	if (rgb == NULL || copy == NULL)
		err(1, "malloc");

	if (exposure >= 0)
		cam_set_control(fd, V4L2_CID_EXPOSURE, "the exposure", exposure);
	if (gain >= 0)
		cam_set_control(fd, V4L2_CID_GAIN, "the gain", gain);
	/* Without -a and -f the lens goes where it was the last time. */
	if (focus >= 0)
		cam_set_control(fd, V4L2_CID_FOCUS_ABSOLUTE, "the focus",
		    focus);
	/* The driver remembers the last one. */
	cam_set_control(fd, V4L2_CID_PRIVATE_BASE, "the test pattern", pattern);

	out = stdout;
	if (outname != NULL) {
		out = fopen(outname, "w");
		if (out == NULL)
			err(1, "%s", outname);
	}

	cam_start(fd);
	/* The first ones may be incomplete. */
	cam_skip(fd, size, 2);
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
		idx = cam_get_frame(fd, size);
		img.data = cam_data(idx);
		if (raw) {
			/*
			 * Writing memory of the driver that was not touched yet
			 * is very slow: with each part UFS notices that only in
			 * the middle, and truncates the file again.
			 */
			memcpy(copy, img.data, size);
			cam_queue(fd, idx);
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
		cam_queue(fd, idx);
		fprintf(out, "P6\n%u %u\n255\n", width / 2, height / 2);
		if (fwrite(rgb, 1, rgb_size, out) != rgb_size)
			err(1, "write");
	}
	if (fflush(out) != 0)
		err(1, "write");

	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (cam_ioctl(fd, VIDIOC_STREAMOFF, &type) != 0)
		warn("cannot stop the camera");
	if (raw && !quiet)
		fprintf(stderr, "%ux%u, %u bits, %u bytes per line, "
		    "first red pixel at %u,%u\n", width, height, img.bits,
		    img.stride, img.red_x, img.red_y);
	return (0);
}
