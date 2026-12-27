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
 * DesignWare APB SSI, an SPI controller.
 *
 * The controller deasserts its own chip selects whenever the transmit FIFO
 * runs empty, and there is no way to notice that reliably.  Transfers that
 * don't fit into the FIFO, and those that leave the chip selected, are only
 * supported with GPIO chip selects therefore.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/gpio.h>
#include <sys/kdb.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rman.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/clk/clk.h>
#include <dev/gpio/gpiobusvar.h>
#include <dev/gpio/gpiobus_internal.h>
#include <dev/hwreset/hwreset.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/spibus/spi.h>
#include <dev/spibus/spibusvar.h>

#include "gpio_if.h"
#include "spibus_if.h"

#define	DW_SPI_CTRLR0		0x00
#define	 CTRLR0_DFS_MASK	0x0000000f
#define	 CTRLR0_DFS_8BIT	(8 - 1)
#define	 CTRLR0_SCPHA		(1 << 6)
#define	 CTRLR0_SCPOL		(1 << 7)
#define	 CTRLR0_DFS32_SHIFT	16
#define	DW_SPI_SSIENR		0x08
#define	DW_SPI_SER		0x10
#define	DW_SPI_BAUDR		0x14
#define	 BAUDR_MIN		2
#define	 BAUDR_MAX		65534
#define	DW_SPI_TXFTLR		0x18
#define	DW_SPI_RXFTLR		0x1c
#define	DW_SPI_RXFLR		0x24
#define	DW_SPI_SR		0x28
#define	 SR_BUSY		(1 << 0)
#define	DW_SPI_IMR		0x2c
#define	 INT_RXF		(1 << 4)
#define	DW_SPI_ICR		0x48
#define	DW_SPI_DR		0x60

/* Flag of GPIO specifiers, as used by gpio_pin_set_active(). */
#define	GPIO_ACTIVE_LOW		1

#define	DW_SPI_MAX_CS		4
#define	DW_SPI_MAX_FIFO		256
#define	DW_SPI_DEFAULT_CLOCK	1000000
/*
 * The next possible frequency is 100 MHz, where received data may be late by a
 * bit without a sample delay.
 */
#define	DW_SPI_RP1_MAX_CLOCK	50000000

struct dw_spi_softc {
	device_t		dev;
	struct resource		*res[2];
	void			*cookie;
	struct mtx		mtx;
	clk_t			clk;
	hwreset_array_t		resets;
	uint64_t		clk_freq;
	uint32_t		max_clock;	/* 0 if not limited. */
	gpio_pin_t		cs_pins[DW_SPI_MAX_CS];
	u_int			ncs;
	u_int			fifo_size;
	bool			dfs32;

	/* Current transfer. */
	bool			busy;
	device_t		cs_owner;	/* Left selected. */
	struct spi_command	*cmd;
	uint32_t		len;
	uint32_t		tx;
	uint32_t		rx;
};

static struct resource_spec dw_spi_spec[] = {
	{ SYS_RES_MEMORY,	0,	RF_ACTIVE },
	{ SYS_RES_IRQ,		0,	RF_ACTIVE | RF_SHAREABLE },
	{ -1, 0 }
};

static struct ofw_compat_data compat_data[] = {
	{ "snps,dw-apb-ssi",	1 },
	{ NULL,			0 }
};

#define	RD4(sc, reg)		bus_read_4((sc)->res[0], (reg))
#define	WR4(sc, reg, val)	bus_write_4((sc)->res[0], (reg), (val))

/*
 * Transfers.  Command and data are treated as a single sequence of bytes, as
 * the chip select must not change in between.
 */
static uint8_t *
dw_spi_byte(void *cmd, uint32_t cmd_len, void *data, uint32_t i)
{
	return (i < cmd_len ? (uint8_t *)cmd + i :
	    (uint8_t *)data + (i - cmd_len));
}

/* Move data between memory and FIFOs, returns true when finished. */
static bool
dw_spi_pump(struct dw_spi_softc *sc)
{
	struct spi_command *cmd;
	uint32_t level;

	cmd = sc->cmd;
	level = RD4(sc, DW_SPI_RXFLR);
	while (level > 0 && sc->rx < sc->tx) {
		*dw_spi_byte(cmd->rx_cmd, cmd->rx_cmd_sz, cmd->rx_data,
		    sc->rx) = RD4(sc, DW_SPI_DR);
		sc->rx++;
		level--;
	}
	if (sc->rx == sc->len)
		return (true);

	/* Never have more in flight than what fits into the receive FIFO. */
	while (sc->tx < sc->len && sc->tx - sc->rx < sc->fifo_size) {
		WR4(sc, DW_SPI_DR, *dw_spi_byte(cmd->tx_cmd, cmd->tx_cmd_sz,
		    cmd->tx_data, sc->tx));
		sc->tx++;
	}
	return (false);
}

