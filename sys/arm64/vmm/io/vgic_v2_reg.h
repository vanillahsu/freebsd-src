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

#ifndef _VMM_IO_VGIC_V2_REG_H_
#define	_VMM_IO_VGIC_V2_REG_H_

/*
 * ARM GICv2 Virtualization Extensions (GICH_*) MMIO registers.
 * Used by vgic_v2.c on hosts such as BCM2712 (ARM GIC-400).
 */
#define	GICH_HCR		0x000
#define	 GICH_HCR_EN		(1U << 0)
#define	 GICH_HCR_UIE		(1U << 1)
#define	 GICH_HCR_LRENPIE	(1U << 2)
#define	 GICH_HCR_NPIE		(1U << 3)
#define	 GICH_HCR_VGRP0EIE	(1U << 4)
#define	 GICH_HCR_VGRP0DIE	(1U << 5)
#define	 GICH_HCR_VGRP1EIE	(1U << 6)
#define	 GICH_HCR_VGRP1DIE	(1U << 7)
#define	 GICH_HCR_EOICOUNT_SH	27
#define	 GICH_HCR_EOICOUNT_MASK	(0x1fU << GICH_HCR_EOICOUNT_SH)

#define	GICH_VTR		0x004
#define	 GICH_VTR_LISTREGS_MASK	0x3fU
#define	 GICH_VTR_PREBITS_SH	26
#define	 GICH_VTR_PREBITS_MASK	(0x7U << GICH_VTR_PREBITS_SH)
#define	 GICH_VTR_PRIBITS_SH	29
#define	 GICH_VTR_PRIBITS_MASK	(0x7U << GICH_VTR_PRIBITS_SH)

#define	GICH_VMCR		0x008
#define	 GICH_VMCR_ENGRP0	(1U << 0)
#define	 GICH_VMCR_ENGRP1	(1U << 1)
#define	 GICH_VMCR_ACKCTL	(1U << 2)
#define	 GICH_VMCR_FIQEN	(1U << 3)
#define	 GICH_VMCR_CBPR		(1U << 4)
#define	 GICH_VMCR_EOIM		(1U << 9)
#define	 GICH_VMCR_BPR1_SH	18
#define	 GICH_VMCR_BPR0_SH	21
#define	 GICH_VMCR_PMR_SH	24
#define	 GICH_VMCR_PMR_MASK	(0xffU << GICH_VMCR_PMR_SH)

#define	GICH_MISR		0x010
#define	 GICH_MISR_EOI		(1U << 0)
#define	 GICH_MISR_U		(1U << 1)
#define	 GICH_MISR_LRENP	(1U << 2)
#define	 GICH_MISR_NP		(1U << 3)
#define	 GICH_MISR_VGRP0E	(1U << 4)
#define	 GICH_MISR_VGRP0D	(1U << 5)
#define	 GICH_MISR_VGRP1E	(1U << 6)
#define	 GICH_MISR_VGRP1D	(1U << 7)

#define	GICH_EISR0		0x020
#define	GICH_ELSR0		0x030
#define	GICH_APR		0x0f0
#define	GICH_LR(n)		(0x100 + 4 * (n))

#define	GICH_LR_VID_MASK	0x3ffU
#define	GICH_LR_CPUID_SH	10
#define	GICH_LR_CPUID_MASK	(0x7U << GICH_LR_CPUID_SH)
#define	GICH_LR_PID_SH		10
#define	GICH_LR_PID_MASK	(0x3ffU << GICH_LR_PID_SH)
#define	GICH_LR_EOI		(1U << 19)
#define	GICH_LR_PRIO_SH		23
#define	GICH_LR_PRIO_MASK	(0x1fU << GICH_LR_PRIO_SH)
#define	GICH_LR_STATE_SH	28
#define	GICH_LR_STATE_INVALID	(0U << GICH_LR_STATE_SH)
#define	GICH_LR_STATE_PENDING	(1U << GICH_LR_STATE_SH)
#define	GICH_LR_STATE_ACTIVE	(2U << GICH_LR_STATE_SH)
#define	GICH_LR_STATE_PEND_ACT	(3U << GICH_LR_STATE_SH)
#define	GICH_LR_STATE_MASK	(3U << GICH_LR_STATE_SH)
#define	GICH_LR_GRP1		(1U << 30)
#define	GICH_LR_HW		(1U << 31)

#define	VGIC_V2_MAX_CPUS	8
#define	VGIC_V2_NIRQS		256

/* Guest GICD_* registers */
#define	VGIC_V2_GICD_CTLR	0x000
#define	VGIC_V2_GICD_TYPER	0x004
#define	VGIC_V2_GICD_IIDR	0x008
#define	VGIC_V2_GICD_IGROUPR	0x080
#define	VGIC_V2_GICD_ISENABLER	0x100
#define	VGIC_V2_GICD_ICENABLER	0x180
#define	VGIC_V2_GICD_ISPENDR	0x200
#define	VGIC_V2_GICD_ICPENDR	0x280
#define	VGIC_V2_GICD_ISACTIVER	0x300
#define	VGIC_V2_GICD_ICACTIVER	0x380
#define	VGIC_V2_GICD_IPRIORITYR	0x400
#define	VGIC_V2_GICD_ITARGETSR	0x800
#define	VGIC_V2_GICD_ICFGR	0xc00
#define	VGIC_V2_GICC_DIR	0x1000

#define	VGIC_V2_GICD_SGIR	0xf00
#define	 VGIC_V2_SGIR_LIST_SH	16
#define	 VGIC_V2_SGIR_LIST_MASK	(0xffU << VGIC_V2_SGIR_LIST_SH)
#define	 VGIC_V2_SGIR_FILT_SH	24
#define	 VGIC_V2_SGIR_FILT_MASK	(0x3U << VGIC_V2_SGIR_FILT_SH)
#define	VGIC_V2_GICD_CPENDSGIR	0xf10
#define	VGIC_V2_GICD_SPENDSGIR	0xf20
#define	VGIC_V2_GICD_PIDR2	0xfe8

#endif /* _VMM_IO_VGIC_V2_REG_H_ */
