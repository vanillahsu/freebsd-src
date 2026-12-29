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
 * Native FreeBSD ioctl ABI for /dev/hevc0 (BCM2712 stateless HEVC decoder).
 *
 * Matches src/tools/rpi/docs/specs/rpi-hevc-dec.md section 4:
 *   - Per-open buffer table and working context isolation.
 *   - Fixed-width integer fields and no embedded pointers for clean ABI.
 *   - Usable from both kernel and userland.
 */

#ifndef _RPI_HEVC_IOCTL_H_
#define	_RPI_HEVC_IOCTL_H_

#include <sys/types.h>
#include <sys/ioccom.h>
#ifndef _KERNEL
#include <stdint.h>
#endif

#define	HEVC_MAX_DPB_REFS		16
#define	HEVC_DEFAULT_TIMEOUT_MS		200

/* Capability flags returned in hevc_caps.flags. */
#define	HEVC_CAP_CONTIG_MEM		(1u << 0) /* Requires contiguous DMA */
#define	HEVC_CAP_IOMMU			(1u << 1) /* Backed by bcm2712_iommu */
#define	HEVC_CAP_10BIT			(1u << 2) /* 10-bit HEVC supported */
#define	HEVC_CAP_TILED_OUT		(1u << 3) /* Broadcom tiled output */

/* Output pixel format identifiers (hevc_caps.formats / hevc_submit.out_fmt). */
#define	HEVC_FMT_SAND128_8		(1u << 0)
#define	HEVC_FMT_SAND128_10		(1u << 1)
#define	HEVC_FMT_NV12			(1u << 2)

/* Buffer types for hevc_create_buf.type. */
#define	HEVC_BUF_TYPE_BITSTREAM		1
#define	HEVC_BUF_TYPE_FRAME		2
#define	HEVC_BUF_TYPE_INTERNAL		3	/* PU / ColMV / VP / params */

/* Buffer flags for hevc_create_buf.flags. */
#define	HEVC_BUF_FLAG_CONTIG		(1u << 0)

/* Job status flags returned in hevc_wait.status. */
#define	HEVC_JOB_STATUS_DONE		(1u << 0)
#define	HEVC_JOB_STATUS_TIMEOUT		(1u << 1)
#define	HEVC_JOB_STATUS_RESET		(1u << 2)
#define	HEVC_JOB_STATUS_HW_ERR		(1u << 3)

struct hevc_caps {
	uint32_t	hw_version;	/* Hardware version (0 if unprobed) */
	uint32_t	flags;		/* HEVC_CAP_* */
	uint32_t	max_width;	/* Maximum frame width in pixels */
	uint32_t	max_height;	/* Maximum frame height in pixels */
	uint32_t	max_bit_depth;	/* 8 or 10 */
	uint32_t	formats;	/* Bitmask of HEVC_FMT_* */
	uint32_t	max_timeout_ms;	/* Upper bound for wait timeout */
	uint32_t	clock_hz;	/* Measured HEVC clock rate (Hz) */
	uint32_t	reserved[4];
};

struct hevc_create_buf {
	uint64_t	size;		/* Requested bytes (page-rounded) */
	uint32_t	type;		/* HEVC_BUF_TYPE_* */
	uint32_t	flags;		/* HEVC_BUF_FLAG_* */
	uint32_t	handle;		/* Returned per-fd buffer handle */
	uint32_t	reserved;
	uint64_t	alloc_size;	/* Returned actual allocated bytes */
};

struct hevc_destroy_buf {
	uint32_t	handle;		/* Buffer handle to destroy */
	uint32_t	reserved;	/* Must be 0 */
};

struct hevc_mmap_info {
	uint32_t	handle;		/* Buffer handle */
	uint32_t	reserved;	/* Must be 0 */
	uint64_t	offset;		/* Returned mmap(2) offset */
	uint64_t	size;		/* Returned mappable size in bytes */
};

/*
 * Stateless single-frame decode submission.
 *
 * The packed SPS/PPS/slice parameter layout stored in params_buf is reserved
 * for Phase 2 once hardware register fields are verified on real Pi 5 silicon.
 */
struct hevc_submit {
	uint32_t	bitstream_buf;	/* Handle of compressed bitstream */
	uint32_t	bitstream_off;	/* Byte offset within bitstream_buf */
	uint32_t	bitstream_size;	/* Valid bitstream bytes */
	uint32_t	params_buf;	/* Handle of SPS/PPS/slice params buf */
	uint32_t	params_size;	/* Valid parameter bytes */
	uint32_t	output_buf;	/* Handle of reconstructed Y/UV buf */
	uint32_t	out_fmt;	/* HEVC_FMT_* */
	uint32_t	dpb_count;	/* Number of valid entries in dpb_bufs */
	uint32_t	dpb_bufs[HEVC_MAX_DPB_REFS];
	uint32_t	flags;		/* Reserved, must be 0 */
	uint32_t	timeout_ms;	/* 0 = driver default */
	uint64_t	job_seq;	/* Returned monotonically increasing seq */
	int32_t		error;		/* Returned immediate error (0 = ok) */
	uint32_t	reserved;
};

struct hevc_wait {
	uint64_t	job_seq;	/* Sequence returned by HEVC_IOC_SUBMIT */
	uint32_t	timeout_ms;	/* 0 = driver default (capped) */
	int32_t		error;		/* Returned: 0, ETIMEDOUT, EIO, etc. */
	uint32_t	status;		/* Returned HEVC_JOB_STATUS_* */
	uint32_t	reserved;
	uint64_t	elapsed_ns;	/* Returned wall time spent waiting */
};

#define	HEVC_IOC_GET_CAPS	_IOR('H', 0, struct hevc_caps)
#define	HEVC_IOC_CREATE_BUF	_IOWR('H', 1, struct hevc_create_buf)
#define	HEVC_IOC_DESTROY_BUF	_IOW('H', 2, struct hevc_destroy_buf)
#define	HEVC_IOC_MMAP_INFO	_IOWR('H', 3, struct hevc_mmap_info)
#define	HEVC_IOC_SUBMIT		_IOWR('H', 4, struct hevc_submit)
#define	HEVC_IOC_WAIT		_IOWR('H', 5, struct hevc_wait)
#define	HEVC_IOC_RESET		_IO('H', 6)

#endif /* !_RPI_HEVC_IOCTL_H_ */
