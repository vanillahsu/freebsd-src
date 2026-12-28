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
 * UHS-I support for the SD card slot of the Raspberry Pi 5.
 *
 * This driver only takes the slot over from sdhci_fdt(4) when it is asked to
 * by the hw.sdhci_bcm2712.uhs tunable, and leaves everything but the supplies
 * and the signaling voltage of the card to it.
 *
 * A card that has been switched to 1.8 V signaling can only return to 3.3 V
 * when its power is cycled.  Neither the drivers nor the boot firmware are able
 * to talk to it otherwise, so the supplies must be available and the card is
 * power cycled before it is identified and when the system goes down, also after
 * a panic.  Only a reset by the watchdog leaves it as it is.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/eventhandler.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/clk/clk.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/ofw/openfirm.h>
#include <dev/phy/phy.h>
#include <dev/regulator/regulator.h>
#include <dev/syscon/syscon.h>

#include <dev/mmc/bridge.h>
#include <dev/sdhci/sdhci.h>
#include <dev/sdhci/sdhci_fdt.h>

#include "mmcbr_if.h"
#include "sdhci_if.h"

#include "opt_mmccam.h"

/* The MMCCAM stack does not know the voltage switch sequence of SD cards. */
#ifndef MMCCAM

/* In the second register range. */
#define	BCM2712_CFG_MAX_50MHZ		0x1ac
#define	 BCM2712_CFG_MAX_50MHZ_OVERRIDE	(1u << 31)
#define	 BCM2712_CFG_MAX_50MHZ_ENABLE	(1u << 0)

#define	SDHCI_STATE_DAT0		0x00100000	/* Level of DAT[0] */

#define	CARD_POWER_OFF_MS		50
#define	CARD_POWER_ON_MS		20

#define	VCCQ_UVOLT_180			1800000
#define	VCCQ_UVOLT_330			3300000

struct bcm2712_sdhci_softc {
	struct sdhci_fdt_softc	base;	/* Must be first */
	regulator_t		vmmc;
	regulator_t		vqmmc;
	eventhandler_tag	shutdown_tag;
	uint32_t		caps2_mask;	/* UHS-I modes to hide */
	bool			card_on;
	bool			io_180;
};

static SYSCTL_NODE(_hw, OID_AUTO, sdhci_bcm2712, CTLFLAG_RD | CTLFLAG_MPSAFE,
    NULL, "BCM2712 SD card slot");

static int bcm2712_sdhci_uhs = 0;
SYSCTL_INT(_hw_sdhci_bcm2712, OID_AUTO, uhs, CTLFLAG_RDTUN, &bcm2712_sdhci_uhs,
    0, "UHS-I modes of SD cards (0 = none, 1 = up to SDR50, 2 = up to SDR104)");

static struct ofw_compat_data compat_data[] = {
	{ "brcm,bcm2712-sdhci",		1 },
	{ NULL,				0 }
};

extern driver_t sdhci_fdt_driver;

static void
bcm2712_sdhci_delay(int ms)
{

	pause_sbt("bcmsd", ms * SBT_1MS, 0, 0);
}

static int
bcm2712_sdhci_set_vccq(struct bcm2712_sdhci_softc *sc, bool io_180)
{
	int error, uvolt;

	if (sc->io_180 == io_180)
		return (0);
	uvolt = io_180 ? VCCQ_UVOLT_180 : VCCQ_UVOLT_330;
	error = regulator_set_voltage(sc->vqmmc, uvolt, uvolt);
	if (error != 0) {
		device_printf(sc->base.dev,
		    "cannot set the signaling voltage to %d uV (error %d)\n",
		    uvolt, error);
		return (error);
	}
	sc->io_180 = io_180;
	return (0);
}

/*
 * Cut the power of the card and get back to 3.3 V signaling.  In this order, as
 * the card may still use 1.8 V.
 */
static void
bcm2712_sdhci_card_off(struct bcm2712_sdhci_softc *sc)
{
	int error;

	if (sc->card_on) {
		error = regulator_disable(sc->vmmc);
		if (error != 0)
			device_printf(sc->base.dev,
			    "cannot turn off the card (error %d)\n", error);
		else
			sc->card_on = false;
		bcm2712_sdhci_delay(CARD_POWER_OFF_MS);
	}
	(void)bcm2712_sdhci_set_vccq(sc, false);
}

