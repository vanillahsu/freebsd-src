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
 * BCM2712 IOMMU ("brcm,bcm2712-iommu") and centralized IOMMU cache controller
 * ("brcm,bcm2712-iommuc") bring-up driver for Raspberry Pi 5.
 *
 * Hardware layout reference (from public Linux bcm2712-iommu / bcm2712.dtsi
 * documentation and mailing-list patches):
 * - iommu2@5100 ("brcm,bcm2712-iommu"): 0x1000005100, size 0x80, 4 GiB IOVA
 *   aperture (shared by HEVC decoder and PiSP-BE).
 * - iommuc@5b00 ("brcm,bcm2712-iommuc"): 0x1000005b00, size 0x80, centralized
 *   shared L2 TLB / cache block referenced via DT "cache = <&iommuc>".
 *
 * Register verification status:
 *   VERIFIED from public Linux bcm2712-iommu.c (raspberrypi/linux):
 *     - MMMU_CTRL_OFFSET         = 0x00
 *       - MMMU_CTRL_ENABLE       = (1U << 0)
 *       - MMMU_CTRL_STATS_ENABLE = (1U << 1)
 *       - MMMU_CTRL_TLB_CLEAR    = (1U << 2)
 *       - MMMU_CTRL_CAP_EXCEEDED = (1U << 27)
 *     - MMMU_PT_PA_BASE_OFFSET   = 0x04
 *     - MMMU_STALL_OFFSET        = 0x10
 *     - MMMU_ADDR_CAP_OFFSET     = 0x14
 *       - MMMU_ADDR_CAP_ENABLE   = (1U << 31)
 *       - Address cap unit       = 256 MiB (1ULL << 28)
 *     - MMMU_SHOOT_DOWN_OFFSET   = 0x18
 *     - MMMU_BYPASS_START_OFFSET = 0x1c
 *     - MMMU_BYPASS_END_OFFSET   = 0x20
 *     - MMMU_MISC_OFFSET         = 0x24
 *
 *   UNVERIFIED (do NOT write to hardware until confirmed against the exact
 *   raspberrypi/linux bcm2712-iommu.c / bcm2712-iommu-cache.c source or tested
 *   on real Pi 5 silicon):
 *     - MMMU_CTRL_CAP_EXCEEDED_ABORT_EN exact bit position
 *     - MMMU_PT_PA_BASE physical-address shift
 *     - Exact bit positions for MMMU_SHOOT_DOWN_SHOOTING/_SHOOT,
 *       MMMU_BYPASS_START_ENABLE/_INVERT, MMMU_BYPASS_END_ENABLE,
 *       MMMU_MISC_SINGLE_TABLE
 *     - TLB clear / shootdown polling sequence & timeout
 *     - Illegal / fault address & status registers
 *     - Exact hardware PTE encoding (4 KiB vs 2 MiB, valid/perm/cache bits)
 *     - MMMU_ADDR_CAP_OFFSET exact value/mask encoding for a 4 GiB aperture
 *     - brcm,bcm2712-iommuc (0x1000005b00) control/flush/status register map
 *
 * Because those details are unverified, BCM2712_IOMMU_HW_VERIFIED is 0.
 * When hw.bcm2712_iommu.enable=0 (default), no MMIO resource is mapped or
 * accessed.  When hw.bcm2712_iommu.enable=1, the register block is mapped
 * read-only (no blind register writes), a sparse 2-level software shadow page
 * table is maintained for the 4 GiB aperture, and bcm2712_iommu_flush()
 * returns EOPNOTSUPP.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/sysctl.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm64/broadcom/bcm2712/bcm2712_iommu.h>

/* Set to 1 only after unverified register/PTE layouts are confirmed on Pi 5. */
#define	BCM2712_IOMMU_HW_VERIFIED	0

/*
 * Verified register offsets / bits (public Linux bcm2712-iommu.c).
 */
#define	MMMU_CTRL_OFFSET		0x00
#define	 MMMU_CTRL_ENABLE		(1U << 0)
#define	 MMMU_CTRL_STATS_ENABLE		(1U << 1)
#define	 MMMU_CTRL_TLB_CLEAR		(1U << 2)
#define	 MMMU_CTRL_CAP_EXCEEDED		(1U << 27)
/* UNVERIFIED: exact bit position for MMMU_CTRL_CAP_EXCEEDED_ABORT_EN. */

