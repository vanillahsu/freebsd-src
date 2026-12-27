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
 * UARTs of the RP1 (Raspberry Pi 5).  These are PL011 with clocks that have to
 * be turned on first.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/module.h>

#include <machine/bus.h>

#include <dev/clk/clk.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/uart/uart.h>
#include <dev/uart/uart_bus.h>

/* Registers are 32 bits wide, and one of these apart. */
#define	RP1_UART_REGSHIFT	2
#define	RP1_UART_IOWIDTH	4

#define	RP1_UART_NCLKS		2

static void
rp1_uart_release_clocks(clk_t *clks)
{
	int i;

	/* This also takes back our clk_enable(). */
	for (i = 0; i < RP1_UART_NCLKS; i++) {
		if (clks[i] != NULL)
			clk_release(clks[i]);
	}
}

/* The first clock is for the baud rate, the optional second for the bus. */
static int
rp1_uart_enable_clocks(device_t dev, clk_t *clks, uint64_t *freq)
{
	int error, i;

	for (i = 0; i < RP1_UART_NCLKS; i++) {
		clks[i] = NULL;
		error = clk_get_by_ofw_index(dev, 0, i, &clks[i]);
		if (error != 0) {
			clks[i] = NULL;
			if (i > 0)
				break;
		}
		if (error == 0)
			error = clk_enable(clks[i]);
		if (error == 0 && i == 0) {
			error = clk_get_freq(clks[i], freq);
			if (error == 0 && *freq == 0)
				error = ENXIO;
		}
		if (error != 0) {
			device_printf(dev, "cannot enable clock %d\n", i);
			rp1_uart_release_clocks(clks);
			return (ENXIO);
		}
	}
	return (0);
}

static int
rp1_uart_probe(device_t dev)
{
	struct uart_softc *sc;
	clk_t clks[RP1_UART_NCLKS] = { NULL, NULL };
	uint64_t freq;
	int error;

	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "arm,pl011-axi"))
		return (ENXIO);
	/* The ID registers are beyond the end of the registers. */
	if (!OF_hasprop(ofw_bus_get_node(dev), "arm,primecell-periphid"))
		return (ENXIO);

	error = rp1_uart_enable_clocks(dev, clks, &freq);
	if (error != 0)
		return (error);

	sc = device_get_softc(dev);
	sc->sc_class = &uart_pl011_class;
	device_set_desc(dev, "RP1 UART");
	error = uart_bus_probe(dev, RP1_UART_REGSHIFT, RP1_UART_IOWIDTH, freq,
	    0, 0, 0);
	/* Otherwise the clocks stay on for good. */
	if (error > 0)
		rp1_uart_release_clocks(clks);
	return (error);
}

static device_method_t rp1_uart_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		rp1_uart_probe),
	DEVMETHOD(device_attach,	uart_bus_attach),
	DEVMETHOD(device_detach,	uart_bus_detach),
	DEVMETHOD_END
};

static driver_t rp1_uart_driver = {
	uart_driver_name,
	rp1_uart_methods,
	sizeof(struct uart_softc),
};
DRIVER_MODULE(rp1_uart, simplebus, rp1_uart_driver, 0, 0);
