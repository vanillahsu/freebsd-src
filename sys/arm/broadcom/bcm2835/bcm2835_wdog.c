/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2012 Alexander Rybalko <ray@freebsd.org>
 * All rights reserved.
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

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/callout.h>
#include <sys/conf.h>
#include <sys/eventhandler.h>
#include <sys/kdb.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/reboot.h>
#include <sys/rman.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/watchdog.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <machine/bus.h>
#include <machine/machdep.h>

#include <arm/broadcom/bcm2835/bcm2835_wdog.h>

#define	BCM2835_PASSWORD	0x5a

#define BCM2835_WDOG_RESET	0
#define BCM2835_PASSWORD_MASK	0xff000000
#define BCM2835_PASSWORD_SHIFT	24
#define BCM2835_WDOG_TIME_MASK	0x000fffff
#define BCM2835_WDOG_TIME_SHIFT	0

#define	READ(_sc, _r) bus_space_read_4((_sc)->bst, (_sc)->bsh, (_r) + (_sc)->regs_offset)
#define	WRITE(_sc, _r, _v) bus_space_write_4((_sc)->bst, (_sc)->bsh, (_r) + (_sc)->regs_offset, (_v))

#define BCM2835_RSTC_WRCFG_CLR		0xffffffcf
#define BCM2835_RSTC_WRCFG_SET		0x00000030
#define BCM2835_RSTC_WRCFG_FULL_RESET	0x00000020
#define BCM2835_RSTC_RESET		0x00000102

#define	BCM2835_RSTC_REG	0x00
#define	BCM2835_RSTS_REG	0x04
#define	BCM2835_WDOG_REG	0x08

/* The timer has 16 fractional bits. */
#define	BCMWD_SBT_TO_TICKS(sbt)	((uint32_t)((sbt) >> 16))
#define	BCMWD_HW_MAX		(15 * SBT_1S)
#define	BCMWD_RELOAD		(5 * SBT_1S)
#define	BCMWD_REBOOT_GUARD	(5 * SBT_1S)

/* From the start of the registers, not shifted by regs_offset. */
#define	BCM2712_PM_GRAFX	0x304

static struct bcmwd_softc *bcmwd_lsc = NULL;

struct bcmwd_softc {
	device_t		dev;
	struct resource *	res;
	bus_space_tag_t		bst;
	bus_space_handle_t	bsh;
	int			wdog_armed;
	int			wdog_period;
	char			wdog_passwd;
	struct mtx		mtx;
	int			regs_offset;
	/* Only used on the BCM2712 */
	struct callout		reload;
	sbintime_t		deadline;	/* 0 if not armed */
};

#define	BSD_DTB		1
#define	UPSTREAM_DTB	2
#define	UPSTREAM_DTB_REGS_OFFSET	0x1c

static struct ofw_compat_data compat_data[] = {
	{"broadcom,bcm2835-wdt",	BSD_DTB},
	{"brcm,bcm2712-pm",		UPSTREAM_DTB},
	{"brcm,bcm2835-pm-wdt",		UPSTREAM_DTB},
	{"brcm,bcm2835-pm",		UPSTREAM_DTB},
	{NULL,				0}
};

static void bcmwd_watchdog_fn(void *private, u_int cmd, int *error);
static void bcmwd_reboot_system(void *, int);
static void bcmwd_bcm2712_watchdog_sbt_fn(void *, sbintime_t, sbintime_t *,
    int *);
static void bcmwd_bcm2712_watchdog_fn(void *, u_int, int *);
static void bcmwd_bcm2712_reboot(void *, int);

static int
bcmwd_probe(device_t dev)
{

	if (!ofw_bus_status_okay(dev))
		return (ENXIO);

	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "BCM2708/2835 Watchdog");

	return (BUS_PROBE_DEFAULT);
}

static int
bcmwd_attach(device_t dev)
{
	struct bcmwd_softc *sc;
	int rid;

	if (bcmwd_lsc != NULL)
		return (ENXIO);

	sc = device_get_softc(dev);
	sc->wdog_period = 7;
	sc->wdog_passwd = BCM2835_PASSWORD;
	sc->wdog_armed = 0;
	sc->dev = dev;

	rid = 0;
	sc->res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->res == NULL) {
		device_printf(dev, "could not allocate memory resource\n");
		return (ENXIO);
	}

	sc->bst = rman_get_bustag(sc->res);
	sc->bsh = rman_get_bushandle(sc->res);

	/* compensate base address difference */
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data
	   == UPSTREAM_DTB)
		sc->regs_offset = UPSTREAM_DTB_REGS_OFFSET;

	bcmwd_lsc = sc;
	mtx_init(&sc->mtx, "BCM2835 Watchdog", "bcmwd", MTX_SPIN);

	if (ofw_bus_node_is_compatible(OF_finddevice("/"), "brcm,bcm2712")) {
		callout_init(&sc->reload, 1);
		EVENTHANDLER_REGISTER(watchdog_sbt_list,
		    bcmwd_bcm2712_watchdog_sbt_fn, sc, 0);
		EVENTHANDLER_REGISTER(watchdog_list,
		    bcmwd_bcm2712_watchdog_fn, sc, 0);
		/* After shutdown_panic, which may wait, but before PSCI. */
		EVENTHANDLER_REGISTER(shutdown_final, bcmwd_bcm2712_reboot, sc,
		    SHUTDOWN_PRI_LAST + 140);
		return (0);
	}

	EVENTHANDLER_REGISTER(watchdog_list, bcmwd_watchdog_fn, sc, 0);

	/*
	 * Handle reboot events. This needs to happen with slightly greater
	 * priority than the PSCI handler, since PSCI reset is not properly
	 * implemented on the Pi and it just puts the Pi into a halt
	 * state.
	 */
	EVENTHANDLER_REGISTER(shutdown_final, bcmwd_reboot_system, sc,
	    SHUTDOWN_PRI_LAST-1);

	return (0);
}

