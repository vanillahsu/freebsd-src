.PATH:	${SRCTOP}/sys/dev/iicbus
KMOD=	reterm_stm32
SRCS=	reterm_stm32.c

SRCS+=	\
	backlight_if.h \
	bus_if.h \
	device_if.h \
	iicbus_if.h \
	opt_platform.h

.if !empty(OPT_FDT)
SRCS+=	ofw_bus_if.h
.endif

.include <bsd.kmod.mk>
