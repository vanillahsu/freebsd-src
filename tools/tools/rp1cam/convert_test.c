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
 * Test of the conversion with synthetic frames.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "convert.h"

#define	BLACK	64

static int failed;

/* The order of the colours for the next frame. */
static unsigned int red_x, red_y;

static void
check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failed = 1;
}

static void
put_pixel(uint8_t *buf, const struct bayer_image *img, unsigned int x,
    unsigned int y, unsigned int val)
{
	uint8_t *line, *low;

	line = buf + (size_t)y * img->stride;
	if (img->bits == 8) {
		line[x] = val >> 2;
		return;
	}
	line += x / 4 * 5;
	low = &line[4];
	line[x % 4] = val >> 2;
	*low = (*low & ~(3 << (x % 4 * 2))) | (val & 3) << (x % 4 * 2);
}

typedef void scene_fn(unsigned int x, unsigned int y, unsigned int v[3]);

static uint8_t *
make_frame(struct bayer_image *img, unsigned int width, unsigned int height,
    unsigned int bits, unsigned int stride, scene_fn *scene)
{
	uint8_t *buf;
	unsigned int v[3], x, y;

	/* What is behind the pixels of a line must not matter. */
	buf = malloc((size_t)stride * height);
	if (buf == NULL)
		exit(2);
	memset(buf, 0xa5, (size_t)stride * height);
	img->data = buf;
	img->width = width;
	img->height = height;
	img->stride = stride;
	img->bits = bits;
	img->red_x = red_x;
	img->red_y = red_y;
	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			scene(x / 2, y / 2, v);
			put_pixel(buf, img, x, y,
			    v[(x % 2 != red_x) + (y % 2 != red_y)]);
		}
	}
	return (buf);
}

/* Eight vertical bars like the ones of the sensor. */
static const uint8_t bars[8][3] = {
	{ 1, 1, 1 }, { 1, 1, 0 }, { 0, 1, 1 }, { 0, 1, 0 },
	{ 1, 0, 1 }, { 1, 0, 0 }, { 0, 0, 1 }, { 0, 0, 0 }
};
static unsigned int bar_width;

static void
bars_scene(unsigned int x, unsigned int y, unsigned int v[3])
{
	unsigned int i;

	(void)y;
	for (i = 0; i < 3; i++)
		v[i] = bars[x / bar_width % 8][i] ? BAYER_MAX : BLACK;
}

/* Different values for all positions, to notice any mix-up. */
static void
ramp_scene(unsigned int x, unsigned int y, unsigned int v[3])
{
	v[0] = (x * 7 + y * 13) % 1024;
	v[1] = (x * 3 + y * 29 + 11) % 1024;
	v[2] = (x * 17 + y * 5 + 501) % 1024;
}

static void
tinted_scene(unsigned int x, unsigned int y, unsigned int v[3])
{
	unsigned int l;

	l = (x + y) % 200;
	v[0] = BLACK + l * 2;
	v[1] = BLACK + l * 4;
	v[2] = BLACK + l;
}

static void
white_scene(unsigned int x, unsigned int y, unsigned int v[3])
{
	(void)x;
	(void)y;
	v[0] = v[1] = v[2] = BAYER_MAX;
}

static void
test_bars(unsigned int width, unsigned int height, unsigned int bits,
    unsigned int stride)
{
	struct bayer_params par = { BLACK, 1, 1, 2.2 };
	struct bayer_image img;
	uint8_t *buf, *rgb;
	unsigned int bad, i, x, y;
	char what[80];

	bar_width = width / 16;
	buf = make_frame(&img, width, height, bits, stride, bars_scene);
	rgb = malloc(width / 2 * (height / 2) * 3);
	bad = bayer_to_rgb(&img, &par, rgb) != 0;
	for (y = 0; y < height / 2; y++) {
		for (x = 0; x < width / 2; x++) {
			for (i = 0; i < 3; i++) {
				/* The largest value with 8 bits is 1020. */
				if (abs(rgb[(y * (width / 2) + x) * 3 + i] -
				    (bars[x / bar_width % 8][i] ? 255 : 0)) > 1)
					bad++;
			}
		}
	}
	snprintf(what, sizeof(what), "colour bars %ux%u, %u bits, stride %u",
	    width, height, bits, stride);
	check(bad == 0, what);
	free(buf);
	free(rgb);
}

