# RP1 Cortex-M3 firmware RPC interface of the Raspberry Pi 5.  The kernel
# needs SOC_BRCM_BCM2712.

.PATH:	${SRCTOP}/sys/arm64/broadcom/bcm2712

KMOD=	rp1_firmware
SRCS=	rp1_firmware.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h

.include <bsd.kmod.mk>
