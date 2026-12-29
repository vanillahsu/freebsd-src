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
 * Write an image as PNG, with nothing but the zlib of the base system.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "png.h"

static void
put32(uint8_t *p, uint32_t val)
{
	p[0] = val >> 24;
	p[1] = val >> 16;
	p[2] = val >> 8;
	p[3] = val;
}

static int
chunk(FILE *out, const char *type, const uint8_t *data, uint32_t len)
{
	uint8_t head[8], tail[4];
	uLong crc;

	put32(head, len);
	memcpy(head + 4, type, 4);
	crc = crc32(0, head + 4, 4);
	/* Without data, crc32() would start again. */
	if (len != 0)
		crc = crc32(crc, data, len);
	put32(tail, crc);
	return (fwrite(head, 1, 8, out) == 8 &&
	    (len == 0 || fwrite(data, 1, len, out) == len) &&
	    fwrite(tail, 1, 4, out) == 4 ? 0 : -1);
}

/* Three bytes per pixel.  Returns 0, or -1 if there is no memory or space. */
int
png_write(FILE *out, const uint8_t *rgb, uint32_t width, uint32_t height)
{
	static const uint8_t magic[8] = {
		0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'
	};
	uint8_t head[13] = { 0 }, *lines, *p, *packed;
	size_t i, line, size;
	uLongf len;
	uint32_t y;
	int error;

	line = (size_t)width * 3;
	size = (line + 1) * height;
	len = compressBound(size);
	lines = malloc(size);
	packed = malloc(len);
	error = -1;
	if (lines == NULL || packed == NULL)
		goto out;
	/* Each line starts with its filter: 2, the difference to the one above. */
	p = lines;
	for (y = 0; y < height; y++) {
		*p++ = y == 0 ? 0 : 2;
		for (i = 0; i < line; i++, rgb++)
			*p++ = y == 0 ? *rgb : *rgb - *(rgb - line);
	}
	if (compress2(packed, &len, lines, size, 1) != Z_OK)
		goto out;
	put32(head, width);
	put32(head + 4, height);
	head[8] = 8;		/* Bits */
	head[9] = 2;		/* Red, green and blue */
	if (fwrite(magic, 1, sizeof(magic), out) == sizeof(magic) &&
	    chunk(out, "IHDR", head, sizeof(head)) == 0 &&
	    chunk(out, "IDAT", packed, len) == 0 &&
	    chunk(out, "IEND", NULL, 0) == 0)
		error = 0;
out:
	free(lines);
	free(packed);
	return (error);
}
