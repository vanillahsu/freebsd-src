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
 * RP1 Programmable I/O (PIO) driver (Raspberry Pi 5, Phase 1 safe skeleton).
 *
 * Hardware notes (see src/tools/rpi/docs/specs/rp1-pio.md):
 * - Compatible: "raspberrypi,rp1-pio" (RP1 BAR1 offset 0x40178000)
 * - Unlike BCM2712 peripherals using VideoCore bcm2835-mbox, RP1 PIO is
 *   managed by RP1's internal Cortex-M3 firmware over a dedicated RP1
 *   mailbox/RPC channel.  bcm2835_firmware is listed as MODULE_DEPEND only
 *   as the existing Pi 5 firmware module in-tree until rp1_mbox/rp1_firmware
 *   are implemented.
 *
 * Safety default:
 * - Unless hw.rp1_pio.enable is set to 1, attach succeeds dormant without
 *   creating /dev/pio* or sending any firmware mailbox IPC.
 * - All unverified firmware mailbox / hardware submit paths are guarded by
 *   RP1_PIO_HW_VERIFIED (0) and return EOPNOTSUPP instead of touching
 *   unverified mailbox offsets or registers.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <machine/atomic.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm64/broadcom/bcm2712/rp1_pio_ioctl.h>

/* Set to 1 only after RP1 mailbox/RPC ABI and PIO ops are verified. */
#define	RP1_PIO_HW_VERIFIED		0

SYSCTL_NODE(_hw, OID_AUTO, rp1_pio, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "RP1 Programmable I/O (PIO)");

static int rp1_pio_enable = 0;
SYSCTL_INT(_hw_rp1_pio, OID_AUTO, enable, CTLFLAG_RDTUN, &rp1_pio_enable, 0,
    "Enable RP1 PIO driver bring-up (0 = dormant, no /dev/pio* or IPC)");

struct rp1_pio_softc;

#if RP1_PIO_HW_VERIFIED
/*
 * RP1 PIO firmware RPC framing (placeholder ABI).
 *
 * Command IDs, header layout, and payload framing below are structured
 * placeholders ready to bind to the RP1 Cortex-M3 mailbox transport once
 * rp1_mbox / rp1_firmware land and opcodes are verified against upstream
 * RP1 firmware.
 */
#define	RP1_PIO_RPC_MAX_PAYLOAD_WORDS	260
#define	RP1_PIO_RPC_MAX_PAYLOAD_BYTES	\
    (RP1_PIO_RPC_MAX_PAYLOAD_WORDS * sizeof(uint32_t))

enum rp1_pio_rpc_cmd {
	RP1_PIO_RPC_GET_VERSION = 1,
	RP1_PIO_RPC_SM_CLAIM,
	RP1_PIO_RPC_SM_UNCLAIM,
	RP1_PIO_RPC_SM_CLAIM_UNUSED,
	RP1_PIO_RPC_ADD_PROGRAM,
	RP1_PIO_RPC_REMOVE_PROGRAM,
	RP1_PIO_RPC_SM_INIT,
	RP1_PIO_RPC_SM_CONFIG,
	RP1_PIO_RPC_SM_SET_ENABLED,
	RP1_PIO_RPC_SM_RESTART,
	RP1_PIO_RPC_SM_EXEC,
	RP1_PIO_RPC_SM_PUT,
	RP1_PIO_RPC_SM_GET,
	RP1_PIO_RPC_SM_XFER_BUF,
	RP1_PIO_RPC_GPIO_INIT,
	RP1_PIO_RPC_SM_SET_PINS,
	RP1_PIO_RPC_SM_SET_PINDIRS,
	RP1_PIO_RPC_CMD_MAX = RP1_PIO_RPC_SM_SET_PINDIRS,
};

struct rp1_pio_rpc_hdr {
	uint32_t	cmd;		/* enum rp1_pio_rpc_cmd */
	uint32_t	seq;		/* Monotonic sequence number */
	uint32_t	payload_len;	/* Payload length in bytes */
	uint32_t	status;		/* 0 = OK, nonzero = firmware error */
};

struct rp1_pio_rpc_msg {
	struct rp1_pio_rpc_hdr	hdr;
	uint32_t		payload[RP1_PIO_RPC_MAX_PAYLOAD_WORDS];
};

_Static_assert(sizeof(struct rp1_pio_sm_xfer_buf) <=
    RP1_PIO_RPC_MAX_PAYLOAD_BYTES,
    "RP1 PIO RPC payload buffer too small for rp1_pio_sm_xfer_buf");