/* Request an interrupt once a part of the outstanding data has arrived. */
static void
dw_spi_arm_intr(struct dw_spi_softc *sc)
{
	WR4(sc, DW_SPI_RXFTLR, MIN(sc->tx - sc->rx, sc->fifo_size / 2) - 1);
	WR4(sc, DW_SPI_IMR, INT_RXF);
}

static void
dw_spi_intr(void *arg)
{
	struct dw_spi_softc *sc;

	sc = arg;
	mtx_lock(&sc->mtx);
	if (sc->cmd != NULL && RD4(sc, DW_SPI_IMR) != 0) {
		WR4(sc, DW_SPI_IMR, 0);
		if (dw_spi_pump(sc)) {
			sc->cmd = NULL;
			wakeup(&sc->cmd);
		} else
			dw_spi_arm_intr(sc);
	}
	mtx_unlock(&sc->mtx);
}

static void
dw_spi_setup(struct dw_spi_softc *sc, uint32_t mode, uint32_t div)
{
	uint32_t ctrl;

	WR4(sc, DW_SPI_SSIENR, 0);
	ctrl = sc->dfs32 ? CTRLR0_DFS_8BIT << CTRLR0_DFS32_SHIFT :
	    CTRLR0_DFS_8BIT;
	if ((mode & SPIBUS_MODE_CPHA) != 0)
		ctrl |= CTRLR0_SCPHA;
	if ((mode & SPIBUS_MODE_CPOL) != 0)
		ctrl |= CTRLR0_SCPOL;
	WR4(sc, DW_SPI_CTRLR0, ctrl);
	WR4(sc, DW_SPI_BAUDR, div);
	WR4(sc, DW_SPI_IMR, 0);
	WR4(sc, DW_SPI_SER, 0);
	WR4(sc, DW_SPI_SSIENR, 1);
}

static int
dw_spi_run(struct dw_spi_softc *sc, uint32_t cs, uint64_t freq, bool poll)
{
	sbintime_t timeout;
	uint64_t ms, us;
	int error, i;

	mtx_assert(&sc->mtx, MA_OWNED);

	/* Nothing is sent before a chip is selected, even with a GPIO one. */
	error = 0;
	dw_spi_pump(sc);
	WR4(sc, DW_SPI_SER, 1U << cs);

	/* Twice the time needed, and a second for everything else. */
	ms = howmany((uint64_t)sc->len * 8 * 1000, freq) * 2 + 1000;
	if (poll) {
		/* Time may stand still here. */
		for (us = 0; !dw_spi_pump(sc); us++) {
			if (us > ms * 1000) {
				error = ETIMEDOUT;
				break;
			}
			DELAY(1);
		}
	} else {
		timeout = getsbinuptime() + ms * SBT_1MS;
		dw_spi_arm_intr(sc);
		while (sc->cmd != NULL && error == 0)
			error = msleep_sbt(&sc->cmd, &sc->mtx, 0, "dwspi",
			    timeout, 0, C_ABSOLUTE);
		/* Finished just now? */
		error = sc->cmd == NULL ? 0 : ETIMEDOUT;
	}
	WR4(sc, DW_SPI_IMR, 0);
	sc->cmd = NULL;

	/* The last bit has been received, but its clock cycle may be going on. */
	for (i = 0; error == 0 && (RD4(sc, DW_SPI_SR) & SR_BUSY) != 0; i++) {
		if (i == 1000)
			error = ETIMEDOUT;
		DELAY(1);
	}
	return (error);
}

