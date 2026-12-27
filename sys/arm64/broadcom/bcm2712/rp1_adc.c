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
 * ADC of the RP1 (Raspberry Pi 5), with four external inputs and a sensor for
 * the temperature of the chip.  Conversions are only done on request.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/rman.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/clk/clk.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#define	ADC_CS			0x00
#define	 ADC_CS_EN		(1 << 0)
#define	 ADC_CS_TS_EN		(1 << 1)
#define	 ADC_CS_START_ONCE	(1 << 2)
#define	 ADC_CS_READY		(1 << 8)
#define	 ADC_CS_ERR		(1 << 9)
#define	 ADC_CS_AINSEL_SHIFT	12
#define	ADC_RESULT		0x04
#define	 ADC_RESULT_MASK	0xfff
#define	ADC_INTE		0x18

#define	RP1_ADC_NINPUTS		4
#define	RP1_ADC_TEMP_CHANNEL	4
#define	RP1_ADC_CLOCK		50000000
#define	RP1_ADC_TIMEOUT_US	1000

/* Plausible reference voltages, and the one of all known boards. */
#define	RP1_ADC_MIN_VREF_UV	1000000
#define	RP1_ADC_MAX_VREF_UV	3600000
#define	RP1_ADC_VREF_UV		3300000

/* Typical values of the sensor, there is no calibration. */
#define	RP1_ADC_TEMP_REF_MC	27000	/* Millidegree Celsius */
#define	RP1_ADC_TEMP_REF_UV	706000	/* Voltage at that temperature */
#define	RP1_ADC_TEMP_SLOPE_UV	1721	/* Decrease per degree */

struct rp1_adc_softc {
	device_t	dev;
	struct resource	*res;
	struct sx	lock;
	clk_t		clk;
	pcell_t		vref;	/* In microvolts */
};

static int
rp1_adc_read_uv(struct rp1_adc_softc *sc, u_int channel, int *uv)
{
	uint32_t cs, val;
	int error, i;

	cs = ADC_CS_EN | ADC_CS_TS_EN | channel << ADC_CS_AINSEL_SHIFT;
	error = EIO;
	sx_xlock(&sc->lock);
	bus_write_4(sc->res, ADC_CS, cs);
	bus_write_4(sc->res, ADC_CS, cs | ADC_CS_START_ONCE);
	/* A conversion takes about 2 us. */
	for (i = 0; i < RP1_ADC_TIMEOUT_US; i += 5) {
		DELAY(5);
		val = bus_read_4(sc->res, ADC_CS);
		if ((val & ADC_CS_READY) == 0)
			continue;
		if ((val & ADC_CS_ERR) == 0) {
			val = bus_read_4(sc->res, ADC_RESULT) &
			    ADC_RESULT_MASK;
			*uv = (uint64_t)val * sc->vref / ADC_RESULT_MASK;
			error = 0;
		}
		break;
	}
	sx_xunlock(&sc->lock);
	return (error);
}

static int
rp1_adc_input_sysctl(SYSCTL_HANDLER_ARGS)
{
	int error, val;

	error = rp1_adc_read_uv(arg1, arg2, &val);
	if (error != 0)
		return (error);
	val = (val + 500) / 1000;
	return (sysctl_handle_int(oidp, &val, 0, req));
}

static int
rp1_adc_temp_sysctl(SYSCTL_HANDLER_ARGS)
{
	int error, mc, uv, val;

	error = rp1_adc_read_uv(arg1, RP1_ADC_TEMP_CHANNEL, &uv);
	if (error != 0)
		return (error);
	mc = RP1_ADC_TEMP_REF_MC - (int)((int64_t)(uv - RP1_ADC_TEMP_REF_UV) *
	    1000 / RP1_ADC_TEMP_SLOPE_UV);
	/* The unit of temperatures is a tenth of a Kelvin. */
	val = (mc + 273150) / 100;
	return (sysctl_handle_int(oidp, &val, 0, req));
}

/* The supply is a fixed regulator, so there is no need for its driver. */
static pcell_t
rp1_adc_get_vref(device_t dev)
{
	phandle_t node;
	pcell_t max, min, xref;

	if (OF_getencprop(ofw_bus_get_node(dev), "vref-supply", &xref,
	    sizeof(xref)) <= 0)
		return (RP1_ADC_VREF_UV);
	node = OF_node_from_xref(xref);
	if (OF_getencprop(node, "regulator-min-microvolt", &min,
	    sizeof(min)) <= 0 ||
	    OF_getencprop(node, "regulator-max-microvolt", &max,
	    sizeof(max)) <= 0 ||
	    min != max || min < RP1_ADC_MIN_VREF_UV ||
	    min > RP1_ADC_MAX_VREF_UV)
		return (RP1_ADC_VREF_UV);
	return (min);
}

static int
rp1_adc_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "raspberrypi,rp1-adc"))
		return (ENXIO);

	device_set_desc(dev, "RP1 ADC");
	return (BUS_PROBE_DEFAULT);
}

static int
rp1_adc_attach(device_t dev)
{
	struct rp1_adc_softc *sc;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *tree;
	char name[8];
	int error, i, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;

	rid = 0;
	sc->res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->res == NULL) {
		device_printf(dev, "cannot allocate memory resource\n");
		return (ENXIO);
	}
	error = clk_get_by_ofw_index(dev, 0, 0, &sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot get clock\n");
		sc->clk = NULL;
		goto fail;
	}
	error = clk_set_freq(sc->clk, RP1_ADC_CLOCK, CLK_SET_ROUND_DOWN);
	if (error == 0)
		error = clk_enable(sc->clk);
	if (error != 0) {
		device_printf(dev, "cannot enable clock\n");
		goto fail;
	}
	sc->vref = rp1_adc_get_vref(dev);
	sx_init(&sc->lock, device_get_nameunit(dev));

	/* The sensor stays on as it needs some time to settle. */
	bus_write_4(sc->res, ADC_INTE, 0);
	bus_write_4(sc->res, ADC_CS, ADC_CS_EN | ADC_CS_TS_EN);

	ctx = device_get_sysctl_ctx(dev);
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	for (i = 0; i < RP1_ADC_NINPUTS; i++) {
		snprintf(name, sizeof(name), "in%d", i);
		SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, name,
		    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, i,
		    rp1_adc_input_sysctl, "I", "Input voltage in millivolts");
	}
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "temperature",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    rp1_adc_temp_sysctl, "IK", "Temperature of the RP1 (uncalibrated)");
	return (0);

fail:
	if (sc->clk != NULL)
		clk_release(sc->clk);
	bus_release_resource(dev, SYS_RES_MEMORY, 0, sc->res);
	return (error);
}

static device_method_t rp1_adc_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		rp1_adc_probe),
	DEVMETHOD(device_attach,	rp1_adc_attach),

	DEVMETHOD_END
};

DEFINE_CLASS_0(rp1_adc, rp1_adc_driver, rp1_adc_methods,
    sizeof(struct rp1_adc_softc));
DRIVER_MODULE(rp1_adc, simplebus, rp1_adc_driver, 0, 0);