#endif

struct rp1_pio_client {
	struct rp1_pio_softc	*sc;
	uint32_t		claimed_sm_mask;
};

struct rp1_pio_softc {
	device_t		dev;
	struct cdev		*cdev;
	struct sysctl_ctx_list	sysctl_ctx;
	struct sx		sx;
	const char		*state;
	bool			dying;
	u_int			open_count;
	uint32_t		fw_version;
	uint32_t		sm_claimed_mask;
	uint64_t		rpc_ok;
	uint64_t		rpc_timeouts;
#if RP1_PIO_HW_VERIFIED
	uint32_t		rpc_seq;
	struct rp1_pio_rpc_msg	rpc_req;
	struct rp1_pio_rpc_msg	rpc_resp;
#endif
};

static struct ofw_compat_data compat_data[] = {
	{ "raspberrypi,rp1-pio",	1 },
	{ NULL,				0 }
};

static d_open_t rp1_pio_dev_open;
static d_ioctl_t rp1_pio_dev_ioctl;

static struct cdevsw rp1_pio_cdevsw = {
	.d_version =		D_VERSION,
	.d_open =		rp1_pio_dev_open,
	.d_ioctl =		rp1_pio_dev_ioctl,
	.d_name =		"pio",
};

#if RP1_PIO_HW_VERIFIED
static bool
rp1_pio_rpc_cmd_valid(uint32_t cmd)
{
	return (cmd >= RP1_PIO_RPC_GET_VERSION &&
	    cmd <= RP1_PIO_RPC_CMD_MAX);
}

static int
rp1_pio_rpc_init_req(struct rp1_pio_softc *sc, struct rp1_pio_rpc_msg *req,
    enum rp1_pio_rpc_cmd cmd, const void *payload, size_t payload_len)
{
	size_t padded_len;

	if (sc == NULL || req == NULL || !rp1_pio_rpc_cmd_valid(cmd))
		return (EINVAL);
	if (payload_len > RP1_PIO_RPC_MAX_PAYLOAD_BYTES)
		return (EINVAL);
	if (payload_len > 0 && payload == NULL)
		return (EINVAL);

	req->hdr.cmd = (uint32_t)cmd;
	req->hdr.seq = ++sc->rpc_seq;
	req->hdr.payload_len = (uint32_t)payload_len;
	req->hdr.status = 0;

	if (payload_len > 0) {
		memcpy(req->payload, payload, payload_len);
		padded_len = roundup2(payload_len, sizeof(uint32_t));
		if (padded_len > payload_len)
			memset((uint8_t *)req->payload + payload_len, 0,
			    padded_len - payload_len);
	}
	return (0);
}

static int
rp1_pio_rpc_validate_resp(const struct rp1_pio_rpc_msg *req,
    const struct rp1_pio_rpc_msg *resp, size_t min_payload_len,
    size_t max_payload_len)
{
	if (req == NULL || resp == NULL)
		return (EINVAL);
	if (resp->hdr.cmd != req->hdr.cmd || resp->hdr.seq != req->hdr.seq)
		return (EPROTO);
	if (resp->hdr.payload_len > RP1_PIO_RPC_MAX_PAYLOAD_BYTES)
		return (EPROTO);
	if (resp->hdr.payload_len < min_payload_len ||
	    resp->hdr.payload_len > max_payload_len)
		return (EPROTO);
	return (0);
}

static int
rp1_pio_rpc_transport(struct rp1_pio_softc *sc __unused,
    const struct rp1_pio_rpc_msg *req __unused,
    struct rp1_pio_rpc_msg *resp __unused,
    uint32_t timeout_ms __unused)
{
	/*
	 * Hook point for RP1 Cortex-M3 mailbox transport (rp1_fw_call).
	 * Returns EOPNOTSUPP until rp1_mbox / rp1_firmware are implemented.
	 */
	return (EOPNOTSUPP);
}