static void
bcm2712_sdhci_card_on(struct bcm2712_sdhci_softc *sc)
{
	int error;

	if (sc->card_on || !sc->base.own_supplies)
		return;
	error = regulator_enable(sc->vmmc);
	if (error != 0) {
		device_printf(sc->base.dev, "cannot turn on the card "
		    "(error %d)\n", error);
		return;
	}
	sc->card_on = true;
	bcm2712_sdhci_delay(CARD_POWER_ON_MS);
}

/*
 * Stop the clock of the card, without the knowledge of sdhci(4).
 */
static void
bcm2712_sdhci_gate_clock(device_t dev, struct sdhci_slot *slot)
{
	uint16_t clk;

	mtx_lock(&slot->mtx);
	clk = SDHCI_READ_2(dev, slot, SDHCI_CLOCK_CONTROL);
	SDHCI_WRITE_2(dev, slot, SDHCI_CLOCK_CONTROL,
	    clk & ~SDHCI_CLOCK_CARD_EN);
	mtx_unlock(&slot->mtx);
}

static uint32_t
bcm2712_sdhci_read_4(device_t dev, struct sdhci_slot *slot, bus_size_t off)
{
	struct bcm2712_sdhci_softc *sc;
	uint32_t val;

	sc = device_get_softc(dev);
	val = bus_read_4(sc->base.mem_res[slot->num], off);
	if (off == SDHCI_CAPABILITIES2)
		val &= ~sc->caps2_mask;
	return (val);
}

static int
bcm2712_sdhci_update_ios(device_t brdev, device_t reqdev)
{
	struct bcm2712_sdhci_softc *sc;
	struct sdhci_slot *slot;
	int error;

	sc = device_get_softc(brdev);
	slot = device_get_ivars(reqdev);

	switch (slot->host.ios.power_mode) {
	case power_off:
		/* The next card may not know the tuning command. */
		mtx_lock(&slot->mtx);
		slot->opt &= ~SDHCI_TUNING_ENABLED;
		slot->retune_req = 0;
		callout_stop(&slot->retune_callout);
		mtx_unlock(&slot->mtx);

		error = sdhci_generic_update_ios(brdev, reqdev);
		bcm2712_sdhci_card_off(sc);
		return (error);
	case power_up:
		bcm2712_sdhci_card_on(sc);
		break;
	default:
		break;
	}
	return (sdhci_generic_update_ios(brdev, reqdev));
}

static int
bcm2712_sdhci_switch_vccq(device_t brdev, device_t reqdev)
{
	struct bcm2712_sdhci_softc *sc;
	struct sdhci_slot *slot;
	int error;

	sc = device_get_softc(brdev);
	slot = device_get_ivars(reqdev);

	switch (slot->host.ios.vccq) {
	case vccq_330:
		error = sdhci_generic_switch_vccq(brdev, reqdev);
		if (error != 0)
			return (error);
		return (bcm2712_sdhci_set_vccq(sc, false));
	case vccq_180:
		break;
	default:
		return (EINVAL);
	}

	if ((slot->host.caps & MMC_CAP_SIGNALING_180) == 0 ||
	    slot->host.mode != mode_sd)
		return (EINVAL);
	if (sc->io_180)
		return (0);

	/*
	 * The card has accepted CMD11 and now holds the data lines low, until
	 * the clock runs again at the new voltage.
	 */
	DELAY(1000);
	if ((SDHCI_READ_4(brdev, slot, SDHCI_PRESENT_STATE) & SDHCI_STATE_DAT0) != 0) {
		device_printf(brdev, "card did not start the voltage switch\n");
		return (EIO);
	}
	bcm2712_sdhci_gate_clock(brdev, slot);
	error = bcm2712_sdhci_set_vccq(sc, true);
	if (error != 0)
		return (error);
	/* This waits for another 5 ms and starts the clock again. */
	error = sdhci_generic_switch_vccq(brdev, reqdev);
	if (error != 0)
		return (error);
	DELAY(1000);
	if ((SDHCI_READ_4(brdev, slot, SDHCI_PRESENT_STATE) & SDHCI_STATE_DAT0) == 0) {
		device_printf(brdev, "card did not finish the voltage switch\n");
		return (EIO);
	}
	return (0);
}

