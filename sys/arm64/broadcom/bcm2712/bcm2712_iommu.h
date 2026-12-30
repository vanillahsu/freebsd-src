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
 * Kernel client interface for the BCM2712 IOMMU ("brcm,bcm2712-iommu") and
 * shared IOMMU cache controller ("brcm,bcm2712-iommuc") on Raspberry Pi 5.
 *
 * Safety default:
 * - hw.bcm2712_iommu.enable defaults to 0.  While disabled, the driver does
 *   not map or touch any IOMMU or IOMMUC register, and bcm2712_iommu_find()
 *   returns NULL.
 * - Even when enabled, hardware register programming and cache flush remain
 *   guarded by BCM2712_IOMMU_HW_VERIFIED until the unverified register offsets,
 *   bit positions, and PTE encoding are confirmed on real Pi 5 hardware.
 */

#ifndef _BCM2712_IOMMU_H_
#define	_BCM2712_IOMMU_H_

#include <sys/types.h>
#include <sys/bus.h>

#define	BCM2712_IOMMU_PAGE_SIZE		4096U
#define	BCM2712_IOMMU_PAGE_SHIFT	12U
#define	BCM2712_IOMMU_APERTURE_START	0x00000000ULL
#define	BCM2712_IOMMU_APERTURE_END	0xffffffffULL
#define	BCM2712_IOMMU_APERTURE_SIZE	(1ULL << 32)	/* 4 GiB aperture */

/* Protection flags for bcm2712_iommu_map_pages(). */
#define	BCM2712_IOMMU_PROT_READ		(1U << 0)
#define	BCM2712_IOMMU_PROT_WRITE	(1U << 1)
#define	BCM2712_IOMMU_PROT_RW		\
    (BCM2712_IOMMU_PROT_READ | BCM2712_IOMMU_PROT_WRITE)

/*
 * Find the BCM2712 IOMMU instance ("brcm,bcm2712-iommu") bound to consumer
 * via the OFW "iommus" property.  Returns NULL if hw.bcm2712_iommu.enable is 0,
 * if the consumer has no "iommus" reference, or if the referenced IOMMU is not
 * attached and ready.
 */
device_t	bcm2712_iommu_find(device_t consumer);

/*
 * Map [iova, iova + len) -> [pa, pa + len) into the IOMMU translation tables.
 * iova, pa, and len must be multiples of BCM2712_IOMMU_PAGE_SIZE and fit
 * within BCM2712_IOMMU_APERTURE_SIZE.  Returns 0 on success, ENXIO if the
 * IOMMU is disabled/unavailable, EINVAL on bad arguments, or ENOMEM if page
 * table allocation fails.
 */
int		bcm2712_iommu_map_pages(device_t iommu, uint64_t iova,
		    vm_paddr_t pa, size_t len, uint32_t prot);

/*
 * Unmap [iova, iova + len) from the IOMMU translation tables.
 * iova and len must be multiples of BCM2712_IOMMU_PAGE_SIZE and fit within
 * BCM2712_IOMMU_APERTURE_SIZE.
 */
int		bcm2712_iommu_unmap_pages(device_t iommu, uint64_t iova,
		    size_t len);

/*
 * Flush the IOMMU TLB and, if attached, its shared IOMMUC cache.
 * Currently returns EOPNOTSUPP while hardware flush register offsets remain
 * unverified on real Pi 5 silicon.
 */
int		bcm2712_iommu_flush(device_t iommu);

#endif /* !_BCM2712_IOMMU_H_ */