#define	MMMU_PT_PA_BASE_OFFSET		0x04	/* UNVERIFIED: PA shift */
#define	MMMU_STALL_OFFSET		0x10

#define	MMMU_ADDR_CAP_OFFSET		0x14
#define	 MMMU_ADDR_CAP_ENABLE		(1U << 31)
#define	 MMMU_ADDR_CAP_SHIFT		28	/* 256 MiB granularity */

#define	MMMU_SHOOT_DOWN_OFFSET		0x18	/* UNVERIFIED: bit positions */
#define	MMMU_BYPASS_START_OFFSET	0x1c	/* UNVERIFIED: bit positions */
#define	MMMU_BYPASS_END_OFFSET		0x20	/* UNVERIFIED: bit positions */
#define	MMMU_MISC_OFFSET		0x24	/* UNVERIFIED: bit positions */

/*
 * Unverified register details (intentionally NOT programmed while
 * BCM2712_IOMMU_HW_VERIFIED == 0).
 *
 * - Per-IOMMU MMMU_PT_PA_BASE physical-address shift.
 * - Per-IOMMU TLB clear / shootdown polling sequence & timeout.
 * - Per-IOMMU fault/illegal address status registers (offsets unverified).
 * - Shared IOMMUC cache flush control/status registers (offsets unverified).
 */

/*
 * Sparse 2-level software shadow page table covering the 4 GiB aperture
 * (0x00000000..0xffffffff):
 *   - 1024 L1 entries, each covering 4 MiB (1024 * 4 KiB).
 *   - 1024 L2 entries per L1 slot, each covering one 4 KiB page.
 *   - Shadow L2 entries use 64-bit host-side records so full 64-bit physical
 *     addresses and software protection bits are preserved without guessing
 *     the unverified hardware PTE layout.
 *
 * Hardware PTE format note (UNVERIFIED, BCM2712_IOMMU_HW_VERIFIED == 0):
 *   - Once confirmed against raspberrypi/linux bcm2712-iommu.c / real Pi 5
 *     silicon, add the hardware L1/L2 4-KiB table encoder (page valid bit,
 *     2 MiB vs 4 KiB entry encoding, R/W permission bits, cacheability bits,
 *     and PA shift for MMMU_PT_PA_BASE_OFFSET) behind BCM2712_IOMMU_HW_VERIFIED.
 */
#define	BCM2712_IOMMU_L1_ENTRIES	1024U	/* 4 MiB per L1 entry */
#define	BCM2712_IOMMU_L2_ENTRIES	1024U	/* 4 KiB per L2 entry */
#define	BCM2712_IOMMU_L1_SHIFT		22U
#define	BCM2712_IOMMU_L2_SHIFT		12U
#define	BCM2712_IOMMU_L2_MASK		(BCM2712_IOMMU_L2_ENTRIES - 1U)

/* Software PTE flags (NOT the unverified hardware PTE format). */
#define	BCM2712_IOMMU_SW_VALID		(1ULL << 0)
#define	BCM2712_IOMMU_SW_READ		(1ULL << 1)
#define	BCM2712_IOMMU_SW_WRITE		(1ULL << 2)
#define	BCM2712_IOMMU_SW_PA_MASK	(~((uint64_t)BCM2712_IOMMU_PAGE_SIZE - 1ULL))

enum bcm2712_iommu_role {
	BCM2712_IOMMU_ROLE_NONE = 0,
	BCM2712_IOMMU_ROLE_MMU,		/* "brcm,bcm2712-iommu" */
	BCM2712_IOMMU_ROLE_CACHE,	/* "brcm,bcm2712-iommuc" */
};

struct bcm2712_iommu_softc {
	device_t		dev;
	enum bcm2712_iommu_role	role;
	struct resource		*res;
	struct sysctl_ctx_list	sysctl_ctx;
	struct mtx		mtx;
	bool			enabled;
	bool			ready;
	const char		*state;

	/* MMU-only fields. */
	device_t		cache_dev;
	uint64_t		**l2_tables;	/* [L1_ENTRIES] array of L2 ptrs */
	uint16_t		*l2_used;	/* [L1_ENTRIES] valid entry count */
	vm_paddr_t		l1_phys;	/* Root placeholder table PA */
	void			*l1_virt;	/* 4 KiB zeroed root table */
	uint32_t		ctrl_snapshot;	/* Read-only snapshot at attach */
	uint32_t		cap_snapshot;	/* Read-only snapshot at attach */
	uint64_t		mapped_pages;
	uint64_t		l2_alloc_count;	/* Active allocated L2 tables */
	uint64_t		flush_count;
	bool			warned_unverified_flush;
};

