PROG=	rp1cam
SRCS=	rp1cam.c camera.c convert.c
BINDIR?=/usr/local/bin
MAN=

LIBADD=	m

# rp1view needs Wayland: tools/rpi/rpi5-desktop/build-rp1view.sh makes it.

# Test of the conversion, needs no camera.
CLEANFILES+=	convert_test
check: convert_test .PHONY
	./convert_test
convert_test: convert_test.c convert.c convert.h
	${CC} ${CFLAGS} -o ${.TARGET} ${.CURDIR}/convert_test.c \
	    ${.CURDIR}/convert.c -lm

.include <bsd.prog.mk>
