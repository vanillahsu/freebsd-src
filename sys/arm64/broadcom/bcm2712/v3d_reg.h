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
 * Registers of the V3D 7.1, the GPU of the BCM2712.  Only what the driver uses.
 */

#ifndef _V3D_REG_H_
#define	_V3D_REG_H_

/* Hub */
#define	V3D_HUB_UIFCFG		0x0004
#define	V3D_HUB_IDENT1		0x000c
#define	 V3D_HUB_IDENT1_TVER(x)	((x) & 0xf)
#define	 V3D_HUB_IDENT1_REV(x)	(((x) >> 4) & 0xf)
#define	 V3D_HUB_IDENT1_NCORES(x) (((x) >> 8) & 0xf)
#define	V3D_HUB_IDENT2		0x0010
#define	V3D_HUB_IDENT3		0x0014
#define	 V3D_HUB_IDENT3_IPREV(x) (((x) >> 8) & 0xff)

/* The interrupt registers are at the same offsets in the hub and the core. */
#define	V3D_INT_STS		0x0050
#define	V3D_INT_CLR		0x0058
#define	V3D_INT_MSK_SET		0x0060	/* 1 = mask */
#define	V3D_INT_MSK_CLR		0x0064	/* 1 = unmask */

#define	V3D_HUB_INT_TFUC	(1u << 1)	/* TFU conversion complete */
#define	V3D_HUB_INT_MMU_CAP	(1u << 3)	/* Address above the limit */
#define	V3D_HUB_INT_MMU_PTI	(1u << 4)	/* Invalid page table entry */
#define	V3D_HUB_INT_MMU_WRV	(1u << 5)	/* Write to a read-only page */
#define	V3D_HUB_INT_GMPV	(1u << 6)	/* Memory protection */
#define	V3D_HUB_INT_MMU		(V3D_HUB_INT_MMU_CAP |			\
				    V3D_HUB_INT_MMU_PTI | V3D_HUB_INT_MMU_WRV)
#define	V3D_HUB_INT_ALL		(V3D_HUB_INT_MMU | V3D_HUB_INT_TFUC |	\
				    V3D_HUB_INT_GMPV)

#define	V3D_GMP_STATUS		0x0600
#define	 V3D_GMP_STATUS_BUSY	0x7f7f0008	/* Writes, reads, set-up */
#define	V3D_GMP_CFG		0x0604
#define	 V3D_GMP_CFG_STOP_REQ	(1u << 1)

/* Texture Formatting Unit (TFU), V3D 7.1 hub offsets. */
#define	V3D_TFU_CS		0x0700
#define	 V3D_TFU_CS_BUSY	(1u << 0)
#define	 V3D_TFU_CS_TFURST	(1u << 31)
#define	V3D_TFU_ICFG		0x0708
#define	 V3D_TFU_ICFG_IOC	(1u << 0)	/* Interrupt on completion */
#define	V3D_TFU_IIA		0x070c	/* Input image address */
#define	V3D_TFU_ICA		0x0710	/* Input chroma address */
#define	V3D_TFU_IIS		0x0714	/* Input image stride */
#define	V3D_TFU_IUA		0x0718	/* Input image U-plane address */
#define	V3D_V7_TFU_IOC		0x071c	/* Image output config (V3D 7.x) */
#define	V3D_TFU_IOA		0x0720	/* Output image address */
#define	V3D_TFU_IOS		0x0724	/* Image output size */
#define	V3D_TFU_COEF0		0x0728
#define	V3D_TFU_COEF1		0x072c
#define	V3D_TFU_COEF2		0x0730
#define	V3D_TFU_COEF3		0x0734
/*
 * Offset 0x0704 and any V3D 7.1 TFU status/CRC offsets beyond 0x0734 are
 * unverified on BCM2712 hardware and omitted intentionally.
 */

#define	V3D_MMUC_CONTROL	0x1000
#define	 V3D_MMUC_ENABLE	(1u << 0)
#define	 V3D_MMUC_FLUSH		(1u << 1)
#define	 V3D_MMUC_FLUSHING	(1u << 2)
#define	V3D_MMU_CTL		0x1200
#define	 V3D_MMU_CTL_ENABLE	(1u << 0)
#define	 V3D_MMU_CTL_TLB_CLEAR	(1u << 2)
#define	 V3D_MMU_CTL_TLB_CLEARING (1u << 7)
#define	 V3D_MMU_CTL_WRV_INT	(1u << 10)
#define	 V3D_MMU_CTL_WRV_ABORT	(1u << 11)
#define	 V3D_MMU_CTL_PTI_ENABLE	(1u << 16)
#define	 V3D_MMU_CTL_PTI_INT	(1u << 18)
#define	 V3D_MMU_CTL_PTI_ABORT	(1u << 19)
#define	 V3D_MMU_CTL_CAP_INT	(1u << 25)
#define	 V3D_MMU_CTL_CAP_ABORT	(1u << 26)
#define	V3D_MMU_PT_PA_BASE	0x1204
#define	V3D_MMU_VIO_ID		0x122c
#define	 V3D_MMU_VIO_ID_AXI(x)	((x) & 0x7f)
#define	V3D_MMU_ILLEGAL_ADDR	0x1230
#define	 V3D_MMU_ILLEGAL_ADDR_ENABLE (1u << 31)
#define	V3D_MMU_VIO_ADDR	0x1234
#define	V3D_MMU_DEBUG_INFO	0x1238
#define	 V3D_MMU_DEBUG_INFO_VA_BITS(x) (30 + (((x) >> 4) & 0xf))
#define	 V3D_MMU_DEBUG_INFO_PA_BITS(x) (30 + (((x) >> 8) & 0xf))