static int
dw_spi_transfer(device_t dev, device_t child, struct spi_command *cmd)
{
	struct dw_spi_softc *sc;
	gpio_pin_t cs_pin;
	uint64_t div;
	uint32_t clock, cs, cs_delay, len, mode;
	int error;
	bool cs_high, keep_cs, poll, stopped;

	KASSERT(cmd->tx_cmd_sz == cmd->rx_cmd_sz,
	    ("TX/RX command sizes should be equal"));
	KASSERT(cmd->tx_data_sz == cmd->rx_data_sz,
	    ("TX/RX data sizes should be equal"));

	sc = device_get_softc(dev);
	spibus_get_cs(child, &cs);
	spibus_get_clock(child, &clock);
	spibus_get_mode(child, &mode);
	spibus_get_cs_delay(child, &cs_delay);

	cs_high = (cs & SPIBUS_CS_HIGH) != 0;
	cs &= ~SPIBUS_CS_HIGH;
	if (cs >= sc->ncs) {
		device_printf(dev, "invalid chip select %u\n", cs);
		return (EINVAL);
	}
	cs_pin = sc->cs_pins[cs];
	len = cmd->tx_cmd_sz + cmd->tx_data_sz;
	keep_cs = (cmd->flags & SPI_FLAG_KEEP_CS) != 0;
	if (cs_pin == NULL && (cs_high || keep_cs || len > sc->fifo_size)) {
		device_printf(dev, "transfer needs a GPIO chip select\n");
		return (EOPNOTSUPP);
	}
	/* The idle level was set when attaching. */
	if (cs_pin != NULL &&
	    cs_high != ((cs_pin->flags & GPIO_ACTIVE_LOW) == 0)) {
		device_printf(dev, "wrong polarity for chip select %u\n", cs);
		return (EINVAL);
	}
	if (len == 0 && cs_pin == NULL)
		return (0);

	if (clock == 0)
		clock = DW_SPI_DEFAULT_CLOCK;
	if (sc->max_clock != 0)
		clock = MIN(clock, sc->max_clock);
	div = roundup2(howmany(sc->clk_freq, clock), 2);
	div = MIN(MAX(div, BAUDR_MIN), BAUDR_MAX);

	stopped = kdb_active || SCHEDULER_STOPPED();
	poll = stopped || cold || (cmd->flags & SPI_FLAG_NO_SLEEP) != 0;

	mtx_lock(&sc->mtx);
	/* Whoever uses the controller won't finish when we are the last one. */
	while (!stopped && (sc->busy ||
	    (sc->cs_owner != NULL && sc->cs_owner != child))) {
		if (poll) {
			mtx_unlock(&sc->mtx);
			return (EBUSY);
		}
		mtx_sleep(&sc->busy, &sc->mtx, 0, "dwspib", 0);
	}
	sc->busy = true;
	dw_spi_setup(sc, mode, div);
	mtx_unlock(&sc->mtx);

	/* The clock is idle with the new polarity now. */
	error = 0;
	if (cs_pin != NULL)
		error = gpio_pin_set_active(cs_pin, true);
	if (error == 0 && cs_delay != 0)
		DELAY(cs_delay);
	if (error == 0 && len != 0) {
		mtx_lock(&sc->mtx);
		sc->cmd = cmd;
		sc->len = len;
		sc->tx = sc->rx = 0;
		error = dw_spi_run(sc, cs, sc->clk_freq / div, poll);
		mtx_unlock(&sc->mtx);
	}
	if (error != 0)
		keep_cs = false;
	if (cs_pin != NULL && !keep_cs)
		gpio_pin_set_active(cs_pin, false);

	mtx_lock(&sc->mtx);
	WR4(sc, DW_SPI_SER, 0);
	WR4(sc, DW_SPI_SSIENR, 0);
	sc->busy = false;
	sc->cs_owner = keep_cs ? child : NULL;
	/* Not everyone waiting can go on if the chip is left selected. */
	wakeup(&sc->busy);
	mtx_unlock(&sc->mtx);
	return (error);
}

/*
 * Device interface.
 */
static int
dw_spi_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "DesignWare SPI controller");
	return (BUS_PROBE_DEFAULT);
}

static void
dw_spi_init_hw(struct dw_spi_softc *sc)
{
	uint32_t val;
	u_int i;

	WR4(sc, DW_SPI_SSIENR, 0);
	WR4(sc, DW_SPI_IMR, 0);
	WR4(sc, DW_SPI_SER, 0);
	(void)RD4(sc, DW_SPI_ICR);

	/* The threshold can only be set to values that make sense. */
	for (i = 1; i < DW_SPI_MAX_FIFO; i++) {
		WR4(sc, DW_SPI_TXFTLR, i);
		if (RD4(sc, DW_SPI_TXFTLR) != i)
			break;
	}
	WR4(sc, DW_SPI_TXFTLR, 0);
	sc->fifo_size = i;

	/* With support for 32 bit frames the size is in another field. */
	val = RD4(sc, DW_SPI_CTRLR0);
	WR4(sc, DW_SPI_CTRLR0, 0xffffffff);
	sc->dfs32 = (RD4(sc, DW_SPI_CTRLR0) & CTRLR0_DFS_MASK) == 0;
	WR4(sc, DW_SPI_CTRLR0, val);
}

