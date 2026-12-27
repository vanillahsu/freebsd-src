PACKAGE=	bluetooth

# The framer and the node's names are shared with ng_h4.
H4DIR=		${SRCTOP}/sys/netgraph/bluetooth/drivers/h4
.PATH:		${H4DIR}
CFLAGS+=	-I${.CURDIR} -I${H4DIR}

PROGS=		rpibtattach rpibtfw rpibtpower rpibtprobe

UART_SRCS=	bthci.c btuart.c btuartline.c btuartutil.c h4frame.c

SRCS.rpibtattach=	rpibtattach.c rpibtlink.c ${UART_SRCS}
LIBADD.rpibtattach=	netgraph util
MAN.rpibtattach=	rpibt.8 rpibtattach.8

SRCS.rpibtfw=	rpibtfw.c btaddr.c btboard.c btbringup.c btbringuptail.c \
		btpatchfile.c btplan.c btwait.c hcd.c ${UART_SRCS}
MAN.rpibtfw=	rpibtfw.8

SRCS.rpibtpower=	rpibtpower.c btwait.c
LIBADD.rpibtpower=	gpio
MAN.rpibtpower=	rpibtpower.8

SRCS.rpibtprobe=	rpibtprobe.c btaddr.c btwait.c hcd.c ${UART_SRCS}
MAN.rpibtprobe=	rpibtprobe.8

.include <bsd.progs.mk>
