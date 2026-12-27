/*-
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * cywfm, bus "mmcbr": a BCM2712 board (Raspberry Pi 5) that was started with a
 * device tree.
 *
 * There the kernel looks after the pins (bcm2712_pinctrl) and knows the power
 * line of the chip, WL_ON, as the regulator that the controller's node names
 * in "vmmc-supply".  The controller is the one that has the Wi-Fi chip as a
 * child node, so no address and no board name is needed.
 *
 * The regulator framework turns WL_ON off at the end of the boot, as nothing
 * uses it.  The chip is switched on at load and off again at unload, so that
 * every load starts with a cold chip.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/regulator/regulator.h>

#include "cywfm_var.h"
#include "cywfm_wlonrule.h"

#define	CYWFM_FDT_HOST_DRIVER	"sdhci_fdt"
#define	CYWFM_FDT_HOST_COMPAT	"brcm,bcm2712-sdhci"
#define	CYWFM_FDT_CHIP_COMPAT	"brcm,bcm4329-fmac"

/* The node of the Wi-Fi chip below the node of a controller, or 0. */
static phandle_t
cywfmFdtChipNode(phandle_t host)
{
	phandle_t child;

	for (child = OF_child(host); child > 0; child = OF_peer(child))
		if (ofw_bus_node_is_compatible(child, CYWFM_FDT_CHIP_COMPAT))
			return (child);
	return (0);
}

/* True for the controller of the Wi-Fi chip on such a board. */
bool
cywfmFdtHostIsWifi(device_t bridgeDev)
{
	driver_t *driver = device_get_driver(bridgeDev);
	phandle_t node = ofw_bus_get_node(bridgeDev);

	return (driver != NULL && node > 0 &&
	    strcmp(driver->name, CYWFM_FDT_HOST_DRIVER) == 0 &&
	    ofw_bus_node_is_compatible(node, CYWFM_FDT_HOST_COMPAT) &&
	    cywfmFdtChipNode(node) != 0);
}

/*
 * The station address that the boot firmware put into the device tree.  It is
 * all zero if the firmware has none.
 */
bool
cywfmFdtMac(struct cywfmSoftc *sc, uint8_t mac[CYWFM_MAC_LEN])
{
	phandle_t node;

	if (!sc->fdtHost)
		return (false);
	node = cywfmFdtChipNode(ofw_bus_get_node(sc->bridgeDev));
	if (node == 0 || OF_getprop(node, "local-mac-address", mac,
	    CYWFM_MAC_LEN) != CYWFM_MAC_LEN)
		return (false);
	return ((mac[0] & 1) == 0 && (mac[0] | mac[1] | mac[2] | mac[3] |
	    mac[4] | mac[5]) != 0);
}

/*
 * Switch the chip off and on.  *cycled is set when the chip starts cold.
 * Without the regulator the chip stays the way the boot firmware left it.
 */
int
cywfmFdtPowerOn(struct cywfmSoftc *sc, bool *cycled)
{
	int error;

	*cycled = false;
	error = regulator_get_by_ofw_property(sc->bridgeDev, 0, "vmmc-supply",
	    &sc->powerReg);
	if (error != 0) {
		sc->powerReg = NULL;
		printf("cywfm: no power regulator (error %d), the chip stays "
		    "as it is\n", error);
		return (0);
	}
	/* Off, unless somebody else uses the line. */
	error = regulator_stop(sc->powerReg);
	if (error == 0)
		cywfmDelayMs(CYWFM_WL_ON_LOW_MS);
	else
		printf("cywfm: cannot switch the chip off first: error %d\n",
		    error);
	*cycled = error == 0;
	error = regulator_enable(sc->powerReg);
	if (error != 0) {
		printf("cywfm: cannot switch the chip on: error %d\n", error);
		regulator_release(sc->powerReg);
		sc->powerReg = NULL;
		*cycled = false;
		return (error);
	}
	cywfmDelayMs(CYWFM_WL_ON_SETTLE_MS);
	return (0);
}

/* Undo cywfmFdtPowerOn(). */
void
cywfmFdtPowerOff(struct cywfmSoftc *sc)
{

	if (sc->powerReg == NULL)
		return;
	(void)regulator_disable(sc->powerReg);
	regulator_release(sc->powerReg);
	sc->powerReg = NULL;
}