static int
rp1_pio_rpc_call(struct rp1_pio_softc *sc, enum rp1_pio_rpc_cmd cmd,
    const void *req_payload, size_t req_len,
    void *resp_payload, size_t min_resp_len, size_t max_resp_len,
    uint32_t timeout_ms)
{
	struct rp1_pio_rpc_msg *req, *resp;
	sbintime_t deadline;
	int error;

	sx_assert(&sc->sx, SA_XLOCKED);

	if (max_resp_len > RP1_PIO_RPC_MAX_PAYLOAD_BYTES ||
	    min_resp_len > max_resp_len)
		return (EINVAL);
	if (max_resp_len > 0 && resp_payload == NULL)
		return (EINVAL);
	if (timeout_ms == 0)
		timeout_ms = RP1_PIO_DEFAULT_TIMEOUT_MS;
	else if (timeout_ms > RP1_PIO_MAX_TIMEOUT_MS)
		return (EINVAL);

	req = &sc->rpc_req;
	resp = &sc->rpc_resp;
	error = rp1_pio_rpc_init_req(sc, req, cmd, req_payload, req_len);
	if (error != 0)
		return (error);
	memset(resp, 0, sizeof(resp->hdr));

	deadline = sbinuptime() + (sbintime_t)timeout_ms * SBT_1MS;
	error = rp1_pio_rpc_transport(sc, req, resp, timeout_ms);
	if (error == ETIMEDOUT || (error == 0 && sbinuptime() > deadline)) {
		sc->rpc_timeouts++;
		return (ETIMEDOUT);
	}
	if (error != 0)
		return (error);

	error = rp1_pio_rpc_validate_resp(req, resp, min_resp_len,
	    max_resp_len);
	if (error != 0)
		return (error);
	if (resp->hdr.status != 0)
		return (EIO);

	if (resp->hdr.payload_len > 0)
		memcpy(resp_payload, resp->payload, resp->hdr.payload_len);
	sc->rpc_ok++;
	return (0);
}
#endif

static void
rp1_pio_client_dtor(void *arg)
{
	struct rp1_pio_client *client;
	struct rp1_pio_softc *sc;

	client = arg;
	sc = client->sc;
	if (sc != NULL) {
		sx_xlock(&sc->sx);
		if (client->claimed_sm_mask != 0) {
#if RP1_PIO_HW_VERIFIED
			struct rp1_pio_sm_claim unclaim;
			uint32_t sm;

			for (sm = 0; sm < RP1_PIO_MAX_SM; sm++) {
				if ((client->claimed_sm_mask & (1u << sm)) == 0)
					continue;
				memset(&unclaim, 0, sizeof(unclaim));
				unclaim.sm = sm;
				(void)rp1_pio_rpc_call(sc,
				    RP1_PIO_RPC_SM_UNCLAIM,
				    &unclaim, sizeof(unclaim), NULL, 0, 0, 0);
			}
#endif
			sc->sm_claimed_mask &= ~client->claimed_sm_mask;
			client->claimed_sm_mask = 0;
		}
		if (sc->open_count > 0)
			sc->open_count--;
		sx_xunlock(&sc->sx);
	}
	free(client, M_DEVBUF);
}

static int
rp1_pio_dev_open(struct cdev *cdev, int oflags __unused, int devtype __unused,
    struct thread *td __unused)
{
	struct rp1_pio_softc *sc;
	struct rp1_pio_client *client;
	int error;

	sc = cdev->si_drv1;
	sx_xlock(&sc->sx);
	if (sc->dying) {
		sx_xunlock(&sc->sx);
		return (ENXIO);
	}
	sc->open_count++;
	sx_xunlock(&sc->sx);

	client = malloc(sizeof(*client), M_DEVBUF, M_WAITOK | M_ZERO);
	client->sc = sc;

	error = devfs_set_cdevpriv(client, rp1_pio_client_dtor);
	if (error != 0)
		rp1_pio_client_dtor(client);
	return (error);
}

static int
rp1_pio_ioc_get_info(struct rp1_pio_softc *sc, struct rp1_pio_info *info)
{
	memset(info, 0, sizeof(*info));
	info->fw_version = sc->fw_version;
	info->num_pio = 1;
	info->num_sm = RP1_PIO_MAX_SM;
	info->imem_size = RP1_PIO_MAX_INSTR;
#if RP1_PIO_HW_VERIFIED
	info->flags |= RP1_PIO_INFO_FLAG_HW_VERIFIED;
#endif
	return (0);
}