static void
test_exact(unsigned int bits, unsigned int stride)
{
	struct bayer_params par = { 0, 1, 1, 1 };
	struct bayer_image img;
	uint32_t *xrgb;
	uint8_t *buf, *p, *rgb;
	unsigned int bad, i, v[3], want, x, y;
	char what[80];

	buf = make_frame(&img, 64, 32, bits, stride, ramp_scene);
	rgb = malloc(32 * 16 * 3);
	xrgb = malloc(32 * 16 * 4);
	bad = bayer_to_rgb(&img, &par, rgb) != 0;
	bad += bayer_to_xrgb(&img, &par, xrgb) != 0;
	for (y = 0; y < 16; y++) {
		for (x = 0; x < 32; x++) {
			ramp_scene(x, y, v);
			for (i = 0; i < 3; i++) {
				want = bits == 8 ? v[i] & ~3 : v[i];
				want = lround(want * 255.0 / BAYER_MAX);
				if (rgb[(y * 32 + x) * 3 + i] != want)
					bad++;
			}
			p = &rgb[(y * 32 + x) * 3];
			if (xrgb[y * 32 + x] != (0xff000000U |
			    (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]))
				bad++;
		}
	}
	snprintf(what, sizeof(what), "each pixel, %u bits, red at %u,%u",
	    bits, red_x, red_y);
	check(bad == 0, what);
	free(buf);
	free(rgb);
	free(xrgb);
}

static void
test_white_balance(unsigned int bits, unsigned int stride)
{
	struct bayer_params par = { BLACK, 0, 0, 1 };
	struct bayer_stats st;
	struct bayer_image img;
	uint8_t *buf, *rgb;
	unsigned int bad, i;
	char what[80];

	buf = make_frame(&img, 400, 400, bits, stride, tinted_scene);
	bayer_measure(&img, BLACK, &st);
	bayer_white_balance(&st, &par.red, &par.blue);
	snprintf(what, sizeof(what), "white balance, %u bits: %.3f %.3f", bits,
	    par.red, par.blue);
	/* The missing bits shift the averages with 8 bits. */
	check(fabs(par.red - 2) < 0.05 && fabs(par.blue - 4) < 0.15, what);
	rgb = malloc(200 * 200 * 3);
	bad = bayer_to_rgb(&img, &par, rgb) != 0;
	for (i = 0; i < 200 * 200; i++) {
		if (abs(rgb[i * 3] - rgb[i * 3 + 1]) > 4 ||
		    abs(rgb[i * 3 + 2] - rgb[i * 3 + 1]) > 4)
			bad++;
	}
	snprintf(what, sizeof(what), "grey after white balance, %u bits", bits);
	check(bad == 0, what);
	free(buf);
	free(rgb);
}

static void
test_white(void)
{
	struct bayer_params par = { BLACK, 0.5, 1.7, 2.2 };
	struct bayer_stats st;
	struct bayer_image img;
	uint8_t *buf, rgb[8 * 8 * 3];
	unsigned int bad, i;
	double blue, red;

	buf = make_frame(&img, 16, 16, 10, 32, white_scene);
	bad = bayer_to_rgb(&img, &par, rgb) != 0;
	for (i = 0; i < sizeof(rgb); i++)
		bad += rgb[i] != 255;
	check(bad == 0, "overexposed is white with any gains");
	bayer_measure(&img, BLACK, &st);
	bayer_white_balance(&st, &red, &blue);
	check(st.clipped == 1 && red == 1 && blue == 1,
	    "no white balance without usable pixels");
	free(buf);
}