SYSCTL_NODE(_hw, OID_AUTO, bcm2712_iommu, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "BCM2712 IOMMU and IOMMUC");

static int bcm2712_iommu_enable = 0;
SYSCTL_INT(_hw_bcm2712_iommu, OID_AUTO, enable, CTLFLAG_RDTUN,
    &bcm2712_iommu_enable, 0,
    "Enable BCM2712 IOMMU bring-up (0 = do not map or touch hardware)");

static struct ofw_compat_data compat_data[] = {
	{ "brcm,bcm2712-iommu",		BCM2712_IOMMU_ROLE_MMU },
	{ "brcm,bcm2712-iommuc",	BCM2712_IOMMU_ROLE_CACHE },
	{ NULL,				BCM2712_IOMMU_ROLE_NONE }
};

static bool
bcm2712_iommu_is_role(device_t dev, enum bcm2712_iommu_role role)
{
	struct bcm2712_iommu_softc *sc;

	if (dev == NULL || device_get_driver(dev) == NULL)
		return (false);
	if (strcmp(device_get_name(dev), "bcm2712_iommu") != 0)
		return (false);
	sc = device_get_softc(dev);
	return (sc != NULL && sc->role == role && sc->ready);
}

static device_t
bcm2712_iommu_find_by_phandle(phandle_t target, enum bcm2712_iommu_role role)
{
	device_t *devs;
	device_t found;
	devclass_t dc;
	int count, i;

	if (target == 0 || target == (phandle_t)-1)
		return (NULL);

	dc = devclass_find("bcm2712_iommu");
	if (dc == NULL)
		return (NULL);

	devs = NULL;
	count = 0;
	if (devclass_get_devices(dc, &devs, &count) != 0)
		return (NULL);

	found = NULL;
	for (i = 0; i < count; i++) {
		if (!bcm2712_iommu_is_role(devs[i], role))
			continue;
		if (OF_xref_from_node(ofw_bus_get_node(devs[i])) == target) {
			found = devs[i];
			break;
		}
	}
	free(devs, M_TEMP);
	return (found);
}

static device_t
bcm2712_iommu_find_cache(device_t mmu_dev)
{
	pcell_t cell;
	phandle_t node;

	node = ofw_bus_get_node(mmu_dev);
	if (node != 0 && node != (phandle_t)-1 &&
	    OF_getencprop(node, "cache", &cell, sizeof(cell)) == sizeof(cell))
		return (bcm2712_iommu_find_by_phandle((phandle_t)cell,
		    BCM2712_IOMMU_ROLE_CACHE));

	return (NULL);
}

device_t
bcm2712_iommu_find(device_t consumer)
{
	struct bcm2712_iommu_softc *sc;
	device_t iommu;
	pcell_t cells[2];
	phandle_t node;
	ssize_t len;

	if (!bcm2712_iommu_enable || consumer == NULL)
		return (NULL);

	node = ofw_bus_get_node(consumer);
	if (node == 0 || node == (phandle_t)-1)
		return (NULL);

	len = OF_getencprop(node, "iommus", cells, sizeof(cells));
	if (len < (ssize_t)sizeof(cells[0]))
		return (NULL);

	iommu = bcm2712_iommu_find_by_phandle((phandle_t)cells[0],
	    BCM2712_IOMMU_ROLE_MMU);
	if (iommu != NULL) {
		sc = device_get_softc(iommu);
		if (sc->cache_dev == NULL) {
			mtx_lock(&sc->mtx);
			if (sc->cache_dev == NULL)
				sc->cache_dev = bcm2712_iommu_find_cache(iommu);
			mtx_unlock(&sc->mtx);
		}
	}
	return (iommu);
}

static int
bcm2712_iommu_validate_range(uint64_t iova, size_t len)
{
	if (len == 0)
		return (EINVAL);
	if ((iova & (BCM2712_IOMMU_PAGE_SIZE - 1U)) != 0 ||
	    (len & (BCM2712_IOMMU_PAGE_SIZE - 1U)) != 0)
		return (EINVAL);
	if (iova < BCM2712_IOMMU_APERTURE_START ||
	    iova > BCM2712_IOMMU_APERTURE_END ||
	    len > BCM2712_IOMMU_APERTURE_SIZE - iova)
		return (EINVAL);
	return (0);
}

