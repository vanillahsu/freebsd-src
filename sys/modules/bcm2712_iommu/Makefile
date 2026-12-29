# BCM2712 IOMMU ("brcm,bcm2712-iommu") and shared IOMMU cache controller
# ("brcm,bcm2712-iommuc") for Raspberry Pi 5.  The kernel needs
# SOC_BRCM_BCM2712.

.PATH:	${SRCTOP}/sys/arm64/broadcom/bcm2712

KMOD=	bcm2712_iommu
SRCS=	bcm2712_iommu.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h

EXPORT_SYMS=	bcm2712_iommu_find
EXPORT_SYMS+=	bcm2712_iommu_map_pages
EXPORT_SYMS+=	bcm2712_iommu_unmap_pages
EXPORT_SYMS+=	bcm2712_iommu_flush

.include <bsd.kmod.mk>
