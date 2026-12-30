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
 * RP1 Cortex-M3 firmware RPC driver (Raspberry Pi 5, Phase 1 safe skeleton).
 *
 * Hardware notes (see src/tools/rpi/docs/specs/rp1-mbox.md):
 * - Compatible: "raspberrypi,rp1-firmware"
 * - Located at device-tree root (ofwbus/simplebus), NOT under the rp1
 *   PCIe simplebus.  Its shmem property references shmem@ff00 (0x100 bytes)
 *   inside sram@400000.
 * - Because the node also carries "simple-mfd", this driver must be preloaded
 *   via /boot/loader.conf (rp1_mbox_load="YES", rp1_firmware_load="YES") and
 *   registered with EARLY_DRIVER_MODULE at BUS_PASS_BUS + BUS_PASS_ORDER_LATE;
 *   a post-boot kldload will not attach because simple_mfd claims it first.
 * - Because rp1_firmware attaches earlier than rp1_mbox, future transport
 *   initialization must NOT run in attach; defer it until rp1_mbox is ready.
 *
 * Safety default:
 * - Unless hw.rp1_firmware.enable is set to 1, attach succeeds dormant
 *   without binding shared SRAM or issuing mailbox IPC.
 * - Unverified transport calls are guarded by RP1_FIRMWARE_HW_VERIFIED (0);
 *   rp1_fw_call() returns EOPNOTSUPP instead of performing unverified writes.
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

#include <arm64/broadcom/bcm2712/rp1_firmware.h>

/* Set to 1 only after RP1 mailbox/shmem ABI and RPC framing are verified. */
#define	RP1_FIRMWARE_HW_VERIFIED	0

SYSCTL_NODE(_hw, OID_AUTO, rp1_firmware, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "RP1 Cortex-M3 firmware RPC interface");

static int rp1_firmware_enable = 0;
SYSCTL_INT(_hw_rp1_firmware, OID_AUTO, enable, CTLFLAG_RDTUN,
    &rp1_firmware_enable, 0,
    "Enable RP1 firmware driver bring-up (0 = dormant, no IPC)");

struct rp1_firmware_softc {
	device_t		dev;
	struct sysctl_ctx_list	sysctl_ctx;
	struct sx		sx;
	const char		*state;
	bool			enabled;
	uint64_t		rpc_ok;
	uint64_t		rpc_timeouts;
	uint64_t		rpc_errors;
};

static struct sx rp1_fw_global_sx;
SX_SYSINIT(rp1_fw_global_sx, &rp1_fw_global_sx, "rp1_fw_global");
static struct rp1_firmware_softc *rp1_fw_sc;

static struct ofw_compat_data compat_data[] = {
	{ "raspberrypi,rp1-firmware",	1 },
	{ NULL,				0 }
};

bool
rp1_fw_ready(void)
{
#if !RP1_FIRMWARE_HW_VERIFIED
	return (false);
#else
	struct rp1_firmware_softc *sc;
	bool ready;

	sx_slock(&rp1_fw_global_sx);
	sc = rp1_fw_sc;
	ready = (sc != NULL && sc->enabled);
	sx_sunlock(&rp1_fw_global_sx);
	return (ready);
#endif
}

int
rp1_fw_call(uint32_t cmd __unused, const void *req, size_t req_len,
    void *resp, size_t resp_len, uint32_t timeout_ms)
{
	struct rp1_firmware_softc *sc;

	if (req_len > 0 && req == NULL)
		return (EINVAL);
	if (resp_len > 0 && resp == NULL)
		return (EINVAL);
	if (timeout_ms == 0)
		timeout_ms = RP1_FW_DEFAULT_TIMEOUT_MS;
	else if (timeout_ms > RP1_FW_MAX_TIMEOUT_MS)
		return (EINVAL);

	sx_slock(&rp1_fw_global_sx);
	sc = rp1_fw_sc;
	if (sc == NULL || !sc->enabled) {
		sx_sunlock(&rp1_fw_global_sx);
		return (EOPNOTSUPP);
	}

	sx_xlock(&sc->sx);
#if !RP1_FIRMWARE_HW_VERIFIED
	sx_xunlock(&sc->sx);
	sx_sunlock(&rp1_fw_global_sx);
	return (EOPNOTSUPP);
#else
	/*
	 * Hook point for verified RP1 Cortex-M3 shmem/mailbox RPC exchange.
	 */
	sx_xunlock(&sc->sx);
	sx_sunlock(&rp1_fw_global_sx);
	return (EOPNOTSUPP);
#endif
}