/* Simulate a scene with a given brightness and see where the loop ends. */
static void
test_exposure(double light, int reachable)
{
	const struct exposure_limits lim = { 4, 1759, 0, 232 };
	struct exposure exp = { 1600, 0 };
	struct bayer_stats st;
	double v;
	int i;
	char what[80];

	for (i = 0; i < 20; i++) {
		v = light * exp.lines * 256 / (256 - exp.gain);
		memset(&st, 0, sizeof(st));
		if (v >= 1)
			st.clipped = 1;
		else
			st.green = v * (BAYER_MAX - BLACK);
		if (!exposure_adjust(&st, BLACK, 0.18, &lim, &exp))
			break;
		if (exp.lines < lim.min_lines || exp.lines > lim.max_lines ||
		    exp.gain < lim.min_gain || exp.gain > lim.max_gain)
			break;
	}
	v = light * exp.lines * 256 / (256 - exp.gain);
	snprintf(what, sizeof(what), "exposure for %g: %d lines, gain %d, "
	    "%d steps, %.3f", light, exp.lines, exp.gain, i, v);
	if (reachable)
		check(i < 10 && v > 0.15 && v < 0.21, what);
	else
		check(i < 10 && (v < 0.15 ? exp.lines == lim.max_lines &&
		    exp.gain == lim.max_gain : exp.lines == lim.min_lines &&
		    exp.gain == lim.min_gain), what);
}

/* Stripes that get weaker with blur, and noise. */
static double stripes;
static unsigned int noise;

static void
stripes_scene(unsigned int x, unsigned int y, unsigned int v[3])
{
	static uint32_t seed = 1;
	double val;

	(void)y;
	seed = seed * 1103515245 + 12345;
	val = 200 + stripes * sin(x * 0.2);
	if (noise != 0)
		val += (int)((seed >> 16) % (2 * noise + 1)) - (int)noise;
	v[0] = v[1] = v[2] = BLACK + lround(val);
}

static double
stripes_sharpness(double contrast, unsigned int bits, unsigned int stride)
{
	struct bayer_image img;
	uint8_t *buf;
	double val;

	stripes = contrast;
	buf = make_frame(&img, 960, 540, bits, stride, stripes_scene);
	val = bayer_sharpness(&img, BLACK);
	free(buf);
	return (val);
}

static void
test_sharpness(void)
{
	struct bayer_image img;
	uint8_t *buf;
	double a, b, c;
	unsigned int size;
	int ok;

	noise = 0;
	check(stripes_sharpness(0, 10, 1200) == 0, "a flat image has none");
	a = stripes_sharpness(20, 10, 1200);
	b = stripes_sharpness(40, 10, 1216);
	c = stripes_sharpness(40, 8, 960);
	check(b / a > 3.8 && b / a < 4.2, "sharpness follows the contrast");
	check(c / b > 0.9 && c / b < 1.1, "same sharpness with 8 bits");
	noise = 60;
	a = stripes_sharpness(0, 10, 1200);
	b = stripes_sharpness(40, 10, 1200);
	check(b / a > 3, "much noise does not hide the stripes");
	noise = 0;
	/* No access outside of small images. */
	ok = 1;
	for (size = 4; size <= 64; size += 4) {
		buf = make_frame(&img, size, size, 10, size * 5 / 4,
		    stripes_scene);
		if (!(bayer_sharpness(&img, BLACK) >= 0))
			ok = 0;
		free(buf);
	}
	check(ok, "sharpness of small images");
}

struct lens {
	int	min;
	int	max;
	double	peak[2];
	double	height[2];
	double	width;
	double	floor;
	double	jitter;
	int	last;
	int	turns;
	int	bad;
};

static double
lens_measure(void *arg, int position)
{
	struct lens *lens;
	double d, val;
	int i;

	lens = arg;
	if (position < lens->min || position > lens->max)
		lens->bad++;
	if (position <= lens->last)
		lens->turns++;
	lens->last = position;
	val = lens->floor;
	for (i = 0; i < 2; i++) {
		d = (position - lens->peak[i]) / lens->width;
		val += lens->height[i] * exp(-d * d);
	}
	/* The same each time, but without a pattern. */
	return (val * (1 + lens->jitter * sin(position * 12.9898)));
}