/*
 * Get hold of the supplies of the card.
 */
static int
bcm2712_sdhci_get_supplies(struct bcm2712_sdhci_softc *sc)
{
	device_t dev;
	int error, uvolt;

	dev = sc->base.dev;
	error = regulator_get_by_ofw_property(dev, 0, "vmmc-supply", &sc->vmmc);
	if (error != 0)
		return (error);
	error = regulator_get_by_ofw_property(dev, 0, "vqmmc-supply",
	    &sc->vqmmc);
	if (error != 0)
		goto fail_vmmc;
	error = regulator_check_voltage(sc->vqmmc, VCCQ_UVOLT_180);
	if (error == 0)
		error = regulator_check_voltage(sc->vqmmc, VCCQ_UVOLT_330);
	if (error == 0)
		error = regulator_get_voltage(sc->vqmmc, &uvolt);
	if (error != 0)
		goto fail_vqmmc;
	error = regulator_enable(sc->vqmmc);
	if (error != 0)
		goto fail_vqmmc;
	error = regulator_enable(sc->vmmc);
	if (error != 0) {
		(void)regulator_disable(sc->vqmmc);
		goto fail_vqmmc;
	}
	sc->card_on = true;
	sc->io_180 = uvolt < VCCQ_UVOLT_330;
	return (0);

fail_vqmmc:
	regulator_release(sc->vqmmc);
fail_vmmc:
	regulator_release(sc->vmmc);
	return (error);
}

/*
 * Clock the controller by the delay line PHY instead of the 50 MHz mode.
 */
