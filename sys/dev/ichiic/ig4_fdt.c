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
 * FDT attachment for DesignWare I2C controllers.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/sx.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/clk/clk.h>
#include <dev/hwreset/hwreset.h>
#include <dev/iicbus/iicbus.h>
#include <dev/iicbus/iiconf.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <dev/ichiic/ig4_reg.h>
#include <dev/ichiic/ig4_var.h>

#define	IG4_FDT_STD_SPEED	100000

struct ig4iic_fdt_softc {
	struct ig4iic_softc	ig4;	/* Must be first. */
	clk_t			clk;
	hwreset_array_t		resets;
};

static struct ofw_compat_data compat_data[] = {
	{ "snps,designware-i2c",	1 },
	{ NULL,				0 }
};

static int
ig4iic_fdt_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "DesignWare I2C controller");
	return (BUS_PROBE_DEFAULT);
}

static int
ig4iic_fdt_detach(device_t dev)
{
	struct ig4iic_fdt_softc *fsc;
	struct ig4iic_softc *sc;
	int error;

	fsc = device_get_softc(dev);
	sc = &fsc->ig4;

	if (sc->platform_attached) {
		error = ig4iic_detach(sc);
		if (error != 0)
			return (error);
		sc->platform_attached = false;
	}
	if (sc->intr_res != NULL)
		bus_release_resource(dev, SYS_RES_IRQ, sc->intr_rid,
		    sc->intr_res);
	if (sc->regs_res != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, sc->regs_rid,
		    sc->regs_res);
	if (fsc->resets != NULL)
		hwreset_array_release(fsc->resets);
	if (fsc->clk != NULL) {
		clk_disable(fsc->clk);
		clk_release(fsc->clk);
	}
	sc->intr_res = NULL;
	sc->regs_res = NULL;
	fsc->resets = NULL;
	fsc->clk = NULL;
	return (0);
}

static int
ig4iic_fdt_attach(device_t dev)
{
	struct ig4iic_fdt_softc *fsc;
	struct ig4iic_softc *sc;
	uint64_t freq;
	pcell_t speed;
	int error;

	fsc = device_get_softc(dev);
	sc = &fsc->ig4;
	sc->dev = dev;
	sc->version = IG4_FDT;

	error = clk_get_by_ofw_index(dev, 0, 0, &fsc->clk);
	if (error != 0) {
		device_printf(dev, "cannot get clock\n");
		fsc->clk = NULL;
		return (ENXIO);
	}
	error = clk_enable(fsc->clk);
	if (error != 0) {
		device_printf(dev, "cannot enable clock\n");
		clk_release(fsc->clk);
		fsc->clk = NULL;
		return (ENXIO);
	}
	error = clk_get_freq(fsc->clk, &freq);
	if (error != 0 || freq < 1000000) {
		device_printf(dev, "unknown clock frequency\n");
		error = ENXIO;
		goto fail;
	}
	if (OF_hasprop(ofw_bus_get_node(dev), "resets")) {
		error = hwreset_array_get_ofw(dev, 0, &fsc->resets);
		if (error == 0)
			error = hwreset_array_deassert(fsc->resets);
		if (error != 0) {
			device_printf(dev, "cannot deassert resets\n");
			goto fail;
		}
	}
	/* Round up, which makes the bus slower and not faster. */
	sc->ic_clock_rate = howmany(freq, 1000000);

	if (OF_getencprop(ofw_bus_get_node(dev), "clock-frequency", &speed,
	    sizeof(speed)) <= 0)
		speed = IG4_FDT_STD_SPEED;
	sc->bus_speed = speed >= 400000 ? IG4_CTL_SPEED_FAST :
	    IG4_CTL_SPEED_STD;

	sc->regs_rid = 0;
	sc->regs_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
	    &sc->regs_rid, RF_ACTIVE);
	sc->intr_rid = 0;
	sc->intr_res = bus_alloc_resource_any(dev, SYS_RES_IRQ, &sc->intr_rid,
	    RF_SHAREABLE | RF_ACTIVE);
	if (sc->regs_res == NULL || sc->intr_res == NULL) {
		device_printf(dev, "cannot allocate resources\n");
		error = ENXIO;
		goto fail;
	}

	sc->platform_attached = true;
	error = ig4iic_attach(sc);
	if (error == 0)
		return (0);

fail:
	ig4iic_fdt_detach(dev);
	return (error);
}

static phandle_t
ig4iic_fdt_get_node(device_t bus, device_t dev)
{
	/* iicbus shares our node. */
	return (ofw_bus_get_node(bus));
}

static device_method_t ig4iic_fdt_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		ig4iic_fdt_probe),
	DEVMETHOD(device_attach,	ig4iic_fdt_attach),
	DEVMETHOD(device_detach,	ig4iic_fdt_detach),

	/* Bus interface */
	DEVMETHOD(bus_setup_intr,	bus_generic_setup_intr),
	DEVMETHOD(bus_teardown_intr,	bus_generic_teardown_intr),
	DEVMETHOD(bus_alloc_resource,	bus_generic_alloc_resource),
	DEVMETHOD(bus_release_resource,	bus_generic_release_resource),
	DEVMETHOD(bus_activate_resource, bus_generic_activate_resource),
	DEVMETHOD(bus_deactivate_resource, bus_generic_deactivate_resource),
	DEVMETHOD(bus_adjust_resource,	bus_generic_adjust_resource),

	/* iicbus interface */
	DEVMETHOD(iicbus_transfer,	ig4iic_transfer),
	DEVMETHOD(iicbus_reset,		ig4iic_reset),
	DEVMETHOD(iicbus_callback,	ig4iic_callback),

	/* ofw_bus interface */
	DEVMETHOD(ofw_bus_get_node,	ig4iic_fdt_get_node),

	DEVMETHOD_END
};

DEFINE_CLASS_0(ig4iic, ig4iic_fdt_driver, ig4iic_fdt_methods,
    sizeof(struct ig4iic_fdt_softc));
DRIVER_MODULE(ig4iic_fdt, simplebus, ig4iic_fdt_driver, 0, 0);
DRIVER_MODULE(ofw_iicbus, ig4iic, ofw_iicbus_driver, 0, 0);
MODULE_DEPEND(ig4iic_fdt, iicbus, IICBUS_MINVER, IICBUS_PREFVER,
    IICBUS_MAXVER);
SIMPLEBUS_PNP_INFO(compat_data);
