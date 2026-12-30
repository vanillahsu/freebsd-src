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
 * Native FreeBSD ioctl ABI for /dev/pisp0 (BCM2712 PiSP Back End ISP, M2M).
 *
 * Matches src/tools/rpi/docs/specs/pisp-be.md section 4:
 *   - Per-open buffer table isolation.
 *   - Fixed-width integer fields and no embedded pointers for clean ABI.
 *   - Usable from both kernel and userland.
 */

#ifndef _RPI_PISP_IOCTL_H_
#define	_RPI_PISP_IOCTL_H_

#include <sys/types.h>
#include <sys/ioccom.h>
#ifndef _KERNEL
#include <stdint.h>
#endif

#define	PISP_DEFAULT_TIMEOUT_MS		200

/* Capability flags returned in pisp_caps.flags. */
#define	PISP_CAP_CONTIG_MEM		(1u << 0) /* Requires contiguous DMA */
#define	PISP_CAP_IOMMU			(1u << 1) /* Backed by bcm2712_iommu */

/* Pixel format identifiers (pisp_caps.*_formats / pisp_submit.*_fmt). */
#define	PISP_FMT_RAW8			(1u << 0)
#define	PISP_FMT_RAW10			(1u << 1)
#define	PISP_FMT_RGB888			(1u << 2)
#define	PISP_FMT_XRGB8888		(1u << 3)
#define	PISP_FMT_NV12			(1u << 4)
#define	PISP_FMT_YUV420			(1u << 5)

/* Buffer types for pisp_create_buf.type. */
#define	PISP_BUF_TYPE_INPUT		1	/* Raw Bayer input frame */
#define	PISP_BUF_TYPE_OUTPUT		2	/* Processed RGB/YUV output */
#define	PISP_BUF_TYPE_CONFIG		3	/* PiSP BE config parameters */
#define	PISP_BUF_TYPE_TILES		4	/* PiSP BE tile descriptors */

/* Buffer flags for pisp_create_buf.flags. */
#define	PISP_BUF_FLAG_CONTIG		(1u << 0)

/* Job status flags returned in pisp_wait.status. */
#define	PISP_JOB_STATUS_DONE		(1u << 0)
#define	PISP_JOB_STATUS_TIMEOUT		(1u << 1)
#define	PISP_JOB_STATUS_RESET		(1u << 2)
#define	PISP_JOB_STATUS_HW_ERR		(1u << 3)

struct pisp_caps {
	uint32_t	hw_version;	/* Hardware version (0 if unprobed) */
	uint32_t	flags;		/* PISP_CAP_* */
	uint32_t	max_width;	/* Maximum frame width in pixels */
	uint32_t	max_height;	/* Maximum frame height in pixels */
	uint32_t	in_formats;	/* Bitmask of supported input PISP_FMT_* */
	uint32_t	out_formats;	/* Bitmask of supported output PISP_FMT_* */
	uint32_t	max_timeout_ms;	/* Upper bound for wait timeout */
	uint32_t	clock_hz;	/* Measured ISP clock rate (Hz) */
	uint32_t	reserved[4];
};

struct pisp_create_buf {
	uint64_t	size;		/* Requested bytes (page-rounded) */
	uint32_t	type;		/* PISP_BUF_TYPE_* */
	uint32_t	flags;		/* PISP_BUF_FLAG_* */
	uint32_t	handle;		/* Returned per-fd buffer handle */
	uint32_t	reserved;
	uint64_t	alloc_size;	/* Returned actual allocated bytes */
};

struct pisp_destroy_buf {
	uint32_t	handle;		/* Buffer handle to destroy */
	uint32_t	reserved;	/* Must be 0 */
};

struct pisp_mmap_info {
	uint32_t	handle;		/* Buffer handle */
	uint32_t	reserved;	/* Must be 0 */
	uint64_t	offset;		/* Returned mmap(2) offset */
	uint64_t	size;		/* Returned mappable size in bytes */
};

/*
 * Single memory-to-memory PiSP Back End job submission.
 *
 * The packed config/tiles descriptor layout is reserved for Phase 2 once
 * hardware register fields are verified on real Pi 5 silicon.
 */
struct pisp_submit {
	uint32_t	input_buf;	/* Handle of raw Bayer input buffer */
	uint32_t	input_fmt;	/* PISP_FMT_* */
	uint32_t	output_buf;	/* Handle of RGB/YUV output buffer */
	uint32_t	output_fmt;	/* PISP_FMT_* */
	uint32_t	config_buf;	/* Handle of BE config buffer */
	uint32_t	config_size;	/* Valid config bytes */
	uint32_t	tiles_buf;	/* Optional handle of tiles buffer (0=none) */
	uint32_t	tiles_size;	/* Valid tiles bytes */
	uint32_t	width;		/* Frame width in pixels */
	uint32_t	height;		/* Frame height in pixels */
	uint32_t	in_stride;	/* Input row stride in bytes (0=packed) */
	uint32_t	out_stride;	/* Output row stride in bytes (0=packed) */
	uint32_t	flags;		/* Reserved, must be 0 */
	uint32_t	timeout_ms;	/* 0 = driver default */
	uint64_t	job_seq;	/* Returned monotonically increasing seq */
	int32_t		error;		/* Returned immediate error (0 = ok) */
	uint32_t	reserved;
};

struct pisp_wait {
	uint64_t	job_seq;	/* Sequence returned by PISP_IOC_SUBMIT */
	uint32_t	timeout_ms;	/* 0 = driver default (capped) */
	int32_t		error;		/* Returned: 0, ETIMEDOUT, EIO, etc. */
	uint32_t	status;		/* Returned PISP_JOB_STATUS_* */
	uint32_t	reserved;
	uint64_t	elapsed_ns;	/* Returned wall time spent waiting */
};

#define	PISP_IOC_GET_CAPS	_IOR('P', 0, struct pisp_caps)
#define	PISP_IOC_CREATE_BUF	_IOWR('P', 1, struct pisp_create_buf)
#define	PISP_IOC_DESTROY_BUF	_IOW('P', 2, struct pisp_destroy_buf)
#define	PISP_IOC_MMAP_INFO	_IOWR('P', 3, struct pisp_mmap_info)
#define	PISP_IOC_SUBMIT		_IOWR('P', 4, struct pisp_submit)
#define	PISP_IOC_WAIT		_IOWR('P', 5, struct pisp_wait)
#define	PISP_IOC_RESET		_IO('P', 6)

#endif /* !_RPI_PISP_IOCTL_H_ */