static int
bcm2712_sdhci_init_cfg(struct bcm2712_sdhci_softc *sc)
{
	struct resource *res;
	uint32_t reg;
	int rid;

	rid = 1;
	res = bus_alloc_resource_any(sc->base.dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (res == NULL)
		return (ENXIO);
	reg = bus_read_4(res, BCM2712_CFG_MAX_50MHZ);
	reg &= ~BCM2712_CFG_MAX_50MHZ_ENABLE;
	reg |= BCM2712_CFG_MAX_50MHZ_OVERRIDE;
	bus_write_4(res, BCM2712_CFG_MAX_50MHZ, reg);
	bus_release_resource(sc->base.dev, SYS_RES_MEMORY, rid, res);
	return (0);
}

static int
bcm2712_sdhci_probe(device_t dev)
{
	phandle_t node;

	if (bcm2712_sdhci_uhs <= 0 || !ofw_bus_status_okay(dev) ||
	    ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	/* Only take over the slot for SD cards. */
	node = ofw_bus_get_node(dev);
	if (OF_hasprop(node, "non-removable") || OF_hasprop(node, "no-1-8-v") ||
	    !OF_hasprop(node, "vmmc-supply") ||
	    !OF_hasprop(node, "vqmmc-supply") ||
	    (!OF_hasprop(node, "sd-uhs-sdr50") &&
	    !OF_hasprop(node, "sd-uhs-sdr104")))
		return (ENXIO);

	device_set_desc(dev, "Broadcom BCM2712 SDHCI controller (UHS-I)");
	return (BUS_PROBE_VENDOR);
}

/*
 * The firmware has to be able to boot from the card again.  This is not a device
 * method, because these are not called after a panic or for "reboot -n".  Those
 * are the ways in which a system ends that has a problem with the card.
 */
static void
bcm2712_sdhci_shutdown(void *arg, int howto __unused)
{
	struct bcm2712_sdhci_softc *sc;
	struct sdhci_slot *slot;
	device_t dev;
	int i;

	sc = arg;
	dev = sc->base.dev;
	if (!sc->io_180)
		return;

	if (sc->base.num_slots > 0) {
		slot = &sc->base.slots[0];
		/*
		 * With "reboot -n" others may still use the card.  Let the
		 * current transfer end and allow no new one, but do not wait
		 * for ever: the card may be the reason for the restart.
		 */
		for (i = 0; i < 100 && !SCHEDULER_STOPPED(); i++) {
			mtx_lock(&slot->mtx);
			if (slot->bus_busy == 0) {
				slot->bus_busy++;
				mtx_unlock(&slot->mtx);
				break;
			}
			mtx_unlock(&slot->mtx);
			bcm2712_sdhci_delay(10);
		}
		/* The card may still write what it got. */
		for (i = 0; i < 1000 && (SDHCI_READ_4(dev, slot,
		    SDHCI_PRESENT_STATE) & SDHCI_STATE_DAT0) == 0; i++)
			DELAY(1000);
		bcm2712_sdhci_gate_clock(dev, slot);
	}
	bcm2712_sdhci_card_off(sc);
	bcm2712_sdhci_card_on(sc);
}

static int
bcm2712_sdhci_attach(device_t dev)
{
	struct bcm2712_sdhci_softc *sc;
	phandle_t node;
	int error;

	sc = device_get_softc(dev);
	sc->base.dev = dev;
	node = ofw_bus_get_node(dev);

	/* Like SDR50, DDR50 transfers 50 MB/s, but is harder to get right. */
	sc->caps2_mask = SDHCI_CAN_DDR50 | SDHCI_CAN_MMC_HS400;
	if (bcm2712_sdhci_uhs < 2 || !OF_hasprop(node, "sd-uhs-sdr104"))
		sc->caps2_mask |= SDHCI_CAN_SDR104;
	sc->base.quirks = SDHCI_QUIRK_BROKEN_MMC_HS200;

	error = bcm2712_sdhci_get_supplies(sc);
	if (error == 0) {
		sc->base.own_supplies = true;
		error = bcm2712_sdhci_init_cfg(sc);
		if (error == 0) {
			sc->base.slots[0].host.caps |= MMC_CAP_SD_UHS;
			/* Clear whatever state the boot loader left. */
			bcm2712_sdhci_card_off(sc);
		}
	}
	if (error != 0) {
		sc->caps2_mask |= SDHCI_CAN_SDR50 | SDHCI_CAN_SDR104;
		device_printf(dev, "cannot control the %s (error %d), "
		    "UHS-I disabled%s\n",
		    sc->base.own_supplies ? "clock" : "supplies of the card",
		    error, sc->base.own_supplies ? "" :
		    "; is hw.bcm2712_gpio.aon=1 set?");
	}

	error = sdhci_fdt_attach(dev);
	/* After the dump and all other drivers, but before the reset or kexec. */
	if (error == 0 && sc->base.own_supplies)
		sc->shutdown_tag = EVENTHANDLER_REGISTER(shutdown_final,
		    bcm2712_sdhci_shutdown, sc, SHUTDOWN_PRI_LAST - 200);
	return (error);
}

static int
bcm2712_sdhci_detach(device_t dev)
{
	struct bcm2712_sdhci_softc *sc;

	sc = device_get_softc(dev);
	if (sc->shutdown_tag != NULL) {
		EVENTHANDLER_DEREGISTER(shutdown_final, sc->shutdown_tag);
		sc->shutdown_tag = NULL;
	}
	return (sdhci_fdt_detach(dev));
}

static device_method_t bcm2712_sdhci_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		bcm2712_sdhci_probe),
	DEVMETHOD(device_attach,	bcm2712_sdhci_attach),
	DEVMETHOD(device_detach,	bcm2712_sdhci_detach),

	/* MMC bridge interface */
	DEVMETHOD(mmcbr_update_ios,	bcm2712_sdhci_update_ios),
	DEVMETHOD(mmcbr_switch_vccq,	bcm2712_sdhci_switch_vccq),
	DEVMETHOD(mmcbr_tune,		sdhci_generic_tune),
	DEVMETHOD(mmcbr_retune,		sdhci_generic_retune),

	/* SDHCI interface */
	DEVMETHOD(sdhci_read_4,		bcm2712_sdhci_read_4),
	DEVMETHOD(sdhci_set_uhs_timing,	sdhci_generic_set_uhs_timing),

	DEVMETHOD_END
};

DEFINE_CLASS_1(sdhci_bcm2712, bcm2712_sdhci_driver, bcm2712_sdhci_methods,
    sizeof(struct bcm2712_sdhci_softc), sdhci_fdt_driver);

DRIVER_MODULE(sdhci_bcm2712, simplebus, bcm2712_sdhci_driver, NULL, NULL);
SDHCI_DEPEND(sdhci_bcm2712);
MMC_DECLARE_BRIDGE(sdhci_bcm2712);

#endif /* !MMCCAM */
