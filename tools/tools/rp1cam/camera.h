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

#ifndef _CAMERA_H_
#define	_CAMERA_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct bayer_image;

/* Buffers of the driver, all but one can have old frames. */
#define	CAM_NBUFS	4

int	cam_ioctl(int fd, unsigned long cmd, void *arg);
void	cam_set_control(int fd, uint32_t id, const char *name, int val);
bool	cam_get_control(int fd, uint32_t id, int *min, int *max, int *val);
void	cam_set_format(int fd, unsigned int width, unsigned int height,
	    unsigned int bits, struct bayer_image *img, size_t *size);
void	cam_set_flip(int fd, const char *arg);
void	cam_start(int fd);
void	cam_queue(int fd, unsigned int idx);
unsigned int cam_get_frame(int fd, size_t size);
const uint8_t *cam_data(unsigned int idx);
void	cam_skip(int fd, size_t size, int count);
void	cam_drop_old(int fd, size_t size);

#endif /* _CAMERA_H_ */