static void
bcmwd_start(struct bcmwd_softc *sc, uint32_t ticks)
{
	uint32_t reg;

	reg = (BCM2835_PASSWORD << BCM2835_PASSWORD_SHIFT) |
	    (ticks & BCM2835_WDOG_TIME_MASK);
	WRITE(sc, BCM2835_WDOG_REG, reg);

	reg = READ(sc, BCM2835_RSTC_REG);
	reg &= BCM2835_RSTC_WRCFG_CLR;
	reg |= BCM2835_RSTC_WRCFG_FULL_RESET;
	reg |= (BCM2835_PASSWORD << BCM2835_PASSWORD_SHIFT);
	WRITE(sc, BCM2835_RSTC_REG, reg);
}

static void
bcmwd_stop(struct bcmwd_softc *sc)
{

	WRITE(sc, BCM2835_RSTC_REG,
	    (BCM2835_PASSWORD << BCM2835_PASSWORD_SHIFT) |
	    BCM2835_RSTC_RESET);
}

static void
bcmwd_watchdog_fn(void *private, u_int cmd, int *error)
{
	struct bcmwd_softc *sc;
	uint64_t sec;

	sc = private;
	mtx_lock_spin(&sc->mtx);

	cmd &= WD_INTERVAL;

	if (cmd > 0) {
		sec = ((uint64_t)1 << (cmd & WD_INTERVAL)) / 1000000000;
		if (sec == 0 || sec > 15) {
			/*
			 * Can't arm
			 * disable watchdog as watchdog(9) requires
			 */
			bcmwd_stop(sc);
			mtx_unlock_spin(&sc->mtx);
			device_printf(sc->dev,
			    "Can't arm, timeout must be between 1-15 seconds\n");
			*error = EINVAL;
			return;
		}

		bcmwd_start(sc, sec << 16);
		*error = 0;
	} else
		bcmwd_stop(sc);

	mtx_unlock_spin(&sc->mtx);
}

/*
 * Timeouts beyond the limit of the hardware: a callout reloads the timer until
 * the rest of the requested time fits.  Callouts don't run in the debugger and
 * after a panic, so there an armed watchdog resets the board within 15 seconds
 * after the last reload, unless something (as the dump code) pats it.
 */
static void
bcmwd_bcm2712_reload(void *arg)
{
	struct bcmwd_softc *sc;
	sbintime_t left;

	sc = arg;
	mtx_lock_spin(&sc->mtx);
	/* Disarmed while the callout was about to run. */
	if (sc->deadline == 0)
		goto out;

	left = sc->deadline - sbinuptime();
	bcmwd_start(sc, MAX(1, BCMWD_SBT_TO_TICKS(MAX(0,
	    MIN(left, BCMWD_HW_MAX)))));
	/* The locks of the callout code are no use if the CPUs are stopped. */
	if (left > BCMWD_HW_MAX && !SCHEDULER_STOPPED())
		callout_reset_sbt(&sc->reload, BCMWD_RELOAD, 0,
		    bcmwd_bcm2712_reload, sc, 0);
out:
	mtx_unlock_spin(&sc->mtx);
}

static void
bcmwd_bcm2712_disarm(struct bcmwd_softc *sc)
{

	mtx_lock_spin(&sc->mtx);
	sc->deadline = 0;
	bcmwd_stop(sc);
	if (!SCHEDULER_STOPPED())
		callout_stop(&sc->reload);
	mtx_unlock_spin(&sc->mtx);
}

static void
bcmwd_bcm2712_watchdog_sbt_fn(void *private, sbintime_t sbt,
    sbintime_t *error_sbt __unused, int *error)
{
	struct bcmwd_softc *sc;
	sbintime_t now;

	sc = private;
	if (sbt < SBT_1S) {
		/* watchdog(9) requires to disable it if it can't be armed. */
		bcmwd_bcm2712_disarm(sc);
		if (sbt != 0) {
			device_printf(sc->dev,
			    "Can't arm, timeout must be at least 1 second\n");
			*error = EINVAL;
		}
		return;
	}

	mtx_lock_spin(&sc->mtx);
	now = sbinuptime();
	sc->deadline = sbt < SBT_MAX - now ? now + sbt : SBT_MAX;
	mtx_unlock_spin(&sc->mtx);
	bcmwd_bcm2712_reload(sc);
	*error = 0;
}

