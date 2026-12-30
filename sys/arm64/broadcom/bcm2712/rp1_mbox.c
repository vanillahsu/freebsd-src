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
 * RP1 mailbox transport driver (Raspberry Pi 5, Phase 1 safe skeleton).
 *
 * Hardware notes (see src/tools/rpi/docs/specs/rp1-mbox.md):
 * - Compatible: "raspberrypi,rp1-mbox"
 * - RP1 BAR1 offset 0x40008000, size 0x4000, IRQ 58 (level high)
 * - Communicates with RP1's internal Cortex-M3 firmware (distinct from
 *   BCM2712 VideoCore bcm2835-mbox).
 *
 * Safety default:
 * - Unless hw.rp1_mbox.enable is set to 1, attach succeeds dormant without
 *   allocating MMIO/IRQ resources or touching any hardware registers.
 * - Register layout and doorbell protocol are guarded by RP1_MBOX_HW_VERIFIED
 *   (0); zero unverified register writes are performed.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

/* Set to 1 only after RP1 mailbox registers and IRQ behavior are verified. */
#define	RP1_MBOX_HW_VERIFIED		0

SYSCTL_NODE(_hw, OID_AUTO, rp1_mbox, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "RP1 mailbox transport");

static int rp1_mbox_enable = 0;
SYSCTL_INT(_hw_rp1_mbox, OID_AUTO, enable, CTLFLAG_RDTUN, &rp1_mbox_enable, 0,
    "Enable RP1 mailbox driver bring-up (0 = dormant, no MMIO/IRQ access)");

struct rp1_mbox_softc {
	device_t		dev;
	struct sysctl_ctx_list	sysctl_ctx;
	struct sx		sx;
	const char		*state;
	uint64_t		tx_ok;
	uint64_t		timeouts;
};

static struct ofw_compat_data compat_data[] = {
	{ "raspberrypi,rp1-mbox",	1 },
	{ NULL,				0 }
};

static int
rp1_mbox_sysctl_state(struct sysctl_oid *oidp, void *arg1,
    intmax_t arg2 __unused, struct sysctl_req *req)
{
	struct rp1_mbox_softc *sc;
	const char *state;

	sc = arg1;
	/* Lockless read: sc->sx may be destroyed before sysctl teardown. */
	state = sc->state != NULL ? sc->state : "unknown";
	return (sysctl_handle_string(oidp, __DECONST(char *, state), 0, req));
}

static int
rp1_mbox_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "RP1 Mailbox");
	return (BUS_PROBE_DEFAULT);
}

static int
rp1_mbox_attach(device_t dev)
{
	struct rp1_mbox_softc *sc;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid *tree;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->state = "disabled";
	sx_init(&sc->sx, device_get_nameunit(dev));

	sysctl_ctx_init(&sc->sysctl_ctx);
	ctx = &sc->sysctl_ctx;
	tree = device_get_sysctl_tree(dev);
	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "state",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    rp1_mbox_sysctl_state, "A", "Driver bring-up state");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "tx_ok",
	    CTLFLAG_RD, &sc->tx_ok, 0, "Completed RP1 mailbox doorbells");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "timeouts",
	    CTLFLAG_RD, &sc->timeouts, 0, "Timed-out RP1 mailbox operations");

	if (!rp1_mbox_enable) {
		device_printf(dev, "not enabled, see hw.rp1_mbox.enable\n");
		return (0);
	}

#if !RP1_MBOX_HW_VERIFIED
	device_printf(dev,
	    "RP1 mailbox hardware access is unverified (stub mode)\n");
#endif

	sx_xlock(&sc->sx);
	sc->state = RP1_MBOX_HW_VERIFIED ? "ready" : "stub";
	sx_xunlock(&sc->sx);

	device_printf(dev, "%s (hw=%s)\n",
	    RP1_MBOX_HW_VERIFIED ? "ready" : "stub",
	    RP1_MBOX_HW_VERIFIED ? "enabled" : "disabled");
	return (0);
}

static int
rp1_mbox_detach(device_t dev)
{
	struct rp1_mbox_softc *sc;

	sc = device_get_softc(dev);
	sysctl_ctx_free(&sc->sysctl_ctx);
	sx_destroy(&sc->sx);
	return (0);
}

static device_method_t rp1_mbox_methods[] = {
	DEVMETHOD(device_probe,		rp1_mbox_probe),
	DEVMETHOD(device_attach,	rp1_mbox_attach),
	DEVMETHOD(device_detach,	rp1_mbox_detach),
	DEVMETHOD_END
};

DEFINE_CLASS_0(rp1_mbox, rp1_mbox_driver, rp1_mbox_methods,
    sizeof(struct rp1_mbox_softc));
DRIVER_MODULE(rp1_mbox, simplebus, rp1_mbox_driver, 0, 0);
MODULE_VERSION(rp1_mbox, 1);
