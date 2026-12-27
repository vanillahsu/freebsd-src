/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * The UART of the Bluetooth module on the BCM2712 (Raspberry Pi 5).
 *
 * This is a 16550 with 32 bit wide registers and a fixed clock.  As the
 * upstream device tree does not tell so, these are the defaults of the class;
 * the properties of the vendor's one override them.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>

#include <machine/bus.h>

#include <dev/ic/ns16550.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/uart/uart.h>
#include <dev/uart/uart_bus.h>
#include <dev/uart/uart_cpu.h>
#include <dev/uart/uart_cpu_fdt.h>
#include <dev/uart/uart_dev_ns8250.h>

#include "uart_if.h"

#define	BCM7271_UART_CLOCK	96000000

/* Automatic RTS and CTS; ns8250(4) takes this bit for an unknown device. */
#define	MCR_AFE			0x20

static int
bcm2712_uart_probe(struct uart_softc *sc)
{
	struct uart_bas *bas;
	uint8_t mcr;

	bas = &sc->sc_bas;
	/* The firmware may leave a mode that ns8250_bus_probe() rejects. */
	mcr = uart_getreg(bas, REG_MCR);
	if ((mcr & (MCR_PRESCALE | MCR_AFE)) != 0) {
		uart_setreg(bas, REG_MCR, mcr & ~(MCR_PRESCALE | MCR_AFE));
		uart_barrier(bas);
	}
	return (ns8250_bus_probe(sc));
}

static int
bcm2712_uart_attach(struct uart_softc *sc)
{
	int error;

	error = ns8250_bus_attach(sc);
	if (error != 0)
		return (error);

	/*
	 * One bit enables both directions, so only announce the output one.
	 * uart(4) then goes on to drop RTS when the tty is full.
	 */
	sc->sc_hwiflow = 0;
	sc->sc_hwoflow = ofw_bus_has_prop(sc->sc_dev, "uart-has-rtscts");
	return (0);
}

static int
bcm2712_uart_ioctl(struct uart_softc *sc, int request, intptr_t data)
{
	struct ns8250_softc *ns8250;

	switch (request) {
	case UART_IOCTL_IFLOW:
		return (EINVAL);
	case UART_IOCTL_OFLOW:
		/* There is no EFR register as in the 16650. */
		ns8250 = (struct ns8250_softc *)sc;
		uart_lock(sc->sc_hwmtx);
		if (data != 0)
			ns8250->mcr |= MCR_AFE;
		else
			ns8250->mcr &= ~MCR_AFE;
		uart_setreg(&sc->sc_bas, REG_MCR, ns8250->mcr);
		uart_barrier(&sc->sc_bas);
		uart_unlock(sc->sc_hwmtx);
		return (0);
	default:
		return (ns8250_bus_ioctl(sc, request, data));
	}
}

static kobj_method_t bcm2712_uart_methods[] = {
	KOBJMETHOD(uart_probe,		bcm2712_uart_probe),
	KOBJMETHOD(uart_attach,		bcm2712_uart_attach),
	KOBJMETHOD(uart_detach,		ns8250_bus_detach),
	KOBJMETHOD(uart_flush,		ns8250_bus_flush),
	KOBJMETHOD(uart_getsig,		ns8250_bus_getsig),
	KOBJMETHOD(uart_ioctl,		bcm2712_uart_ioctl),
	KOBJMETHOD(uart_ipend,		ns8250_bus_ipend),
	KOBJMETHOD(uart_param,		ns8250_bus_param),
	KOBJMETHOD(uart_receive,	ns8250_bus_receive),
	KOBJMETHOD(uart_setsig,		ns8250_bus_setsig),
	KOBJMETHOD(uart_transmit,	ns8250_bus_transmit),
	KOBJMETHOD(uart_txbusy,		ns8250_bus_txbusy),
	KOBJMETHOD(uart_grab,		ns8250_bus_grab),
	KOBJMETHOD(uart_ungrab,		ns8250_bus_ungrab),
	KOBJMETHOD_END
};

static struct uart_class bcm2712_uart_class = {
	"bcm7271",
	bcm2712_uart_methods,
	sizeof(struct ns8250_softc),
	.uc_ops = &uart_ns8250_ops,
	.uc_range = 8,
	.uc_rclk = BCM7271_UART_CLOCK,
	.uc_rshift = 2,
	.uc_riowidth = 4,
};

static struct ofw_compat_data compat_data[] = {
	{ "brcm,bcm7271-uart",	(uintptr_t)&bcm2712_uart_class },
	{ NULL,			0 }
};
UART_FDT_CLASS_AND_DEVICE(compat_data);
