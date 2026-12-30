# RP1 mailbox transport of the Raspberry Pi 5.  The kernel needs
# SOC_BRCM_BCM2712.

.PATH:	${SRCTOP}/sys/arm64/broadcom/bcm2712

KMOD=	rp1_mbox
SRCS=	rp1_mbox.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h

.include <bsd.kmod.mk>