static int
rp1_pio_dev_ioctl(struct cdev *cdev __unused, u_long cmd, caddr_t data,
    int fflag __unused, struct thread *td __unused)
{
	struct rp1_pio_client *client;
	struct rp1_pio_softc *sc;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	sc = client->sc;

	sx_xlock(&sc->sx);
	if (sc->dying) {
		sx_xunlock(&sc->sx);
		return (ENXIO);
	}

	switch (cmd) {
	case PIO_IOC_GET_INFO:
		error = rp1_pio_ioc_get_info(sc, (struct rp1_pio_info *)data);
		break;

	case PIO_IOC_SM_CLAIM:
	case PIO_IOC_SM_UNCLAIM: {
		struct rp1_pio_sm_claim *req = (struct rp1_pio_sm_claim *)data;

		if (req->sm >= RP1_PIO_MAX_SM || req->reserved != 0) {
			error = EINVAL;
			break;
		}
#if !RP1_PIO_HW_VERIFIED
		error = EOPNOTSUPP;
#else
		error = rp1_pio_rpc_call(sc,
		    cmd == PIO_IOC_SM_CLAIM ? RP1_PIO_RPC_SM_CLAIM :
		    RP1_PIO_RPC_SM_UNCLAIM,
		    req, sizeof(*req), NULL, 0, 0, 0);
#endif
		break;
	}

	case PIO_IOC_CLAIM_UNUSED: {
		struct rp1_pio_sm_claim *req = (struct rp1_pio_sm_claim *)data;

		if (req->reserved != 0) {
			error = EINVAL;
			break;
		}
#if !RP1_PIO_HW_VERIFIED
		error = EOPNOTSUPP;
#else
		error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_SM_CLAIM_UNUSED,
		    req, sizeof(*req), req, sizeof(*req), sizeof(*req), 0);
#endif
		break;
	}

	case PIO_IOC_ADD_PROGRAM: {
		struct rp1_pio_program *req = (struct rp1_pio_program *)data;

		if (req->length == 0 || req->length > RP1_PIO_MAX_INSTR ||
		    req->reserved != 0) {
			error = EINVAL;
			break;
		}
		if (req->origin != RP1_PIO_ORIGIN_ANY &&
		    (req->origin < 0 ||
		    req->origin + req->length > RP1_PIO_MAX_INSTR)) {
			error = EINVAL;
			break;
		}
#if !RP1_PIO_HW_VERIFIED
		error = EOPNOTSUPP;
#else
		error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_ADD_PROGRAM,
		    req, sizeof(*req), req, sizeof(*req), sizeof(*req), 0);
#endif
		break;
	}

	case PIO_IOC_REMOVE_PROGRAM: {
		struct rp1_pio_remove_program *req =
		    (struct rp1_pio_remove_program *)data;

		if (req->length == 0 || req->length > RP1_PIO_MAX_INSTR ||
		    (uint32_t)req->offset + req->length > RP1_PIO_MAX_INSTR) {
			error = EINVAL;
			break;
		}
#if !RP1_PIO_HW_VERIFIED
		error = EOPNOTSUPP;
#else
		error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_REMOVE_PROGRAM,
		    req, sizeof(*req), NULL, 0, 0, 0);
#endif
		break;
	}

	case PIO_IOC_SM_CONFIG: {
		struct rp1_pio_sm_config *req =
		    (struct rp1_pio_sm_config *)data;

		if (req->sm >= RP1_PIO_MAX_SM || req->flags != 0 ||
		    req->reserved[0] != 0 || req->reserved[1] != 0 ||
		    req->reserved[2] != 0) {
			error = EINVAL;
			break;
		}
		if (req->wrap_target >= RP1_PIO_MAX_INSTR ||
		    req->wrap >= RP1_PIO_MAX_INSTR ||
		    req->in_base >= 32 || req->in_count > 32 ||
		    req->out_base >= 32 || req->out_count > 32 ||
		    req->set_base >= 32 || req->set_count > 5 ||
		    req->sideset_base >= 32 || req->sideset_count > 5) {
			error = EINVAL;
			break;
		}
		if (req->pull_thresh > 32 || req->push_thresh > 32 ||
		    req->in_shiftdir > 1 || req->out_shiftdir > 1) {
			error = EINVAL;
			break;
		}
#if !RP1_PIO_HW_VERIFIED
		error = EOPNOTSUPP;
#else
		error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_SM_CONFIG,
		    req, sizeof(*req), NULL, 0, 0, 0);