static uint64_t
bcm2712_iommu_sw_pte_encode(vm_paddr_t pa, uint32_t prot)
{
	uint64_t pte;

	pte = ((uint64_t)pa & BCM2712_IOMMU_SW_PA_MASK) |
	    BCM2712_IOMMU_SW_VALID;
	if ((prot & BCM2712_IOMMU_PROT_READ) != 0)
		pte |= BCM2712_IOMMU_SW_READ;
	if ((prot & BCM2712_IOMMU_PROT_WRITE) != 0)
		pte |= BCM2712_IOMMU_SW_WRITE;
	return (pte);
}

/*
 * Allocate or look up an L2 shadow table slot while sc->mtx is held.
 * Drops and re-acquires sc->mtx if a new L2 allocation is needed; returns
 * NULL if the device was detached while unlocked.
 */
static uint64_t *
bcm2712_iommu_l2_get_or_alloc(struct bcm2712_iommu_softc *sc, u_int l1_idx)
{
	uint64_t *l2;

	mtx_assert(&sc->mtx, MA_OWNED);
	if (!sc->ready || sc->l2_tables == NULL || sc->l2_used == NULL)
		return (NULL);

	l2 = sc->l2_tables[l1_idx];
	if (l2 != NULL)
		return (l2);

	mtx_unlock(&sc->mtx);
	l2 = malloc(sizeof(uint64_t) * BCM2712_IOMMU_L2_ENTRIES,
	    M_DEVBUF, M_WAITOK | M_ZERO);
	mtx_lock(&sc->mtx);
	if (!sc->ready || sc->l2_tables == NULL || sc->l2_used == NULL) {
		free(l2, M_DEVBUF);
		return (NULL);
	}
	if (sc->l2_tables[l1_idx] == NULL) {
		sc->l2_tables[l1_idx] = l2;
		sc->l2_alloc_count++;
	} else {
		free(l2, M_DEVBUF);
		l2 = sc->l2_tables[l1_idx];
	}
	return (l2);
}

static void
bcm2712_iommu_l2_maybe_free(struct bcm2712_iommu_softc *sc, u_int l1_idx)
{
	uint64_t *l2;

	mtx_assert(&sc->mtx, MA_OWNED);
	if (sc->l2_used[l1_idx] != 0)
		return;
	l2 = sc->l2_tables[l1_idx];
	if (l2 == NULL)
		return;
	sc->l2_tables[l1_idx] = NULL;
	sc->l2_alloc_count--;
	free(l2, M_DEVBUF);
}

#if BCM2712_IOMMU_HW_VERIFIED
static int
bcm2712_iommu_hw_enable(struct bcm2712_iommu_softc *sc)
{
	/*
	 * Program MMMU_PT_PA_BASE_OFFSET, MMMU_ADDR_CAP_OFFSET,
	 * MMMU_BYPASS_START/END_OFFSET, MMMU_MISC_OFFSET, and
	 * MMMU_CTRL_ENABLE once register shifts and bits are confirmed on Pi 5.
	 */
	(void)sc;
	return (0);
}

static int
bcm2712_iommu_hw_flush(struct bcm2712_iommu_softc *sc)
{
	/*
	 * Program MMMU_CTRL_TLB_CLEAR / MMMU_SHOOT_DOWN_OFFSET and, if
	 * sc->cache_dev != NULL, the shared brcm,bcm2712-iommuc flush sequence
	 * once register offsets and polling timeouts are confirmed on Pi 5.
	 */
	(void)sc;
	return (0);
}
#endif

