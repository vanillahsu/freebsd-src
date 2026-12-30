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

#ifndef _ARM64_BROADCOM_BCM2712_RP1_FIRMWARE_H_
#define	_ARM64_BROADCOM_BCM2712_RP1_FIRMWARE_H_

#include <sys/types.h>

#define	RP1_FW_DEFAULT_TIMEOUT_MS	100
#define	RP1_FW_MAX_TIMEOUT_MS		1000

/*
 * Return true if the RP1 Cortex-M3 firmware RPC channel is attached, enabled,
 * and backed by verified transport support.
 */
bool	rp1_fw_ready(void);

/*
 * Submit a synchronous RPC request to the RP1 Cortex-M3 firmware.
 *
 * Context & locking:
 * - May sleep while holding the internal rp1_firmware sx lock; callers must
 *   not hold MTX_SPIN locks or invoke from interrupt context.
 * - Lock order: consumer sx (e.g. rp1_pio sc->sx) -> rp1_firmware/rp1_mbox sx.
 * - Passes req/resp payloads verbatim without altering cmd/seq/status.
 * - Returns EOPNOTSUPP while RP1_FIRMWARE_HW_VERIFIED is 0 or when the driver
 *   is disabled/unattached.
 */
int	rp1_fw_call(uint32_t cmd, const void *req, size_t req_len,
	    void *resp, size_t resp_len, uint32_t timeout_ms);

#endif /* _ARM64_BROADCOM_BCM2712_RP1_FIRMWARE_H_ */