/*
 * The polarity of a chip select is a property of the device using it, what the
 * GPIO specifier says has to be ignored (see spi-controller.yaml).
 */
static bool
dw_spi_cs_is_high(phandle_t node, uint32_t cs)
{
	phandle_t child;
	pcell_t reg;

	for (child = OF_child(node); child != 0; child = OF_peer(child)) {
		if (OF_getencprop(child, "reg", &reg, sizeof(reg)) > 0 &&
		    reg == cs)
			return (OF_hasprop(child, "spi-cs-high"));
	}
	return (false);
}

static int
dw_spi_get_cs_gpio(struct dw_spi_softc *sc, phandle_t node, u_int cs,
    phandle_t xref, pcell_t *cells, int ncells)
{
	struct gpiobus_pin pin;
	device_t busdev;
	int error;

	pin.dev = OF_device_from_xref(xref);
	if (pin.dev == NULL || (busdev = GPIO_GET_BUS(pin.dev)) == NULL)
		return (ENODEV);
	error = gpio_map_gpios(pin.dev, node, OF_node_from_xref(xref), ncells,
	    cells, &pin.pin, &pin.flags);
	if (error != 0)
		return (error);
	if (gpiobus_acquire_pin(busdev, pin.pin) != 0)
		return (EBUSY);
	pin.flags &= ~GPIO_ACTIVE_LOW;
	if (!dw_spi_cs_is_high(node, cs))
		pin.flags |= GPIO_ACTIVE_LOW;

	sc->cs_pins[cs] = malloc(sizeof(pin), M_DEVBUF, M_WAITOK | M_ZERO);
	*sc->cs_pins[cs] = pin;

	error = gpio_pin_set_active(sc->cs_pins[cs], false);
	if (error == 0)
		error = gpio_pin_setflags(sc->cs_pins[cs], GPIO_PIN_OUTPUT);
	return (error);
}

static int
dw_spi_setup_cs(struct dw_spi_softc *sc)
{
	phandle_t node;
	pcell_t *cells, gpio_cells, ncs;
	int error, i, len;
	u_int cs;

	node = ofw_bus_get_node(sc->dev);
	if (OF_getencprop(node, "num-cs", &ncs, sizeof(ncs)) <= 0)
		ncs = DW_SPI_MAX_CS;
	sc->ncs = MIN(ncs, DW_SPI_MAX_CS);

	/*
	 * Empty entries stand for native chip selects, the usual functions for
	 * such lists don't support them.
	 */
	len = OF_getencprop_alloc_multi(node, "cs-gpios", sizeof(*cells),
	    (void **)&cells);
	if (len <= 0)
		return (0);
	error = 0;
	for (i = 0, cs = 0; i < len && cs < DW_SPI_MAX_CS; cs++) {
		if (cells[i] == 0) {
			i++;
			continue;
		}
		if (OF_getencprop(OF_node_from_xref(cells[i]), "#gpio-cells",
		    &gpio_cells, sizeof(gpio_cells)) <= 0 ||
		    gpio_cells >= len - i) {
			error = EINVAL;
			break;
		}
		error = dw_spi_get_cs_gpio(sc, node, cs, cells[i],
		    &cells[i + 1], gpio_cells);
		if (error != 0)
			break;
		i += 1 + gpio_cells;
	}
	sc->ncs = MAX(sc->ncs, cs);
	OF_prop_free(cells);
	return (error);
}

static int
dw_spi_detach(device_t dev)
{
	struct dw_spi_softc *sc;
	int error, i;

	sc = device_get_softc(dev);
	error = bus_generic_detach(dev);
	if (error != 0)
		return (error);

	if (sc->cookie != NULL) {
		WR4(sc, DW_SPI_SSIENR, 0);
		bus_teardown_intr(dev, sc->res[1], sc->cookie);
	}
	for (i = 0; i < DW_SPI_MAX_CS; i++) {
		if (sc->cs_pins[i] != NULL)
			gpio_pin_release(sc->cs_pins[i]);
	}
	if (sc->resets != NULL)
		hwreset_array_release(sc->resets);
	if (sc->clk != NULL)
		clk_release(sc->clk);
	bus_release_resources(dev, dw_spi_spec, sc->res);
	mtx_destroy(&sc->mtx);
	return (0);
}

