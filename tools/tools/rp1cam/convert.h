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

#ifndef _CONVERT_H_
#define	_CONVERT_H_

#include <stdint.h>

/*
 * A raw frame.  Each cell of 2x2 pixels has a red one, a blue one in the
 * opposite corner, and two green ones.  Pixels have 8 or 10 bits, in the latter
 * case four of them are packed into five bytes.  All values below are in units
 * of 10 bits.
 */
struct bayer_image {
	const uint8_t	*data;
	unsigned int	width;
	unsigned int	height;
	unsigned int	stride;		/* Bytes from one line to the next */
	unsigned int	bits;
	unsigned int	red_x;		/* Red pixel of a cell, 0 or 1 */
	unsigned int	red_y;
};

#define	BAYER_MAX	1023

struct bayer_stats {
	double		red;		/* Averages, without the black level */
	double		green;
	double		blue;
	double		clipped;	/* Overexposed part, 0 to 1 */
};

struct bayer_params {
	unsigned int	black;		/* Value of a dark pixel */
	double		red;		/* Gains */
	double		blue;
	double		gamma;
};

struct exposure {
	int		lines;
	int		gain;		/* As the sensor has it */
};

struct exposure_limits {
	int		min_lines;
	int		max_lines;
	int		min_gain;
	int		max_gain;
};

struct focus_result {
	int		position;
	double		sharpness;
	double		lowest;		/* Of all positions */
	int		steps;		/* Number of measurements */
};

/* Move the lens and return how sharp the image is then. */
typedef double focus_measure_fn(void *arg, int position);

int	bayer_check(const struct bayer_image *img);
void	bayer_measure(const struct bayer_image *img, unsigned int black,
	    struct bayer_stats *st);
void	bayer_white_balance(const struct bayer_stats *st, double *red,
	    double *blue);
int	bayer_to_rgb(const struct bayer_image *img,
	    const struct bayer_params *par, uint8_t *rgb);
int	bayer_to_xrgb(const struct bayer_image *img,
	    const struct bayer_params *par, uint32_t *xrgb);
int	exposure_adjust(const struct bayer_stats *st, unsigned int black,
	    double target, const struct exposure_limits *lim,
	    struct exposure *exp);
double	bayer_sharpness(const struct bayer_image *img, unsigned int black);
int	focus_search(int min, int max, focus_measure_fn *measure, void *arg,
	    struct focus_result *res);

#endif /* _CONVERT_H_ */
