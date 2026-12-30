# PiSP Back End ISP of the BCM2712 (Raspberry Pi 5).  The kernel needs
# SOC_BRCM_BCM2712.

.PATH:	${SRCTOP}/sys/arm64/broadcom/bcm2712

KMOD=	rpi_pisp
SRCS=	rpi_pisp.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h

.include <bsd.kmod.mk>
