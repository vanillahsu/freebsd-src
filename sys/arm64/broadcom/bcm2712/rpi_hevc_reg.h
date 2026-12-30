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
 * Register definitions for the BCM2712 HEVC / H.265 stateless decoder
 * ("brcm,bcm2712-hevc-dec", "raspberrypi,hevc-dec" / Argon HEVC core).
 *
 * Resource layout verified from boot-rpi5/bcm2712-rpi-5-b.dtb and
 * boot-rpi5/bcm2712d0-rpi-5-b.dtb:
 *   reg[0] "hevc": 0x1000800000, size 0x10000 (64 KiB)
 *   reg[1] "intc": 0x1000840000, size 0x1000  (4 KiB)
 *   interrupts:    GIC_SPI 98, IRQ_TYPE_LEVEL_HIGH
 *   clocks:        firmware_clocks ID 11 ("hevc")
 *
 * Register offsets are cross-referenced against public Linux
 * drivers/media/platform/raspberrypi/hevc_dec/hevc_d_hw.h patches.
 * Each definition is explicitly annotated as:
 *   [VERIFIED]   - Offset confirmed from public Linux hevc_d_hw.h sources.
 *   [UNVERIFIED] - Bitfield position or offset NOT yet verified verbatim
 *                  against upstream hevc_d_hw.h or real Pi 5 hardware.
 *                  Do NOT rely on [UNVERIFIED] bitmasks in production
 *                  register writes without confirming on target silicon.
 */

#ifndef _RPI_HEVC_REG_H_
#define	_RPI_HEVC_REG_H_

/* Resource region sizes (from DTB). */
#define	RPI_HEVC_MAIN_SIZE		0x10000
#define	RPI_HEVC_INTC_SIZE		0x1000

/* Sub-block bases within the "hevc" MMIO region. */
#define	RPI_HEVC_PHASE1_BASE		0x0000	/* [VERIFIED] */
#define	RPI_HEVC_PHASE2_BASE		0x8000	/* [VERIFIED] */

/*
 * Argon Core Interrupt Controller ("intc" region, 0x1000840000).
 */
#define	ARG_IC_ICTRL			0x0000	/* [VERIFIED] ARGON_INTCTRL_ICTRL */
#define	RPI_HEVC_INTC_ICTRL		ARG_IC_ICTRL

/*
 * ARG_IC_ICTRL bit definitions.
 *
 * Verified from public Linux drivers/media/platform/raspberrypi/hevc_dec/
 * hevc_d_hw.h patch snippets:
 *   ACTIVE1 (Phase 1): INT = BIT(0), EDGE = BIT(1), EN = BIT(2)
 *   ACTIVE2 (Phase 2): INT = BIT(4)
 *
 * [UNVERIFIED] ACTIVE2 EDGE and EN bit positions have not yet been verified
 * verbatim against upstream hevc_d_hw.h or real Pi 5 hardware.
 *
 * Clear-status discipline:
 *   When acknowledging interrupts in ARG_IC_ICTRL, mask the value written
 *   back to ARG_IC_ICTRL_ALL_INT_MASK rather than echoing the entire snapshot
 *   so control/enable bits (EDGE/EN) and reserved fields are not altered.
 *   Exact W1C vs. separate-clear semantics MUST be confirmed on real Pi 5
 *   silicon before enabling RPI_HEVC_HW_SUBMIT_VERIFIED.
 */
#define	ARG_IC_ICTRL_ACTIVE1_INT_SET	(1u << 0)	/* [VERIFIED] W1C */
#define	ARG_IC_ICTRL_ACTIVE1_EDGE_SET	(1u << 1)	/* [VERIFIED] */
#define	ARG_IC_ICTRL_ACTIVE1_EN_SET	(1u << 2)	/* [VERIFIED] */
#define	ARG_IC_ICTRL_ACTIVE2_INT_SET	(1u << 4)	/* [VERIFIED] W1C */
#define	ARG_IC_ICTRL_ACTIVE2_EDGE_SET	(1u << 5)	/* [UNVERIFIED] */
#define	ARG_IC_ICTRL_ACTIVE2_EN_SET	(1u << 6)	/* [UNVERIFIED] */
#define	ARG_IC_ICTRL_ALL_INT_MASK	\
	    (ARG_IC_ICTRL_ACTIVE1_INT_SET | ARG_IC_ICTRL_ACTIVE2_INT_SET)

