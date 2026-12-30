.PATH:	${SRCTOP}/sys/dev/iicbus/sensor
KMOD=	lis3dh
SRCS=	lis3dh.c

SRCS+=	\
	bus_if.h \
	device_if.h \
	iicbus_if.h \
	opt_platform.h

.if !empty(OPT_FDT)
SRCS+=	ofw_bus_if.h
.endif

.include <bsd.kmod.mk>
