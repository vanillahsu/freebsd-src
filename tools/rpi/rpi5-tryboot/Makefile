PROG=	tryboot
BINDIR?=/usr/local/bin
MAN=

# Needs no board.
CLEANFILES+=	tryboot_test
check: tryboot_test .PHONY
	./tryboot_test
tryboot_test: tryboot.c
	${CC} ${CFLAGS} -DFAKE -o ${.TARGET} ${.CURDIR}/tryboot.c

.include <bsd.prog.mk>
