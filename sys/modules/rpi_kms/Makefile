# Display device on the framebuffer of the firmware (Raspberry Pi 5).

.PATH:	${SRCTOP}/sys/arm64/broadcom/bcm2712

KMOD=	rpi_kms
SRCS=	rpi_kms.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h

.include <bsd.kmod.mk>
