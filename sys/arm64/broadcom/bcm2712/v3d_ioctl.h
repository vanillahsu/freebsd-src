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
 * Interface of /dev/v3dN: compute jobs for the V3D, the GPU of the BCM2712.
 *
 * Buffers are named by their address in the V3D, which is also their offset for
 * mmap(2).  They belong to the open file: a job can only access the buffers of
 * the file that it was submitted with.
 */

#ifndef _V3D_IOCTL_H_
#define	_V3D_IOCTL_H_

#include <sys/types.h>
#include <sys/ioccom.h>

struct v3d_info {
	uint32_t	version;	/* 71 */
	uint32_t	revision;	/* 10 for 7.1.10 */
	uint32_t	va_start;	/* Range of the addresses */
	uint32_t	va_end;		/* The last one */
	uint64_t	mem_limit;	/* Bytes, for all files together */
	uint64_t	mem_used;
	uint32_t	max_timeout_ms;
	uint32_t	reserved;
};

struct v3d_alloc {
	uint64_t	size;		/* Rounded up to whole pages */
	uint32_t	flags;
#define	V3D_ALLOC_READONLY	0x1	/* Jobs cannot write to it */
	uint32_t	addr;		/* Returned */
};

struct v3d_free {
	uint32_t	addr;
	uint32_t	reserved;	/* 0 */
};

/*
 * Runs a job and returns after its end.  If the ioctl itself succeeds, "error"
 * has the result of the job: 0, EFAULT after an access to an address that is
 * not mapped or must not be written, or ETIMEDOUT.  The V3D is reset after a
 * job that failed, and the contents of the buffers are then not defined.
 */
struct v3d_submit {
	uint32_t	cfg[7];		/* CSD_QUEUED_CFG0 to 6 */
	uint32_t	timeout_ms;	/* 0: one second */
	int32_t		error;		/* Returned, like all below */
	uint32_t	fault_status;	/* Bits of the interrupt */
	uint64_t	fault_addr;	/* The last one */
	uint64_t	time_ns;
};

#define	V3DIOC_INFO	_IOR('3', 0, struct v3d_info)
#define	V3DIOC_ALLOC	_IOWR('3', 1, struct v3d_alloc)
#define	V3DIOC_FREE	_IOW('3', 2, struct v3d_free)
#define	V3DIOC_SUBMIT	_IOWR('3', 3, struct v3d_submit)

#endif /* !_V3D_IOCTL_H_ */