static int
rp1_firmware_sysctl_state(struct sysctl_oid *oidp, void *arg1,
    intmax_t arg2 __unused, struct sysctl_req *req)
{
	struct rp1_firmware_softc *sc;
	const char *state;

	sc = arg1;
	/* Lockless read: sc->sx may be destroyed before sysctl teardown. */
	state = sc->state != NULL ? sc->state : "unknown";
	return (sysctl_handle_string(oidp, __DECONST(char *, state), 0, req));
}

static int
rp1_firmware_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "RP1 Firmware");
	return (BUS_PROBE_DEFAULT);
}

static int
rp1_firmware_attach(device_t dev)
{
	struct rp1_firmware_softc *sc;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid *tree;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->state = "disabled";
	sc->enabled = false;
	sx_init(&sc->sx, device_get_nameunit(dev));

	sysctl_ctx_init(&sc->sysctl_ctx);
	ctx = &sc->sysctl_ctx;
	tree = device_get_sysctl_tree(dev);
	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "state",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    rp1_firmware_sysctl_state, "A", "Driver bring-up state");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "rpc_ok",
	    CTLFLAG_RD, &sc->rpc_ok, 0, "Completed RP1 firmware RPCs");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "rpc_timeouts",
	    CTLFLAG_RD, &sc->rpc_timeouts, 0, "Timed-out RP1 firmware RPCs");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "rpc_errors",
	    CTLFLAG_RD, &sc->rpc_errors, 0, "Failed RP1 firmware RPCs");

	if (!rp1_firmware_enable) {
		device_printf(dev, "not enabled, see hw.rp1_firmware.enable\n");
		return (0);
	}

#if !RP1_FIRMWARE_HW_VERIFIED
	device_printf(dev,
	    "RP1 firmware transport is unverified (stub mode)\n");
#endif

	sx_xlock(&rp1_fw_global_sx);
	sx_xlock(&sc->sx);
	sc->enabled = true;
	sc->state = RP1_FIRMWARE_HW_VERIFIED ? "ready" : "stub";
	if (rp1_fw_sc == NULL)
		rp1_fw_sc = sc;
	sx_xunlock(&sc->sx);
	sx_xunlock(&rp1_fw_global_sx);

	device_printf(dev, "%s (rpc=%s)\n",
	    RP1_FIRMWARE_HW_VERIFIED ? "ready" : "stub",
	    RP1_FIRMWARE_HW_VERIFIED ? "enabled" : "disabled");
	return (0);
}

static int
rp1_firmware_detach(device_t dev)
{
	struct rp1_firmware_softc *sc;

	sc = device_get_softc(dev);
	sx_xlock(&rp1_fw_global_sx);
	sx_xlock(&sc->sx);
	sc->enabled = false;
	if (rp1_fw_sc == sc)
		rp1_fw_sc = NULL;
	sx_xunlock(&sc->sx);
	sx_xunlock(&rp1_fw_global_sx);

	sysctl_ctx_free(&sc->sysctl_ctx);
	sx_destroy(&sc->sx);
	return (0);
}

static device_method_t rp1_firmware_methods[] = {
	DEVMETHOD(device_probe,		rp1_firmware_probe),
	DEVMETHOD(device_attach,	rp1_firmware_attach),
	DEVMETHOD(device_detach,	rp1_firmware_detach),
	DEVMETHOD_END
};

DEFINE_CLASS_0(rp1_firmware, rp1_firmware_driver, rp1_firmware_methods,
    sizeof(struct rp1_firmware_softc));
EARLY_DRIVER_MODULE(rp1_firmware, simplebus, rp1_firmware_driver, 0, 0,
    BUS_PASS_BUS + BUS_PASS_ORDER_LATE);
EARLY_DRIVER_MODULE(rp1_firmware, ofwbus, rp1_firmware_driver, 0, 0,
    BUS_PASS_BUS + BUS_PASS_ORDER_LATE);
MODULE_DEPEND(rp1_firmware, rp1_mbox, 1, 1, 1);
MODULE_VERSION(rp1_firmware, 1);
