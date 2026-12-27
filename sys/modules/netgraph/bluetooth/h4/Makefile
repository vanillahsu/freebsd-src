.PATH: ${SRCTOP}/sys/netgraph/bluetooth/drivers/h4

CFLAGS+=	-I${SRCTOP}/sys/netgraph/bluetooth/drivers/h4

KMOD=	ng_h4
SRCS=	ng_h4.c ng_h4_data.c ng_h4_msg.c h4frame.c

.include <bsd.kmod.mk>