/*
 * The debugger only knows the legacy interface.  Everything else has called
 * the handler above already, with the time before it was rounded.
 */
static void
bcmwd_bcm2712_watchdog_fn(void *private, u_int cmd, int *error)
{
	sbintime_t error_sbt, sbt;

	if (!kdb_active || dumping)
		return;

	cmd &= WD_INTERVAL;
	/* 2^60 ns are more than 36 years and don't overflow. */
	sbt = cmd == WD_TO_NEVER ? 0 : nstosbt(1ULL << MIN(cmd, 60));
	error_sbt = 0;
	bcmwd_bcm2712_watchdog_sbt_fn(private, sbt, &error_sbt, error);
}

/*
 * PSCI resets the BCM2712: this is what happens without this driver, and it
 * comes late enough to let the panic message be read.  The watchdog, armed for
 * a short time, is the fallback if the firmware hangs or returns.
 */
static void
bcmwd_bcm2712_reboot(void *private, int howto)
{
	struct bcmwd_softc *sc;

	/* "watchdogd -x" leaves it armed, and a halted board must stay halted. */
	sc = private;
	bcmwd_bcm2712_disarm(sc);
	if ((howto & (RB_HALT | RB_POWEROFF)) != 0)
		return;

	mtx_lock_spin(&sc->mtx);
	bcmwd_start(sc, BCMWD_SBT_TO_TICKS(BCMWD_REBOOT_GUARD));
	mtx_unlock_spin(&sc->mtx);
}

void
bcmwd_watchdog_reset(void)
{

	if (bcmwd_lsc == NULL)
		return;

	WRITE(bcmwd_lsc, BCM2835_WDOG_REG,
	    (BCM2835_PASSWORD << BCM2835_PASSWORD_SHIFT) | 10);

	WRITE(bcmwd_lsc, BCM2835_RSTC_REG,
	    (READ(bcmwd_lsc, BCM2835_RSTC_REG) & BCM2835_RSTC_WRCFG_CLR) |
		(BCM2835_PASSWORD << BCM2835_PASSWORD_SHIFT) |
		BCM2835_RSTC_WRCFG_FULL_RESET);
}

/*
 * The power manager of the BCM2712 also has the reset of the V3D.  Other
 * models have something else at this offset.
 */
static struct bcmwd_softc *
bcm2712_pm_get_softc(void)
{
	struct bcmwd_softc *sc;

	sc = bcmwd_lsc;
	if (sc == NULL || !ofw_bus_is_compatible(sc->dev, "brcm,bcm2712-pm") ||
	    rman_get_size(sc->res) < BCM2712_PM_GRAFX + sizeof(uint32_t))
		return (NULL);
	return (sc);
}

int
bcm2712_pm_v3d_get(uint32_t *val)
{
	struct bcmwd_softc *sc;

	sc = bcm2712_pm_get_softc();
	if (sc == NULL)
		return (ENXIO);
	mtx_lock_spin(&sc->mtx);
	*val = bus_space_read_4(sc->bst, sc->bsh, BCM2712_PM_GRAFX);
	mtx_unlock_spin(&sc->mtx);
	return (0);
}

/* Takes the V3D out of reset or puts it into reset. */
int
bcm2712_pm_v3d_set(bool on)
{
	struct bcmwd_softc *sc;
	uint32_t reg;

	sc = bcm2712_pm_get_softc();
	if (sc == NULL)
		return (ENXIO);
	mtx_lock_spin(&sc->mtx);
	reg = bus_space_read_4(sc->bst, sc->bsh, BCM2712_PM_GRAFX);
	reg &= ~(BCM2835_PASSWORD_MASK | BCM2712_PM_GRAFX_V3DRSTN);
	reg |= (uint32_t)BCM2835_PASSWORD << BCM2835_PASSWORD_SHIFT;
	if (on)
		reg |= BCM2712_PM_GRAFX_V3DRSTN;
	bus_space_write_4(sc->bst, sc->bsh, BCM2712_PM_GRAFX, reg);
	mtx_unlock_spin(&sc->mtx);
	return (0);
}

static void
bcmwd_reboot_system(void *sc, int howto)
{
	int cmd, error = 0;

	/* Only handle reset. */
	if (howto & RB_HALT || howto & RB_POWEROFF)
		return;

	printf("Resetting system ... ");

	cmd = WD_TO_1SEC;
	bcmwd_watchdog_fn(sc, cmd, &error);

	/* Wait for watchdog timeout. */
	DELAY(2000000);

	/* Not reached ... one hopes. */
	printf("failed to reset (errno %d).\n", error);
}

static device_method_t bcmwd_methods[] = {
	DEVMETHOD(device_probe, bcmwd_probe),
	DEVMETHOD(device_attach, bcmwd_attach),

	DEVMETHOD_END
};

static driver_t bcmwd_driver = {
	"bcmwd",
	bcmwd_methods,
	sizeof(struct bcmwd_softc),
};

DRIVER_MODULE(bcmwd, simplebus, bcmwd_driver, 0, 0);
