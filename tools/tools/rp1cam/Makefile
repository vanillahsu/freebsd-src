PROG=	rp1cam
SRCS=	rp1cam.c convert.c
BINDIR?=/usr/local/bin
MAN=

LIBADD=	m

# Test of the conversion, needs no camera.
CLEANFILES+=	convert_test
check: convert_test .PHONY
	./convert_test
convert_test: convert_test.c convert.c convert.h
	${CC} ${CFLAGS} -o ${.TARGET} ${.CURDIR}/convert_test.c \
	    ${.CURDIR}/convert.c -lm

.include <bsd.prog.mk>
