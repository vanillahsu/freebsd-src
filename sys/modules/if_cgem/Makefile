.PATH: ${SRCTOP}/sys/dev/cadence

KMOD=	if_cgem
SRCS=	if_cgem.c
SRCS+=	bus_if.h device_if.h gpio_if.h gpiobus_if.h miibus_if.h ofw_bus_if.h \
	opt_platform.h

.include <bsd.kmod.mk>