/* One flat table of 32-bit entries, for an address space of 4 GB. */
#define	V3D_MMU_PAGE_SHIFT	12
#define	V3D_MMU_TABLE_SIZE	(4 * 1024 * 1024)
#define	V3D_MMU_PTE_PA_BITS	36
#define	 V3D_MMU_PTE_VALID	(1u << 28)
#define	 V3D_MMU_PTE_WRITEABLE	(1u << 29)

/* Core */
#define	V3D_CTL_IDENT0		0x0000
#define	V3D_CTL_IDENT1		0x0004
#define	V3D_CTL_IDENT2		0x0008
#define	V3D_CTL_SLCACTL		0x0024
#define	 V3D_SLCACTL_ALL	0x0f0f0f0f
#define	V3D_CTL_L2TCACTL	0x0030
#define	 V3D_L2TCACTL_FLUSHING	(1u << 0)	/* Also starts it */
#define	 V3D_L2TCACTL_FLUSH	(0u << 1)
#define	 V3D_L2TCACTL_CLEAN	(2u << 1)
#define	 V3D_L2TCACTL_TMUWCF	(1u << 8)	/* TMU write combiner */
#define	V3D_CTL_L2TFLSTA	0x0034
#define	V3D_CTL_L2TFLEND	0x0038
/* Command lists.  Thread 0 is the binner, 1 the renderer. */
#define	V3D_CLE_CTCS(n)		(0x0100 + 4 * (n))
#define	V3D_CLE_CTCA(n)		(0x0110 + 4 * (n))	/* Current address */
#define	V3D_CLE_CTRA(n)		(0x0118 + 4 * (n))	/* Return address */
#define	V3D_CLE_CT0QTS		0x015c	/* Tile state */
#define	 V3D_CLE_CT0QTS_ENABLE	(1u << 1)
#define	V3D_CLE_CTQBA(n)	(0x0160 + 4 * (n))	/* Start */
#define	V3D_CLE_CTQEA(n)	(0x0168 + 4 * (n))	/* End, starts it */
#define	V3D_CLE_CT0QMA		0x0170	/* Memory for the tile lists */
#define	V3D_CLE_CT0QMS		0x0174	/* Its size */
/* More memory for the binner, asked for with V3D_CORE_INT_OUTOMEM */
#define	V3D_PTB_BPOA		0x0308	/* Address */
#define	V3D_PTB_BPOS		0x030c	/* Size, gives it to the binner */
/* Compute dispatches.  A new one is queued, the current ones are read-only. */
#define	V3D_CSD_STATUS		0x0900
#define	V3D_CSD_QUEUED_CFG(n)	(0x0930 + 4 * (n))	/* 0 starts it */
#define	 V3D_CSD_CFG012_WGS(x)	((x) << 16)	/* Workgroups in x, y, z */
#define	 V3D_CSD_CFG3_BATCHES_PER_SG_M1(x) ((x) << 12)
#define	 V3D_CSD_CFG3_WGS_PER_SG(x) ((x) << 8)
#define	 V3D_CSD_CFG3_WG_SIZE(x) (x)
/* 4: number of batches, 5: program, 6: uniforms, 7: not used */
#define	 V3D_CSD_CFG5_PROPAGATE_NANS (1u << 2)
#define	V3D_CSD_CURRENT_CFG(n)	(0x0958 + 4 * (n))
#define	V3D_ERR_STAT		0x0f20

#define	V3D_CORE_INT_FRDONE	(1u << 0)
#define	V3D_CORE_INT_FLDONE	(1u << 1)
#define	V3D_CORE_INT_OUTOMEM	(1u << 2)
#define	V3D_CORE_INT_CSDDONE	(1u << 6)
#define	V3D_CORE_INT_ALL	(V3D_CORE_INT_FRDONE | V3D_CORE_INT_FLDONE | \
				    V3D_CORE_INT_OUTOMEM | V3D_CORE_INT_CSDDONE)

/* State management (SMS).  Both registers have the same layout. */
#define	V3D_SMS_REE_CS		0x0000
#define	V3D_SMS_TEE_CS		0x0400
#define	 V3D_SMS_CS_STATE	0xf
#define	  V3D_SMS_IDLE		0x0
#define	  V3D_SMS_POWER_OFF	0xd
#define	 V3D_SMS_CS_RESET	0x4	/* Request, if written to the state */
/* 0xa: isolating for the reset, 0xb: resetting */
#define	 V3D_SMS_CS_RESETTING_MASK 0xe
#define	 V3D_SMS_CS_RESETTING	0xa
#define	 V3D_SMS_CS_CLR_POWER_OFF (1u << 29)
#define	 V3D_SMS_CS_POWER_OFF	(1u << 30)

#endif /* !_V3D_REG_H_ */