#endif
		break;
	}

	case PIO_IOC_SM_INIT:
	case PIO_IOC_SM_SET_ENABLED:
	case PIO_IOC_SM_RESTART:
	case PIO_IOC_SM_EXEC:
	case PIO_IOC_SM_SET_PINS:
	case PIO_IOC_SM_SET_PINDIRS: {
		struct rp1_pio_sm_ctrl *req = (struct rp1_pio_sm_ctrl *)data;

		if (req->sm >= RP1_PIO_MAX_SM ||
		    req->timeout_ms > RP1_PIO_MAX_TIMEOUT_MS) {
			error = EINVAL;
			break;
		}
#if !RP1_PIO_HW_VERIFIED
		error = EOPNOTSUPP;
#else
		enum rp1_pio_rpc_cmd rpc_cmd;

		switch (cmd) {
		case PIO_IOC_SM_INIT:
			rpc_cmd = RP1_PIO_RPC_SM_INIT;
			break;
		case PIO_IOC_SM_SET_ENABLED:
			rpc_cmd = RP1_PIO_RPC_SM_SET_ENABLED;
			break;
		case PIO_IOC_SM_RESTART:
			rpc_cmd = RP1_PIO_RPC_SM_RESTART;
			break;
		case PIO_IOC_SM_EXEC:
			rpc_cmd = RP1_PIO_RPC_SM_EXEC;
			break;
		case PIO_IOC_SM_SET_PINS:
			rpc_cmd = RP1_PIO_RPC_SM_SET_PINS;
			break;
		default:
			rpc_cmd = RP1_PIO_RPC_SM_SET_PINDIRS;
			break;
		}
		error = rp1_pio_rpc_call(sc, rpc_cmd, req, sizeof(*req),
		    NULL, 0, 0, req->timeout_ms);
#endif
		break;
	}

	case PIO_IOC_SM_PUT:
	case PIO_IOC_SM_GET: {
		struct rp1_pio_sm_fifo *req = (struct rp1_pio_sm_fifo *)data;

		if (req->sm >= RP1_PIO_MAX_SM ||
		    req->timeout_ms > RP1_PIO_MAX_TIMEOUT_MS ||
		    req->reserved != 0) {
			error = EINVAL;
			break;
		}
#if !RP1_PIO_HW_VERIFIED
		error = EOPNOTSUPP;
#else
		if (cmd == PIO_IOC_SM_PUT)
			error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_SM_PUT,
			    req, sizeof(*req), NULL, 0, 0, req->timeout_ms);
		else
			error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_SM_GET,
			    req, sizeof(*req), req, sizeof(*req), sizeof(*req),
			    req->timeout_ms);
#endif
		break;
	}

	case PIO_IOC_SM_XFER_BUF: {
		struct rp1_pio_sm_xfer_buf *req =
		    (struct rp1_pio_sm_xfer_buf *)data;

		if (req->sm >= RP1_PIO_MAX_SM ||
		    (req->direction != RP1_PIO_XFER_WRITE &&
		    req->direction != RP1_PIO_XFER_READ) ||
		    req->count == 0 || req->count > RP1_PIO_MAX_XFER_WORDS ||
		    req->timeout_ms > RP1_PIO_MAX_TIMEOUT_MS) {
			error = EINVAL;
			break;
		}
#if !RP1_PIO_HW_VERIFIED
		error = EOPNOTSUPP;
#else
		size_t xfer_len;

		xfer_len = offsetof(struct rp1_pio_sm_xfer_buf, words) +
		    (size_t)req->count * sizeof(uint32_t);
		if (req->direction == RP1_PIO_XFER_WRITE)
			error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_SM_XFER_BUF,
			    req, xfer_len, NULL, 0, 0, req->timeout_ms);
		else
			error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_SM_XFER_BUF,
			    req, offsetof(struct rp1_pio_sm_xfer_buf, words),
			    req, xfer_len, xfer_len, req->timeout_ms);
#endif
		break;
	}

	case PIO_IOC_GPIO_INIT: {
		struct rp1_pio_gpio *req = (struct rp1_pio_gpio *)data;

		if (req->gpio > RP1_PIO_MAX_GPIO ||
		    req->reserved[0] != 0 || req->reserved[1] != 0) {
			error = EINVAL;
			break;
		}
#if !RP1_PIO_HW_VERIFIED
		error = EOPNOTSUPP;
#else
		error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_GPIO_INIT,
		    req, sizeof(*req), NULL, 0, 0, 0);
#endif
		break;
	}

	default:
		error = ENOTTY;
		break;
	}

	sx_xunlock(&sc->sx);
	return (error);
}

static int
rp1_pio_sysctl_state(struct sysctl_oid *oidp, void *arg1, intmax_t arg2 __unused,
    struct sysctl_req *req)
{
	struct rp1_pio_softc *sc;
	const char *state;