/* Aliases using the RPI_HEVC_INTC_* naming convention. */
#define	RPI_HEVC_INTC_PHASE1_INT	ARG_IC_ICTRL_ACTIVE1_INT_SET
#define	RPI_HEVC_INTC_PHASE2_INT	ARG_IC_ICTRL_ACTIVE2_INT_SET
#define	RPI_HEVC_INTC_PHASE1_EN		ARG_IC_ICTRL_ACTIVE1_EN_SET
#define	RPI_HEVC_INTC_PHASE2_EN		ARG_IC_ICTRL_ACTIVE2_EN_SET

/*
 * Phase 1 registers (CABAC / syntax parsing, "hevc" + 0x0000).
 */
#define	RPI_SPS0			0x0000	/* [VERIFIED] SPS config 0 */
#define	RPI_SPS1			0x0004	/* [VERIFIED] SPS config 1 */
#define	RPI_PPS				0x0008	/* [VERIFIED] PPS config */
#define	RPI_SLICE			0x000c	/* [VERIFIED] Slice config */
#define	RPI_TILESTART			0x0010	/* [VERIFIED] Tile start */
#define	RPI_TILEEND			0x0014	/* [VERIFIED] Tile end */
#define	RPI_SLICESTART			0x0018	/* [VERIFIED] Slice start */
#define	RPI_MODE			0x001c	/* [VERIFIED] Decode mode */
#define	RPI_QP				0x0030	/* [VERIFIED] QP config */
#define	RPI_CONTROL			0x0034	/* [VERIFIED] Control */
#define	RPI_STATUS			0x0038	/* [VERIFIED] Status */
#define	RPI_BFBASE			0x0040	/* [VERIFIED] Bitstream FIFO base */
#define	RPI_CFBASE			0x006c	/* [VERIFIED] Command FIFO base */
#define	RPI_CFNUM			0x0070	/* [VERIFIED] Command FIFO count */
#define	RPI_CFSTATUS			0x0074	/* [VERIFIED] Command FIFO status */

/*
 * Additional known Phase 1 register names from Linux hevc_d_hw.h whose exact
 * offsets have NOT yet been verified verbatim (intentionally left undefined
 * so unverified offsets are not silently written to hardware):
 *   RPI_SLICEC, RPI_BFNUM, RPI_BFCONTROL, RPI_BFSTATUS, RPI_CFGB, RPI_PURST.
 */

/*
 * Known Phase 1 status flags reported by RPI_STATUS in Linux hevc_d_hw.h.
 * [UNVERIFIED] Exact bit positions must be checked against upstream before use.
 */
#define	RPI_HEVC_STATUS_PU_EXHAUSTED	(1u << 0)	/* [UNVERIFIED] */
#define	RPI_HEVC_STATUS_COEFF_EXHAUSTED	(1u << 1)	/* [UNVERIFIED] */

/*
 * Phase 2 registers (reconstruction / MC / deblocking / SAO, "hevc" + 0x8000).
 */
#define	RPI_PURBASE			0x8000	/* [UNVERIFIED] inferred base */
#define	RPI_PURSTRIDE			0x8004	/* [VERIFIED] PU/recon stride */
#define	RPI_COEFFRBASE			0x8008	/* [VERIFIED] Coeff recon base */
#define	RPI_OUTYBASE			0x8018	/* [VERIFIED] Output luma base */
#define	RPI_OUTCBASE			0x8020	/* [VERIFIED] Output chroma base */
#define	RPI_FRAMESIZE			0x802c	/* [VERIFIED] Frame dimensions */
#define	RPI_MVBASE			0x8030	/* [VERIFIED] Motion vector base */

/*
 * Additional known Phase 2 register names from Linux hevc_d_hw.h whose exact
 * offsets have NOT yet been verified verbatim:
 *   RPI_COEFFRSTRIDE, RPI_BE_*.
 */

#endif /* !_RPI_HEVC_REG_H_ */
