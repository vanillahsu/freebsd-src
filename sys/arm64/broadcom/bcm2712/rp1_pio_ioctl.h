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
 * Native FreeBSD ioctl ABI for /dev/pio* (RP1 PIO on Raspberry Pi 5).
 *
 * Matches src/tools/rpi/docs/specs/rp1-pio.md section 3.1:
 *   - Fixed-width integer fields and no embedded pointers for clean ABI.
 *   - Usable from both kernel and userland.
 *   - RP1 firmware mailbox/RPC opcodes remain unverified until rp1_mbox /
 *     rp1_firmware are implemented and checked against upstream RP1 firmware.
 */

#ifndef _RP1_PIO_IOCTL_H_
#define	_RP1_PIO_IOCTL_H_

#include <sys/types.h>
#include <sys/ioccom.h>
#ifndef _KERNEL
#include <stdint.h>
#endif

#define	RP1_PIO_MAX_SM			4
#define	RP1_PIO_MAX_INSTR		32
#define	RP1_PIO_ORIGIN_ANY		(-1)
#define	RP1_PIO_MAX_GPIO		27	/* GPIO 0-27 func 7 ("pio") */
#define	RP1_PIO_DEFAULT_TIMEOUT_MS	100
#define	RP1_PIO_MAX_TIMEOUT_MS		1000

/* Direction flags for rp1_pio_sm_xfer_buf.direction. */
#define	RP1_PIO_XFER_WRITE		0
#define	RP1_PIO_XFER_READ		1
#define	RP1_PIO_MAX_XFER_WORDS		256

/* Capability flags returned in rp1_pio_info.flags. */
#define	RP1_PIO_INFO_FLAG_HW_VERIFIED	(1u << 0)

struct rp1_pio_info {
	uint32_t	fw_version;	/* RP1 firmware version (0 if stub) */
	uint32_t	num_pio;	/* Number of PIO blocks */
	uint32_t	num_sm;		/* State machines per PIO block */
	uint32_t	imem_size;	/* Instruction RAM size in words */
	uint32_t	flags;		/* RP1_PIO_INFO_FLAG_* */
	uint32_t	reserved[3];
};

struct rp1_pio_sm_claim {
	uint32_t	sm;		/* SM index (input/output for unused) */
	uint32_t	reserved;	/* Must be 0 */
};

struct rp1_pio_program {
	uint16_t	length;		/* Instruction count (1..32) */
	int16_t		origin;		/* Preferred offset or ORIGIN_ANY */
	int16_t		offset;		/* Returned loaded offset */
	uint16_t	reserved;	/* Must be 0 */
	uint16_t	instructions[RP1_PIO_MAX_INSTR];
};

struct rp1_pio_remove_program {
	uint16_t	offset;		/* Program offset in instruction RAM */
	uint16_t	length;		/* Instruction count (1..32) */
};

struct rp1_pio_sm_config {
	uint32_t	sm;		/* State machine index (0..3) */
	uint32_t	flags;		/* Reserved, must be 0 */
	uint16_t	clkdiv_int;	/* Clock divider integer part */
	uint16_t	clkdiv_frac;	/* Clock divider fractional part */
	uint8_t		wrap_target;	/* Wrap target instruction offset */
	uint8_t		wrap;		/* Wrap instruction offset */
	uint8_t		in_base;	/* IN pin base */
	uint8_t		in_count;	/* IN pin count */
	uint8_t		out_base;	/* OUT pin base */
	uint8_t		out_count;	/* OUT pin count */
	uint8_t		set_base;	/* SET pin base */
	uint8_t		set_count;	/* SET pin count */
	uint8_t		sideset_base;	/* SIDESET pin base */
	uint8_t		sideset_count;	/* SIDESET pin count */
	uint8_t		in_shiftdir;	/* 0 = left, 1 = right */
	uint8_t		out_shiftdir;	/* 0 = left, 1 = right */
	uint8_t		pull_thresh;	/* Autopull threshold (0..32) */
	uint8_t		push_thresh;	/* Autopush threshold (0..32) */
	uint16_t	reserved[3];	/* Must be 0 */
};

struct rp1_pio_sm_ctrl {
	uint32_t	sm;		/* State machine index (0..3) */
	uint32_t	value;		/* Enable flag, instr, or initial PC */
	uint32_t	mask;		/* Optional mask (0 if unused) */
	uint32_t	timeout_ms;	/* 0 = driver default */
};

struct rp1_pio_sm_fifo {
	uint32_t	sm;		/* State machine index (0..3) */
	uint32_t	timeout_ms;	/* 0 = driver default */
	uint32_t	value;		/* Word to write (PUT) or read (GET) */
	uint32_t	reserved;	/* Must be 0 */
};

struct rp1_pio_sm_xfer_buf {
	uint32_t	sm;		/* State machine index (0..3) */
	uint32_t	direction;	/* RP1_PIO_XFER_WRITE / READ */
	uint32_t	count;		/* Words to transfer (1..MAX) */
	uint32_t	timeout_ms;	/* 0 = driver default */
	uint32_t	words[RP1_PIO_MAX_XFER_WORDS];
};

struct rp1_pio_gpio {
	uint32_t	gpio;		/* GPIO pin number (0..27) */
	uint32_t	value;		/* Pin value / direction (if applicable) */
	uint32_t	reserved[2];	/* Must be 0 */
};

#define	PIO_IOC_GET_INFO	_IOR('O', 0, struct rp1_pio_info)
#define	PIO_IOC_SM_CLAIM	_IOW('O', 1, struct rp1_pio_sm_claim)
#define	PIO_IOC_SM_UNCLAIM	_IOW('O', 2, struct rp1_pio_sm_claim)
#define	PIO_IOC_CLAIM_UNUSED	_IOWR('O', 3, struct rp1_pio_sm_claim)
#define	PIO_IOC_ADD_PROGRAM	_IOWR('O', 4, struct rp1_pio_program)
#define	PIO_IOC_REMOVE_PROGRAM	_IOW('O', 5, struct rp1_pio_remove_program)
#define	PIO_IOC_SM_INIT		_IOW('O', 6, struct rp1_pio_sm_ctrl)
#define	PIO_IOC_SM_CONFIG	_IOW('O', 7, struct rp1_pio_sm_config)
#define	PIO_IOC_SM_SET_ENABLED	_IOW('O', 8, struct rp1_pio_sm_ctrl)
#define	PIO_IOC_SM_RESTART	_IOW('O', 9, struct rp1_pio_sm_ctrl)
#define	PIO_IOC_SM_EXEC		_IOW('O', 10, struct rp1_pio_sm_ctrl)
#define	PIO_IOC_SM_PUT		_IOW('O', 11, struct rp1_pio_sm_fifo)
#define	PIO_IOC_SM_GET		_IOWR('O', 12, struct rp1_pio_sm_fifo)
#define	PIO_IOC_SM_XFER_BUF	_IOWR('O', 13, struct rp1_pio_sm_xfer_buf)
#define	PIO_IOC_GPIO_INIT	_IOW('O', 14, struct rp1_pio_gpio)
#define	PIO_IOC_SM_SET_PINS	_IOW('O', 15, struct rp1_pio_sm_ctrl)
#define	PIO_IOC_SM_SET_PINDIRS	_IOW('O', 16, struct rp1_pio_sm_ctrl)

#endif /* !_RP1_PIO_IOCTL_H_ */