	sc = arg1;
	/* Lockless read: sc->sx may be destroyed before sysctl teardown. */
	state = sc->state != NULL ? sc->state : "unknown";
	return (sysctl_handle_string(oidp, __DECONST(char *, state), 0, req));
}

static int
rp1_pio_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);

	device_set_desc(dev, "RP1 Programmable I/O (PIO)");
	return (BUS_PROBE_DEFAULT);
}

static int
rp1_pio_attach(device_t dev)
{
	struct rp1_pio_softc *sc;
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid *tree;
	struct make_dev_args args;
	int error;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->state = "disabled";
	sx_init(&sc->sx, device_get_nameunit(dev));

	sysctl_ctx_init(&sc->sysctl_ctx);
	ctx = &sc->sysctl_ctx;
	tree = device_get_sysctl_tree(dev);
	SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "state",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    rp1_pio_sysctl_state, "A", "Driver bring-up state");
	SYSCTL_ADD_U32(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "fw_version",
	    CTLFLAG_RD, &sc->fw_version, 0, "RP1 firmware version");
	SYSCTL_ADD_U32(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "sm_claimed_mask",
	    CTLFLAG_RD, &sc->sm_claimed_mask, 0,
	    "Bitmask of claimed PIO state machines");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "rpc_ok",
	    CTLFLAG_RD, &sc->rpc_ok, 0, "Completed RP1 PIO firmware RPCs");
	SYSCTL_ADD_U64(ctx, SYSCTL_CHILDREN(tree), OID_AUTO, "rpc_timeouts",
	    CTLFLAG_RD, &sc->rpc_timeouts, 0, "Timed-out RP1 PIO firmware RPCs");

	if (!rp1_pio_enable) {
		device_printf(dev, "not enabled, see hw.rp1_pio.enable\n");
		return (0);
	}

#if RP1_PIO_HW_VERIFIED
	sx_xlock(&sc->sx);
	error = rp1_pio_rpc_call(sc, RP1_PIO_RPC_GET_VERSION,
	    NULL, 0, &sc->fw_version, sizeof(sc->fw_version),
	    sizeof(sc->fw_version), 0);
	sx_xunlock(&sc->sx);
	if (error != 0)
		device_printf(dev, "RP1 firmware version RPC failed: %d\n",
		    error);
#endif

	make_dev_args_init(&args);
	args.mda_flags = MAKEDEV_CHECKNAME | MAKEDEV_WAITOK;
	args.mda_devsw = &rp1_pio_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_WHEEL;
	args.mda_mode = 0660;
	args.mda_si_drv1 = sc;
	error = make_dev_s(&args, &sc->cdev, "pio%d", device_get_unit(dev));
	if (error != 0) {
		device_printf(dev, "cannot create /dev/pio%d: %d\n",
		    device_get_unit(dev), error);
		sc->state = "cdev_failed";
		return (0);
	}

	sc->state = "ready";
	device_printf(dev, "ready (ipc=%s)\n",
	    RP1_PIO_HW_VERIFIED ? "enabled" : "stub");
	return (0);
}

static int
rp1_pio_detach(device_t dev)
{
	struct rp1_pio_softc *sc;

	sc = device_get_softc(dev);
	sx_xlock(&sc->sx);
	if (sc->open_count > 0) {
		sx_xunlock(&sc->sx);
		return (EBUSY);
	}
	sc->dying = true;
	sx_xunlock(&sc->sx);

	sysctl_ctx_free(&sc->sysctl_ctx);

	if (sc->cdev != NULL) {
		destroy_dev(sc->cdev);
		sc->cdev = NULL;
	}
	sx_destroy(&sc->sx);
	return (0);
}

static device_method_t rp1_pio_methods[] = {
	DEVMETHOD(device_probe,		rp1_pio_probe),
	DEVMETHOD(device_attach,	rp1_pio_attach),
	DEVMETHOD(device_detach,	rp1_pio_detach),
	DEVMETHOD_END
};

DEFINE_CLASS_0(rp1_pio, rp1_pio_driver, rp1_pio_methods,
    sizeof(struct rp1_pio_softc));
DRIVER_MODULE(rp1_pio, simplebus, rp1_pio_driver, 0, 0);
MODULE_DEPEND(rp1_pio, bcm2835_firmware, 1, 1, 1);
MODULE_VERSION(rp1_pio, 1);
