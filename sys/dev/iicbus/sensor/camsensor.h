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

#ifndef _DEV_IICBUS_SENSOR_CAMSENSOR_H_
#define	_DEV_IICBUS_SENSOR_CAMSENSOR_H_

#include <dev/video/video.h>

/* Data types of MIPI CSI-2. */
#define	CSI2_DT_RAW8		0x2a
#define	CSI2_DT_RAW10		0x2b

struct camsensor_mode {
	uint32_t		pixelformat;	/* V4L2 fourcc */
	uint32_t		width;
	uint32_t		height;
	u_int			bits;		/* Per pixel on the wire */
	u_int			data_type;	/* CSI2_DT_* */
	u_int			lanes;
	uint64_t		link_freq;	/* Hz, half the bit rate */
	struct video_fract	interval;	/* Between two frames */
};

#endif /* _DEV_IICBUS_SENSOR_CAMSENSOR_H_ */