int
bcm2712_iommu_map_pages(device_t iommu, uint64_t iova, vm_paddr_t pa,
    size_t len, uint32_t prot)
{
	struct bcm2712_iommu_softc *sc;
	uint64_t cur_iova;
	vm_paddr_t cur_pa;
	size_t off;
	u_int l1_idx, l2_idx;
	uint64_t *l2;
	int error;

	if (!bcm2712_iommu_is_role(iommu, BCM2712_IOMMU_ROLE_MMU))
		return (ENXIO);
	error = bcm2712_iommu_validate_range(iova, len);
	if (error != 0)
		return (error);
	if ((pa & (BCM2712_IOMMU_PAGE_SIZE - 1U)) != 0 ||
	    len > (size_t)(UINT64_MAX - (uint64_t)pa))
		return (EINVAL);
	if ((prot & ~(BCM2712_IOMMU_PROT_RW)) != 0)
		return (EINVAL);

	sc = device_get_softc(iommu);
	mtx_lock(&sc->mtx);
	if (!sc->ready || sc->l2_tables == NULL || sc->l2_used == NULL) {
		mtx_unlock(&sc->mtx);
		return (ENXIO);
	}
	for (off = 0; off < len; off += BCM2712_IOMMU_PAGE_SIZE) {
		cur_iova = iova + off;
		cur_pa = pa + off;
		l1_idx = (u_int)(cur_iova >> BCM2712_IOMMU_L1_SHIFT);
		l2_idx = (u_int)((cur_iova >> BCM2712_IOMMU_L2_SHIFT) &
		    BCM2712_IOMMU_L2_MASK);

		l2 = bcm2712_iommu_l2_get_or_alloc(sc, l1_idx);
		if (l2 == NULL) {
			mtx_unlock(&sc->mtx);
			return (ENXIO);
		}

		if ((l2[l2_idx] & BCM2712_IOMMU_SW_VALID) == 0) {
			sc->mapped_pages++;
			sc->l2_used[l1_idx]++;
		}
		l2[l2_idx] = bcm2712_iommu_sw_pte_encode(cur_pa, prot);
	}
	mtx_unlock(&sc->mtx);

#if BCM2712_IOMMU_HW_VERIFIED
	/* Hardware PTE programming and cache flush go here once verified. */
#endif
	return (0);
}

int
bcm2712_iommu_unmap_pages(device_t iommu, uint64_t iova, size_t len)
{
	struct bcm2712_iommu_softc *sc;
	uint64_t cur_iova;
	size_t off;
	u_int l1_idx, l2_idx;
	uint64_t *l2;
	int error;

	if (!bcm2712_iommu_is_role(iommu, BCM2712_IOMMU_ROLE_MMU))
		return (ENXIO);
	error = bcm2712_iommu_validate_range(iova, len);
	if (error != 0)
		return (error);

	sc = device_get_softc(iommu);
	mtx_lock(&sc->mtx);
	if (!sc->ready || sc->l2_tables == NULL || sc->l2_used == NULL) {
		mtx_unlock(&sc->mtx);
		return (ENXIO);
	}
	for (off = 0; off < len; off += BCM2712_IOMMU_PAGE_SIZE) {
		cur_iova = iova + off;
		l1_idx = (u_int)(cur_iova >> BCM2712_IOMMU_L1_SHIFT);
		l2_idx = (u_int)((cur_iova >> BCM2712_IOMMU_L2_SHIFT) &
		    BCM2712_IOMMU_L2_MASK);
		l2 = sc->l2_tables[l1_idx];
		if (l2 == NULL)
			continue;
		if ((l2[l2_idx] & BCM2712_IOMMU_SW_VALID) != 0) {
			l2[l2_idx] = 0;
			sc->mapped_pages--;
			sc->l2_used[l1_idx]--;
			bcm2712_iommu_l2_maybe_free(sc, l1_idx);
		}
	}
	mtx_unlock(&sc->mtx);

#if BCM2712_IOMMU_HW_VERIFIED
	/* Hardware PTE clear and TLB/IOMMUC flush go here once verified. */
#endif
	return (0);
}

int
bcm2712_iommu_flush(device_t iommu)
{
	struct bcm2712_iommu_softc *sc;
#if !BCM2712_IOMMU_HW_VERIFIED
	bool warn;
#endif

	if (!bcm2712_iommu_is_role(iommu, BCM2712_IOMMU_ROLE_MMU))
		return (ENXIO);

	sc = device_get_softc(iommu);
	mtx_lock(&sc->mtx);
	sc->flush_count++;
#if !BCM2712_IOMMU_HW_VERIFIED
	warn = !sc->warned_unverified_flush;
	sc->warned_unverified_flush = true;
#endif
	mtx_unlock(&sc->mtx);

#if BCM2712_IOMMU_HW_VERIFIED
	return (bcm2712_iommu_hw_flush(sc));
#else
	if (warn)
		device_printf(iommu,
		    "hardware TLB/IOMMUC flush skipped (unverified registers)\n");
	return (EOPNOTSUPP);
#endif
}

