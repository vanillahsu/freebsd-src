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
 * Conversion of raw frames of an image sensor.  This is plain C without any
 * dependency on the camera, see convert_test.c.
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "convert.h"

/* Everything above is too close to the maximum to tell the colour. */
#define	CLIPPED		1000

#define	MAX_WB_GAIN	8.0

/* The gain of the sensor is 256 / (256 - value). */
#define	GAIN_BASE	256.0

/* Pixels of a line are needed in pairs, so these are always at an even x. */
static inline void
get_pair(const uint8_t *line, unsigned int bits, unsigned int x,
    unsigned int *a, unsigned int *b)
{
	const uint8_t *group;
	unsigned int i;

	if (bits == 8) {
		*a = line[x] << 2;
		*b = line[x + 1] << 2;
		return;
	}
	/* Four bytes with the upper bits, then one with the lower ones. */
	group = line + x / 4 * 5;
	i = x % 4;
	*a = group[i] << 2 | ((group[4] >> (i * 2)) & 3);
	*b = group[i + 1] << 2 | ((group[4] >> (i * 2 + 2)) & 3);
}

/* Get red, green and blue of a cell of 2x2 pixels. */
static inline void
get_cell(const struct bayer_image *img, unsigned int x, unsigned int y,
    unsigned int v[3])
{
	const uint8_t *line;
	unsigned int g1, g2;

	line = img->data + (size_t)y * img->stride;
	get_pair(line, img->bits, x, &v[0], &g1);
	get_pair(line + img->stride, img->bits, x, &g2, &v[2]);
	v[1] = (g1 + g2 + 1) / 2;
}

/* Returns 0 if the description of the image makes sense. */
int
bayer_check(const struct bayer_image *img)
{
	uint64_t need;

	if (img->bits != 8 && img->bits != 10)
		return (-1);
	if (img->width == 0 || img->height == 0 || img->width % 4 != 0 ||
	    img->height % 2 != 0)
		return (-1);
	need = (uint64_t)img->width * img->bits / 8;
	return (img->stride >= need ? 0 : -1);
}

void
bayer_measure(const struct bayer_image *img, unsigned int black,
    struct bayer_stats *st)
{
	uint64_t cells, clipped, sum[3];
	unsigned int i, v[3], x, y;

	cells = clipped = 0;
	sum[0] = sum[1] = sum[2] = 0;
	for (y = 0; y + 1 < img->height; y += 2) {
		for (x = 0; x + 1 < img->width; x += 2) {
			get_cell(img, x, y, v);
			if (v[0] >= CLIPPED || v[1] >= CLIPPED ||
			    v[2] >= CLIPPED) {
				clipped++;
				continue;
			}
			for (i = 0; i < 3; i++)
				sum[i] += v[i] > black ? v[i] - black : 0;
			cells++;
		}
	}
	if (cells == 0) {
		st->red = st->green = st->blue = 0;
	} else {
		st->red = (double)sum[0] / cells;
		st->green = (double)sum[1] / cells;
		st->blue = (double)sum[2] / cells;
	}
	st->clipped = cells + clipped == 0 ? 0 :
	    (double)clipped / (cells + clipped);
}

/* Assume that the scene is grey on average. */
void
bayer_white_balance(const struct bayer_stats *st, double *red, double *blue)
{
	*red = *blue = 1;
	/* There is just noise if it is too dark. */
	if (st->red < 1 || st->green < 1 || st->blue < 1)
		return;
	*red = fmin(fmax(st->green / st->red, 1 / MAX_WB_GAIN), MAX_WB_GAIN);
	*blue = fmin(fmax(st->green / st->blue, 1 / MAX_WB_GAIN), MAX_WB_GAIN);
}

static void
make_table(uint8_t *table, const struct bayer_params *par, double gain)
{
	double v;
	unsigned int i;

	for (i = 0; i <= BAYER_MAX; i++) {
		v = i <= par->black ? 0 :
		    gain * (i - par->black) / (BAYER_MAX - par->black);
		table[i] = lround(255 * pow(fmin(v, 1), 1 / par->gamma));
	}
}

/*
 * Make one pixel of each cell, that is half the width and height, with three
 * bytes per pixel.
 */
int
bayer_to_rgb(const struct bayer_image *img, const struct bayer_params *par,
    uint8_t *rgb)
{
	static uint8_t table[3][BAYER_MAX + 1];
	unsigned int v[3], x, y;
	double low;

	if (bayer_check(img) != 0 || par->black >= BAYER_MAX ||
	    !(par->gamma > 0) || !(par->red > 0) || !(par->blue > 0))
		return (-1);

	/* No gain may be below 1, or overexposed parts would get a colour. */
	low = fmin(1, fmin(par->red, par->blue));
	make_table(table[0], par, par->red / low);
	make_table(table[1], par, 1 / low);
	make_table(table[2], par, par->blue / low);

	for (y = 0; y < img->height; y += 2) {
		for (x = 0; x < img->width; x += 2) {
			get_cell(img, x, y, v);
			*rgb++ = table[0][v[0]];
			*rgb++ = table[1][v[1]];
			*rgb++ = table[2][v[2]];
		}
	}
	return (0);
}

/*
 * Get closer to a brightness, given as a part of the full range.  Prefers a
 * longer exposure to a higher gain, which adds noise.  Returns 1 if something
 * has changed, and 0 if it is good enough or cannot be any better.
 */
int
exposure_adjust(const struct bayer_stats *st, unsigned int black, double target,
    const struct exposure_limits *lim, struct exposure *exp)
{
	struct exposure old;
	double factor, mean, total;

	/* Count overexposed cells as white. */
	mean = st->green / (BAYER_MAX - black) * (1 - st->clipped) +
	    st->clipped;
	factor = target / fmax(mean, 0.001);
	if (factor > 0.85 && factor < 1.15)
		return (0);
	factor = fmin(fmax(factor, 0.125), 8);

	old = *exp;
	total = exp->lines * GAIN_BASE / (GAIN_BASE - exp->gain) * factor;
	exp->lines = fmin(fmax(lround(total), lim->min_lines), lim->max_lines);
	exp->gain = lround(GAIN_BASE - GAIN_BASE * exp->lines /
	    fmax(total, exp->lines));
	if (exp->gain < lim->min_gain)
		exp->gain = lim->min_gain;
	if (exp->gain > lim->max_gain)
		exp->gain = lim->max_gain;
	return (exp->lines != old.lines || exp->gain != old.gain);
}