/* The instances of the RP1 have no compatible string of their own. */
static bool
dw_spi_is_rp1(device_t dev)
{
	pcell_t xref;

	return (OF_getencprop(ofw_bus_get_node(dev), "clocks", &xref,
	    sizeof(xref)) > 0 &&
	    ofw_bus_node_is_compatible(OF_node_from_xref(xref),
	    "raspberrypi,rp1-clocks"));
}

static int
dw_spi_attach(device_t dev)
{
	struct dw_spi_softc *sc;
	int error;

	sc = device_get_softc(dev);
	sc->dev = dev;

	if (bus_alloc_resources(dev, dw_spi_spec, sc->res) != 0) {
		device_printf(dev, "cannot allocate resources\n");
		return (ENXIO);
	}
	mtx_init(&sc->mtx, device_get_nameunit(dev), NULL, MTX_DEF);

	error = clk_get_by_ofw_index(dev, 0, 0, &sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot get clock\n");
		sc->clk = NULL;
		goto fail;
	}
	error = clk_enable(sc->clk);
	if (error == 0)
		error = clk_get_freq(sc->clk, &sc->clk_freq);
	if (error == 0 && sc->clk_freq < BAUDR_MAX)
		error = ENXIO;
	if (error != 0) {
		device_printf(dev, "cannot enable clock\n");
		goto fail;
	}

	if (dw_spi_is_rp1(dev))
		sc->max_clock = DW_SPI_RP1_MAX_CLOCK;

	if (OF_hasprop(ofw_bus_get_node(dev), "resets")) {
		error = hwreset_array_get_ofw(dev, 0, &sc->resets);
		if (error == 0)
			error = hwreset_array_deassert(sc->resets);
		if (error != 0) {
			device_printf(dev, "cannot deassert resets\n");
			goto fail;
		}
	}

	dw_spi_init_hw(sc);
	if (sc->fifo_size < 2) {
		device_printf(dev, "cannot determine the FIFO size\n");
		error = ENXIO;
		goto fail;
	}
	error = dw_spi_setup_cs(sc);
	if (error != 0) {
		device_printf(dev, "cannot set up chip selects\n");
		goto fail;
	}
	if (bootverbose)
		device_printf(dev, "%u byte FIFO, %u chip selects, %ju Hz\n",
		    sc->fifo_size, sc->ncs, (uintmax_t)sc->clk_freq);

	error = bus_setup_intr(dev, sc->res[1], INTR_TYPE_MISC | INTR_MPSAFE,
	    NULL, dw_spi_intr, sc, &sc->cookie);
	if (error != 0) {
		device_printf(dev, "cannot set up interrupt\n");
		goto fail;
	}

	device_add_child(dev, "spibus", DEVICE_UNIT_ANY);
	bus_attach_children(dev);
	return (0);

fail:
	dw_spi_detach(dev);
	return (error);
}

static phandle_t
dw_spi_get_node(device_t bus, device_t dev)
{
	/* spibus shares our node. */
	return (ofw_bus_get_node(bus));
}

static device_method_t dw_spi_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		dw_spi_probe),
	DEVMETHOD(device_attach,	dw_spi_attach),
	DEVMETHOD(device_detach,	dw_spi_detach),

	/* Bus interface */
	DEVMETHOD(bus_setup_intr,	bus_generic_setup_intr),
	DEVMETHOD(bus_teardown_intr,	bus_generic_teardown_intr),
	DEVMETHOD(bus_alloc_resource,	bus_generic_alloc_resource),
	DEVMETHOD(bus_release_resource,	bus_generic_release_resource),
	DEVMETHOD(bus_activate_resource, bus_generic_activate_resource),
	DEVMETHOD(bus_deactivate_resource, bus_generic_deactivate_resource),
	DEVMETHOD(bus_adjust_resource,	bus_generic_adjust_resource),

	/* spibus interface */
	DEVMETHOD(spibus_transfer,	dw_spi_transfer),

	/* ofw_bus interface */
	DEVMETHOD(ofw_bus_get_node,	dw_spi_get_node),

	DEVMETHOD_END
};

DEFINE_CLASS_0(spi, dw_spi_driver, dw_spi_methods,
    sizeof(struct dw_spi_softc));
DRIVER_MODULE(dw_spi, simplebus, dw_spi_driver, 0, 0);
MODULE_DEPEND(dw_spi, ofw_spibus, 1, 1, 1);
SIMPLEBUS_PNP_INFO(compat_data);