static int
bcm2712_iommu_probe(device_t dev)
{
	enum bcm2712_iommu_role role;

	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	role = (enum bcm2712_iommu_role)ofw_bus_search_compatible(dev,
	    compat_data)->ocd_data;
	if (role == BCM2712_IOMMU_ROLE_NONE)
		return (ENXIO);

	if (role == BCM2712_IOMMU_ROLE_CACHE)
		device_set_desc(dev, "BCM2712 IOMMU cache controller");
	else
		device_set_desc(dev, "BCM2712 IOMMU");
	return (BUS_PROBE_DEFAULT);
}

static void
bcm2712_iommu_free_tables(struct bcm2712_iommu_softc *sc)
{
	u_int i;

	if (sc->l2_tables != NULL) {
		for (i = 0; i < BCM2712_IOMMU_L1_ENTRIES; i++) {
			if (sc->l2_tables[i] != NULL) {
				free(sc->l2_tables[i], M_DEVBUF);
				sc->l2_tables[i] = NULL;
			}
		}
		free(sc->l2_tables, M_DEVBUF);
		sc->l2_tables = NULL;
	}
	if (sc->l2_used != NULL) {
		free(sc->l2_used, M_DEVBUF);
		sc->l2_used = NULL;
	}
	sc->l2_alloc_count = 0;
	sc->mapped_pages = 0;
	if (sc->l1_virt != NULL) {
		contigfree(sc->l1_virt, BCM2712_IOMMU_PAGE_SIZE, M_DEVBUF);
		sc->l1_virt = NULL;
		sc->l1_phys = 0;
	}
}

static int
bcm2712_iommu_sysctl_state(SYSCTL_HANDLER_ARGS)
{
	struct bcm2712_iommu_softc *sc;

	(void)arg2;
	sc = arg1;
	return (sysctl_handle_string(oidp, __DECONST(char *, sc->state), 0, req));
}

static int
bcm2712_iommu_attach(device_t dev)
{
	struct bcm2712_iommu_softc *sc;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid *tree;
	uint64_t aperture;
	int rid;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->role = (enum bcm2712_iommu_role)ofw_bus_search_compatible(dev,
	    compat_data)->ocd_data;
	sc->enabled = (bcm2712_iommu_enable != 0);
	sc->state = "disabled";
	mtx_init(&sc->mtx, device_get_nameunit(dev), NULL, MTX_DEF);

	sysctl_ctx_init(&sc->sysctl_ctx);
	ctx = &sc->sysctl_ctx;
	tree = device_get_sysctl_tree(dev);
	aperture = BCM2712_IOMMU_APERTURE_SIZE;
	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "state",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    bcm2712_iommu_sysctl_state, "A", "Driver bring-up state");
	SYSCTL_ADD_STRING(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "role",
	    CTLFLAG_RD,
	    __DECONST(char *, sc->role == BCM2712_IOMMU_ROLE_CACHE ?
	    "iommuc" : "iommu"), 0, "Hardware block role");
	SYSCTL_ADD_BOOL(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "enabled",
	    CTLFLAG_RD, &sc->enabled, 0, "Whether IOMMU bring-up is enabled");
	if (sc->role == BCM2712_IOMMU_ROLE_MMU) {
		SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
		    "aperture_size", CTLFLAG_RD, NULL, aperture,
		    "IOVA aperture size in bytes");
		SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
		    "pt_phys", CTLFLAG_RD, &sc->l1_phys, 0,
		    "Root shadow page table physical address");
		SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
		    "mapped_pages", CTLFLAG_RD, &sc->mapped_pages, 0,
		    "Currently mapped 4 KiB pages (software shadow table)");
		SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
		    "l2_alloc_count", CTLFLAG_RD, &sc->l2_alloc_count, 0,
		    "Active allocated L2 shadow page tables");
		SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
		    "flush_count", CTLFLAG_RD, &sc->flush_count, 0,
		    "Number of bcm2712_iommu_flush() calls");
		SYSCTL_ADD_U32(ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
		    "ctrl_snapshot", CTLFLAG_RD, &sc->ctrl_snapshot, 0,
		    "Read-only snapshot of MMMU_CTRL_OFFSET (0x00) at attach");
		SYSCTL_ADD_U32(ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
		    "cap_snapshot", CTLFLAG_RD, &sc->cap_snapshot, 0,
		    "Read-only snapshot of MMMU_ADDR_CAP_OFFSET (0x14)");
	}

	if (!sc->enabled) {
		device_printf(dev, "not enabled, see hw.bcm2712_iommu.enable\n");
		return (0);
	}

	rid = 0;
	sc->res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->res == NULL) {
		device_printf(dev, "cannot map register block\n");
		sc->state = "map_failed";
		return (0);
	}

	if (sc->role == BCM2712_IOMMU_ROLE_CACHE) {
		sc->ready = true;
		sc->state = "cache_ready_ro";
		device_printf(dev,
		    "cache controller mapped (read-only; flush regs unverified)\n");
		return (0);
	}

	/*
	 * Take a read-only snapshot of the two verified register offsets.
	 * Do not write any register until BCM2712_IOMMU_HW_VERIFIED is 1.
	 */
	sc->ctrl_snapshot = bus_read_4(sc->res, MMMU_CTRL_OFFSET);
	sc->cap_snapshot = bus_read_4(sc->res, MMMU_ADDR_CAP_OFFSET);

	sc->l2_tables = malloc(sizeof(uint64_t *) * BCM2712_IOMMU_L1_ENTRIES,
	    M_DEVBUF, M_WAITOK | M_ZERO);
	sc->l2_used = malloc(sizeof(uint16_t) * BCM2712_IOMMU_L1_ENTRIES,
	    M_DEVBUF, M_WAITOK | M_ZERO);
	/*
	 * Keep the L1 page table below 4 GiB until MMMU_PT_PA_BASE shift and
	 * width are verified against upstream Linux and real hardware.
	 */
	sc->l1_virt = contigmalloc(BCM2712_IOMMU_PAGE_SIZE, M_DEVBUF,
	    M_WAITOK | M_ZERO, 0, BUS_SPACE_MAXADDR_32BIT,
	    BCM2712_IOMMU_PAGE_SIZE, 0);
	if (sc->l1_virt == NULL) {
		device_printf(dev, "cannot allocate root page table\n");
		bcm2712_iommu_free_tables(sc);
		bus_release_resource(dev, SYS_RES_MEMORY, 0, sc->res);
		sc->res = NULL;
		sc->state = "pt_alloc_failed";
		return (0);
	}
	sc->l1_phys = vtophys(sc->l1_virt);
	sc->cache_dev = bcm2712_iommu_find_cache(dev);
