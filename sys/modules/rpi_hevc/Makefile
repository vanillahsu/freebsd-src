# HEVC decoder of the BCM2712 (Raspberry Pi 5).  The kernel needs
# SOC_BRCM_BCM2712.

.PATH:	${SRCTOP}/sys/arm64/broadcom/bcm2712

KMOD=	rpi_hevc
SRCS=	rpi_hevc.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h

.include <bsd.kmod.mk>