static void
test_focus(double peak, double height, double second, double jitter, int max)
{
	struct focus_result res;
	struct lens lens = { 0, max, { peak, second }, { height, height / 2 },
	    max / 8.0, 1, jitter, -1, 0, 0 };
	double off, want;
	int clear;
	char what[100];

	clear = focus_search(0, max, lens_measure, &lens, &res) == 0;
	want = fmin(fmax(peak, 0), max);
	off = fabs(res.position - want);
	snprintf(what, sizeof(what), "focus at %g of %d, height %g: %d, "
	    "%d steps%s", peak, max, height, res.position, res.steps,
	    clear ? "" : ", not clear");
	/* Up again only once, for the second pass. */
	check(lens.bad == 0 && lens.turns <= 1 && (height < 0.5 ? !clear :
	    clear && off <= max / 64.0 + 1 + jitter * max), what);
}

static void
test_focus_all(void)
{
	struct focus_result res;
	struct lens lens = { 5, 5, { 0, 0 }, { 1, 0 }, 1, 1, 0, -1, 0, 0 };
	int i;

	for (i = 0; i <= 4095; i += 315)
		test_focus(i, 20, -1e6, 0, 4095);
	test_focus(-200, 20, -1e6, 0, 4095);
	test_focus(4200, 20, -1e6, 0, 4095);
	test_focus(1500, 20, 3500, 0.02, 4095);
	test_focus(3000, 20, 500, 0.02, 4095);
	test_focus(1500, 0, -1e6, 0.1, 4095);
	test_focus(1500, 0.2, -1e6, 0, 4095);
	test_focus(600, 20, -1e6, 0, 1023);
	test_focus(7, 20, -1e6, 0, 10);
	check(focus_search(5, 5, lens_measure, &lens, &res) != 0 &&
	    lens.last == -1, "a lens that cannot move");
}

static void
test_errors(void)
{
	struct bayer_params par = { BLACK, 1, 1, 2.2 };
	struct bayer_image img;
	uint8_t data[64], rgb[64];

	memset(&img, 0, sizeof(img));
	img.data = data;
	img.width = img.height = 4;
	img.stride = 5;
	img.bits = 12;
	check(bayer_to_rgb(&img, &par, rgb) != 0, "refuses 12 bits");
	img.bits = 10;
	check(bayer_check(&img) == 0, "accepts a tight stride");
	img.red_x = 2;
	check(bayer_to_rgb(&img, &par, rgb) != 0, "refuses a strange order");
	img.red_x = 0;
	img.stride = 4;
	check(bayer_to_rgb(&img, &par, rgb) != 0, "refuses a short stride");
	img.stride = 8;
	img.width = 6;
	check(bayer_to_rgb(&img, &par, rgb) != 0, "refuses an odd width");
	img.width = 4;
	par.gamma = 0;
	check(bayer_to_rgb(&img, &par, rgb) != 0, "refuses a gamma of 0");
}

int
main(void)
{
	for (red_y = 0; red_y < 2; red_y++) {
		for (red_x = 0; red_x < 2; red_x++) {
			test_exact(8, 64);
			test_exact(10, 80);
			test_exact(10, 96);
			test_white_balance(10, 512);
		}
	}
	red_x = red_y = 0;
	test_bars(1920, 1080, 8, 1920);
	test_bars(1920, 1080, 10, 2400);
	test_bars(1640, 1232, 10, 2064);
	test_white_balance(8, 400);
	test_white();
	test_exposure(0.18 / 1600, 1);
	test_exposure(0.01, 1);
	test_exposure(0.00003, 1);
	test_exposure(0.2, 0);
	test_exposure(0.000001, 0);
	test_sharpness();
	test_focus_all();
	test_errors();
	return (failed);
}