#if BCM2712_IOMMU_HW_VERIFIED
	if (bcm2712_iommu_hw_enable(sc) != 0) {
		device_printf(dev, "failed to enable IOMMU hardware\n");
		bcm2712_iommu_free_tables(sc);
		bus_release_resource(dev, SYS_RES_MEMORY, 0, sc->res);
		sc->res = NULL;
		sc->state = "hw_enable_failed";
		return (0);
	}
#endif
	sc->ready = true;
	sc->state = BCM2712_IOMMU_HW_VERIFIED ? "ready" : "ready_sw_pt";

	device_printf(dev,
	    "mapped read-only (ctrl=0x%08x cap=0x%08x pt_pa=0x%jx "
	    "cache=%s; hw programming unverified)\n",
	    sc->ctrl_snapshot, sc->cap_snapshot, (uintmax_t)sc->l1_phys,
	    sc->cache_dev != NULL ? device_get_nameunit(sc->cache_dev) : "none");
	return (0);
}

static int
bcm2712_iommu_detach(device_t dev)
{
	struct bcm2712_iommu_softc *sc;

	sc = device_get_softc(dev);
	sysctl_ctx_free(&sc->sysctl_ctx);
	mtx_lock(&sc->mtx);
	sc->ready = false;
	mtx_unlock(&sc->mtx);

	bcm2712_iommu_free_tables(sc);
	if (sc->res != NULL) {
		bus_release_resource(dev, SYS_RES_MEMORY, 0, sc->res);
		sc->res = NULL;
	}
	mtx_destroy(&sc->mtx);
	return (0);
}

static device_method_t bcm2712_iommu_methods[] = {
	DEVMETHOD(device_probe,		bcm2712_iommu_probe),
	DEVMETHOD(device_attach,	bcm2712_iommu_attach),
	DEVMETHOD(device_detach,	bcm2712_iommu_detach),

	DEVMETHOD_END
};

DEFINE_CLASS_0(bcm2712_iommu, bcm2712_iommu_driver, bcm2712_iommu_methods,
    sizeof(struct bcm2712_iommu_softc));
DRIVER_MODULE(bcm2712_iommu, simplebus, bcm2712_iommu_driver, 0, 0);
MODULE_VERSION(bcm2712_iommu, 1);
