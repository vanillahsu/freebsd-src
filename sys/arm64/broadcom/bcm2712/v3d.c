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
 * V3D 7.1, the GPU of the BCM2712 (Raspberry Pi 5).
 *
 * This is only the lower part of a driver: power, clock, MMU, interrupts, reset,
 * a self-test for them, a test that runs small programs on the shader cores and
 * two that render images.
 * If hw.v3d.userdev is set, root can run compute jobs through a device node.
 * If hw.v3d.render_node is set, there is a node with the part of the DRM
 * interface that Mesa needs to render: buffers, jobs and fences.
 * Unless hw.v3d.enable is set, no register of the V3D is mapped or accessed.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/libkern.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/rman.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/time.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include <machine/atomic.h>
#include <machine/bus.h>
#include <machine/cpufunc.h>
#include <machine/resource.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm/broadcom/bcm2835/bcm2835_firmware.h>
#include <arm/broadcom/bcm2835/bcm2835_wdog.h>

#include <arm64/broadcom/bcm2712/v3d_cl.h>
#include <arm64/broadcom/bcm2712/v3d_dmabuf.h>
#include <arm64/broadcom/bcm2712/v3d_drm.h>
#include <arm64/broadcom/bcm2712/v3d_ioctl.h>
#include <arm64/broadcom/bcm2712/v3d_qpu.h>
#include <arm64/broadcom/bcm2712/v3d_reg.h>
#include <arm64/broadcom/bcm2712/v3d_sync.h>

#define	V3D_VERSION		71
#define	V3D_TIMEOUT		(100 * SBT_1MS)
#define	V3D_TEST_TIMEOUT	(500 * SBT_1MS)
#define	V3D_RESET_DELAY		10	/* us */
#define	V3D_CLOCK_LOWEST	1000000	/* Hz */
#define	V3D_CLOCK_TRIES		20
#define	V3D_BOOST_IDLE		1	/* s */
#define	V3D_BOOST_RETRY		60	/* s, after an error */
/* Lets a video console draw the message before the system may hang. */
#define	V3D_STEP_DELAY		50	/* ms */
#define	V3D_STEP_DELAY_MAX	10000	/* ms */

/* MMU faults after which their interrupts are masked until the next reset */
#define	V3D_MAX_FAULTS		1000

/* The self-test needs an address that is not mapped. */
#define	V3D_TEST_VA		0x10000000

/*
 * Memory of the tests: program or command lists, uniforms, input, output or
 * image, and that of the binner.  Each part has its own addresses in the V3D,
 * with unmapped ones around it.
 */
#define	V3D_JOB_WG_SIZE		16	/* Values per workgroup */
#define	V3D_JOB_WGS		1024
#define	V3D_JOB_DATA		(V3D_JOB_WGS * V3D_JOB_WG_SIZE)
#define	V3D_JOB_DATA_SIZE	(V3D_JOB_DATA * sizeof(uint32_t))
#define	V3D_JOB_CODE		0
#define	V3D_JOB_UNIFORMS	PAGE_SIZE
#define	V3D_JOB_INPUT		(2 * PAGE_SIZE)
#define	V3D_JOB_OUTPUT		(V3D_JOB_INPUT + V3D_JOB_DATA_SIZE)
#define	V3D_JOB_TILES		(V3D_JOB_OUTPUT + V3D_JOB_DATA_SIZE)
#define	V3D_JOB_TILES_SIZE	(8 * PAGE_SIZE)
#define	V3D_JOB_SIZE		(V3D_JOB_TILES + V3D_JOB_TILES_SIZE)
#define	V3D_JOB_CODE_VA		0x01000000
#define	V3D_JOB_UNIFORMS_VA	0x02000000
#define	V3D_JOB_INPUT_VA	0x03000000
#define	V3D_JOB_OUTPUT_VA	0x04000000
#define	V3D_JOB_TILES_VA	0x05000000	/* First page: tile state */
#define	V3D_JOB_TIMEOUT		SBT_1S
/* The image of the render test has 32 bits per pixel. */
#define	V3D_IMAGE_PIXELS	128	/* In a line of the memory */
#define	V3D_IMAGE_STRIDE	(V3D_IMAGE_PIXELS * sizeof(uint32_t))
#define	V3D_IMAGE_LINES		(V3D_JOB_DATA / V3D_IMAGE_PIXELS)
/* The time that a job has to end after an MMU fault */
#define	V3D_FAULT_TIMEOUT	(100 * SBT_1MS)

/* Addresses of the buffers of programs, apart from those of the tests */
#define	V3D_USER_VA_START	0x20000000u
#define	V3D_USER_VA_END		0xffffefffu
#define	V3D_USER_MAX_BUFS	4096	/* For each open file */
#define	V3D_USER_MAX_TIMEOUT	10000	/* ms */

/* Render nodes have the numbers from 128 to 191, like in other drivers. */
#define	V3D_RENDER_MINOR	128
#define	V3D_RENDER_MINORS	64
#define	V3D_RENDER_MAX_BUFS	65536	/* For each open file */

/* Jobs of a render node */
#define	V3D_JOB_MAX_QUEUED	256	/* For each open file */
#define	V3D_JOB_MAX_BUFS	V3D_RENDER_MAX_BUFS
#define	V3D_SYNCOBJ_MAX		65536	/* For each open file */
/* A job that makes no progress for this time hangs. */
#define	V3D_HANG_TIMEOUT	(500 * SBT_1MS)
/* The limit even with progress, as a list may be an endless loop */
#define	V3D_JOB_MAX_TIME	(10 * SBT_1S)
/*
 * TFU runs single-pass texture format/mipmap conversions that normally finish
 * in milliseconds. Cap it shorter than V3D_JOB_MAX_TIME so a stuck BUSY bit
 * does not block other GPU clients for 10 seconds, while keeping headroom for
 * large slow conversions.
 */
#define	V3D_TFU_MAX_TIME	(2 * SBT_1S)
#define	V3D_SPILL_SIZE		(256 * 1024)
/* How long the last close waits for the jobs before it cancels them */
#define	V3D_CLOSE_TIMEOUT	(1 * hz)

/* Register windows, named by the device tree */
enum v3d_block {
	V3D_HUB,
	V3D_CORE,
	V3D_SMS,
	V3D_NBLOCKS
};

static const char *v3d_block_names[V3D_NBLOCKS] = { "hub", "core0", "sms" };

/* Indices of the interrupts, which have no names */
#define	V3D_IRQ_HUB		0
#define	V3D_IRQ_CORE		1
#define	V3D_NIRQS		2

enum v3d_state {
	V3D_DISABLED,		/* Never powered up */
	V3D_READY,
	V3D_FAILED		/* No register may be accessed */
};

static const char *v3d_state_names[] = { "disabled", "ready", "failed" };

struct v3d_ident {
	uint32_t		mmu;
	uint32_t		uifcfg;
	uint32_t		hub[3];
	uint32_t		core[3];
};

struct v3d_fault {
	uint32_t		sts;	/* 0 if there was none */
	uint32_t		id;
	uint64_t		addr;
};

/* A buffer of a program */
struct v3d_buf {
	TAILQ_ENTRY(v3d_buf)	link;
	struct v3d_buf		*next;	/* Of the memory for the binner */
	u_int			refs;	/* The handle and unfinished jobs */
	struct v3d_fence	*fence;	/* Of the last job that uses it */
	uint32_t		va;
	uint32_t		npages;
	uint32_t		pte_flags;
	bool			mapped;	/* In the page table */
	vm_object_t		obj;	/* Has all its pages */
	struct v3d_dmabuf	*shared; /* Has the fence then, or NULL */
	bool			imported; /* Not allocated by this client */
};

/* An open file of a device node */
struct v3d_client {
	struct v3d_softc	*sc;
	bool			render;	/* Opened the render node */
	struct v3d_handles	handles; /* Of buffers */
	struct v3d_handles	syncobjs;
	u_int			nsyncobjs;
	TAILQ_HEAD(, v3d_buf)	bufs;	/* In the order of the addresses */
	u_int			nbufs;
	u_int			unmapped; /* Not in the page table */
	u_int			njobs;	/* Queued or running */
	bool			blocked; /* Only for v3d_queue_next() */
	u_int			resets;	/* Because of its jobs */
	bool			lost;	/* The V3D may still use the memory */
};

/* A job of a render node */
enum v3d_job_type {
	V3D_JOB_CL = 0,
	V3D_JOB_CSD = 1,
	V3D_JOB_TFU = 2,
	V3D_JOB_CPU = 3,
};

struct v3d_cpu_job_info {
	uint32_t		op;		/* V3D_DRM_EXT_ID_CPU_* or 0 */
	uint32_t		count;
	uint32_t		offset;		/* Reset / copy dst offset */
	uint32_t		stride;		/* Copy dst stride */
	uint8_t			do_64bit;
	uint8_t			do_partial;
	uint8_t			availability_bit;
	uint32_t		*offsets;	/* Copyin'd offsets[] */
	struct v3d_syncobj	**syncs;	/* Referenced syncobjs[] */
	u_int			nsyncs;
	/* For V3D_DRM_EXT_ID_CPU_INDIRECT_CSD: */
	struct v3d_drm_submit_csd indirect_csd;
	uint32_t		indirect_handle;
	struct v3d_buf		*indirect_buf;	/* Ref held while queued */
	uint32_t		indirect_offset;
	uint32_t		wg_size;
	uint32_t		wg_uniform_offsets[3];
	uint32_t		*csd_handles;	/* Copyin'd CSD bo_handles[] */
	struct v3d_buf		**csd_bufs;	/* Refs held while queued */
	u_int			ncsd_bufs;
};

struct v3d_job {
	TAILQ_ENTRY(v3d_job)	link;
	enum v3d_job_type	type;
	struct v3d_client	*client;
	union {
		struct v3d_drm_submit_cl cl;
		struct v3d_drm_submit_csd csd;
		struct v3d_drm_submit_tfu tfu;
		struct v3d_drm_submit_cpu cpu;
	} args;
	struct v3d_cpu_job_info	cpu;
	struct v3d_fence	*in[2];	/* To wait for, or NULL */
	struct v3d_fence	**in_ext; /* From multi_sync, or NULL */
	u_int			nin_ext;
	struct v3d_fence	*fence;	/* Signalled at the end */
	struct v3d_buf		**bufs;
	u_int			nbufs;
	struct v3d_buf		*spill;	/* More memory for the binner */
};

struct v3d_multi_sync_info {
	bool			present;
	uint32_t		*in_handles;
	u_int			nin;
	uint32_t		*out_handles;
	u_int			nout;
};

struct v3d_softc {
	device_t		dev;
	struct intr_config_hook	hook;
	struct sysctl_ctx_list	sysctl_ctx;

	/*
	 * Power state, tests, jobs, clients.  Not held while a job of the
	 * render node runs: busy keeps the others from the V3D then.
	 */
	struct sx		lock;
	bool			busy;
	u_int			hw_waiters;
	TAILQ_HEAD(, v3d_job)	queue;
	struct proc		*worker;
	bool			worker_stop;
	bool			boosted; /* The maximum rate may be in effect */
	bool			boost_failed;
	u_int			boosts;
	enum v3d_state		state;
	struct resource		*res[V3D_NBLOCKS];
	bool			was_reset; /* The driver released the reset */
	bool			sms_ok;	/* The SMS registers respond */
	struct v3d_ident	ident;

	uint32_t		*pt;
	vm_paddr_t		pt_pa;
	void			*scratch;
	vm_paddr_t		scratch_pa;
	char			*job;	/* Memory of the tests of jobs */
	bool			job_mapped;

	struct cdev		*cdev;
	struct cdev		*render_cdev;
	char			busid[128];	/* For libdrm */
	char			compatible[128];
	bool			dying;
	u_int			nclients;
	uint64_t		user_pages;
	uint64_t		render_pages;
	struct v3d_client	*client; /* Whose buffers are mapped */

	struct resource		*irq_res[V3D_NIRQS];
	void			*irq_cookie[V3D_NIRQS];
	struct mtx		irq_mtx;
	bool			irq_on;	/* Registers may be accessed */
	bool			fault_quiet;
	struct v3d_fault	fault;	/* The last one */
	struct timeval		fault_time;
	int			fault_pps;
	u_int			faults_reset; /* Since the last reset */
	uint32_t		core_sts; /* Interrupts since a job started */
	uint32_t		hub_sts; /* Hub interrupts since a job started */

	u_int			irqs[V3D_NIRQS];
	u_int			faults;
	u_int			late_faults;
	u_int			resets;
	u_int			jobs;
	u_int			failed_jobs;
	u_int			spills;
	struct timeval		job_time; /* Of the last message */
	int			job_pps;
	int			selftest;
	int			computetest;
	int			rendertest;
	int			triangletest;
};

static SYSCTL_NODE(_hw, OID_AUTO, v3d, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "V3D (GPU of the BCM2712)");

static int v3d_enable = 0;
SYSCTL_INT(_hw_v3d, OID_AUTO, enable, CTLFLAG_RDTUN, &v3d_enable, 0,
    "Power up the V3D when the driver attaches");

static int v3d_userdev = 0;
SYSCTL_INT(_hw_v3d, OID_AUTO, userdev, CTLFLAG_RDTUN, &v3d_userdev, 0,
    "Create a device node for compute jobs of root");

static u_int v3d_userdev_mem = 256;
SYSCTL_UINT(_hw_v3d, OID_AUTO, userdev_mem, CTLFLAG_RDTUN, &v3d_userdev_mem, 0,
    "Limit of the memory for compute jobs (MB)");

static int v3d_render_node = 0;
SYSCTL_INT(_hw_v3d, OID_AUTO, render_node, CTLFLAG_RDTUN, &v3d_render_node, 0,
    "Create a DRM render node for root");

static u_int v3d_render_mem = 0;
SYSCTL_UINT(_hw_v3d, OID_AUTO, render_mem, CTLFLAG_RDTUN, &v3d_render_mem, 0,
    "Limit of the memory for the render node (MB), 0 = half of the memory");

static int v3d_boost = 1;
SYSCTL_INT(_hw_v3d, OID_AUTO, boost, CTLFLAG_RWTUN, &v3d_boost, 0,
    "Request the maximum clock rate while there are jobs of the render node");

static int v3d_csd_enable = 0;
SYSCTL_INT(_hw_v3d, OID_AUTO, csd, CTLFLAG_RDTUN, &v3d_csd_enable, 0,
    "Enable V3D_DRM_SUBMIT_CSD and report V3D_DRM_PARAM_CSD");

static int v3d_tfu_enable = 0;
SYSCTL_INT(_hw_v3d, OID_AUTO, tfu, CTLFLAG_RDTUN, &v3d_tfu_enable, 0,
    "Enable V3D_DRM_SUBMIT_TFU and report V3D_DRM_PARAM_TFU");

static int v3d_cpu_queue_enable = 0;
SYSCTL_INT(_hw_v3d, OID_AUTO, cpu_queue, CTLFLAG_RDTUN, &v3d_cpu_queue_enable,
    0, "Enable V3D_DRM_SUBMIT_CPU and report V3D_DRM_PARAM_CPU_QUEUE "
    "(timestamp queries and indirect CSD supported; perf queries return "
    "EOPNOTSUPP)");

static int v3d_multisync_enable = 0;
SYSCTL_INT(_hw_v3d, OID_AUTO, multisync, CTLFLAG_RDTUN, &v3d_multisync_enable,
    0, "Enable V3D_DRM_EXT_ID_MULTI_SYNC and report V3D_DRM_PARAM_MULTISYNC");

/* Set to 1 only after V3D 7.1 PCTR registers are verified on hardware. */
#ifndef V3D_PERFMON_HW_VERIFIED
#define	V3D_PERFMON_HW_VERIFIED	0
#endif

static int v3d_perfmon_enable = 0;
SYSCTL_INT(_hw_v3d, OID_AUTO, perfmon, CTLFLAG_RDTUN, &v3d_perfmon_enable, 0,
    "Enable V3D_DRM_PERFMON_* ioctl skeleton (stubbed; returns EOPNOTSUPP "
    "until V3D 7.1 PCTR registers are verified)");

static u_int v3d_step_delay = V3D_STEP_DELAY;
SYSCTL_UINT(_hw_v3d, OID_AUTO, step_delay, CTLFLAG_RDTUN, &v3d_step_delay, 0,
    "Pause before each step of the power-up and the power-down (ms)");

/* The accesses are not inlined, so that a debugger can trace them. */
static uint32_t __noinline
v3d_read(struct v3d_softc *sc, enum v3d_block block, bus_size_t reg)
{
	return (bus_read_4(sc->res[block], reg));
}

static void __noinline
v3d_write(struct v3d_softc *sc, enum v3d_block block, bus_size_t reg,
    uint32_t val)
{
	bus_write_4(sc->res[block], reg, val);
}

/*
 * For the first access to a block, which may have no power.  This only helps if
 * the bus reports a synchronous abort: an SError still panics.
 */
static int __noinline
v3d_peek(struct v3d_softc *sc, enum v3d_block block, bus_size_t reg,
    uint32_t *val)
{
	if (bus_peek_4(sc->res[block], reg, val) == 0)
		return (0);
	device_printf(sc->dev, "bus error at %s+%#jx\n", v3d_block_names[block],
	    (uintmax_t)reg);
	return (EIO);
}

/* Waits until the masked value is (equal) or is no longer (!equal) want. */
static int
v3d_wait(struct v3d_softc *sc, enum v3d_block block, bus_size_t reg,
    uint32_t mask, uint32_t want, bool equal)
{
	sbintime_t end;
	uint32_t val;
	int i;
	bool expired;

	end = sbinuptime() + V3D_TIMEOUT;
	for (i = 0;; i++) {
		expired = sbinuptime() > end;
		val = v3d_read(sc, block, reg);
		if (((val & mask) == want) == equal)
			return (0);
		if (expired)
			break;
		if (i < 10)
			DELAY(10);
		else
			pause_sbt("v3dwt", SBT_1MS, 0, 0);
	}
	device_printf(sc->dev, "timeout at %s+%#jx, last value %#x\n",
	    v3d_block_names[block], (uintmax_t)reg, val);
	return (ETIMEDOUT);
}

/*
 * Announces the next step: if the system hangs, the last message on the console
 * tells where.
 */
static void
v3d_step(struct v3d_softc *sc, const char *step)
{
	device_printf(sc->dev, "%s\n", step);
	pause_sbt("v3dst", MIN(v3d_step_delay, V3D_STEP_DELAY_MAX) * SBT_1MS,
	    0, 0);
}

/*
 * Clock, controlled by the firmware
 */

/* The clock and one value; only SET_CLOCK_RATE has a third word. */
static int
v3d_clock_prop(uint32_t tag, uint32_t *val)
{
	struct {
		uint32_t	clock_id;
		uint32_t	val;
		uint32_t	skip_turbo;
	} msg;
	device_t firmware;
	size_t len;
	int error;

	firmware = devclass_get_device(devclass_find("bcm2835_firmware"), 0);
	if (firmware == NULL)
		return (ENXIO);
	memset(&msg, 0, sizeof(msg));
	msg.clock_id = BCM2835_FIRMWARE_CLOCK_ID_V3D;
	msg.val = *val;
	len = sizeof(msg);
	if (tag != BCM2835_FIRMWARE_TAG_SET_CLOCK_RATE)
		len -= sizeof(msg.skip_turbo);
	error = bcm2835_firmware_property_quiet(firmware, tag, &msg, len);
	if (error == 0)
		*val = msg.val;
	return (error);
}

/*
 * The clock is trusted to run without a firmware device (ENXIO), or if the
 * request is rejected (EIO).  Firmware that does not answer is an error.
 */
static int
v3d_clock_runs(struct v3d_softc *sc, bool *runs)
{
	uint32_t rate;
	int error;

	*runs = true;
	rate = 0;
	error = v3d_clock_prop(BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED, &rate);
	if (error != 0) {
		device_printf(sc->dev, "cannot measure the clock: %d\n", error);
		return (error == EIO || error == ENXIO ? 0 : error);
	}
	device_printf(sc->dev, "clock: %u Hz\n", rate);
	*runs = rate >= V3D_CLOCK_LOWEST;
	return (0);
}

/*
 * An access to a register without a clock may stop the whole system.  A clock
 * that runs is left alone.  It is never turned off, as the V3D keeps its power.
 */
static int
v3d_clock_start(struct v3d_softc *sc)
{
	uint32_t rate, state;
	int error, i;
	bool runs;

	v3d_step(sc, "power-up: reading the clock state");
	state = 0;
	error = v3d_clock_prop(BCM2835_FIRMWARE_TAG_GET_CLOCK_STATE, &state);
	if (error != 0) {
		device_printf(sc->dev, "cannot read the clock state: %d\n",
		    error);
		if (error != EIO && error != ENXIO)
			return (error);
		state = BCM2835_FIRMWARE_CLOCK_STATE_ON;
	} else
		device_printf(sc->dev, "clock state: %#x\n", state);
	v3d_step(sc, "power-up: measuring the clock");
	error = v3d_clock_runs(sc, &runs);
	if (error != 0)
		return (error);
	if (runs && (state & BCM2835_FIRMWARE_CLOCK_STATE_ON) != 0)
		return (0);

	v3d_step(sc, "power-up: turning on the clock");
	state = BCM2835_FIRMWARE_CLOCK_STATE_ON;
	error = v3d_clock_prop(BCM2835_FIRMWARE_TAG_SET_CLOCK_STATE, &state);
	if (error != 0)
		device_printf(sc->dev, "cannot turn on the clock: %d\n",
		    error);

	v3d_step(sc, "power-up: setting the minimum clock rate");
	rate = 0;
	error = v3d_clock_prop(BCM2835_FIRMWARE_TAG_GET_MIN_CLOCK_RATE, &rate);
	if (error == 0 && rate == 0)
		error = EINVAL;
	if (error == 0)
		error = v3d_clock_prop(BCM2835_FIRMWARE_TAG_SET_CLOCK_RATE,
		    &rate);
	if (error != 0)
		device_printf(sc->dev, "cannot set the minimum clock rate: "
		    "%d\n", error);

	for (i = 0; i < V3D_CLOCK_TRIES; i++) {
		error = v3d_clock_runs(sc, &runs);
		if (error != 0 || runs)
			return (error);
		pause_sbt("v3dclk", 10 * SBT_1MS, 0, 0);
	}
	device_printf(sc->dev, "the clock does not run\n");
	return (ENXIO);
}

/*
 * The firmware raises the clock together with the one of the CPUs.  Without a
 * request of its own, the V3D is slow if a program keeps the CPUs idle.
 */
static void
v3d_clock_boost(struct v3d_softc *sc, bool on)
{
	uint32_t rate;
	int error;
	bool want;

	sx_assert(&sc->lock, SA_XLOCKED);

	/* After an error, which may be a timeout, not again for each job. */
	if (on && sc->boost_failed)
		return;
	want = on && v3d_boost != 0;
	if (want == sc->boosted)
		return;
	rate = 0;
	error = v3d_clock_prop(want ? BCM2835_FIRMWARE_TAG_GET_MAX_CLOCK_RATE :
	    BCM2835_FIRMWARE_TAG_GET_MIN_CLOCK_RATE, &rate);
	if (error == 0 && rate == 0)
		error = EINVAL;
	if (error == 0) {
		/* The firmware may do it even if its answer is lost. */
		if (want)
			sc->boosted = true;
		error = v3d_clock_prop(BCM2835_FIRMWARE_TAG_SET_CLOCK_RATE,
		    &rate);
	}
	if (error == 0) {
		sc->boosted = want;
		if (want)
			sc->boosts++;
	} else {
		if (!sc->boost_failed)
			device_printf(sc->dev, "cannot %s the clock rate: "
			    "%d\n", want ? "raise" : "lower", error);
		sc->boost_failed = true;
	}
}

/*
 * Power and reset
 */
static int
v3d_sms_reset(struct v3d_softc *sc)
{
	v3d_write(sc, V3D_SMS, V3D_SMS_REE_CS, V3D_SMS_CS_RESET);
	return (v3d_wait(sc, V3D_SMS, V3D_SMS_REE_CS, V3D_SMS_CS_RESETTING_MASK,
	    V3D_SMS_CS_RESETTING, false));
}

static int
v3d_power_on(struct v3d_softc *sc)
{
	uint32_t ree, tee, val;
	int error;

	error = bcm2712_pm_v3d_get(&val);
	if (error != 0) {
		device_printf(sc->dev, "no access to the power manager\n");
		return (error);
	}

	error = v3d_clock_start(sc);
	if (error != 0)
		return (error);

	/* The firmware may have left it running, so never assert the reset. */
	if ((val & BCM2712_PM_GRAFX_V3DRSTN) == 0) {
		v3d_step(sc, "power-up: releasing the reset");
		error = bcm2712_pm_v3d_set(true);
		if (error != 0)
			return (error);
		sc->was_reset = true;
		DELAY(V3D_RESET_DELAY);
	}

	v3d_step(sc, "power-up: first access to the SMS");
	error = v3d_peek(sc, V3D_SMS, V3D_SMS_TEE_CS, &tee);
	if (error == 0)
		error = v3d_peek(sc, V3D_SMS, V3D_SMS_REE_CS, &ree);
	if (error != 0)
		return (error);
	device_printf(sc->dev, "SMS state: TEE %#x, REE %#x\n", tee, ree);
	/* See v3d_power_off(). */
	if ((tee & V3D_SMS_CS_STATE) != V3D_SMS_IDLE) {
		device_printf(sc->dev, "powered off by an older driver, "
		    "turn the board off and on\n");
		return (ENXIO);
	}
	sc->sms_ok = true;

	v3d_step(sc, "power-up: SMS reset");
	return (v3d_sms_reset(sc));
}

/*
 * This leaves the V3D as the firmware does: with power and a clock, but idle
 * after a reset, so that it does not access the memory.  It is not powered off
 * through the SMS: after the GPU had drawn, the board often hung completely
 * when it was powered up again.
 */
static int
v3d_power_off(struct v3d_softc *sc)
{
	int error;

	if (!sc->sms_ok && !sc->was_reset)
		return (0);
	v3d_step(sc, "power-down: reset");
	/* The reset by the power manager works whatever the SMS does. */
	if (sc->sms_ok)
		(void)v3d_sms_reset(sc);
	sc->sms_ok = false;
	error = bcm2712_pm_v3d_set(false);
	if (error == 0 && !sc->was_reset) {
		DELAY(V3D_RESET_DELAY);
		error = bcm2712_pm_v3d_set(true);
		DELAY(V3D_RESET_DELAY);
	}
	sc->was_reset = false;
	return (error);
}

static int
v3d_identify(struct v3d_softc *sc)
{
	struct v3d_ident id;
	int error, version;

	memset(&id, 0, sizeof(id));
	error = v3d_peek(sc, V3D_HUB, V3D_MMU_DEBUG_INFO, &id.mmu);
	if (error == 0)
		error = v3d_peek(sc, V3D_HUB, V3D_HUB_UIFCFG, &id.uifcfg);
	if (error == 0)
		error = v3d_peek(sc, V3D_HUB, V3D_HUB_IDENT1, &id.hub[0]);
	if (error == 0)
		error = v3d_peek(sc, V3D_HUB, V3D_HUB_IDENT2, &id.hub[1]);
	if (error == 0)
		error = v3d_peek(sc, V3D_HUB, V3D_HUB_IDENT3, &id.hub[2]);
	if (error == 0)
		error = v3d_peek(sc, V3D_CORE, V3D_CTL_IDENT0, &id.core[0]);
	if (error == 0)
		error = v3d_peek(sc, V3D_CORE, V3D_CTL_IDENT1, &id.core[1]);
	if (error == 0)
		error = v3d_peek(sc, V3D_CORE, V3D_CTL_IDENT2, &id.core[2]);
	sc->ident = id;
	if (error != 0)
		return (error);

	version = V3D_HUB_IDENT1_TVER(id.hub[0]) * 10 +
	    V3D_HUB_IDENT1_REV(id.hub[0]);
	device_printf(sc->dev, "version %d.%d.%u, %u core(s), physical "
	    "addresses of %u bits, virtual of %u bits\n", version / 10,
	    version % 10, V3D_HUB_IDENT3_IPREV(id.hub[2]),
	    V3D_HUB_IDENT1_NCORES(id.hub[0]),
	    V3D_MMU_DEBUG_INFO_PA_BITS(id.mmu),
	    V3D_MMU_DEBUG_INFO_VA_BITS(id.mmu));
	if (version != V3D_VERSION || V3D_HUB_IDENT1_NCORES(id.hub[0]) != 1) {
		device_printf(sc->dev, "unsupported version\n");
		return (ENXIO);
	}
	return (0);
}

static void
v3d_core_init(struct v3d_softc *sc)
{
	/* Flushes apply to all of the L2T cache. */
	v3d_write(sc, V3D_CORE, V3D_CTL_L2TFLSTA, 0);
	v3d_write(sc, V3D_CORE, V3D_CTL_L2TFLEND, 0xffffffff);
}

/*
 * MMU.  The V3D does not snoop the caches of the CPU, so everything that it
 * reads has to be mapped uncached.  VM_MEMATTR_WRITE_COMBINING would not do:
 * the cache is only flushed on a change to VM_MEMATTR_UNCACHEABLE.
 */
static int
v3d_mmu_alloc(struct v3d_softc *sc)
{
	vm_paddr_t high;

	high = ((vm_paddr_t)1 << MIN(V3D_MMU_PTE_PA_BITS,
	    V3D_MMU_DEBUG_INFO_PA_BITS(sc->ident.mmu))) - 1;
	sc->pt = kmem_alloc_contig(V3D_MMU_TABLE_SIZE, M_WAITOK | M_ZERO, 0,
	    high, PAGE_SIZE, 0, VM_MEMATTR_UNCACHEABLE);
	sc->scratch = kmem_alloc_contig(PAGE_SIZE, M_WAITOK | M_ZERO, 0, high,
	    PAGE_SIZE, 0, VM_MEMATTR_UNCACHEABLE);
	if (sc->pt == NULL || sc->scratch == NULL) {
		device_printf(sc->dev, "cannot allocate the page table\n");
		return (ENOMEM);
	}
	sc->pt_pa = pmap_kextract((vm_offset_t)sc->pt);
	sc->scratch_pa = pmap_kextract((vm_offset_t)sc->scratch);
	return (0);
}

static void
v3d_mmu_free(struct v3d_softc *sc)
{
	if (sc->pt != NULL)
		kmem_free(sc->pt, V3D_MMU_TABLE_SIZE);
	if (sc->scratch != NULL)
		kmem_free(sc->scratch, PAGE_SIZE);
	if (sc->job != NULL)
		kmem_free(sc->job, V3D_JOB_SIZE);
	sc->pt = NULL;
	sc->scratch = NULL;
	sc->job = NULL;
	sc->job_mapped = false;
}

/* Needed after every change of the page table */
static int
v3d_mmu_flush(struct v3d_softc *sc)
{
	int error;

	dsb(st);
	v3d_write(sc, V3D_HUB, V3D_MMUC_CONTROL,
	    V3D_MMUC_FLUSH | V3D_MMUC_ENABLE);
	error = v3d_wait(sc, V3D_HUB, V3D_MMUC_CONTROL, V3D_MMUC_FLUSHING, 0,
	    true);
	if (error != 0)
		return (error);
	v3d_write(sc, V3D_HUB, V3D_MMU_CTL,
	    v3d_read(sc, V3D_HUB, V3D_MMU_CTL) | V3D_MMU_CTL_TLB_CLEAR);
	return (v3d_wait(sc, V3D_HUB, V3D_MMU_CTL, V3D_MMU_CTL_TLB_CLEARING, 0,
	    true));
}

static int
v3d_mmu_init(struct v3d_softc *sc)
{
	v3d_write(sc, V3D_HUB, V3D_MMU_PT_PA_BASE,
	    sc->pt_pa >> V3D_MMU_PAGE_SHIFT);
	v3d_write(sc, V3D_HUB, V3D_MMU_CTL, V3D_MMU_CTL_ENABLE |
	    V3D_MMU_CTL_PTI_ENABLE | V3D_MMU_CTL_PTI_ABORT |
	    V3D_MMU_CTL_PTI_INT | V3D_MMU_CTL_WRV_ABORT | V3D_MMU_CTL_WRV_INT |
	    V3D_MMU_CTL_CAP_ABORT | V3D_MMU_CTL_CAP_INT);
	v3d_write(sc, V3D_HUB, V3D_MMU_ILLEGAL_ADDR,
	    (sc->scratch_pa >> V3D_MMU_PAGE_SHIFT) |
	    V3D_MMU_ILLEGAL_ADDR_ENABLE);
	v3d_write(sc, V3D_HUB, V3D_MMUC_CONTROL, V3D_MMUC_ENABLE);
	return (v3d_mmu_flush(sc));
}

/*
 * Interrupts
 */
static const char *
v3d_axi_client(uint32_t id)
{
	static const struct {
		uint8_t		first;
		uint8_t		last;
		const char	*name;
	} clients[] = {
		{ 0x00, 0x2f, "L2T" },
		{ 0x30, 0x37, "CLE" },
		{ 0x38, 0x38, "PTB" },
		{ 0x39, 0x39, "PSE" },
		{ 0x3a, 0x3a, "CSD" },
		{ 0x40, 0x5f, "TLB" },
		{ 0x60, 0x6f, "MMU" },
		{ 0x7c, 0x7d, "TFU" },
		{ 0x7f, 0x7f, "GMP" },
	};
	int i;

	id = V3D_MMU_VIO_ID_AXI(id);
	for (i = 0; i < nitems(clients); i++) {
		if (id >= clients[i].first && id <= clients[i].last)
			return (clients[i].name);
	}
	return ("unknown");
}

static void
v3d_mmu_fault(struct v3d_softc *sc, uint32_t sts)
{
	struct v3d_fault *f;
	int shift;

	mtx_assert(&sc->irq_mtx, MA_OWNED);

	f = &sc->fault;
	shift = MAX(0, V3D_MMU_DEBUG_INFO_VA_BITS(sc->ident.mmu) - 32);
	f->id = v3d_read(sc, V3D_HUB, V3D_MMU_VIO_ID);
	f->addr = (uint64_t)v3d_read(sc, V3D_HUB, V3D_MMU_VIO_ADDR) << shift;
	f->sts = sts & V3D_HUB_INT_MMU;
	/* The status bits are cleared by writing them back. */
	v3d_write(sc, V3D_HUB, V3D_MMU_CTL,
	    v3d_read(sc, V3D_HUB, V3D_MMU_CTL));
	sc->faults++;
	wakeup(&sc->fault);
	wakeup(&sc->core_sts);
	wakeup(&sc->hub_sts);

	if (!sc->fault_quiet && ppsratecheck(&sc->fault_time, &sc->fault_pps,
	    5))
		device_printf(sc->dev, "MMU fault at %#jx, status %#x, "
		    "client %s (%#x)\n", (uintmax_t)f->addr, f->sts,
		    v3d_axi_client(f->id), f->id);
	if (++sc->faults_reset == V3D_MAX_FAULTS) {
		device_printf(sc->dev, "too many MMU faults, ignoring them\n");
		v3d_write(sc, V3D_HUB, V3D_INT_MSK_SET, V3D_HUB_INT_MMU);
	}
}

static void
v3d_hub_intr(void *arg)
{
	struct v3d_softc *sc;
	uint32_t sts;

	sc = arg;
	mtx_lock(&sc->irq_mtx);
	if (sc->irq_on) {
		sts = v3d_read(sc, V3D_HUB, V3D_INT_STS);
		v3d_write(sc, V3D_HUB, V3D_INT_CLR, sts);
		sc->irqs[V3D_IRQ_HUB]++;
		if ((sts & V3D_HUB_INT_MMU) != 0)
			v3d_mmu_fault(sc, sts);
		if ((sts & V3D_HUB_INT_TFUC) != 0) {
			sc->hub_sts |= sts & V3D_HUB_INT_TFUC;
			wakeup(&sc->hub_sts);
		}
	}
	mtx_unlock(&sc->irq_mtx);
}

/*
 * The interrupts of the hub and of the core have separate threads, and the one
 * for a fault can run long after the one for the end of the job.  Has to be
 * called at the end of a job, so that the fault counts for that job and not for
 * the next one, which may belong to another client.
 */
static void
v3d_fault_poll(struct v3d_softc *sc)
{
	uint32_t sts;

	mtx_lock(&sc->irq_mtx);
	if (sc->irq_on) {
		sts = v3d_read(sc, V3D_HUB, V3D_INT_STS) & V3D_HUB_INT_MMU;
		if (sts != 0) {
			v3d_write(sc, V3D_HUB, V3D_INT_CLR, sts);
			sc->late_faults++;
			v3d_mmu_fault(sc, sts);
		}
	}
	mtx_unlock(&sc->irq_mtx);
}

static void
v3d_core_intr(void *arg)
{
	struct v3d_softc *sc;
	uint32_t sts;

	sc = arg;
	mtx_lock(&sc->irq_mtx);
	if (sc->irq_on) {
		sts = v3d_read(sc, V3D_CORE, V3D_INT_STS);
		v3d_write(sc, V3D_CORE, V3D_INT_CLR, sts);
		sc->irqs[V3D_IRQ_CORE]++;
		sc->core_sts |= sts;
		wakeup(&sc->core_sts);
	}
	mtx_unlock(&sc->irq_mtx);
}

/*
 * The lines are level-triggered: everything pending or not handled has to be
 * cleared or masked.
 */
static void
v3d_irq_enable(struct v3d_softc *sc)
{
	mtx_lock(&sc->irq_mtx);
	v3d_write(sc, V3D_CORE, V3D_INT_CLR, V3D_CORE_INT_ALL);
	v3d_write(sc, V3D_HUB, V3D_INT_CLR, V3D_HUB_INT_ALL);
	sc->faults_reset = 0;
	sc->irq_on = true;
	v3d_write(sc, V3D_CORE, V3D_INT_MSK_SET, ~V3D_CORE_INT_ALL);
	v3d_write(sc, V3D_CORE, V3D_INT_MSK_CLR, V3D_CORE_INT_ALL);
	v3d_write(sc, V3D_HUB, V3D_INT_MSK_SET, ~V3D_HUB_INT_ALL);
	v3d_write(sc, V3D_HUB, V3D_INT_MSK_CLR, V3D_HUB_INT_ALL);
	mtx_unlock(&sc->irq_mtx);
}

/* Once this returns, the handlers no longer access a register. */
static void
v3d_irq_disable(struct v3d_softc *sc)
{
	mtx_lock(&sc->irq_mtx);
	v3d_write(sc, V3D_CORE, V3D_INT_MSK_SET, 0xffffffff);
	v3d_write(sc, V3D_HUB, V3D_INT_MSK_SET, 0xffffffff);
	sc->irq_on = false;
	v3d_write(sc, V3D_CORE, V3D_INT_CLR, V3D_CORE_INT_ALL);
	v3d_write(sc, V3D_HUB, V3D_INT_CLR, V3D_HUB_INT_ALL);
	/* A running job is lost. */
	wakeup(&sc->core_sts);
	wakeup(&sc->hub_sts);
	mtx_unlock(&sc->irq_mtx);
}

static int
v3d_irq_setup(struct v3d_softc *sc)
{
	static driver_intr_t * const handlers[V3D_NIRQS] = {
		[V3D_IRQ_HUB] = v3d_hub_intr,
		[V3D_IRQ_CORE] = v3d_core_intr,
	};
	int error, i, rid;

	/* The state left by the firmware is not known. */
	v3d_irq_disable(sc);
	for (i = 0; i < V3D_NIRQS; i++) {
		rid = i;
		sc->irq_res[i] = bus_alloc_resource_any(sc->dev, SYS_RES_IRQ,
		    &rid, RF_ACTIVE);
		if (sc->irq_res[i] == NULL) {
			device_printf(sc->dev, "cannot allocate interrupt %d\n",
			    i);
			return (ENXIO);
		}
		error = bus_setup_intr(sc->dev, sc->irq_res[i],
		    INTR_TYPE_MISC | INTR_MPSAFE, NULL, handlers[i], sc,
		    &sc->irq_cookie[i]);
		if (error != 0) {
			device_printf(sc->dev, "cannot set up interrupt %d\n",
			    i);
			return (error);
		}
	}
	return (0);
}

static void
v3d_irq_teardown(struct v3d_softc *sc)
{
	int i;

	for (i = 0; i < V3D_NIRQS; i++) {
		if (sc->irq_cookie[i] != NULL)
			bus_teardown_intr(sc->dev, sc->irq_res[i],
			    sc->irq_cookie[i]);
		if (sc->irq_res[i] != NULL)
			bus_release_resource(sc->dev, SYS_RES_IRQ, i,
			    sc->irq_res[i]);
		sc->irq_cookie[i] = NULL;
		sc->irq_res[i] = NULL;
	}
}

/*
 * Caches.  There has to be no job running.
 */
static int
v3d_cache_clean(struct v3d_softc *sc)
{
	int error;

	v3d_write(sc, V3D_CORE, V3D_CTL_L2TCACTL, V3D_L2TCACTL_TMUWCF);
	error = v3d_wait(sc, V3D_CORE, V3D_CTL_L2TCACTL, V3D_L2TCACTL_TMUWCF, 0,
	    true);
	if (error != 0)
		return (error);
	v3d_write(sc, V3D_CORE, V3D_CTL_L2TCACTL,
	    V3D_L2TCACTL_FLUSHING | V3D_L2TCACTL_CLEAN);
	return (v3d_wait(sc, V3D_CORE, V3D_CTL_L2TCACTL, V3D_L2TCACTL_FLUSHING,
	    0, true));
}

/* A job that is started next waits for the flush in the hardware. */
static void
v3d_cache_invalidate(struct v3d_softc *sc)
{
	v3d_write(sc, V3D_CORE, V3D_CTL_L2TCACTL,
	    V3D_L2TCACTL_FLUSHING | V3D_L2TCACTL_FLUSH);
	v3d_write(sc, V3D_CORE, V3D_CTL_SLCACTL, V3D_SLCACTL_ALL);
}

/*
 * The device as a whole
 */

/* The part of the bring-up that is needed after each reset */
static int
v3d_hw_init(struct v3d_softc *sc)
{
	int error;

	/* Left by a detach, if neither the power-up nor a reset cleared it. */
	if ((v3d_read(sc, V3D_HUB, V3D_GMP_CFG) & V3D_GMP_CFG_STOP_REQ) != 0)
		v3d_write(sc, V3D_HUB, V3D_GMP_CFG, 0);
	v3d_core_init(sc);
	error = v3d_mmu_init(sc);
	if (error == 0)
		v3d_irq_enable(sc);
	return (error);
}

/* Everything in the V3D is lost.  The page table keeps its contents. */
static int
v3d_reset(struct v3d_softc *sc)
{
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);

	device_printf(sc->dev, "resetting, error status %#x\n",
	    v3d_read(sc, V3D_CORE, V3D_ERR_STAT));
	sc->resets++;
	v3d_irq_disable(sc);
	error = v3d_sms_reset(sc);
	if (error == 0)
		error = bcm2712_pm_v3d_set(false);
	if (error != 0)
		return (error);
	DELAY(V3D_RESET_DELAY);
	error = bcm2712_pm_v3d_set(true);
	if (error != 0)
		return (error);
	DELAY(V3D_RESET_DELAY);
	error = v3d_identify(sc);
	if (error != 0)
		return (error);
	return (v3d_hw_init(sc));
}

static void
v3d_stop(struct v3d_softc *sc, enum v3d_state state)
{
	int i;

	sx_assert(&sc->lock, SA_XLOCKED);

	if (sc->irq_on)
		v3d_irq_disable(sc);
	v3d_irq_teardown(sc);
	if (v3d_power_off(sc) == 0)
		v3d_mmu_free(sc);
	else {
		/* It may still read the page table. */
		device_printf(sc->dev, "cannot stop it, its memory is lost\n");
		sc->pt = NULL;
		sc->scratch = NULL;
		sc->job = NULL;
		sc->job_mapped = false;
		if (sc->client != NULL)
			sc->client->lost = true;
	}
	sc->client = NULL;
	for (i = 0; i < V3D_NBLOCKS; i++) {
		if (sc->res[i] != NULL)
			bus_release_resource(sc->dev, SYS_RES_MEMORY,
			    rman_get_rid(sc->res[i]), sc->res[i]);
		sc->res[i] = NULL;
	}
	sc->state = state;
}

static int
v3d_start(struct v3d_softc *sc)
{
	int error, i, rid;

	sx_assert(&sc->lock, SA_XLOCKED);

	for (i = 0; i < V3D_NBLOCKS; i++) {
		if (ofw_bus_find_string_index(ofw_bus_get_node(sc->dev),
		    "reg-names", v3d_block_names[i], &rid) == 0)
			sc->res[i] = bus_alloc_resource_any(sc->dev,
			    SYS_RES_MEMORY, &rid, RF_ACTIVE);
		if (sc->res[i] == NULL) {
			device_printf(sc->dev, "cannot allocate the %s "
			    "registers\n", v3d_block_names[i]);
			error = ENXIO;
			goto fail;
		}
	}

	error = v3d_power_on(sc);
	if (error != 0)
		goto fail;
	v3d_step(sc, "power-up: first access to the hub and the core");
	error = v3d_identify(sc);
	if (error == 0)
		error = v3d_mmu_alloc(sc);
	if (error != 0)
		goto fail;
	v3d_step(sc, "power-up: interrupts");
	error = v3d_irq_setup(sc);
	if (error == 0) {
		v3d_step(sc, "power-up: MMU");
		error = v3d_hw_init(sc);
	}
	if (error != 0)
		goto fail;
	sc->state = V3D_READY;
	device_printf(sc->dev, "ready\n");
	return (0);

fail:
	device_printf(sc->dev, "power-up failed: %d\n", error);
	v3d_stop(sc, V3D_FAILED);
	return (error);
}

/* After a job that failed.  It has ended when this returns. */
static int
v3d_recover(struct v3d_softc *sc)
{
	int error;

	error = v3d_reset(sc);
	if (error != 0) {
		device_printf(sc->dev, "reset failed: %d\n", error);
		v3d_stop(sc, V3D_FAILED);
	}
	return (error);
}

/*
 * Self-test
 */

/* Lets the binner read its commands from an address that is not mapped. */
static int
v3d_test_fault(struct v3d_softc *sc)
{
	struct v3d_fault fault;
	sbintime_t end;

	mtx_lock(&sc->irq_mtx);
	memset(&sc->fault, 0, sizeof(sc->fault));
	sc->fault_quiet = true;
	mtx_unlock(&sc->irq_mtx);

	v3d_cache_invalidate(sc);
	v3d_write(sc, V3D_CORE, V3D_PTB_BPOS, 0);
	v3d_write(sc, V3D_CORE, V3D_CLE_CTQBA(0), V3D_TEST_VA);
	v3d_write(sc, V3D_CORE, V3D_CLE_CTQEA(0), V3D_TEST_VA + 16);

	end = sbinuptime() + V3D_TEST_TIMEOUT;
	mtx_lock(&sc->irq_mtx);
	while (sc->fault.sts == 0) {
		if (msleep_sbt(&sc->fault, &sc->irq_mtx, 0, "v3dflt", end, 0,
		    C_ABSOLUTE) == EWOULDBLOCK)
			break;
	}
	fault = sc->fault;
	sc->fault_quiet = false;
	mtx_unlock(&sc->irq_mtx);

	if (fault.sts == 0) {
		device_printf(sc->dev, "no MMU fault, interrupt status %#x\n",
		    v3d_read(sc, V3D_HUB, V3D_INT_STS));
		return (ETIMEDOUT);
	}
	device_printf(sc->dev, "expected MMU fault: address %#jx, status %#x, "
	    "client %s (%#x)\n", (uintmax_t)fault.addr, fault.sts,
	    v3d_axi_client(fault.id), fault.id);
	if ((fault.sts & V3D_HUB_INT_MMU_PTI) == 0 ||
	    trunc_page(fault.addr) != V3D_TEST_VA) {
		device_printf(sc->dev, "this is not the fault that was "
		    "provoked\n");
		return (EIO);
	}
	return (0);
}

static int
v3d_selftest(struct v3d_softc *sc)
{
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);

	v3d_step(sc, "self-test: cleaning the caches");
	error = v3d_cache_clean(sc);
	if (error != 0)
		goto fail;
	v3d_step(sc, "self-test: MMU fault and interrupt");
	error = v3d_test_fault(sc);
	if (error != 0)
		goto fail;
	v3d_step(sc, "self-test: reset and recovery");
	error = v3d_reset(sc);
	if (error == 0)
		error = v3d_cache_clean(sc);
	if (error != 0)
		goto fail;
	device_printf(sc->dev, "self-test passed\n");
	return (0);

fail:
	device_printf(sc->dev, "self-test failed: %d\n", error);
	v3d_stop(sc, V3D_FAILED);
	return (error);
}

/*
 * Compute test: the shader cores run small programs, and the CPU checks what
 * they have written to the memory.
 */
static const struct {
	uint32_t	va;
	uint32_t	off;
	uint32_t	size;
	uint32_t	flags;
} v3d_job_parts[] = {
	{ V3D_JOB_CODE_VA, V3D_JOB_CODE, PAGE_SIZE, 0 },
	{ V3D_JOB_UNIFORMS_VA, V3D_JOB_UNIFORMS, PAGE_SIZE, 0 },
	{ V3D_JOB_INPUT_VA, V3D_JOB_INPUT, V3D_JOB_DATA_SIZE, 0 },
	{ V3D_JOB_OUTPUT_VA, V3D_JOB_OUTPUT, V3D_JOB_DATA_SIZE,
	    V3D_MMU_PTE_WRITEABLE },
	{ V3D_JOB_TILES_VA, V3D_JOB_TILES, V3D_JOB_TILES_SIZE,
	    V3D_MMU_PTE_WRITEABLE },
};

static int
v3d_job_alloc(struct v3d_softc *sc)
{
	vm_paddr_t high, pa;
	uint32_t i, j;

	if (sc->job_mapped)
		return (0);
	if (sc->job != NULL)
		goto map;
	high = ((vm_paddr_t)1 << MIN(V3D_MMU_PTE_PA_BITS,
	    V3D_MMU_DEBUG_INFO_PA_BITS(sc->ident.mmu))) - 1;
	sc->job = kmem_alloc_contig(V3D_JOB_SIZE, M_WAITOK | M_ZERO, 0, high,
	    PAGE_SIZE, 0, VM_MEMATTR_UNCACHEABLE);
	if (sc->job == NULL) {
		device_printf(sc->dev, "cannot allocate memory for a job\n");
		return (ENOMEM);
	}
map:
	sc->job_mapped = true;
	for (i = 0; i < nitems(v3d_job_parts); i++) {
		pa = pmap_kextract((vm_offset_t)sc->job) + v3d_job_parts[i].off;
		for (j = 0; j < v3d_job_parts[i].size >> V3D_MMU_PAGE_SHIFT;
		    j++)
			sc->pt[(v3d_job_parts[i].va >> V3D_MMU_PAGE_SHIFT) +
			    j] = ((pa >> V3D_MMU_PAGE_SHIFT) + j) |
			    V3D_MMU_PTE_VALID | v3d_job_parts[i].flags;
	}
	return (v3d_mmu_flush(sc));
}

/* The caller has to flush the MMU. */
static void
v3d_job_unmap(struct v3d_softc *sc)
{
	int i;

	for (i = 0; i < nitems(v3d_job_parts); i++)
		memset(&sc->pt[v3d_job_parts[i].va >> V3D_MMU_PAGE_SHIFT], 0,
		    (v3d_job_parts[i].size >> V3D_MMU_PAGE_SHIFT) *
		    sizeof(*sc->pt));
	sc->job_mapped = false;
}

/* Has to be called before a job is started.  Returns the number of faults. */
static u_int
v3d_job_prepare(struct v3d_softc *sc)
{
	u_int faults;

	sx_assert(&sc->lock, SA_XLOCKED);

	mtx_lock(&sc->irq_mtx);
	sc->core_sts = 0;
	sc->hub_sts = 0;
	memset(&sc->fault, 0, sizeof(sc->fault));
	faults = sc->faults;
	mtx_unlock(&sc->irq_mtx);

	dsb(st);
	v3d_cache_invalidate(sc);
	return (faults);
}

/*
 * Waits for the interrupt at the end of a job.  After an error the caller has
 * to reset the V3D: only then the job no longer accesses the memory.
 */
static int
v3d_job_wait(struct v3d_softc *sc, uint32_t intr, u_int faults,
    sbintime_t start, sbintime_t timeout, sbintime_t *time,
    struct v3d_fault *fault)
{
	sbintime_t end;
	int error;
	bool done;

	end = start + timeout;
	mtx_lock(&sc->irq_mtx);
	while ((sc->core_sts & intr) == 0) {
		if (sc->faults != faults)
			end = MIN(end, sbinuptime() + V3D_FAULT_TIMEOUT);
		if (msleep_sbt(&sc->core_sts, &sc->irq_mtx, 0, "v3djob", end,
		    0, C_ABSOLUTE) == EWOULDBLOCK)
			break;
	}
	*time = sbinuptime() - start;
	done = (sc->core_sts & intr) != 0;
	mtx_unlock(&sc->irq_mtx);

	if (done) {
		error = v3d_cache_clean(sc);
		if (error != 0)
			return (error);
	} else if (intr != V3D_CORE_INT_CSDDONE)
		device_printf(sc->dev, "the job does not end: binner %#x at "
		    "%#x, renderer %#x at %#x, interrupts %#x\n",
		    v3d_read(sc, V3D_CORE, V3D_CLE_CTCS(0)),
		    v3d_read(sc, V3D_CORE, V3D_CLE_CTCA(0)),
		    v3d_read(sc, V3D_CORE, V3D_CLE_CTCS(1)),
		    v3d_read(sc, V3D_CORE, V3D_CLE_CTCA(1)), sc->core_sts);
	else
		device_printf(sc->dev, "the job does not end: CSD status %#x, "
		    "batches left %#x, interrupt status %#x\n",
		    v3d_read(sc, V3D_CORE, V3D_CSD_STATUS),
		    v3d_read(sc, V3D_CORE, V3D_CSD_CURRENT_CFG(4)),
		    v3d_read(sc, V3D_CORE, V3D_INT_STS));

	error = done ? 0 : ETIMEDOUT;
	v3d_fault_poll(sc);
	mtx_lock(&sc->irq_mtx);
	if (sc->faults != faults) {
		device_printf(sc->dev, "%u MMU faults during the job\n",
		    sc->faults - faults);
		error = EFAULT;
	}
	*fault = sc->fault;
	mtx_unlock(&sc->irq_mtx);
	return (error);
}

/* Runs a compute job. */
static int
v3d_csd_run(struct v3d_softc *sc, const uint32_t cfg[7], sbintime_t timeout,
    sbintime_t *time, struct v3d_fault *fault)
{
	sbintime_t start;
	u_int faults;
	int i;

	faults = v3d_job_prepare(sc);
	for (i = 1; i < 7; i++)
		v3d_write(sc, V3D_CORE, V3D_CSD_QUEUED_CFG(i), cfg[i]);
	v3d_write(sc, V3D_CORE, V3D_CSD_QUEUED_CFG(7), 0);
	start = sbinuptime();
	v3d_write(sc, V3D_CORE, V3D_CSD_QUEUED_CFG(0), cfg[0]);
	return (v3d_job_wait(sc, V3D_CORE_INT_CSDDONE, faults, start, timeout,
	    time, fault));
}

/* Runs a command list of the binner (0) or the renderer (1). */
static int
v3d_cl_run(struct v3d_softc *sc, int thread, const struct v3d_cl *cl,
    sbintime_t *time)
{
	struct v3d_fault fault;
	sbintime_t start;
	u_int faults;

	faults = v3d_job_prepare(sc);
	if (thread == 0) {
		/* No memory from an earlier job */
		v3d_write(sc, V3D_CORE, V3D_PTB_BPOS, 0);
		v3d_write(sc, V3D_CORE, V3D_CLE_CT0QMA,
		    V3D_JOB_TILES_VA + PAGE_SIZE);
		v3d_write(sc, V3D_CORE, V3D_CLE_CT0QMS,
		    V3D_JOB_TILES_SIZE - PAGE_SIZE);
		v3d_write(sc, V3D_CORE, V3D_CLE_CT0QTS,
		    V3D_JOB_TILES_VA | V3D_CLE_CT0QTS_ENABLE);
	}
	v3d_write(sc, V3D_CORE, V3D_CLE_CTQBA(thread), cl->va);
	start = sbinuptime();
	v3d_write(sc, V3D_CORE, V3D_CLE_CTQEA(thread), cl->va + cl->len);
	return (v3d_job_wait(sc, thread == 0 ? V3D_CORE_INT_FLDONE :
	    V3D_CORE_INT_FRDONE, faults, start, V3D_JOB_TIMEOUT, time, &fault));
}

/* Runs the program of the test for this number of workgroups. */
static int
v3d_job_run(struct v3d_softc *sc, uint32_t wgs, sbintime_t *time)
{
	struct v3d_fault fault;
	uint32_t cfg[7];

	cfg[0] = V3D_CSD_CFG012_WGS(wgs);
	cfg[1] = V3D_CSD_CFG012_WGS(1);
	cfg[2] = V3D_CSD_CFG012_WGS(1);
	/* A workgroup is one batch, and one supergroup. */
	cfg[3] = V3D_CSD_CFG3_BATCHES_PER_SG_M1(0) |
	    V3D_CSD_CFG3_WGS_PER_SG(1) | V3D_CSD_CFG3_WG_SIZE(V3D_JOB_WG_SIZE);
	/* Up to 7.1.5 this was the number minus one. */
	cfg[4] = V3D_HUB_IDENT3_IPREV(sc->ident.hub[2]) < 6 ? wgs - 1 : wgs;
	cfg[5] = V3D_JOB_CODE_VA | V3D_CSD_CFG5_PROPAGATE_NANS;
	cfg[6] = V3D_JOB_UNIFORMS_VA;
	return (v3d_csd_run(sc, cfg, V3D_JOB_TIMEOUT, time, &fault));
}

/*
 * Runs one program and checks its output.  Values after the end of the output
 * must not change.
 */
static int
v3d_job_test(struct v3d_softc *sc, const char *name, bool copy, uint32_t wgs)
{
	volatile uint32_t *in, *out, *uniforms;
	sbintime_t time;
	uint32_t first, key, val, want;
	u_int bad, i;
	int error;

	v3d_step(sc, name);
	key = arc4random();
	in = (uint32_t *)(sc->job + V3D_JOB_INPUT);
	out = (uint32_t *)(sc->job + V3D_JOB_OUTPUT);
	uniforms = (uint32_t *)(sc->job + V3D_JOB_UNIFORMS);
	memset(sc->job + V3D_JOB_CODE, 0, PAGE_SIZE);
	if (copy) {
		memcpy(sc->job + V3D_JOB_CODE, v3d_prog_copy,
		    sizeof(v3d_prog_copy));
		*uniforms++ = V3D_JOB_INPUT_VA;
	} else
		memcpy(sc->job + V3D_JOB_CODE, v3d_prog_fill,
		    sizeof(v3d_prog_fill));
	*uniforms++ = V3D_JOB_OUTPUT_VA;
	*uniforms++ = key;
	/* No value is right before the job has written it. */
#define	V3D_JOB_WANT(i)	((copy ? in[i] + (i) : (i) * 257) ^ key)
	for (i = 0; i < V3D_JOB_DATA; i++) {
		in[i] = arc4random();
		out[i] = ~V3D_JOB_WANT(i);
	}

	error = v3d_job_run(sc, wgs, &time);
	if (error != 0)
		return (error);

	bad = first = 0;
	for (i = 0; i < V3D_JOB_DATA; i++) {
		want = V3D_JOB_WANT(i);
		if (i >= wgs * V3D_JOB_WG_SIZE)
			want = ~want;
		if (out[i] != want && bad++ == 0)
			first = i;
	}
	if (bad != 0) {
		val = out[first];
		want = V3D_JOB_WANT(first);
		device_printf(sc->dev, "%u of %u values are wrong, the first "
		    "at %u: %#x, expected %#x%s\n", bad, V3D_JOB_DATA, first,
		    val, first < wgs * V3D_JOB_WG_SIZE ? want : ~want,
		    val == ~want ? " (not written)" : "");
		return (EIO);
	}
#undef V3D_JOB_WANT
	device_printf(sc->dev, "%u values are right, %jd us\n",
	    wgs * V3D_JOB_WG_SIZE, (intmax_t)sbttous(time));
	return (0);
}

static int
v3d_computetest(struct v3d_softc *sc)
{
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);

	error = v3d_job_alloc(sc);
	if (error == 0)
		error = v3d_job_test(sc, "compute test: one workgroup", false,
		    1);
	if (error == 0)
		error = v3d_job_test(sc, "compute test: many workgroups", false,
		    V3D_JOB_WGS);
	if (error == 0)
		error = v3d_job_test(sc, "compute test: reading memory", true,
		    V3D_JOB_WGS);
	if (error == 0) {
		device_printf(sc->dev, "compute test passed\n");
		return (0);
	}

	device_printf(sc->dev, "compute test failed: %d\n", error);
	/* Ends a job that hangs, so that the test can be repeated. */
	(void)v3d_recover(sc);
	return (error);
}

/*
 * Device nodes.  Jobs run one at a time, and only the buffers of the file that
 * submits a job are in the page table.  All of this is protected by sc->lock.
 */
static d_open_t v3d_dev_open;
static d_ioctl_t v3d_dev_ioctl;
static d_mmap_single_t v3d_dev_mmap_single;
static d_ioctl_t v3d_render_ioctl;

static void v3d_client_drain(struct v3d_client *client);

static struct cdevsw v3d_cdevsw = {
	.d_version =	D_VERSION,
	.d_open =	v3d_dev_open,
	.d_ioctl =	v3d_dev_ioctl,
	.d_mmap_single = v3d_dev_mmap_single,
	.d_name =	"v3d",
};

static struct cdevsw v3d_render_cdevsw = {
	.d_version =	D_VERSION,
	.d_open =	v3d_dev_open,
	.d_ioctl =	v3d_render_ioctl,
	.d_mmap_single = v3d_dev_mmap_single,
	.d_name =	"v3drender",
};

/* A mapping of a program keeps the object after this. */
static void
v3d_buf_free(struct v3d_buf *buf)
{
	if (buf->obj != NULL)
		vm_object_deallocate(buf->obj);
	if (buf->shared != NULL)
		v3d_dmabuf_put(buf->shared);
	v3d_fence_put(buf->fence);
	free(buf, M_DEVBUF);
}

/* The fence of the last job that uses it, with a new reference, or NULL */
static struct v3d_fence *
v3d_buf_get_fence(struct v3d_buf *buf)
{
	return (buf->shared != NULL ? v3d_dmabuf_get_fence(buf->shared) :
	    v3d_fence_ref(buf->fence));
}

static void
v3d_buf_set_fence(struct v3d_buf *buf, struct v3d_fence *fence)
{
	struct v3d_fence *old;

	if (buf->shared != NULL) {
		v3d_dmabuf_set_fence(buf->shared, fence);
		return;
	}
	old = buf->fence;
	buf->fence = v3d_fence_ref(fence);
	v3d_fence_put(old);
}

/* The caller has to flush the MMU. */
static void
v3d_buf_unmap(struct v3d_client *client, struct v3d_buf *buf)
{
	struct v3d_softc *sc;

	sc = client->sc;
	memset(&sc->pt[buf->va >> V3D_MMU_PAGE_SHIFT], 0,
	    buf->npages * sizeof(*sc->pt));
	buf->mapped = false;
	client->unmapped++;
}

static void
v3d_buf_map(struct v3d_client *client, struct v3d_buf *buf)
{
	struct v3d_softc *sc;
	vm_page_t m;
	uint32_t i;

	sc = client->sc;
	VM_OBJECT_RLOCK(buf->obj);
	for (i = 0; i < buf->npages; i++) {
		m = vm_page_lookup(buf->obj, i);
		KASSERT(m != NULL, ("v3d: no page %u at %#x", i, buf->va));
		sc->pt[(buf->va >> V3D_MMU_PAGE_SHIFT) + i] =
		    (VM_PAGE_TO_PHYS(m) >> V3D_MMU_PAGE_SHIFT) |
		    V3D_MMU_PTE_VALID | buf->pte_flags;
	}
	VM_OBJECT_RUNLOCK(buf->obj);
	buf->mapped = true;
	client->unmapped--;
}

/* Removes the buffers of the current client from the page table. */
static void
v3d_client_unmap(struct v3d_softc *sc)
{
	struct v3d_buf *buf;

	if (sc->client == NULL)
		return;
	TAILQ_FOREACH(buf, &sc->client->bufs, link) {
		if (buf->mapped)
			v3d_buf_unmap(sc->client, buf);
	}
}

/*
 * Lets the V3D access the buffers of this client, and nothing else.  If a job
 * of the client is running, this adds the new buffers.
 */
static int
v3d_client_map(struct v3d_softc *sc, struct v3d_client *client)
{
	struct v3d_buf *buf;
	int error;
	bool changed;

	changed = false;
	if (sc->job_mapped) {
		v3d_job_unmap(sc);
		changed = true;
	}
	if (sc->client != client) {
		v3d_client_unmap(sc);
		changed = true;
	}
	if (changed) {
		/* The old client stays the current one until this is done. */
		error = v3d_mmu_flush(sc);
		if (error != 0)
			return (error);
		sc->client = client;
		changed = false;
	}
	if (client->unmapped != 0) {
		TAILQ_FOREACH(buf, &client->bufs, link) {
			if (!buf->mapped)
				v3d_buf_map(client, buf);
		}
		changed = true;
	}
	return (changed ? v3d_mmu_flush(sc) : 0);
}

/* The number of pages that all files of this kind have allocated */
static uint64_t *
v3d_client_pages(struct v3d_client *client)
{
	return (client->render ? &client->sc->render_pages :
	    &client->sc->user_pages);
}

static uint64_t
v3d_client_limit(struct v3d_client *client)
{
	if (!client->render)
		return (((uint64_t)v3d_userdev_mem << 20) >> PAGE_SHIFT);
	if (v3d_render_mem == 0)
		return (physmem / 2);
	return (((uint64_t)v3d_render_mem << 20) >> PAGE_SHIFT);
}

/* Inserts the buffer at the first gap that is large enough. */
static int
v3d_buf_insert(struct v3d_client *client, struct v3d_buf *buf)
{
	struct v3d_buf *prev, *other;
	uint64_t va;

	va = V3D_USER_VA_START;
	prev = NULL;
	/* There is an unmapped page behind each buffer. */
	TAILQ_FOREACH(other, &client->bufs, link) {
		if (va + ptoa((uint64_t)buf->npages + 1) <= other->va)
			break;
		va = other->va + ptoa((uint64_t)other->npages + 1);
		prev = other;
	}
	if (va + ptoa((uint64_t)buf->npages) > (uint64_t)V3D_USER_VA_END + 1)
		return (ENOSPC);
	buf->va = va;
	buf->refs = 1;
	client->unmapped++;
	if (prev == NULL)
		TAILQ_INSERT_HEAD(&client->bufs, buf, link);
	else
		TAILQ_INSERT_AFTER(&client->bufs, prev, buf, link);
	return (0);
}

/* Drops the lock while it allocates the memory. */
static int
v3d_buf_alloc(struct v3d_client *client, uint64_t size, uint32_t pte_flags,
    struct v3d_buf **bufp)
{
	struct v3d_softc *sc;
	struct v3d_buf *buf;
	uint64_t limit, npages, *pages;
	int error;

	sc = client->sc;
	pages = v3d_client_pages(client);
	limit = v3d_client_limit(client);
	if (size == 0)
		return (EINVAL);
	if (size > (uint64_t)V3D_USER_VA_END)
		return (ENOMEM);
	npages = howmany(size, PAGE_SIZE);
	if (client->nbufs >= (client->render ? V3D_RENDER_MAX_BUFS :
	    V3D_USER_MAX_BUFS) || npages > limit || *pages > limit - npages)
		return (ENOMEM);
	client->nbufs++;
	*pages += npages;
	sx_xunlock(&sc->lock);

	buf = malloc(sizeof(*buf), M_DEVBUF, M_WAITOK | M_ZERO);
	buf->npages = npages;
	buf->pte_flags = pte_flags;
	error = v3d_mem_alloc(npages, &buf->obj);

	sx_xlock(&sc->lock);
	if (error == 0)
		error = v3d_buf_insert(client, buf);
	if (error != 0) {
		client->nbufs--;
		*pages -= npages;
		v3d_buf_free(buf);
		return (error);
	}
	*bufp = buf;
	return (0);
}

/* The buffer that contains these addresses */
static struct v3d_buf *
v3d_buf_find(struct v3d_client *client, uint64_t va, uint64_t size)
{
	struct v3d_buf *buf;

	TAILQ_FOREACH(buf, &client->bufs, link) {
		if (va >= buf->va && va - buf->va < ptoa(buf->npages))
			return (size <= ptoa(buf->npages) - (va - buf->va) ?
			    buf : NULL);
	}
	return (NULL);
}

static void
v3d_buf_remove(struct v3d_client *client, struct v3d_buf *buf)
{
	TAILQ_REMOVE(&client->bufs, buf, link);
	if (!buf->mapped)
		client->unmapped--;
	client->nbufs--;
	if (!buf->imported)
		*v3d_client_pages(client) -= buf->npages;
	if (!client->lost)
		v3d_buf_free(buf);
	else {
		/* Only the memory has to stay. */
		v3d_fence_put(buf->fence);
		buf->fence = NULL;
	}
}

/*
 * Drops one reference to each of these buffers.  Those that lose the last one
 * are taken away from the V3D, which may be running another job, and freed.
 * Uses the array for itself.
 */
static void
v3d_bufs_put(struct v3d_client *client, struct v3d_buf **bufs, u_int n)
{
	struct v3d_softc *sc;
	u_int i, unused;
	bool flush;

	sc = client->sc;
	sx_assert(&sc->lock, SA_XLOCKED);

	flush = false;
	for (i = unused = 0; i < n; i++) {
		if (--bufs[i]->refs != 0)
			continue;
		if (sc->client == client && bufs[i]->mapped) {
			v3d_buf_unmap(client, bufs[i]);
			flush = true;
		}
		bufs[unused++] = bufs[i];
	}
	if (flush && v3d_mmu_flush(sc) != 0)
		(void)v3d_recover(sc);
	for (i = 0; i < unused; i++)
		v3d_buf_remove(client, bufs[i]);
}

/* Frees all buffers.  The client has no jobs. */
static void
v3d_bufs_free(struct v3d_client *client)
{
	struct v3d_softc *sc;
	struct v3d_buf *buf;

	sc = client->sc;
	if (sc->client == client) {
		v3d_client_unmap(sc);
		if (v3d_mmu_flush(sc) != 0)
			(void)v3d_recover(sc);
	}
	if (sc->client == client)
		sc->client = NULL;
	while ((buf = TAILQ_FIRST(&client->bufs)) != NULL)
		v3d_buf_remove(client, buf);
}

/*
 * Waits until no job of the render node runs, and keeps it so.  Not needed for
 * the page table and its flush.
 */
static void
v3d_hw_acquire(struct v3d_softc *sc)
{
	sx_assert(&sc->lock, SA_XLOCKED);

	sc->hw_waiters++;
	while (sc->busy)
		sx_sleep(&sc->busy, &sc->lock, 0, "v3dhw", 0);
}

/* The caller must not have dropped the lock. */
static void
v3d_hw_release(struct v3d_softc *sc)
{
	sx_assert(&sc->lock, SA_XLOCKED);

	if (--sc->hw_waiters == 0)
		wakeup(&sc->queue);
}

static int
v3d_dev_submit(struct v3d_client *client, struct v3d_submit *arg)
{
	struct v3d_fault fault;
	struct v3d_softc *sc;
	sbintime_t time;
	int error, i;

	sc = client->sc;
	if (arg->timeout_ms == 0)
		arg->timeout_ms = sbttoms(V3D_JOB_TIMEOUT);
	if (arg->timeout_ms > V3D_USER_MAX_TIMEOUT || arg->cfg[4] == 0)
		return (EINVAL);
	/* The hardware would take 0 workgroups for the maximum. */
	for (i = 0; i < 3; i++) {
		if (arg->cfg[i] >> 16 == 0)
			return (EINVAL);
	}

	error = v3d_client_map(sc, client);
	if (error != 0) {
		(void)v3d_recover(sc);
		return (EIO);
	}
	arg->error = v3d_csd_run(sc, arg->cfg, mstosbt(arg->timeout_ms), &time,
	    &fault);
	arg->time_ns = sbttons(time);
	arg->fault_status = fault.sts;
	arg->fault_addr = fault.addr;
	if (arg->error != 0 && v3d_recover(sc) != 0)
		return (EIO);
	return (0);
}

static int
v3d_dev_ioctl(struct cdev *cdev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct v3d_client *client;
	struct v3d_alloc *alloc;
	struct v3d_info *info;
	struct v3d_free *arg;
	struct v3d_softc *sc;
	struct v3d_buf *buf;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	sc = client->sc;

	sx_xlock(&sc->lock);
	if (sc->state != V3D_READY) {
		sx_xunlock(&sc->lock);
		return (ENXIO);
	}
	switch (cmd) {
	case V3DIOC_INFO:
		info = (struct v3d_info *)data;
		memset(info, 0, sizeof(*info));
		info->version = V3D_VERSION;
		info->revision = V3D_HUB_IDENT3_IPREV(sc->ident.hub[2]);
		info->va_start = V3D_USER_VA_START;
		info->va_end = V3D_USER_VA_END;
		info->mem_limit = (uint64_t)v3d_userdev_mem << 20;
		info->mem_used = ptoa(sc->user_pages);
		info->max_timeout_ms = V3D_USER_MAX_TIMEOUT;
		break;
	case V3DIOC_ALLOC:
		alloc = (struct v3d_alloc *)data;
		if ((alloc->flags & ~V3D_ALLOC_READONLY) != 0) {
			error = EINVAL;
			break;
		}
		error = v3d_buf_alloc(client, alloc->size,
		    (alloc->flags & V3D_ALLOC_READONLY) != 0 ? 0 :
		    V3D_MMU_PTE_WRITEABLE, &buf);
		if (error == 0) {
			alloc->size = ptoa((uint64_t)buf->npages);
			alloc->addr = buf->va;
		}
		break;
	case V3DIOC_FREE:
		arg = (struct v3d_free *)data;
		buf = v3d_buf_find(client, arg->addr, 0);
		if (arg->reserved != 0 || buf == NULL || buf->va != arg->addr)
			error = EINVAL;
		else
			v3d_bufs_put(client, &buf, 1);
		break;
	case V3DIOC_SUBMIT:
		v3d_hw_acquire(sc);
		error = sc->state != V3D_READY ? ENXIO :
		    v3d_dev_submit(client, (struct v3d_submit *)data);
		v3d_hw_release(sc);
		break;
	default:
		error = ENOTTY;
		break;
	}
	sx_xunlock(&sc->lock);
	return (error);
}

static int
v3d_dev_mmap_single(struct cdev *cdev, vm_ooffset_t *offset, vm_size_t size,
    struct vm_object **objp, int nprot)
{
	struct v3d_client *client;
	struct v3d_softc *sc;
	struct v3d_buf *buf;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	if ((nprot & VM_PROT_EXECUTE) != 0)
		return (EACCES);
	if (*offset < 0)
		return (EINVAL);

	sc = client->sc;
	sx_xlock(&sc->lock);
	buf = v3d_buf_find(client, *offset, size);
	if (buf == NULL)
		error = EINVAL;
	else {
		vm_object_reference(buf->obj);
		*objp = buf->obj;
		*offset -= buf->va;
	}
	sx_xunlock(&sc->lock);
	return (error);
}

/* The last close of the file */
static void
v3d_client_dtor(void *arg)
{
	struct v3d_client *client;
	struct v3d_softc *sc;
	uint32_t i;

	client = arg;
	sc = client->sc;
	sx_xlock(&sc->lock);
	v3d_client_drain(client);
	v3d_bufs_free(client);
	sc->nclients--;
	sx_xunlock(&sc->lock);
	for (i = 0; i < client->syncobjs.size; i++) {
		if (client->syncobjs.table[i] != NULL)
			v3d_syncobj_put(client->syncobjs.table[i]);
	}
	v3d_handles_free(&client->syncobjs);
	v3d_handles_free(&client->handles);
	free(client, M_DEVBUF);
}

static int
v3d_dev_open(struct cdev *cdev, int oflags, int devtype, struct thread *td)
{
	struct v3d_client *client;
	struct v3d_softc *sc;
	int error;

	if ((oflags & (FREAD | FWRITE)) != (FREAD | FWRITE))
		return (EACCES);
	sc = cdev->si_drv1;
	client = malloc(sizeof(*client), M_DEVBUF, M_WAITOK | M_ZERO);
	client->sc = sc;
	client->render = cdev->si_drv2 != NULL;
	TAILQ_INIT(&client->bufs);

	sx_xlock(&sc->lock);
	error = sc->dying || sc->state != V3D_READY ? ENXIO : 0;
	if (error == 0)
		sc->nclients++;
	sx_xunlock(&sc->lock);
	if (error != 0) {
		free(client, M_DEVBUF);
		return (error);
	}
	error = devfs_set_cdevpriv(client, v3d_client_dtor);
	if (error != 0)
		v3d_client_dtor(client);
	return (error);
}

static void
v3d_dev_create(struct v3d_softc *sc)
{
	struct make_dev_args args;
	int error;

	make_dev_args_init(&args);
	args.mda_flags = MAKEDEV_CHECKNAME | MAKEDEV_WAITOK;
	args.mda_devsw = &v3d_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_WHEEL;
	args.mda_mode = 0600;
	args.mda_si_drv1 = sc;
	error = make_dev_s(&args, &sc->cdev, "v3d%d",
	    device_get_unit(sc->dev));
	if (error != 0) {
		sc->cdev = NULL;
		device_printf(sc->dev, "cannot create the device node: %d\n",
		    error);
	}
}

/*
 * Render node.  The errors are those of Linux, as Mesa tells some of them apart.
 * EAGAIN must not be returned: libdrm repeats the request until it ends.
 */

/* Jobs that are not finished keep the buffer. */
static int
v3d_gem_close(struct v3d_client *client, struct v3d_drm_gem_close *arg)
{
	struct v3d_buf *buf;

	buf = v3d_handle_remove(&client->handles, arg->handle);
	if (buf == NULL)
		return (EINVAL);
	v3d_bufs_put(client, &buf, 1);
	return (0);
}

static int
v3d_drm_string(const char *str, char *buf, uint64_t *len)
{
	uint64_t n;
	int error;

	n = strlen(str);
	error = 0;
	if (buf != NULL && *len != 0)
		error = copyout(str, buf, MIN(n, *len));
	*len = n;
	return (error);
}

static int
v3d_drm_version(struct v3d_drm_version *arg)
{
	int error;

	arg->major = 1;
	arg->minor = 0;
	arg->patchlevel = 0;
	error = v3d_drm_string("v3d", arg->name, &arg->name_len);
	if (error == 0)
		error = v3d_drm_string("0", arg->date, &arg->date_len);
	if (error == 0)
		error = v3d_drm_string("Broadcom V3D graphics", arg->desc,
		    &arg->desc_len);
	return (error);
}

static int
v3d_drm_get_cap(struct v3d_drm_get_cap *arg)
{
	switch (arg->cap) {
	case V3D_DRM_CAP_TIMESTAMP_MONOTONIC:
	case V3D_DRM_CAP_SYNCOBJ:
		arg->value = 1;
		return (0);
	case V3D_DRM_CAP_PRIME:
		arg->value = V3D_DRM_PRIME_IMPORT | V3D_DRM_PRIME_EXPORT;
		return (0);
	case V3D_DRM_CAP_SYNCOBJ_TIMELINE:
		arg->value = 0;
		return (0);
	default:
		/* The others are those of display devices. */
		return (EOPNOTSUPP);
	}
}

static int
v3d_drm_get_param(struct v3d_client *client, struct v3d_drm_get_param *arg)
{
	struct v3d_softc *sc;

	sc = client->sc;
	if (arg->pad != 0)
		return (EINVAL);
	switch (arg->param) {
	case V3D_DRM_PARAM_UIFCFG:
		arg->value = sc->ident.uifcfg;
		break;
	case V3D_DRM_PARAM_HUB_IDENT1:
	case V3D_DRM_PARAM_HUB_IDENT2:
	case V3D_DRM_PARAM_HUB_IDENT3:
		arg->value =
		    sc->ident.hub[arg->param - V3D_DRM_PARAM_HUB_IDENT1];
		break;
	case V3D_DRM_PARAM_CORE0_IDENT0:
	case V3D_DRM_PARAM_CORE0_IDENT1:
	case V3D_DRM_PARAM_CORE0_IDENT2:
		arg->value =
		    sc->ident.core[arg->param - V3D_DRM_PARAM_CORE0_IDENT0];
		break;
	case V3D_DRM_PARAM_GLOBAL_RESETS:
		arg->value = sc->resets;
		break;
	case V3D_DRM_PARAM_CONTEXT_RESETS:
		arg->value = client->resets;
		break;
	case V3D_DRM_PARAM_CACHE_FLUSH:
		arg->value = 1;
		break;
	case V3D_DRM_PARAM_CSD:
		arg->value = v3d_csd_enable != 0 ? 1 : 0;
		break;
	case V3D_DRM_PARAM_TFU:
		arg->value = v3d_tfu_enable != 0 ? 1 : 0;
		break;
	case V3D_DRM_PARAM_CPU_QUEUE:
		arg->value = v3d_cpu_queue_enable != 0 ? 1 : 0;
		break;
	case V3D_DRM_PARAM_MULTISYNC:
		arg->value = v3d_multisync_enable != 0 ? 1 : 0;
		break;
	case V3D_DRM_PARAM_PERFMON:
	case V3D_DRM_PARAM_MAX_PERF_COUNTERS:
		/*
		 * Keep reporting 0 until V3D 7.1 PCTR registers are verified
		 * and wired up.
		 */
		arg->value = 0;
		break;
	case V3D_DRM_PARAM_SUPER_PAGES:
		arg->value = 0;
		break;
	default:
		return (EINVAL);
	}
	return (0);
}

static int
v3d_drm_create_bo(struct v3d_client *client, struct v3d_drm_create_bo *arg)
{
	struct v3d_buf *buf;
	int error;

	if (arg->flags != 0)
		return (EINVAL);
	error = v3d_buf_alloc(client, arg->size, V3D_MMU_PTE_WRITEABLE, &buf);
	if (error != 0)
		return (error);
	arg->handle = v3d_handle_alloc(&client->handles, buf);
	arg->offset = buf->va;
	return (0);
}

/*
 * Shared buffers.  The memory stays as long as one of the clients or a
 * descriptor has it, but only the client that allocated it pays for it.
 */
static int
v3d_drm_prime_to_fd(struct v3d_client *client,
    struct v3d_drm_prime_handle *arg, struct thread *td)
{
	struct v3d_dmabuf *shared;
	struct v3d_softc *sc;
	struct v3d_buf *buf;
	int error;

	if ((arg->flags & ~(O_CLOEXEC | O_RDWR)) != 0)
		return (EINVAL);
	sc = client->sc;
	sx_xlock(&sc->lock);
	buf = v3d_handle_find(&client->handles, arg->handle);
	if (buf == NULL) {
		sx_xunlock(&sc->lock);
		return (ENOENT);
	}
	if (buf->shared == NULL) {
		shared = v3d_dmabuf_create(buf->obj, buf->npages);
		v3d_dmabuf_set_fence(shared, buf->fence);
		buf->shared = shared;
		v3d_fence_put(buf->fence);
		buf->fence = NULL;
	}
	shared = v3d_dmabuf_ref(buf->shared);
	sx_xunlock(&sc->lock);
	error = v3d_dmabuf_file_create(td, shared, arg->flags, &arg->fd);
	v3d_dmabuf_put(shared);
	return (error);
}

/* A buffer has only one handle in each client. */
static int
v3d_drm_prime_from_fd(struct v3d_client *client,
    struct v3d_drm_prime_handle *arg, struct thread *td)
{
	struct v3d_dmabuf *shared;
	struct v3d_softc *sc;
	struct v3d_buf *buf;
	uint32_t i;
	int error;

	error = v3d_dmabuf_file_get(td, arg->fd, &shared);
	if (error != 0)
		return (error);
	sc = client->sc;
	sx_xlock(&sc->lock);
	if (sc->state != V3D_READY) {
		error = ENXIO;
		goto out;
	}
	for (i = 1; i < client->handles.size; i++) {
		buf = client->handles.table[i];
		if (buf != NULL && buf->shared == shared) {
			arg->handle = i;
			goto out;
		}
	}
	if (client->nbufs >= V3D_RENDER_MAX_BUFS) {
		error = ENOMEM;
		goto out;
	}
	buf = malloc(sizeof(*buf), M_DEVBUF, M_WAITOK | M_ZERO);
	buf->npages = v3d_dmabuf_npages(shared);
	buf->pte_flags = V3D_MMU_PTE_WRITEABLE;
	buf->obj = v3d_dmabuf_object(shared);
	vm_object_reference(buf->obj);
	buf->shared = v3d_dmabuf_ref(shared);
	buf->imported = true;
	error = v3d_buf_insert(client, buf);
	if (error != 0) {
		v3d_buf_free(buf);
		goto out;
	}
	client->nbufs++;
	arg->handle = v3d_handle_alloc(&client->handles, buf);
out:
	sx_xunlock(&sc->lock);
	v3d_dmabuf_put(shared);
	return (error);
}

/*
 * Jobs of the render node.  A kernel process runs them one after the other, so
 * the fence of a job is signalled only if those before it are finished.  For the
 * same reason, jobs need not wait for others that use the same shared buffer.
 */

/* The first job that can run.  Those of one client keep their order. */
static struct v3d_job *
v3d_queue_next(struct v3d_softc *sc)
{
	struct v3d_job *job;
	u_int i;

	TAILQ_FOREACH(job, &sc->queue, link)
		job->client->blocked = false;
	TAILQ_FOREACH(job, &sc->queue, link) {
		if (job->client->blocked)
			continue;
		for (i = 0; i < nitems(job->in); i++) {
			if (job->in[i] != NULL && !v3d_fence_done(job->in[i]))
				break;
		}
		if (i != nitems(job->in)) {
			job->client->blocked = true;
			continue;
		}
		for (i = 0; i < job->nin_ext; i++) {
			if (job->in_ext[i] != NULL &&
			    !v3d_fence_done(job->in_ext[i]))
				break;
		}
		if (i == job->nin_ext)
			return (job);
		job->client->blocked = true;
	}
	return (NULL);
}

/* The binner needs more memory, and waits for it if it has none left. */
static int
v3d_job_spill(struct v3d_softc *sc, struct v3d_job *job, u_int resets)
{
	struct v3d_buf *buf;
	int error;

	sx_xlock(&sc->lock);
	error = v3d_buf_alloc(job->client, V3D_SPILL_SIZE,
	    V3D_MMU_PTE_WRITEABLE, &buf);
	if (error == 0) {
		buf->next = job->spill;
		job->spill = buf;
		if (sc->state != V3D_READY || sc->resets != resets)
			error = EIO;
		else
			error = v3d_client_map(sc, job->client);
	}
	if (error == 0) {
		v3d_write(sc, V3D_CORE, V3D_PTB_BPOA, buf->va);
		v3d_write(sc, V3D_CORE, V3D_PTB_BPOS, V3D_SPILL_SIZE);
		sc->spills++;
	}
	sx_xunlock(&sc->lock);
	return (error);
}

/*
 * Waits for the end of the list without the lock.  The V3D may be reset
 * meanwhile, if there is a problem with the MMU, and then the job is lost.
 */
static int
v3d_job_wait_cl(struct v3d_softc *sc, struct v3d_job *job, int thread,
    u_int faults, u_int resets)
{
	sbintime_t end, last;
	uint32_t ca, intr, old_ca, old_ra, ra;
	int error;

	sx_assert(&sc->lock, SA_UNLOCKED);

	intr = thread == 0 ? V3D_CORE_INT_FLDONE : V3D_CORE_INT_FRDONE;
	last = sbinuptime() + V3D_JOB_MAX_TIME;
	end = sbinuptime() + V3D_HANG_TIMEOUT;
	old_ca = old_ra = 0;
	error = 0;
	mtx_lock(&sc->irq_mtx);
	while (error == 0) {
		if (sc->resets != resets || !sc->irq_on) {
			error = EIO;
			break;
		}
		if ((sc->core_sts & intr) != 0)
			break;
		if (thread == 0 &&
		    (sc->core_sts & V3D_CORE_INT_OUTOMEM) != 0) {
			sc->core_sts &= ~V3D_CORE_INT_OUTOMEM;
			mtx_unlock(&sc->irq_mtx);
			error = v3d_job_spill(sc, job, resets);
			mtx_lock(&sc->irq_mtx);
			end = sbinuptime() + V3D_HANG_TIMEOUT;
			continue;
		}
		if (sc->faults != faults)
			end = MIN(end, sbinuptime() + V3D_FAULT_TIMEOUT);
		if (msleep_sbt(&sc->core_sts, &sc->irq_mtx, 0, "v3djob", end,
		    0, C_ABSOLUTE) != EWOULDBLOCK || !sc->irq_on ||
		    (sc->core_sts & (intr | V3D_CORE_INT_OUTOMEM)) != 0)
			continue;
		ca = v3d_read(sc, V3D_CORE, V3D_CLE_CTCA(thread));
		ra = v3d_read(sc, V3D_CORE, V3D_CLE_CTRA(thread));
		if (sc->faults != faults || (ca == old_ca && ra == old_ra) ||
		    sbinuptime() >= last)
			error = ETIMEDOUT;
		old_ca = ca;
		old_ra = ra;
		end = sbinuptime() + V3D_HANG_TIMEOUT;
	}
	mtx_unlock(&sc->irq_mtx);
	return (error);
}

/* Runs the list of the binner (0) or the renderer (1). */
static int
v3d_job_run_cl(struct v3d_softc *sc, struct v3d_job *job, int thread)
{
	const struct v3d_drm_submit_cl *args;
	u_int faults, resets;
	int error;

	args = &job->args.cl;
	faults = v3d_job_prepare(sc);
	resets = sc->resets;
	if (thread == 0) {
		/* No memory from an earlier job */
		v3d_write(sc, V3D_CORE, V3D_PTB_BPOS, 0);
		if (args->qma != 0) {
			v3d_write(sc, V3D_CORE, V3D_CLE_CT0QMA, args->qma);
			v3d_write(sc, V3D_CORE, V3D_CLE_CT0QMS, args->qms);
		}
		if (args->qts != 0)
			v3d_write(sc, V3D_CORE, V3D_CLE_CT0QTS, args->qts |
			    V3D_CLE_CT0QTS_ENABLE);
		v3d_write(sc, V3D_CORE, V3D_CLE_CTQBA(0), args->bcl_start);
		v3d_write(sc, V3D_CORE, V3D_CLE_CTQEA(0), args->bcl_end);
	} else {
		v3d_write(sc, V3D_CORE, V3D_CLE_CTQBA(1), args->rcl_start);
		v3d_write(sc, V3D_CORE, V3D_CLE_CTQEA(1), args->rcl_end);
	}

	sc->busy = true;
	sx_xunlock(&sc->lock);
	error = v3d_job_wait_cl(sc, job, thread, faults, resets);
	sx_xlock(&sc->lock);
	sc->busy = false;
	wakeup(&sc->busy);

	if (sc->state != V3D_READY || sc->resets != resets)
		return (EIO);
	if (error == 0)
		error = v3d_cache_clean(sc);
	v3d_fault_poll(sc);
	if (sc->faults != faults)
		error = EFAULT;
	if (error == 0)
		return (0);

	if (ppsratecheck(&sc->job_time, &sc->job_pps, 5))
		device_printf(sc->dev, "%s failed: %d, status %#x at %#x "
		    "(%#x), list from %#x to %#x\n",
		    thread == 0 ? "binner" : "renderer", error,
		    v3d_read(sc, V3D_CORE, V3D_CLE_CTCS(thread)),
		    v3d_read(sc, V3D_CORE, V3D_CLE_CTCA(thread)),
		    v3d_read(sc, V3D_CORE, V3D_CLE_CTRA(thread)),
		    thread == 0 ? args->bcl_start : args->rcl_start,
		    thread == 0 ? args->bcl_end : args->rcl_end);
	/* The job has ended only after this. */
	job->client->resets++;
	(void)v3d_recover(sc);
	return (error);
}

static int
v3d_job_wait_csd(struct v3d_softc *sc, u_int faults, u_int resets)
{
	sbintime_t end, last;
	uint32_t batches, old_batches;
	int error;

	sx_assert(&sc->lock, SA_UNLOCKED);

	last = sbinuptime() + V3D_JOB_MAX_TIME;
	end = sbinuptime() + V3D_HANG_TIMEOUT;
	old_batches = UINT32_MAX;
	error = 0;
	mtx_lock(&sc->irq_mtx);
	while (error == 0) {
		if (sc->resets != resets || !sc->irq_on) {
			error = EIO;
			break;
		}
		if ((sc->core_sts & V3D_CORE_INT_CSDDONE) != 0)
			break;
		if (sc->faults != faults)
			end = MIN(end, sbinuptime() + V3D_FAULT_TIMEOUT);
		if (msleep_sbt(&sc->core_sts, &sc->irq_mtx, 0, "v3dcsd", end,
		    0, C_ABSOLUTE) != EWOULDBLOCK || !sc->irq_on ||
		    (sc->core_sts & V3D_CORE_INT_CSDDONE) != 0)
			continue;
		batches = v3d_read(sc, V3D_CORE, V3D_CSD_CURRENT_CFG(4));
		if (sc->faults != faults || batches == old_batches ||
		    sbinuptime() >= last)
			error = ETIMEDOUT;
		old_batches = batches;
		end = sbinuptime() + V3D_HANG_TIMEOUT;
	}
	mtx_unlock(&sc->irq_mtx);
	return (error);
}

static int
v3d_job_run_csd(struct v3d_softc *sc, struct v3d_job *job,
    struct v3d_fault *fault)
{
	u_int faults, resets;
	int error, i;

	faults = v3d_job_prepare(sc);
	resets = sc->resets;
	for (i = 1; i < 7; i++)
		v3d_write(sc, V3D_CORE, V3D_CSD_QUEUED_CFG(i),
		    job->args.csd.cfg[i]);
	v3d_write(sc, V3D_CORE, V3D_CSD_QUEUED_CFG(7), 0);
	v3d_write(sc, V3D_CORE, V3D_CSD_QUEUED_CFG(0), job->args.csd.cfg[0]);

	sc->busy = true;
	sx_xunlock(&sc->lock);
	error = v3d_job_wait_csd(sc, faults, resets);
	sx_xlock(&sc->lock);
	sc->busy = false;
	wakeup(&sc->busy);

	if (sc->state != V3D_READY || sc->resets != resets)
		return (EIO);
	if (error == 0)
		error = v3d_cache_clean(sc);
	v3d_fault_poll(sc);
	mtx_lock(&sc->irq_mtx);
	if (sc->faults != faults)
		error = EFAULT;
	*fault = sc->fault;
	mtx_unlock(&sc->irq_mtx);
	return (error);
}

static int
v3d_job_wait_tfu(struct v3d_softc *sc, u_int faults, u_int resets)
{
	sbintime_t end, last;
	int error;

	sx_assert(&sc->lock, SA_UNLOCKED);

	last = sbinuptime() + V3D_TFU_MAX_TIME;
	end = sbinuptime() + V3D_HANG_TIMEOUT;
	error = 0;
	mtx_lock(&sc->irq_mtx);
	while (error == 0) {
		if (sc->resets != resets || !sc->irq_on) {
			error = EIO;
			break;
		}
		if ((sc->hub_sts & V3D_HUB_INT_TFUC) != 0)
			break;
		if (sc->faults != faults)
			end = MIN(end, sbinuptime() + V3D_FAULT_TIMEOUT);
		if (msleep_sbt(&sc->hub_sts, &sc->irq_mtx, 0, "v3dtfu", end,
		    0, C_ABSOLUTE) != EWOULDBLOCK || !sc->irq_on ||
		    (sc->hub_sts & V3D_HUB_INT_TFUC) != 0)
			continue;
		if (sc->faults != faults || sbinuptime() >= last ||
		    (v3d_read(sc, V3D_HUB, V3D_TFU_CS) &
		    V3D_TFU_CS_BUSY) == 0)
			error = ETIMEDOUT;
		end = sbinuptime() + V3D_HANG_TIMEOUT;
	}
	mtx_unlock(&sc->irq_mtx);
	return (error);
}

static int
v3d_job_run_tfu(struct v3d_softc *sc, struct v3d_job *job,
    struct v3d_fault *fault)
{
	const struct v3d_drm_submit_tfu *args;
	u_int faults, resets;
	int error;

	args = &job->args.tfu;
	faults = v3d_job_prepare(sc);
	resets = sc->resets;

	v3d_write(sc, V3D_HUB, V3D_TFU_IIA, args->iia);
	v3d_write(sc, V3D_HUB, V3D_TFU_IIS, args->iis);
	v3d_write(sc, V3D_HUB, V3D_TFU_ICA, args->ica);
	v3d_write(sc, V3D_HUB, V3D_TFU_IUA, args->iua);
	v3d_write(sc, V3D_HUB, V3D_TFU_IOA, args->ioa);
	v3d_write(sc, V3D_HUB, V3D_TFU_IOS, args->ios);
	v3d_write(sc, V3D_HUB, V3D_TFU_COEF0, args->coef[0]);
	v3d_write(sc, V3D_HUB, V3D_TFU_COEF1, args->coef[1]);
	v3d_write(sc, V3D_HUB, V3D_TFU_COEF2, args->coef[2]);
	v3d_write(sc, V3D_HUB, V3D_TFU_COEF3, args->coef[3]);
	v3d_write(sc, V3D_HUB, V3D_V7_TFU_IOC, args->v71.ioc);
	/* Writing ICFG with IOC starts the TFU conversion. */
	v3d_write(sc, V3D_HUB, V3D_TFU_ICFG, args->icfg | V3D_TFU_ICFG_IOC);

	sc->busy = true;
	sx_xunlock(&sc->lock);
	error = v3d_job_wait_tfu(sc, faults, resets);
	sx_xlock(&sc->lock);
	sc->busy = false;
	wakeup(&sc->busy);

	if (sc->state != V3D_READY || sc->resets != resets)
		return (EIO);
	if (error == 0)
		error = v3d_cache_clean(sc);
	v3d_fault_poll(sc);
	mtx_lock(&sc->irq_mtx);
	if (sc->faults != faults)
		error = EFAULT;
	*fault = sc->fault;
	mtx_unlock(&sc->irq_mtx);
	return (error);
}

/*
 * Bounds-checked CPU access to a buffer's backing pages via the direct map.
 * Pages in buf->obj are not physically contiguous, so iterate page by page.
 * Cache maintenance keeps non-snooping GPU DMA coherent with DMAP accesses.
 */
static int
v3d_bo_read(struct v3d_buf *buf, uint64_t off, void *dst, size_t len)
{
	vm_page_t m;
	uint8_t *kva, *out;
	uint64_t size;
	size_t chunk, pgoff;
	vm_pindex_t pidx;

	if (buf == NULL || buf->obj == NULL)
		return (EINVAL);
	size = ptoa((uint64_t)buf->npages);
	if (off > size || len > size - off)
		return (EINVAL);
	if (len == 0)
		return (0);

	out = dst;
	VM_OBJECT_RLOCK(buf->obj);
	while (len > 0) {
		pidx = (vm_pindex_t)(off >> PAGE_SHIFT);
		pgoff = (size_t)(off & PAGE_MASK);
		chunk = MIN(len, PAGE_SIZE - pgoff);
		m = vm_page_lookup(buf->obj, pidx);
		if (m == NULL) {
			VM_OBJECT_RUNLOCK(buf->obj);
			return (EIO);
		}
		kva = (uint8_t *)PHYS_TO_DMAP(VM_PAGE_TO_PHYS(m)) + pgoff;
		cpu_dcache_wbinv_range(kva, chunk);
		memcpy(out, kva, chunk);
		out += chunk;
		off += chunk;
		len -= chunk;
	}
	VM_OBJECT_RUNLOCK(buf->obj);
	return (0);
}

static int
v3d_bo_write(struct v3d_buf *buf, uint64_t off, const void *src, size_t len)
{
	const uint8_t *in;
	vm_page_t m;
	uint8_t *kva;
	uint64_t size;
	size_t chunk, pgoff;
	vm_pindex_t pidx;

	if (buf == NULL || buf->obj == NULL)
		return (EINVAL);
	size = ptoa((uint64_t)buf->npages);
	if (off > size || len > size - off)
		return (EINVAL);
	if (len == 0)
		return (0);

	in = src;
	VM_OBJECT_RLOCK(buf->obj);
	while (len > 0) {
		pidx = (vm_pindex_t)(off >> PAGE_SHIFT);
		pgoff = (size_t)(off & PAGE_MASK);
		chunk = MIN(len, PAGE_SIZE - pgoff);
		m = vm_page_lookup(buf->obj, pidx);
		if (m == NULL) {
			VM_OBJECT_RUNLOCK(buf->obj);
			return (EIO);
		}
		kva = (uint8_t *)PHYS_TO_DMAP(VM_PAGE_TO_PHYS(m)) + pgoff;
		memcpy(kva, in, chunk);
		cpu_dcache_wbinv_range(kva, chunk);
		in += chunk;
		off += chunk;
		len -= chunk;
	}
	VM_OBJECT_RUNLOCK(buf->obj);
	dsb(st);
	return (0);
}

static void
v3d_cpu_job_free(struct v3d_cpu_job_info *cpu)
{
	u_int i;

	free(cpu->offsets, M_DEVBUF);
	cpu->offsets = NULL;
	if (cpu->syncs != NULL) {
		for (i = 0; i < cpu->nsyncs; i++)
			v3d_syncobj_put(cpu->syncs[i]);
		free(cpu->syncs, M_DEVBUF);
		cpu->syncs = NULL;
		cpu->nsyncs = 0;
	}
	free(cpu->csd_handles, M_DEVBUF);
	cpu->csd_handles = NULL;
	free(cpu->csd_bufs, M_DEVBUF);
	cpu->csd_bufs = NULL;
	cpu->ncsd_bufs = 0;
}

static int
v3d_job_exec_cpu(struct v3d_softc *sc, struct v3d_job *job,
    struct v3d_fault *fault)
{
	struct v3d_cpu_job_info *cpu;
	struct v3d_buf *dst, *src;
	struct v3d_fence *fence;
	struct timespec ts;
	uint64_t batches, dst_off, ns, rem, size, val, zero[16];
	uint32_t avail32, val32, wg_counts[3];
	uint64_t avail64;
	u_int i, resets;
	int error;
	bool available;

	cpu = &job->cpu;
	switch (cpu->op) {
	case 0:
		return (0);

	case V3D_DRM_EXT_ID_CPU_TIMESTAMP_QUERY:
		if (job->nbufs < 1 || job->bufs[0] == NULL)
			return (EINVAL);
		nanouptime(&ts);
		ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
		for (i = 0; i < cpu->count; i++) {
			error = v3d_bo_write(job->bufs[0], cpu->offsets[i],
			    &ns, sizeof(ns));
			if (error != 0)
				return (error);
		}
		for (i = 0; i < cpu->nsyncs; i++)
			v3d_syncobj_set(cpu->syncs[i], job->fence);
		return (0);

	case V3D_DRM_EXT_ID_CPU_RESET_TIMESTAMP_QUERY:
		if (job->nbufs < 1 || job->bufs[0] == NULL)
			return (EINVAL);
		size = ptoa((uint64_t)job->bufs[0]->npages);
		rem = (uint64_t)cpu->count * sizeof(uint64_t);
		if (cpu->offset > size || rem > size - cpu->offset)
			return (EINVAL);
		memset(zero, 0, sizeof(zero));
		dst_off = cpu->offset;
		while (rem > 0) {
			size_t chunk = (size_t)MIN(rem, sizeof(zero));

			error = v3d_bo_write(job->bufs[0], dst_off, zero,
			    chunk);
			if (error != 0)
				return (error);
			dst_off += chunk;
			rem -= chunk;
		}
		for (i = 0; i < cpu->nsyncs; i++)
			v3d_syncobj_set(cpu->syncs[i], NULL);
		return (0);

	case V3D_DRM_EXT_ID_CPU_COPY_TIMESTAMP_QUERY:
		if (job->nbufs < 1 || job->bufs[0] == NULL)
			return (EINVAL);
		dst = job->bufs[0];
		src = job->nbufs >= 2 ? job->bufs[1] : job->bufs[0];
		if (src == NULL)
			return (EINVAL);
		for (i = 0; i < cpu->count; i++) {
			fence = v3d_syncobj_get(cpu->syncs[i]);
			available = fence != NULL && v3d_fence_done(fence);
			v3d_fence_put(fence);

			dst_off = (uint64_t)cpu->offset +
			    (uint64_t)i * cpu->stride;
			val = 0;
			if (available) {
				error = v3d_bo_read(src, cpu->offsets[i], &val,
				    sizeof(val));
				if (error != 0)
					return (error);
			}
			if (available || cpu->do_partial) {
				if (cpu->do_64bit) {
					error = v3d_bo_write(dst, dst_off,
					    &val, sizeof(val));
				} else {
					val32 = (uint32_t)val;
					error = v3d_bo_write(dst, dst_off,
					    &val32, sizeof(val32));
				}
				if (error != 0)
					return (error);
			}
			if (cpu->availability_bit) {
				if (cpu->do_64bit) {
					avail64 = available ? 1 : 0;
					error = v3d_bo_write(dst,
					    dst_off + sizeof(uint64_t),
					    &avail64, sizeof(avail64));
				} else {
					avail32 = available ? 1 : 0;
					error = v3d_bo_write(dst,
					    dst_off + sizeof(uint32_t),
					    &avail32, sizeof(avail32));
				}
				if (error != 0)
					return (error);
			}
		}
		return (0);

	case V3D_DRM_EXT_ID_CPU_INDIRECT_CSD:
		if (job->nbufs == 0 || job->bufs[0] == NULL ||
		    cpu->indirect_buf == NULL)
			return (ENOENT);
		error = v3d_bo_read(job->bufs[0], cpu->indirect_offset,
		    wg_counts, sizeof(wg_counts));
		if (error != 0)
			return (error);
		if (wg_counts[0] == 0 || wg_counts[1] == 0 ||
		    wg_counts[2] == 0)
			return (0);
		if (cpu->wg_size == 0)
			return (EINVAL);
		batches = howmany((uint64_t)cpu->wg_size, 16);
		for (i = 0; i < 3; i++) {
			if (wg_counts[i] > 65535u)
				return (EINVAL);
			batches *= wg_counts[i];
			if (batches > UINT32_MAX)
				return (EINVAL);
		}

		job->args.csd = cpu->indirect_csd;
		for (i = 0; i < 3; i++) {
			job->args.csd.cfg[i] =
			    (job->args.csd.cfg[i] & 0xffffu) |
			    V3D_CSD_CFG012_WGS(wg_counts[i]);
			if (cpu->wg_uniform_offsets[i] != 0xffffffffu) {
				error = v3d_bo_write(cpu->indirect_buf,
				    (uint64_t)cpu->wg_uniform_offsets[i] *
				    sizeof(uint32_t), &wg_counts[i],
				    sizeof(wg_counts[i]));
				if (error != 0)
					return (error);
			}
		}
		/* V3D 7.1.6+ takes exact batch count (no -1). */
		job->args.csd.cfg[4] = (uint32_t)batches;

		error = v3d_client_map(sc, job->client);
		if (error != 0) {
			(void)v3d_recover(sc);
			return (EIO);
		}
		resets = sc->resets;
		error = v3d_job_run_csd(sc, job, fault);
		if (error != 0 && sc->state == V3D_READY &&
		    sc->resets == resets) {
			if (ppsratecheck(&sc->job_time, &sc->job_pps, 5))
				device_printf(sc->dev, "indirect CSD failed: "
				    "%d, fault %#x at %#jx\n", error,
				    fault->sts, (uintmax_t)fault->addr);
			job->client->resets++;
			(void)v3d_recover(sc);
		}
		return (error);

	case V3D_DRM_EXT_ID_CPU_RESET_PERFORMANCE_QUERY:
	case V3D_DRM_EXT_ID_CPU_COPY_PERFORMANCE_QUERY:
		return (EOPNOTSUPP);

	default:
		return (EINVAL);
	}
}

static int
v3d_job_exec(struct v3d_softc *sc, struct v3d_job *job)
{
	struct v3d_fault fault;
	int error;

	memset(&fault, 0, sizeof(fault));
	if (sc->state != V3D_READY)
		return (EIO);
	if (job->type == V3D_JOB_CPU)
		return (v3d_job_exec_cpu(sc, job, &fault));
	error = v3d_client_map(sc, job->client);
	if (error != 0) {
		(void)v3d_recover(sc);
		return (EIO);
	}
	if (job->type == V3D_JOB_CSD) {
		u_int resets = sc->resets;

		error = v3d_job_run_csd(sc, job, &fault);
		if (error != 0 && sc->state == V3D_READY &&
		    sc->resets == resets) {
			if (ppsratecheck(&sc->job_time, &sc->job_pps, 5))
				device_printf(sc->dev, "CSD failed: %d, "
				    "fault %#x at %#jx\n", error, fault.sts,
				    (uintmax_t)fault.addr);
			job->client->resets++;
			(void)v3d_recover(sc);
		}
		return (error);
	}
	if (job->type == V3D_JOB_TFU) {
		u_int resets = sc->resets;

		error = v3d_job_run_tfu(sc, job, &fault);
		if (error != 0 && sc->state == V3D_READY &&
		    sc->resets == resets) {
			if (ppsratecheck(&sc->job_time, &sc->job_pps, 5))
				device_printf(sc->dev, "TFU failed: %d, "
				    "fault %#x at %#jx\n", error, fault.sts,
				    (uintmax_t)fault.addr);
			job->client->resets++;
			(void)v3d_recover(sc);
		}
		return (error);
	}
	if (job->args.cl.bcl_start != job->args.cl.bcl_end)
		error = v3d_job_run_cl(sc, job, 0);
	if (error == 0)
		error = v3d_job_run_cl(sc, job, 1);
	return (error);
}

/* The job is no longer in the queue, and does not run. */
static void
v3d_job_finish(struct v3d_job *job, int error)
{
	struct v3d_client *client;
	struct v3d_softc *sc;
	struct v3d_buf *buf;
	u_int i;

	client = job->client;
	sc = client->sc;
	sx_assert(&sc->lock, SA_XLOCKED);

	if (error == 0)
		sc->jobs++;
	else
		sc->failed_jobs++;
	v3d_fence_signal(job->fence, error);
	v3d_fence_put(job->fence);
	for (i = 0; i < nitems(job->in); i++)
		v3d_fence_put(job->in[i]);
	for (i = 0; i < job->nin_ext; i++)
		v3d_fence_put(job->in_ext[i]);
	v3d_bufs_put(client, job->bufs, job->nbufs);
	if (job->cpu.indirect_buf != NULL) {
		v3d_bufs_put(client, &job->cpu.indirect_buf, 1);
		job->cpu.indirect_buf = NULL;
	}
	if (job->cpu.csd_bufs != NULL)
		v3d_bufs_put(client, job->cpu.csd_bufs, job->cpu.ncsd_bufs);
	while ((buf = job->spill) != NULL) {
		job->spill = buf->next;
		v3d_bufs_put(client, &buf, 1);
	}
	v3d_cpu_job_free(&job->cpu);
	free(job->in_ext, M_DEVBUF);
	free(job->bufs, M_DEVBUF);
	free(job, M_DEVBUF);
	client->njobs--;
	wakeup(&client->njobs);
}

static void
v3d_worker(void *arg)
{
	struct v3d_softc *sc;
	struct v3d_job *job;
	int timeout;

	sc = arg;
	sx_xlock(&sc->lock);
	for (;;) {
		job = sc->hw_waiters == 0 ? v3d_queue_next(sc) : NULL;
		if (job != NULL) {
			TAILQ_REMOVE(&sc->queue, job, link);
			v3d_clock_boost(sc, true);
			v3d_job_finish(job, v3d_job_exec(sc, job));
		} else if (sc->worker_stop)
			break;
		else {
			timeout = 0;
			if (sc->boosted)
				timeout = hz * (sc->boost_failed ?
				    V3D_BOOST_RETRY : V3D_BOOST_IDLE);
			if (sx_sleep(&sc->queue, &sc->lock, 0, "v3didl",
			    timeout) == EWOULDBLOCK)
				v3d_clock_boost(sc, false);
		}
	}
	v3d_clock_boost(sc, false);
	sx_xunlock(&sc->lock);
	kproc_exit(0);
}

/* Before the client goes away: gives its jobs some time, then cancels them. */
static void
v3d_client_drain(struct v3d_client *client)
{
	struct v3d_job *job, *next;
	struct v3d_softc *sc;
	int end;

	sc = client->sc;
	end = ticks + V3D_CLOSE_TIMEOUT;
	while (client->njobs != 0 && end - ticks > 0)
		sx_sleep(&client->njobs, &sc->lock, 0, "v3dcls", end - ticks);
	if (client->njobs == 0)
		return;
	TAILQ_FOREACH_SAFE(job, &sc->queue, link, next) {
		if (job->client != client)
			continue;
		TAILQ_REMOVE(&sc->queue, job, link);
		v3d_job_finish(job, ECANCELED);
	}
	/* Others may wait for the fences. */
	wakeup(&sc->queue);
	while (client->njobs != 0)
		sx_sleep(&client->njobs, &sc->lock, 0, "v3dcls", 0);
}

/* Finds the fence that the job has to wait for. */
static int
v3d_job_add_in(struct v3d_job *job, int i, uint32_t handle)
{
	struct v3d_syncobj *obj;

	if (handle == 0)
		return (0);
	obj = v3d_handle_find(&job->client->syncobjs, handle);
	if (obj == NULL)
		return (ENOENT);
	job->in[i] = v3d_syncobj_get(obj);
	return (job->in[i] != NULL ? 0 : EINVAL);
}

static void
v3d_multi_sync_free(struct v3d_multi_sync_info *ms)
{
	free(ms->in_handles, M_DEVBUF);
	free(ms->out_handles, M_DEVBUF);
	memset(ms, 0, sizeof(*ms));
}

static int
v3d_copy_sems(uint64_t ptr, uint32_t count, uint32_t **handlesp)
{
	struct v3d_drm_sem *sems;
	uint32_t *handles, i;
	int error;

	if (count == 0) {
		*handlesp = NULL;
		return (0);
	}
	if (count > V3D_SYNCOBJ_MAX)
		return (EINVAL);
	sems = mallocarray(count, sizeof(*sems), M_DEVBUF, M_WAITOK);
	error = copyin((void *)(uintptr_t)ptr, sems, count * sizeof(*sems));
	if (error != 0) {
		free(sems, M_DEVBUF);
		return (error);
	}
	handles = mallocarray(count, sizeof(*handles), M_DEVBUF, M_WAITOK);
	for (i = 0; i < count; i++) {
		if (sems[i].handle == 0 || sems[i].flags != 0 ||
		    sems[i].point != 0 || sems[i].mbz[0] != 0 ||
		    sems[i].mbz[1] != 0) {
			free(handles, M_DEVBUF);
			free(sems, M_DEVBUF);
			return (EINVAL);
		}
		handles[i] = sems[i].handle;
	}
	free(sems, M_DEVBUF);
	*handlesp = handles;
	return (0);
}

static int
v3d_ext_parse_multi_sync(uint64_t addr, struct v3d_multi_sync_info *ms)
{
	struct v3d_drm_multi_sync mext;
	int error;

	if (v3d_multisync_enable == 0 || ms->present)
		return (EINVAL);
	error = copyin((void *)(uintptr_t)addr, &mext, sizeof(mext));
	if (error != 0)
		return (error);
	if (mext.pad != 0 || mext.wait_stage > V3D_DRM_QUEUE_CPU)
		return (EINVAL);
	error = v3d_copy_sems(mext.in_syncs, mext.in_sync_count,
	    &ms->in_handles);
	if (error != 0)
		return (error);
	ms->nin = mext.in_sync_count;
	error = v3d_copy_sems(mext.out_syncs, mext.out_sync_count,
	    &ms->out_handles);
	if (error != 0)
		return (error);
	ms->nout = mext.out_sync_count;
	ms->present = true;
	return (0);
}

static int
v3d_ext_parse(uint64_t extensions, struct v3d_multi_sync_info *ms)
{
	struct v3d_drm_extension ext;
	uint64_t next;
	u_int n;
	int error;

	memset(ms, 0, sizeof(*ms));
	if (extensions == 0)
		return (0);
	if (v3d_multisync_enable == 0)
		return (EINVAL);

	next = extensions;
	for (n = 0; next != 0; n++) {
		if (n >= 16) {
			error = EINVAL;
			goto fail;
		}
		error = copyin((void *)(uintptr_t)next, &ext, sizeof(ext));
		if (error != 0)
			goto fail;
		if (ext.flags != 0 || ext.id != V3D_DRM_EXT_ID_MULTI_SYNC) {
			error = EINVAL;
			goto fail;
		}
		error = v3d_ext_parse_multi_sync(next, ms);
		if (error != 0)
			goto fail;
		next = ext.next;
	}
	return (0);

fail:
	v3d_multi_sync_free(ms);
	return (error);
}

/*
 * Linux V3D UAPI layouts for V3D_DRM_EXT_ID_CPU_* extensions.  Timestamp
 * queries and indirect CSD are implemented in v3d_job_exec_cpu() (behind
 * hw.v3d.cpu_queue=0); performance queries still return EOPNOTSUPP.
 */
struct v3d_drm_indirect_csd {
	struct v3d_drm_extension base;
	struct v3d_drm_submit_csd submit;
	uint32_t		indirect;
	uint32_t		offset;
	uint32_t		wg_size;
	uint32_t		wg_uniform_offsets[3];
};

struct v3d_drm_timestamp_query {
	struct v3d_drm_extension base;
	uint64_t		offsets;	/* __u32[] in timestamp BO */
	uint64_t		syncs;		/* __u32[] syncobj handles */
	uint32_t		count;
	uint32_t		pad;		/* Must be zero */
};

struct v3d_drm_reset_timestamp_query {
	struct v3d_drm_extension base;
	uint64_t		syncs;		/* __u32[] syncobj handles */
	uint32_t		offset;
	uint32_t		count;
};

struct v3d_drm_copy_timestamp_query {
	struct v3d_drm_extension base;
	uint8_t			do_64bit;
	uint8_t			do_partial;
	uint8_t			availability_bit;
	uint8_t			pad;		/* Must be zero */
	uint32_t		offset;
	uint32_t		stride;
	uint32_t		count;
	uint64_t		offsets;	/* __u32[] in timestamp BO */
	uint64_t		syncs;		/* __u32[] syncobj handles */
};

struct v3d_drm_reset_performance_query {
	struct v3d_drm_extension base;
	uint64_t		syncs;		/* __u32[] syncobj handles */
	uint32_t		count;
	uint32_t		nperfmons;
	uint64_t		kperfmon_ids;	/* __u64[] -> __u32[] */
};

struct v3d_drm_copy_performance_query {
	struct v3d_drm_extension base;
	uint8_t			do_64bit;
	uint8_t			do_partial;
	uint8_t			availability_bit;
	uint8_t			pad;		/* Must be zero */
	uint32_t		offset;
	uint32_t		stride;
	uint32_t		nperfmons;
	uint32_t		ncounters;
	uint32_t		count;
	uint64_t		syncs;		/* __u32[] syncobj handles */
	uint64_t		kperfmon_ids;	/* __u64[] -> __u32[] */
};

static int v3d_syncobj_array(struct v3d_client *client, uint64_t ptr,
    uint32_t n, struct v3d_syncobj ***objsp);

static int
v3d_cpu_ext_load(struct v3d_client *client, uint64_t addr, uint32_t id,
    struct v3d_cpu_job_info *cpu)
{
	union {
		struct v3d_drm_indirect_csd indirect_csd;
		struct v3d_drm_timestamp_query ts_query;
		struct v3d_drm_reset_timestamp_query reset_ts;
		struct v3d_drm_copy_timestamp_query copy_ts;
		struct v3d_drm_reset_performance_query reset_perf;
		struct v3d_drm_copy_performance_query copy_perf;
	} u;
	int error, i;

	switch (id) {
	case V3D_DRM_EXT_ID_CPU_INDIRECT_CSD:
		error = copyin((void *)(uintptr_t)addr, &u.indirect_csd,
		    sizeof(u.indirect_csd));
		if (error != 0)
			return (error);
		if (u.indirect_csd.indirect == 0 ||
		    u.indirect_csd.submit.pad != 0 ||
		    u.indirect_csd.submit.perfmon_id != 0 ||
		    u.indirect_csd.submit.bo_handle_count == 0 ||
		    u.indirect_csd.submit.bo_handle_count > V3D_JOB_MAX_BUFS ||
		    u.indirect_csd.submit.cfg[4] == 0)
			return (EINVAL);
		for (i = 0; i < (int)nitems(u.indirect_csd.submit.coef); i++) {
			if (u.indirect_csd.submit.coef[i] != 0)
				return (EINVAL);
		}
		cpu->op = id;
		cpu->indirect_csd = u.indirect_csd.submit;
		cpu->indirect_handle = u.indirect_csd.indirect;
		cpu->indirect_offset = u.indirect_csd.offset;
		cpu->wg_size = u.indirect_csd.wg_size;
		memcpy(cpu->wg_uniform_offsets,
		    u.indirect_csd.wg_uniform_offsets,
		    sizeof(cpu->wg_uniform_offsets));
		cpu->ncsd_bufs = u.indirect_csd.submit.bo_handle_count;
		cpu->csd_handles = mallocarray(cpu->ncsd_bufs,
		    sizeof(*cpu->csd_handles), M_DEVBUF, M_WAITOK);
		error = copyin((void *)(uintptr_t)
		    u.indirect_csd.submit.bo_handles, cpu->csd_handles,
		    cpu->ncsd_bufs * sizeof(*cpu->csd_handles));
		if (error != 0)
			return (error);
		cpu->csd_bufs = mallocarray(cpu->ncsd_bufs,
		    sizeof(*cpu->csd_bufs), M_DEVBUF, M_WAITOK | M_ZERO);
		return (0);
	case V3D_DRM_EXT_ID_CPU_TIMESTAMP_QUERY:
		error = copyin((void *)(uintptr_t)addr, &u.ts_query,
		    sizeof(u.ts_query));
		if (error != 0)
			return (error);
		if (u.ts_query.pad != 0 || u.ts_query.count == 0 ||
		    u.ts_query.count > V3D_SYNCOBJ_MAX ||
		    u.ts_query.offsets == 0 || u.ts_query.syncs == 0)
			return (EINVAL);
		cpu->op = id;
		cpu->count = u.ts_query.count;
		cpu->offsets = mallocarray(cpu->count, sizeof(*cpu->offsets),
		    M_DEVBUF, M_WAITOK);
		error = copyin((void *)(uintptr_t)u.ts_query.offsets,
		    cpu->offsets, cpu->count * sizeof(*cpu->offsets));
		if (error != 0)
			return (error);
		error = v3d_syncobj_array(client, u.ts_query.syncs, cpu->count,
		    &cpu->syncs);
		if (error != 0)
			return (error);
		cpu->nsyncs = cpu->count;
		return (0);
	case V3D_DRM_EXT_ID_CPU_RESET_TIMESTAMP_QUERY:
		error = copyin((void *)(uintptr_t)addr, &u.reset_ts,
		    sizeof(u.reset_ts));
		if (error != 0)
			return (error);
		if (u.reset_ts.count == 0 ||
		    u.reset_ts.count > V3D_SYNCOBJ_MAX ||
		    u.reset_ts.syncs == 0)
			return (EINVAL);
		cpu->op = id;
		cpu->offset = u.reset_ts.offset;
		cpu->count = u.reset_ts.count;
		error = v3d_syncobj_array(client, u.reset_ts.syncs, cpu->count,
		    &cpu->syncs);
		if (error != 0)
			return (error);
		cpu->nsyncs = cpu->count;
		return (0);
	case V3D_DRM_EXT_ID_CPU_COPY_TIMESTAMP_QUERY:
		error = copyin((void *)(uintptr_t)addr, &u.copy_ts,
		    sizeof(u.copy_ts));
		if (error != 0)
			return (error);
		if (u.copy_ts.pad != 0 || u.copy_ts.count == 0 ||
		    u.copy_ts.count > V3D_SYNCOBJ_MAX ||
		    u.copy_ts.offsets == 0 || u.copy_ts.syncs == 0)
			return (EINVAL);
		cpu->op = id;
		cpu->do_64bit = u.copy_ts.do_64bit != 0;
		cpu->do_partial = u.copy_ts.do_partial != 0;
		cpu->availability_bit = u.copy_ts.availability_bit != 0;
		cpu->offset = u.copy_ts.offset;
		cpu->stride = u.copy_ts.stride;
		cpu->count = u.copy_ts.count;
		cpu->offsets = mallocarray(cpu->count, sizeof(*cpu->offsets),
		    M_DEVBUF, M_WAITOK);
		error = copyin((void *)(uintptr_t)u.copy_ts.offsets,
		    cpu->offsets, cpu->count * sizeof(*cpu->offsets));
		if (error != 0)
			return (error);
		error = v3d_syncobj_array(client, u.copy_ts.syncs, cpu->count,
		    &cpu->syncs);
		if (error != 0)
			return (error);
		cpu->nsyncs = cpu->count;
		return (0);
	case V3D_DRM_EXT_ID_CPU_RESET_PERFORMANCE_QUERY:
		error = copyin((void *)(uintptr_t)addr, &u.reset_perf,
		    sizeof(u.reset_perf));
		if (error != 0)
			return (error);
		if (u.reset_perf.count == 0 ||
		    u.reset_perf.count > V3D_SYNCOBJ_MAX ||
		    u.reset_perf.nperfmons == 0 || u.reset_perf.syncs == 0 ||
		    u.reset_perf.kperfmon_ids == 0)
			return (EINVAL);
		cpu->op = id;
		return (0);
	case V3D_DRM_EXT_ID_CPU_COPY_PERFORMANCE_QUERY:
		error = copyin((void *)(uintptr_t)addr, &u.copy_perf,
		    sizeof(u.copy_perf));
		if (error != 0)
			return (error);
		if (u.copy_perf.pad != 0 || u.copy_perf.count == 0 ||
		    u.copy_perf.count > V3D_SYNCOBJ_MAX ||
		    u.copy_perf.nperfmons == 0 ||
		    u.copy_perf.kperfmon_ids == 0 ||
		    u.copy_perf.syncs == 0)
			return (EINVAL);
		cpu->op = id;
		cpu->do_64bit = u.copy_perf.do_64bit != 0;
		cpu->do_partial = u.copy_perf.do_partial != 0;
		cpu->availability_bit = u.copy_perf.availability_bit != 0;
		return (0);
	default:
		return (EINVAL);
	}
}

static int
v3d_cpu_ext_parse(struct v3d_client *client, uint64_t extensions,
    struct v3d_multi_sync_info *ms, struct v3d_cpu_job_info *cpu)
{
	struct v3d_drm_extension ext;
	uint64_t next;
	u_int n;
	int error;

	memset(ms, 0, sizeof(*ms));
	memset(cpu, 0, sizeof(*cpu));
	next = extensions;
	for (n = 0; next != 0; n++) {
		if (n >= 16) {
			error = EINVAL;
			goto fail;
		}
		error = copyin((void *)(uintptr_t)next, &ext, sizeof(ext));
		if (error != 0)
			goto fail;
		if (ext.flags != 0) {
			error = EINVAL;
			goto fail;
		}
		switch (ext.id) {
		case V3D_DRM_EXT_ID_MULTI_SYNC:
			error = v3d_ext_parse_multi_sync(next, ms);
			if (error != 0)
				goto fail;
			break;
		case V3D_DRM_EXT_ID_CPU_INDIRECT_CSD:
		case V3D_DRM_EXT_ID_CPU_TIMESTAMP_QUERY:
		case V3D_DRM_EXT_ID_CPU_RESET_TIMESTAMP_QUERY:
		case V3D_DRM_EXT_ID_CPU_COPY_TIMESTAMP_QUERY:
		case V3D_DRM_EXT_ID_CPU_RESET_PERFORMANCE_QUERY:
		case V3D_DRM_EXT_ID_CPU_COPY_PERFORMANCE_QUERY:
			if (cpu->op != 0) {
				error = EINVAL;
				goto fail;
			}
			error = v3d_cpu_ext_load(client, next, ext.id, cpu);
			if (error != 0)
				goto fail;
			break;
		default:
			error = EINVAL;
			goto fail;
		}
		next = ext.next;
	}
	return (0);

fail:
	v3d_cpu_job_free(cpu);
	v3d_multi_sync_free(ms);
	return (error);
}

static void
v3d_job_discard(struct v3d_job *job)
{
	u_int i;

	for (i = 0; i < nitems(job->in); i++)
		v3d_fence_put(job->in[i]);
	for (i = 0; i < job->nin_ext; i++)
		v3d_fence_put(job->in_ext[i]);
	v3d_fence_put(job->fence);
	v3d_cpu_job_free(&job->cpu);
	free(job->in_ext, M_DEVBUF);
	free(job->bufs, M_DEVBUF);
	free(job, M_DEVBUF);
}

/* Fills in the job and queues it.  All or nothing. */
static int
v3d_job_queue(struct v3d_job *job, const uint32_t *handles,
    const struct v3d_multi_sync_info *ms, struct v3d_syncobj **out_objs)
{
	struct v3d_syncobj *obj, *out;
	struct v3d_client *client;
	struct v3d_softc *sc;
	struct v3d_buf *buf;
	uint32_t out_handle;
	u_int i;
	int error;

	client = job->client;
	sc = client->sc;
	sx_assert(&sc->lock, SA_XLOCKED);

	error = 0;
	while (sc->state == V3D_READY && error == 0 &&
	    client->njobs >= V3D_JOB_MAX_QUEUED)
		error = sx_sleep(&client->njobs, &sc->lock, PCATCH, "v3dque",
		    0);
	if (error != 0)
		return (error);
	if (sc->state != V3D_READY)
		return (ENXIO);

	out = NULL;
	if (ms->present) {
		for (i = 0; i < ms->nout; i++) {
			out_objs[i] = v3d_handle_find(&client->syncobjs,
			    ms->out_handles[i]);
			if (out_objs[i] == NULL)
				return (ENOENT);
		}
	} else {
		switch (job->type) {
		case V3D_JOB_CL:
			out_handle = job->args.cl.out_sync;
			break;
		case V3D_JOB_CSD:
			out_handle = job->args.csd.out_sync;
			break;
		case V3D_JOB_TFU:
			out_handle = job->args.tfu.out_sync;
			break;
		case V3D_JOB_CPU:
			out_handle = 0;
			break;
		}
		if (out_handle != 0) {
			out = v3d_handle_find(&client->syncobjs, out_handle);
			if (out == NULL)
				return (ENOENT);
		}
	}
	for (i = 0; i < job->nbufs; i++) {
		job->bufs[i] = v3d_handle_find(&client->handles, handles[i]);
		if (job->bufs[i] == NULL)
			return (ENOENT);
	}
	if (job->type == V3D_JOB_CPU &&
	    job->cpu.op == V3D_DRM_EXT_ID_CPU_INDIRECT_CSD) {
		job->cpu.indirect_buf = v3d_handle_find(&client->handles,
		    job->cpu.indirect_handle);
		if (job->cpu.indirect_buf == NULL)
			return (ENOENT);
		for (i = 0; i < job->cpu.ncsd_bufs; i++) {
			job->cpu.csd_bufs[i] = v3d_handle_find(&client->handles,
			    job->cpu.csd_handles[i]);
			if (job->cpu.csd_bufs[i] == NULL)
				return (ENOENT);
		}
	}
	if (ms->present) {
		job->nin_ext = ms->nin;
		for (i = 0; i < ms->nin; i++) {
			obj = v3d_handle_find(&client->syncobjs,
			    ms->in_handles[i]);
			if (obj == NULL)
				return (ENOENT);
			job->in_ext[i] = v3d_syncobj_get(obj);
			if (job->in_ext[i] == NULL)
				return (EINVAL);
		}
	} else if (job->type == V3D_JOB_CSD) {
		error = v3d_job_add_in(job, 0, job->args.csd.in_sync);
	} else if (job->type == V3D_JOB_TFU) {
		error = v3d_job_add_in(job, 0, job->args.tfu.in_sync);
	} else if (job->type == V3D_JOB_CL) {
		error = v3d_job_add_in(job, 0, job->args.cl.in_sync_bcl);
		if (error == 0)
			error = v3d_job_add_in(job, 1,
			    job->args.cl.in_sync_rcl);
	}
	if (error != 0)
		return (error);

	for (i = 0; i < job->nbufs; i++) {
		buf = job->bufs[i];
		buf->refs++;
		v3d_buf_set_fence(buf, job->fence);
	}
	if (job->cpu.indirect_buf != NULL) {
		job->cpu.indirect_buf->refs++;
		v3d_buf_set_fence(job->cpu.indirect_buf, job->fence);
	}
	for (i = 0; i < job->cpu.ncsd_bufs; i++) {
		buf = job->cpu.csd_bufs[i];
		buf->refs++;
		v3d_buf_set_fence(buf, job->fence);
	}
	if (ms->present) {
		for (i = 0; i < ms->nout; i++)
			v3d_syncobj_set(out_objs[i], job->fence);
	} else if (out != NULL) {
		v3d_syncobj_set(out, job->fence);
	}
	client->njobs++;
	TAILQ_INSERT_TAIL(&sc->queue, job, link);
	wakeup(&sc->queue);
	return (0);
}

static int
v3d_drm_submit_cl(struct v3d_client *client, struct v3d_drm_submit_cl *arg)
{
	struct v3d_multi_sync_info ms;
	struct v3d_syncobj **out_objs;
	struct v3d_softc *sc;
	struct v3d_job *job;
	uint32_t *handles;
	int error;

	/* The list of the renderer cannot be empty. */
	if ((arg->flags & ~(V3D_DRM_SUBMIT_FLUSH_CACHE |
	    (v3d_multisync_enable ? V3D_DRM_SUBMIT_EXTENSION : 0))) != 0 ||
	    ((arg->flags & V3D_DRM_SUBMIT_EXTENSION) == 0 &&
	    arg->extensions != 0) ||
	    arg->perfmon_id != 0 || arg->pad != 0 ||
	    arg->bcl_end < arg->bcl_start || arg->rcl_end <= arg->rcl_start ||
	    arg->bo_handle_count == 0 ||
	    arg->bo_handle_count > V3D_JOB_MAX_BUFS)
		return (EINVAL);

	if ((arg->flags & V3D_DRM_SUBMIT_EXTENSION) != 0)
		error = v3d_ext_parse(arg->extensions, &ms);
	else {
		memset(&ms, 0, sizeof(ms));
		error = 0;
	}
	if (error != 0)
		return (error);

	sc = client->sc;
	handles = mallocarray(arg->bo_handle_count, sizeof(*handles), M_DEVBUF,
	    M_WAITOK);
	out_objs = ms.nout != 0 ? mallocarray(ms.nout, sizeof(*out_objs),
	    M_DEVBUF, M_WAITOK) : NULL;
	job = malloc(sizeof(*job), M_DEVBUF, M_WAITOK | M_ZERO);
	job->type = V3D_JOB_CL;
	job->client = client;
	job->args.cl = *arg;
	job->nbufs = arg->bo_handle_count;
	job->bufs = mallocarray(job->nbufs, sizeof(*job->bufs), M_DEVBUF,
	    M_WAITOK);
	job->in_ext = ms.nin != 0 ? mallocarray(ms.nin, sizeof(*job->in_ext),
	    M_DEVBUF, M_WAITOK | M_ZERO) : NULL;
	job->fence = v3d_fence_create();
	error = copyin((void *)(uintptr_t)arg->bo_handles, handles,
	    job->nbufs * sizeof(*handles));
	if (error == 0) {
		sx_xlock(&sc->lock);
		error = v3d_job_queue(job, handles, &ms, out_objs);
		sx_xunlock(&sc->lock);
	}
	if (error != 0)
		v3d_job_discard(job);
	free(out_objs, M_DEVBUF);
	free(handles, M_DEVBUF);
	v3d_multi_sync_free(&ms);
	return (error);
}

static int
v3d_drm_submit_csd(struct v3d_client *client, struct v3d_drm_submit_csd *arg)
{
	struct v3d_multi_sync_info ms;
	struct v3d_syncobj **out_objs;
	struct v3d_softc *sc;
	struct v3d_job *job;
	uint32_t *handles;
	int error, i;

	if ((arg->flags & ~(v3d_multisync_enable ?
	    V3D_DRM_SUBMIT_EXTENSION : 0)) != 0 ||
	    ((arg->flags & V3D_DRM_SUBMIT_EXTENSION) == 0 &&
	    arg->extensions != 0) ||
	    arg->perfmon_id != 0 || arg->pad != 0 ||
	    arg->bo_handle_count == 0 ||
	    arg->bo_handle_count > V3D_JOB_MAX_BUFS || arg->cfg[4] == 0)
		return (EINVAL);
	for (i = 0; i < 3; i++) {
		if (arg->cfg[i] >> 16 == 0)
			return (EINVAL);
	}
	/*
	 * Reject non-zero coef[0..3] until the V3D 7.1 coefficient register
	 * mapping is verified on real BCM2712 hardware.
	 */
	for (i = 0; i < (int)nitems(arg->coef); i++) {
		if (arg->coef[i] != 0)
			return (EINVAL);
	}

	if ((arg->flags & V3D_DRM_SUBMIT_EXTENSION) != 0)
		error = v3d_ext_parse(arg->extensions, &ms);
	else {
		memset(&ms, 0, sizeof(ms));
		error = 0;
	}
	if (error != 0)
		return (error);

	sc = client->sc;
	handles = mallocarray(arg->bo_handle_count, sizeof(*handles), M_DEVBUF,
	    M_WAITOK);
	out_objs = ms.nout != 0 ? mallocarray(ms.nout, sizeof(*out_objs),
	    M_DEVBUF, M_WAITOK) : NULL;
	job = malloc(sizeof(*job), M_DEVBUF, M_WAITOK | M_ZERO);
	job->type = V3D_JOB_CSD;
	job->client = client;
	job->args.csd = *arg;
	job->nbufs = arg->bo_handle_count;
	job->bufs = mallocarray(job->nbufs, sizeof(*job->bufs), M_DEVBUF,
	    M_WAITOK);
	job->in_ext = ms.nin != 0 ? mallocarray(ms.nin, sizeof(*job->in_ext),
	    M_DEVBUF, M_WAITOK | M_ZERO) : NULL;
	job->fence = v3d_fence_create();
	error = copyin((void *)(uintptr_t)arg->bo_handles, handles,
	    job->nbufs * sizeof(*handles));
	if (error == 0) {
		sx_xlock(&sc->lock);
		error = v3d_job_queue(job, handles, &ms, out_objs);
		sx_xunlock(&sc->lock);
	}
	if (error != 0)
		v3d_job_discard(job);
	free(out_objs, M_DEVBUF);
	free(handles, M_DEVBUF);
	v3d_multi_sync_free(&ms);
	return (error);
}

static int
v3d_drm_submit_tfu(struct v3d_client *client, struct v3d_drm_submit_tfu *arg)
{
	struct v3d_multi_sync_info ms;
	struct v3d_syncobj **out_objs;
	struct v3d_softc *sc;
	struct v3d_job *job;
	uint32_t handles[4];
	u_int i, nbufs;
	int error;

	if ((arg->flags & ~(v3d_multisync_enable ?
	    V3D_DRM_SUBMIT_EXTENSION : 0)) != 0 ||
	    ((arg->flags & V3D_DRM_SUBMIT_EXTENSION) == 0 &&
	    arg->extensions != 0) ||
	    arg->v71.pad != 0 || arg->bo_handles[0] == 0)
		return (EINVAL);

	nbufs = 0;
	for (i = 0; i < nitems(arg->bo_handles); i++) {
		if (arg->bo_handles[i] != 0)
			handles[nbufs++] = arg->bo_handles[i];
	}

	if ((arg->flags & V3D_DRM_SUBMIT_EXTENSION) != 0)
		error = v3d_ext_parse(arg->extensions, &ms);
	else {
		memset(&ms, 0, sizeof(ms));
		error = 0;
	}
	if (error != 0)
		return (error);

	sc = client->sc;
	out_objs = ms.nout != 0 ? mallocarray(ms.nout, sizeof(*out_objs),
	    M_DEVBUF, M_WAITOK) : NULL;
	job = malloc(sizeof(*job), M_DEVBUF, M_WAITOK | M_ZERO);
	job->type = V3D_JOB_TFU;
	job->client = client;
	job->args.tfu = *arg;
	job->nbufs = nbufs;
	job->bufs = mallocarray(job->nbufs, sizeof(*job->bufs), M_DEVBUF,
	    M_WAITOK);
	job->in_ext = ms.nin != 0 ? mallocarray(ms.nin, sizeof(*job->in_ext),
	    M_DEVBUF, M_WAITOK | M_ZERO) : NULL;
	job->fence = v3d_fence_create();
	sx_xlock(&sc->lock);
	error = v3d_job_queue(job, handles, &ms, out_objs);
	sx_xunlock(&sc->lock);
	if (error != 0)
		v3d_job_discard(job);
	free(out_objs, M_DEVBUF);
	v3d_multi_sync_free(&ms);
	return (error);
}

static int
v3d_drm_submit_cpu(struct v3d_client *client, struct v3d_drm_submit_cpu *arg)
{
	struct v3d_multi_sync_info ms;
	struct v3d_cpu_job_info cpu;
	struct v3d_syncobj **out_objs;
	struct v3d_softc *sc;
	struct v3d_job *job;
	uint32_t *handles;
	int error;

	if ((arg->flags & ~V3D_DRM_SUBMIT_EXTENSION) != 0 ||
	    ((arg->flags & V3D_DRM_SUBMIT_EXTENSION) == 0 &&
	    arg->extensions != 0) ||
	    arg->bo_handle_count > V3D_JOB_MAX_BUFS)
		return (EINVAL);

	if ((arg->flags & V3D_DRM_SUBMIT_EXTENSION) != 0) {
		error = v3d_cpu_ext_parse(client, arg->extensions, &ms, &cpu);
		if (error != 0)
			return (error);
		if (cpu.op == V3D_DRM_EXT_ID_CPU_RESET_PERFORMANCE_QUERY ||
		    cpu.op == V3D_DRM_EXT_ID_CPU_COPY_PERFORMANCE_QUERY) {
			v3d_cpu_job_free(&cpu);
			v3d_multi_sync_free(&ms);
			return (EOPNOTSUPP);
		}
		if ((cpu.op == V3D_DRM_EXT_ID_CPU_TIMESTAMP_QUERY ||
		    cpu.op == V3D_DRM_EXT_ID_CPU_RESET_TIMESTAMP_QUERY ||
		    cpu.op == V3D_DRM_EXT_ID_CPU_COPY_TIMESTAMP_QUERY ||
		    cpu.op == V3D_DRM_EXT_ID_CPU_INDIRECT_CSD) &&
		    arg->bo_handle_count == 0) {
			v3d_cpu_job_free(&cpu);
			v3d_multi_sync_free(&ms);
			return (EINVAL);
		}
	} else {
		memset(&ms, 0, sizeof(ms));
		memset(&cpu, 0, sizeof(cpu));
	}

	sc = client->sc;
	handles = arg->bo_handle_count != 0 ?
	    mallocarray(arg->bo_handle_count, sizeof(*handles), M_DEVBUF,
	    M_WAITOK) : NULL;
	out_objs = ms.nout != 0 ? mallocarray(ms.nout, sizeof(*out_objs),
	    M_DEVBUF, M_WAITOK) : NULL;
	job = malloc(sizeof(*job), M_DEVBUF, M_WAITOK | M_ZERO);
	job->type = V3D_JOB_CPU;
	job->client = client;
	job->args.cpu = *arg;
	job->cpu = cpu;
	job->nbufs = arg->bo_handle_count;
	job->bufs = job->nbufs != 0 ? mallocarray(job->nbufs,
	    sizeof(*job->bufs), M_DEVBUF, M_WAITOK) : NULL;
	job->in_ext = ms.nin != 0 ? mallocarray(ms.nin, sizeof(*job->in_ext),
	    M_DEVBUF, M_WAITOK | M_ZERO) : NULL;
	job->fence = v3d_fence_create();
	error = 0;
	if (job->nbufs != 0)
		error = copyin((void *)(uintptr_t)arg->bo_handles, handles,
		    job->nbufs * sizeof(*handles));
	if (error == 0) {
		sx_xlock(&sc->lock);
		error = v3d_job_queue(job, handles, &ms, out_objs);
		sx_xunlock(&sc->lock);
	}
	if (error != 0)
		v3d_job_discard(job);
	free(out_objs, M_DEVBUF);
	free(handles, M_DEVBUF);
	v3d_multi_sync_free(&ms);
	return (error);
}

/* A time of CLOCK_MONOTONIC in terms of sbinuptime() */
static sbintime_t
v3d_abs_time(uint64_t ns)
{
	/* The limit of the conversion is 68 years. */
	return (ns / 1000000000 >= INT32_MAX ? SBT_MAX : nstosbt(ns));
}

/*
 * The last job that uses the buffer is also the last one to end.  If a signal
 * interrupts this, the time starts again, as it is relative.
 */
static int
v3d_drm_wait_bo(struct v3d_client *client, struct v3d_drm_wait_bo *arg)
{
	struct v3d_fence *fence;
	struct v3d_softc *sc;
	struct v3d_buf *buf;
	sbintime_t end;
	int error;

	if (arg->pad != 0)
		return (EINVAL);
	sc = client->sc;
	sx_xlock(&sc->lock);
	buf = v3d_handle_find(&client->handles, arg->handle);
	fence = buf != NULL ? v3d_buf_get_fence(buf) : NULL;
	sx_xunlock(&sc->lock);
	if (buf == NULL)
		return (EINVAL);
	if (fence == NULL)
		return (0);
	end = v3d_abs_time(arg->timeout_ns);
	if (end != SBT_MAX)
		end = sbinuptime() < SBT_MAX - end ? sbinuptime() + end :
		    SBT_MAX;
	error = v3d_fence_wait(fence, end);
	v3d_fence_put(fence);
	return (error);
}

/*
 * Syncobjs
 */
static int
v3d_drm_syncobj_create(struct v3d_client *client,
    struct v3d_drm_syncobj_create *arg)
{
	struct v3d_syncobj *obj;
	struct v3d_softc *sc;
	int error;

	if ((arg->flags & ~V3D_DRM_SYNCOBJ_SIGNALED) != 0)
		return (EINVAL);
	obj = v3d_syncobj_create((arg->flags & V3D_DRM_SYNCOBJ_SIGNALED) != 0);
	sc = client->sc;
	error = 0;
	sx_xlock(&sc->lock);
	if (client->nsyncobjs < V3D_SYNCOBJ_MAX) {
		client->nsyncobjs++;
		arg->handle = v3d_handle_alloc(&client->syncobjs, obj);
	} else
		error = ENOMEM;
	sx_xunlock(&sc->lock);
	if (error != 0)
		v3d_syncobj_put(obj);
	return (error);
}

static int
v3d_drm_syncobj_destroy(struct v3d_client *client,
    struct v3d_drm_syncobj_destroy *arg)
{
	struct v3d_syncobj *obj;
	struct v3d_softc *sc;

	if (arg->pad != 0)
		return (EINVAL);
	sc = client->sc;
	sx_xlock(&sc->lock);
	obj = v3d_handle_remove(&client->syncobjs, arg->handle);
	if (obj != NULL)
		client->nsyncobjs--;
	sx_xunlock(&sc->lock);
	if (obj == NULL)
		return (EINVAL);
	v3d_syncobj_put(obj);
	return (0);
}

/* The syncobj with a new reference, or NULL */
static struct v3d_syncobj *
v3d_syncobj_find(struct v3d_client *client, uint32_t handle)
{
	struct v3d_syncobj *obj;
	struct v3d_softc *sc;

	sc = client->sc;
	sx_xlock(&sc->lock);
	obj = v3d_handle_find(&client->syncobjs, handle);
	if (obj != NULL)
		v3d_syncobj_ref(obj);
	sx_xunlock(&sc->lock);
	return (obj);
}

/*
 * Exports/imports either a syncobj itself (flags == 0) or its fence as a
 * sync file (flags == V3D_DRM_SYNCOBJ_SYNC_FILE).
 */
static int
v3d_drm_syncobj_convert(struct v3d_client *client,
    struct v3d_drm_syncobj_handle *arg, bool to_fd, struct thread *td)
{
	struct v3d_syncobj *obj;
	struct v3d_softc *sc;
	struct v3d_fence *fence;
	int error;

	if (arg->pad != 0)
		return (EINVAL);
	if (arg->flags == 0) {
		if (to_fd) {
			obj = v3d_syncobj_find(client, arg->handle);
			if (obj == NULL)
				return (ENOENT);
			error = v3d_syncobj_file_create(td, obj, &arg->fd);
			v3d_syncobj_put(obj);
			return (error);
		}
		error = v3d_syncobj_file_get(td, arg->fd, &obj);
		if (error != 0)
			return (error);
		sc = client->sc;
		sx_xlock(&sc->lock);
		if (sc->state != V3D_READY) {
			sx_xunlock(&sc->lock);
			v3d_syncobj_put(obj);
			return (ENXIO);
		}
		if (client->nsyncobjs >= V3D_SYNCOBJ_MAX) {
			sx_xunlock(&sc->lock);
			v3d_syncobj_put(obj);
			return (ENOMEM);
		}
		client->nsyncobjs++;
		arg->handle = v3d_handle_alloc(&client->syncobjs, obj);
		sx_xunlock(&sc->lock);
		return (0);
	}
	if (arg->flags != V3D_DRM_SYNCOBJ_SYNC_FILE)
		return (EINVAL);
	obj = v3d_syncobj_find(client, arg->handle);
	if (obj == NULL)
		return (ENOENT);
	if (to_fd) {
		fence = v3d_syncobj_get(obj);
		error = fence == NULL ? EINVAL :
		    v3d_sync_file_create(td, fence, "v3d", &arg->fd);
		v3d_fence_put(fence);
	} else {
		error = v3d_sync_file_get(td, arg->fd, &fence);
		if (error == 0) {
			v3d_syncobj_set(obj, fence);
			v3d_fence_put(fence);
		}
	}
	v3d_syncobj_put(obj);
	return (error);
}

/* Finds all syncobjs of an array in the memory of the program. */
static int
v3d_syncobj_array(struct v3d_client *client, uint64_t ptr, uint32_t n,
    struct v3d_syncobj ***objsp)
{
	struct v3d_syncobj **objs;
	uint32_t *handles, i;
	int error;

	if (n > V3D_SYNCOBJ_MAX)
		return (EINVAL);
	handles = mallocarray(n, sizeof(*handles), M_DEVBUF, M_WAITOK);
	objs = mallocarray(n, sizeof(*objs), M_DEVBUF, M_WAITOK);
	error = copyin((void *)(uintptr_t)ptr, handles, n * sizeof(*handles));
	for (i = 0; i < n && error == 0; i++) {
		objs[i] = v3d_syncobj_find(client, handles[i]);
		if (objs[i] == NULL) {
			error = ENOENT;
			break;
		}
	}
	free(handles, M_DEVBUF);
	if (error != 0) {
		while (i-- > 0)
			v3d_syncobj_put(objs[i]);
		free(objs, M_DEVBUF);
		return (error);
	}
	*objsp = objs;
	return (0);
}

static void
v3d_syncobj_array_free(struct v3d_syncobj **objs, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		v3d_syncobj_put(objs[i]);
	free(objs, M_DEVBUF);
}

static int
v3d_drm_syncobj_wait(struct v3d_client *client,
    struct v3d_drm_syncobj_wait *arg)
{
	struct v3d_syncobj **objs;
	int error;

	if ((arg->flags & ~(V3D_DRM_SYNCOBJ_WAIT_ALL |
	    V3D_DRM_SYNCOBJ_WAIT_SUBMIT | V3D_DRM_SYNCOBJ_WAIT_DEADLINE)) != 0)
		return (EINVAL);
	if (arg->count_handles == 0)
		return (0);
	error = v3d_syncobj_array(client, arg->handles, arg->count_handles,
	    &objs);
	if (error != 0)
		return (error);
	/* The errors of jobs are not reported here. */
	error = v3d_syncobj_wait(objs, arg->count_handles,
	    (arg->flags & V3D_DRM_SYNCOBJ_WAIT_ALL) != 0,
	    (arg->flags & V3D_DRM_SYNCOBJ_WAIT_SUBMIT) != 0,
	    v3d_abs_time(MAX(arg->timeout_nsec, 0)), &arg->first_signaled);
	v3d_syncobj_array_free(objs, arg->count_handles);
	return (error);
}

static int
v3d_drm_syncobj_update(struct v3d_client *client,
    struct v3d_drm_syncobj_array *arg, bool signal)
{
	struct v3d_syncobj **objs;
	uint32_t i;
	int error;

	if (arg->pad != 0 || arg->count_handles == 0)
		return (EINVAL);
	error = v3d_syncobj_array(client, arg->handles, arg->count_handles,
	    &objs);
	if (error != 0)
		return (error);
	for (i = 0; i < arg->count_handles; i++) {
		if (signal)
			v3d_syncobj_signal(objs[i]);
		else
			v3d_syncobj_set(objs[i], NULL);
	}
	v3d_syncobj_array_free(objs, arg->count_handles);
	return (0);
}

/* Returns ENOIOCTL if this is another request. */
static int
v3d_syncobj_ioctl(struct v3d_client *client, u_long cmd, caddr_t data,
    struct thread *td)
{
	switch (cmd) {
	case V3D_DRM_SYNCOBJ_CREATE:
		return (v3d_drm_syncobj_create(client,
		    (struct v3d_drm_syncobj_create *)data));
	case V3D_DRM_SYNCOBJ_DESTROY:
		return (v3d_drm_syncobj_destroy(client,
		    (struct v3d_drm_syncobj_destroy *)data));
	case V3D_DRM_SYNCOBJ_TO_FD2:
	case V3D_DRM_SYNCOBJ_FROM_FD2:
		if (((struct v3d_drm_syncobj_handle2 *)data)->point != 0)
			return (EINVAL);
		/* FALLTHROUGH */
	case V3D_DRM_SYNCOBJ_TO_FD:
	case V3D_DRM_SYNCOBJ_FROM_FD:
		return (v3d_drm_syncobj_convert(client,
		    (struct v3d_drm_syncobj_handle *)data,
		    cmd == V3D_DRM_SYNCOBJ_TO_FD ||
		    cmd == V3D_DRM_SYNCOBJ_TO_FD2, td));
	case V3D_DRM_SYNCOBJ_WAIT:
		return (v3d_drm_syncobj_wait(client,
		    (struct v3d_drm_syncobj_wait *)data));
	case V3D_DRM_SYNCOBJ_RESET:
	case V3D_DRM_SYNCOBJ_SIGNAL:
		return (v3d_drm_syncobj_update(client,
		    (struct v3d_drm_syncobj_array *)data,
		    cmd == V3D_DRM_SYNCOBJ_SIGNAL));
	default:
		return (ENOIOCTL);
	}
}

static int
v3d_perfmon_ioctl(struct v3d_client *client __unused, u_long cmd, caddr_t data)
{
	struct v3d_drm_perfmon_create *create;
	struct v3d_drm_perfmon_destroy *destroy;
	struct v3d_drm_perfmon_get_values *get_values;

	switch (cmd) {
	case V3D_DRM_PERFMON_CREATE:
		if (v3d_perfmon_enable == 0 || !V3D_PERFMON_HW_VERIFIED)
			return (EOPNOTSUPP);
		create = (struct v3d_drm_perfmon_create *)data;
		if (create->ncounters == 0 ||
		    create->ncounters > V3D_DRM_MAX_PERF_COUNTERS)
			return (EINVAL);
		return (EOPNOTSUPP);
	case V3D_DRM_PERFMON_DESTROY:
		if (v3d_perfmon_enable == 0 || !V3D_PERFMON_HW_VERIFIED)
			return (EOPNOTSUPP);
		destroy = (struct v3d_drm_perfmon_destroy *)data;
		if (destroy->id == 0)
			return (EINVAL);
		return (EOPNOTSUPP);
	case V3D_DRM_PERFMON_GET_VALUES:
		if (v3d_perfmon_enable == 0 || !V3D_PERFMON_HW_VERIFIED)
			return (EOPNOTSUPP);
		get_values = (struct v3d_drm_perfmon_get_values *)data;
		if (get_values->id == 0 || get_values->pad != 0 ||
		    get_values->values_ptr == 0)
			return (EINVAL);
		return (EOPNOTSUPP);
	default:
		return (ENOIOCTL);
	}
}

static int
v3d_render_ioctl(struct cdev *cdev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct v3d_drm_get_bo_offset *offset;
	struct v3d_drm_mmap_bo *map;
	struct v3d_client *client;
	struct v3d_softc *sc;
	struct v3d_buf *buf;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	sc = client->sc;

	if (cmd == FIONBIO || cmd == FIOASYNC)
		return (0);
	if (cmd == V3D_DRM_VERSION)
		return (v3d_drm_version((struct v3d_drm_version *)data));
	if (cmd == V3D_DRM_GET_CAP)
		return (v3d_drm_get_cap((struct v3d_drm_get_cap *)data));
	if (cmd == V3D_DRM_WAIT_BO)
		return (v3d_drm_wait_bo(client,
		    (struct v3d_drm_wait_bo *)data));
	if (cmd == V3D_DRM_SUBMIT_CL)
		return (v3d_drm_submit_cl(client,
		    (struct v3d_drm_submit_cl *)data));
	if (cmd == V3D_DRM_SUBMIT_CSD) {
		if (v3d_csd_enable == 0)
			return (EOPNOTSUPP);
		return (v3d_drm_submit_csd(client,
		    (struct v3d_drm_submit_csd *)data));
	}
	if (cmd == V3D_DRM_SUBMIT_TFU) {
		if (v3d_tfu_enable == 0)
			return (EOPNOTSUPP);
		return (v3d_drm_submit_tfu(client,
		    (struct v3d_drm_submit_tfu *)data));
	}
	if (cmd == V3D_DRM_SUBMIT_CPU) {
		if (v3d_cpu_queue_enable == 0)
			return (EOPNOTSUPP);
		return (v3d_drm_submit_cpu(client,
		    (struct v3d_drm_submit_cpu *)data));
	}
	if (cmd == V3D_DRM_PRIME_TO_FD)
		return (v3d_drm_prime_to_fd(client,
		    (struct v3d_drm_prime_handle *)data, td));
	if (cmd == V3D_DRM_PRIME_FROM_FD)
		return (v3d_drm_prime_from_fd(client,
		    (struct v3d_drm_prime_handle *)data, td));
	error = v3d_syncobj_ioctl(client, cmd, data, td);
	if (error != ENOIOCTL)
		return (error);
	error = v3d_perfmon_ioctl(client, cmd, data);
	if (error != ENOIOCTL)
		return (error);

	error = 0;
	sx_xlock(&sc->lock);
	if (sc->state != V3D_READY) {
		sx_xunlock(&sc->lock);
		return (ENXIO);
	}
	switch (cmd) {
	case V3D_DRM_GEM_CLOSE:
		error = v3d_gem_close(client,
		    (struct v3d_drm_gem_close *)data);
		break;
	case V3D_DRM_GET_PARAM:
		error = v3d_drm_get_param(client,
		    (struct v3d_drm_get_param *)data);
		break;
	case V3D_DRM_CREATE_BO:
		error = v3d_drm_create_bo(client,
		    (struct v3d_drm_create_bo *)data);
		break;
	case V3D_DRM_MMAP_BO:
		map = (struct v3d_drm_mmap_bo *)data;
		buf = v3d_handle_find(&client->handles, map->handle);
		if (map->flags != 0)
			error = EINVAL;
		else if (buf == NULL)
			error = ENOENT;
		else
			map->offset = buf->va;
		break;
	case V3D_DRM_GET_BO_OFFSET:
		offset = (struct v3d_drm_get_bo_offset *)data;
		buf = v3d_handle_find(&client->handles, offset->handle);
		if (buf == NULL)
			error = ENOENT;
		else
			offset->offset = buf->va;
		break;
	default:
		error = EINVAL;
		break;
	}
	sx_xunlock(&sc->lock);
	return (error);
}

/* The path in the device tree, or just the name of the device */
static void
v3d_node_path(struct v3d_softc *sc, char *buf, size_t size)
{
	char name[64];
	phandle_t node, parent;
	size_t len, pos;

	parent = 0;
	pos = size - 1;
	buf[pos] = '\0';
	for (node = ofw_bus_get_node(sc->dev); node > 0; node = parent) {
		parent = OF_parent(node);
		if (parent <= 0)
			break;
		memset(name, 0, sizeof(name));
		if (OF_getprop(node, "name", name, sizeof(name) - 1) <= 0)
			break;
		len = strlen(name);
		if (len + 1 > pos)
			break;
		pos -= len;
		memcpy(&buf[pos], name, len);
		buf[--pos] = '/';
	}
	if (parent != 0 || pos == size - 1)
		snprintf(buf, size, "/%s", device_get_nameunit(sc->dev));
	else
		memmove(buf, &buf[pos], size - pos);
}

/*
 * Tells libdrm what the device is.  Drivers of PCI devices have the node
 * hw.dri.N, too, and busid starts with "pci:" there.
 */
static void
v3d_render_add_sysctls(struct v3d_softc *sc, int unit)
{
	struct sysctl_oid *oid;
	char name[8];
	ssize_t i, len;

	strlcpy(sc->busid, "platform:", sizeof(sc->busid));
	len = strlen(sc->busid);
	v3d_node_path(sc, sc->busid + len, sizeof(sc->busid) - len);

	/* A list of strings, which becomes one with spaces */
	len = OF_getprop(ofw_bus_get_node(sc->dev), "compatible",
	    sc->compatible, sizeof(sc->compatible) - 1);
	len = MIN(len, (ssize_t)sizeof(sc->compatible) - 1);
	for (i = 0; i < len - 1; i++) {
		if (sc->compatible[i] == '\0')
			sc->compatible[i] = ' ';
	}

	oid = SYSCTL_ADD_NODE(&sc->sysctl_ctx, SYSCTL_STATIC_CHILDREN(_hw),
	    OID_AUTO, "dri", CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, "DRI Graphics");
	snprintf(name, sizeof(name), "%d", unit);
	oid = SYSCTL_ADD_NODE(&sc->sysctl_ctx, SYSCTL_CHILDREN(oid), OID_AUTO,
	    name, CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, "Render node");
	SYSCTL_ADD_STRING(&sc->sysctl_ctx, SYSCTL_CHILDREN(oid), OID_AUTO,
	    "busid", CTLFLAG_RD, sc->busid, 0, "Bus and name of the device");
	SYSCTL_ADD_STRING(&sc->sysctl_ctx, SYSCTL_CHILDREN(oid), OID_AUTO,
	    "compatible", CTLFLAG_RD, sc->compatible, 0,
	    "Compatible strings of the device tree");
}

static void
v3d_render_create(struct v3d_softc *sc)
{
	struct make_dev_args args;
	int error, i;

	error = kproc_create(v3d_worker, sc, &sc->worker, 0, 0, "v3d");
	if (error != 0) {
		device_printf(sc->dev, "cannot create the process for the "
		    "jobs: %d\n", error);
		return;
	}

	make_dev_args_init(&args);
	args.mda_flags = MAKEDEV_CHECKNAME | MAKEDEV_WAITOK;
	args.mda_devsw = &v3d_render_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_WHEEL;
	args.mda_mode = 0600;
	args.mda_si_drv1 = sc;
	args.mda_si_drv2 = sc;		/* This is the render node. */
	/* Another GPU may have the first ones. */
	for (i = 0, error = EEXIST; i < V3D_RENDER_MINORS && error == EEXIST;
	    i++)
		error = make_dev_s(&args, &sc->render_cdev, "dri/renderD%d",
		    V3D_RENDER_MINOR + i);
	if (error != 0) {
		sc->render_cdev = NULL;
		device_printf(sc->dev, "cannot create the render node: %d\n",
		    error);
		return;
	}
	v3d_render_add_sysctls(sc, i - 1);
}

/* Places in the memory of the input for the triangle test */
#define	V3D_TRIANGLE_COORD	0
#define	V3D_TRIANGLE_VERTEX	0x1000
#define	V3D_TRIANGLE_FRAGMENT	0x2000
#define	V3D_TRIANGLE_VERTICES	0x3000

/*
 * Prepares the shaders and the vertices.  The corners are in 1/64 of a pixel,
 * which is also the unit of the hardware.
 */
static void
v3d_triangle_setup(struct v3d_softc *sc, uint32_t width, uint32_t height,
    const int32_t corners[6], uint32_t color)
{
	struct v3d_shader_record record;
	char *in;
	uint32_t *uniforms, v[3][8], w;
	int32_t x, y;
	int i;

	in = sc->job + V3D_JOB_INPUT;
	memset(in, 0, V3D_JOB_DATA_SIZE);
	memcpy(in + V3D_TRIANGLE_COORD, v3d_prog_coord, sizeof(v3d_prog_coord));
	memcpy(in + V3D_TRIANGLE_VERTEX, v3d_prog_vertex,
	    sizeof(v3d_prog_vertex));
	memcpy(in + V3D_TRIANGLE_FRAGMENT, v3d_prog_fragment,
	    sizeof(v3d_prog_fragment));

	/* This W makes all clip coordinates integers. */
	w = 32 * width * height;
	for (i = 0; i < 3; i++) {
		x = corners[2 * i] - (int32_t)width * 32;
		y = corners[2 * i + 1] - (int32_t)height * 32;
		v[i][0] = v3d_float(1, -1);
		v[i][1] = v3d_float((1l << 40) / w, -40);
		v[i][2] = x;
		v[i][3] = y;
		v[i][4] = v3d_float((int64_t)x * height, 0);
		v[i][5] = v3d_float((int64_t)y * width, 0);
		v[i][6] = v3d_float(w, -1);
		v[i][7] = v3d_float(w, 0);
	}
	memcpy(in + V3D_TRIANGLE_VERTICES, v, sizeof(v));

	memset(&record, 0, sizeof(record));
	record.flags = V3D_SHADER_CLIPPING |
	    V3D_SHADER_NO_POINT_LINE(V3D_HUB_IDENT3_IPREV(sc->ident.hub[2]));
	record.vpm = V3D_SHADER_CS_OUTPUT(1) | V3D_SHADER_VS_OUTPUT(1);
	record.fragment = (V3D_JOB_INPUT_VA + V3D_TRIANGLE_FRAGMENT) |
	    V3D_SHADER_4_THREADS;
	record.vertex = (V3D_JOB_INPUT_VA + V3D_TRIANGLE_VERTEX) |
	    V3D_SHADER_4_THREADS | V3D_SHADER_SINGLE_SEG;
	record.coord = (V3D_JOB_INPUT_VA + V3D_TRIANGLE_COORD) |
	    V3D_SHADER_4_THREADS | V3D_SHADER_SINGLE_SEG;
	record.fragment_uniforms = record.vertex_uniforms =
	    record.coord_uniforms = V3D_JOB_UNIFORMS_VA + 256;
	for (i = 0; i < 2; i++) {
		record.attr[i].address = V3D_JOB_INPUT_VA +
		    V3D_TRIANGLE_VERTICES + 16 * i;
		record.attr[i].format = V3D_ATTR_RAW4;
		record.attr[i].stride = sizeof(v[0]);
		record.attr[i].max_index = nitems(v);
	}
	memset(sc->job + V3D_JOB_UNIFORMS, 0, PAGE_SIZE);
	memcpy(sc->job + V3D_JOB_UNIFORMS, &record, sizeof(record));
	uniforms = (uint32_t *)(sc->job + V3D_JOB_UNIFORMS + 256);
	for (i = 0; i < 4; i++)
		uniforms[i] = color >> (8 * i) & 0xff;
	uniforms[4] = V3D_TLB_CONFIG;
}

/*
 * Returns 1 if the centre of the pixel is in the triangle, 0 if not, and -1 if
 * it is exactly on an edge.
 */
static int
v3d_triangle_covers(const int32_t c[6], int32_t x, int32_t y)
{
	int64_t e;
	int i, j, neg, pos;

	x = x * 64 + 32;
	y = y * 64 + 32;
	neg = pos = 0;
	for (i = 0; i < 3; i++) {
		j = (i + 1) % 3;
		e = (int64_t)(c[2 * j] - c[2 * i]) * (y - c[2 * i + 1]) -
		    (int64_t)(c[2 * j + 1] - c[2 * i + 1]) * (x - c[2 * i]);
		if (e < 0)
			neg++;
		else if (e > 0)
			pos++;
	}
	if (neg != 0 && pos != 0)
		return (0);
	return (neg == 3 || pos == 3 ? 1 : -1);
}

/*
 * Fills an image with a colour, draws a triangle on it if there is one, and
 * checks each pixel and the memory around the image.
 */
static int
v3d_render(struct v3d_softc *sc, const char *name, uint32_t width,
    uint32_t height, const int32_t *corners)
{
	struct v3d_cl binning, generic, rendering;
	volatile uint32_t *image;
	sbintime_t bin_time, time;
	uint32_t bad, color, covered, fill, first, i, val, want, x, y;
	int error, in;

	v3d_step(sc, name);
	color = arc4random();
	/* These differ from each other and from ~color in each byte. */
	fill = color ^ 0x55555555;
	image = (uint32_t *)(sc->job + V3D_JOB_OUTPUT);
	for (i = 0; i < V3D_JOB_DATA; i++)
		image[i] = ~color;
	memset(sc->job + V3D_JOB_CODE, 0, PAGE_SIZE);
	memset(sc->job + V3D_JOB_TILES, 0, V3D_JOB_TILES_SIZE);
	if (corners != NULL)
		v3d_triangle_setup(sc, width, height, corners, fill);

	CTASSERT(PAGE_SIZE >= 4 * V3D_CL_READAHEAD);
	binning.p = (uint8_t *)sc->job + V3D_JOB_CODE;
	binning.va = V3D_JOB_CODE_VA;
	generic.p = binning.p + V3D_CL_READAHEAD;
	generic.va = binning.va + V3D_CL_READAHEAD;
	rendering.p = generic.p + V3D_CL_READAHEAD;
	rendering.va = generic.va + V3D_CL_READAHEAD;
	binning.len = generic.len = rendering.len = 0;
	v3d_cl_binning(&binning, width, height,
	    corners != NULL ? V3D_JOB_UNIFORMS_VA : 0);
	v3d_cl_generic(&generic, V3D_JOB_OUTPUT_VA, V3D_IMAGE_STRIDE,
	    corners != NULL);
	v3d_cl_rendering(&rendering, &generic, V3D_JOB_TILES_VA + PAGE_SIZE,
	    width, height, color);

	error = v3d_cl_run(sc, 0, &binning, &bin_time);
	if (error != 0) {
		device_printf(sc->dev, "the binner failed\n");
		return (error);
	}
	error = v3d_cl_run(sc, 1, &rendering, &time);
	if (error != 0) {
		device_printf(sc->dev, "the renderer failed\n");
		return (error);
	}

	bad = covered = first = 0;
	for (i = 0; i < V3D_JOB_DATA; i++) {
		x = i % V3D_IMAGE_PIXELS;
		y = i / V3D_IMAGE_PIXELS;
		want = ~color;
		if (x < width && y < height) {
			want = color;
			in = corners == NULL ? 0 :
			    v3d_triangle_covers(corners, x, y);
			if (in == 1 || (in == -1 && image[i] == fill))
				want = fill;
		}
		if (want == fill)
			covered++;
		if (image[i] != want && bad++ == 0)
			first = i;
	}
	if (bad != 0) {
		val = image[first];
		device_printf(sc->dev, "%u of %u pixels are wrong, the first "
		    "at (%u, %u): %#x%s, background %#x, triangle %#x\n", bad,
		    V3D_JOB_DATA, first % V3D_IMAGE_PIXELS,
		    first / V3D_IMAGE_PIXELS, val,
		    val == ~color ? " (not written)" : "", color, fill);
		return (EIO);
	}
	if (corners != NULL)
		device_printf(sc->dev, "the triangle covers %u pixels\n",
		    covered);
	device_printf(sc->dev, "%u x %u pixels are right, binning %jd us, "
	    "rendering %jd us\n", width, height, (intmax_t)sbttous(bin_time),
	    (intmax_t)sbttous(time));
	return (0);
}

static int
v3d_rendertest(struct v3d_softc *sc)
{
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);

	error = v3d_job_alloc(sc);
	if (error == 0)
		error = v3d_render(sc, "render test: one tile", V3D_TILE_SIZE,
		    V3D_TILE_SIZE, NULL);
	if (error == 0)
		error = v3d_render(sc, "render test: many tiles",
		    V3D_IMAGE_PIXELS, V3D_IMAGE_LINES, NULL);
	if (error == 0)
		error = v3d_render(sc, "render test: parts of tiles", 117, 75,
		    NULL);
	if (error == 0) {
		device_printf(sc->dev, "render test passed\n");
		return (0);
	}

	device_printf(sc->dev, "render test failed: %d\n", error);
	(void)v3d_recover(sc);
	return (error);
}

/* Triangle test: the same with a triangle, which needs all kinds of shaders. */
static int
v3d_triangletest(struct v3d_softc *sc)
{
	/* In 1/64 of a pixel, once clockwise and once the other way round */
	static const int32_t one[6] = {
		8 * 64 + 5, 6 * 64 + 9, 55 * 64 + 3, 20 * 64 + 1,
		17 * 64 + 7, 58 * 64 + 11
	};
	static const int32_t many[6] = {
		3 * 64 + 13, 9 * 64 + 2, 40 * 64 + 17, 121 * 64 + 6,
		125 * 64 + 1, 30 * 64 + 21
	};
	int32_t c[6];
	int64_t area;
	int error, i, n;

	sx_assert(&sc->lock, SA_XLOCKED);

	error = v3d_job_alloc(sc);
	if (error == 0)
		error = v3d_render(sc, "triangle test: one tile", V3D_TILE_SIZE,
		    V3D_TILE_SIZE, one);
	if (error == 0)
		error = v3d_render(sc, "triangle test: many tiles",
		    V3D_IMAGE_PIXELS, V3D_IMAGE_LINES, many);
	for (n = 0; n < 8 && error == 0; n++) {
		/* At least 200 pixels */
		do {
			for (i = 0; i < 6; i++)
				c[i] = arc4random_uniform((i % 2 == 0 ? 117 :
				    75) * 64 + 1);
			area = (int64_t)(c[2] - c[0]) * (c[5] - c[1]) -
			    (int64_t)(c[3] - c[1]) * (c[4] - c[0]);
		} while (area < 400 * 64 * 64 && area > -400 * 64 * 64);
		error = v3d_render(sc, "triangle test: random corners", 117, 75,
		    c);
		if (error != 0)
			device_printf(sc->dev, "corners in 1/64 of a pixel: "
			    "(%d, %d) (%d, %d) (%d, %d)\n", c[0], c[1], c[2],
			    c[3], c[4], c[5]);
	}
	if (error == 0) {
		device_printf(sc->dev, "triangle test passed\n");
		return (0);
	}

	device_printf(sc->dev, "triangle test failed: %d\n", error);
	(void)v3d_recover(sc);
	return (error);
}

/* The number of the test is in arg2. */
static int
v3d_test_sysctl(SYSCTL_HANDLER_ARGS)
{
	static int (* const tests[])(struct v3d_softc *) = {
		v3d_selftest, v3d_computetest, v3d_rendertest,
		v3d_triangletest
	};
	struct v3d_softc *sc;
	int error, *result, val;

	sc = arg1;
	result = arg2 == 0 ? &sc->selftest : arg2 == 1 ? &sc->computetest :
	    arg2 == 2 ? &sc->rendertest : &sc->triangletest;
	val = *result;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val != 1)
		return (EINVAL);

	sx_xlock(&sc->lock);
	v3d_hw_acquire(sc);
	if (sc->state == V3D_READY)
		error = *result = tests[arg2](sc);
	else
		error = ENXIO;
	v3d_hw_release(sc);
	sx_xunlock(&sc->lock);
	return (error);
}

static int
v3d_state_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct v3d_softc *sc;

	sc = arg1;
	return (SYSCTL_OUT_STR(req, v3d_state_names[sc->state]));
}

static int
v3d_reset_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t reg;
	int error, val;

	error = bcm2712_pm_v3d_get(&reg);
	if (error != 0)
		return (error);
	val = (reg & BCM2712_PM_GRAFX_V3DRSTN) == 0;
	return (sysctl_handle_int(oidp, &val, 0, req));
}

static int
v3d_clock_sysctl(SYSCTL_HANDLER_ARGS)
{
	uint32_t val;
	int error;

	val = 0;
	error = v3d_clock_prop(arg2, &val);
	if (error != 0)
		return (error);
	return (sysctl_handle_int(oidp, &val, 0, req));
}

static void
v3d_add_sysctls(struct v3d_softc *sc)
{
	struct {
		const char	*name;
		uint32_t	*val;
	} idents[] = {
		{ "mmu_debug_info",	&sc->ident.mmu },
		{ "uifcfg",		&sc->ident.uifcfg },
		{ "hub_ident1",		&sc->ident.hub[0] },
		{ "hub_ident2",		&sc->ident.hub[1] },
		{ "hub_ident3",		&sc->ident.hub[2] },
		{ "core_ident0",	&sc->ident.core[0] },
		{ "core_ident1",	&sc->ident.core[1] },
		{ "core_ident2",	&sc->ident.core[2] },
	};
	static const struct {
		const char	*name;
		const char	*descr;
		uint32_t	tag;
	} clocks[] = {
		{ "state", "Bit 0: on, bit 1: there is no such clock",
		    BCM2835_FIRMWARE_TAG_GET_CLOCK_STATE },
		{ "rate", "Rate that was requested last (Hz)",
		    BCM2835_FIRMWARE_TAG_GET_CLOCK_RATE },
		{ "measured", "Measured rate (Hz)",
		    BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED },
		{ "min", "Minimum rate (Hz)",
		    BCM2835_FIRMWARE_TAG_GET_MIN_CLOCK_RATE },
		{ "max", "Maximum rate (Hz)",
		    BCM2835_FIRMWARE_TAG_GET_MAX_CLOCK_RATE },
	};
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *clock, *ident, *tree;
	int i;

	ctx = &sc->sysctl_ctx;
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));

	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "state",
	    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    v3d_state_sysctl, "A", "State of the driver");
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "in_reset",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    v3d_reset_sysctl, "I", "The power manager holds the V3D in reset");
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "selftest",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    v3d_test_sysctl, "I",
	    "Write 1 to run the self-test; last result, -1 = none");
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "computetest",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 1,
	    v3d_test_sysctl, "I",
	    "Write 1 to run programs on the GPU; last result, -1 = none");
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "rendertest",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 2,
	    v3d_test_sysctl, "I",
	    "Write 1 to render images; last result, -1 = none");
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "triangletest",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 3,
	    v3d_test_sysctl, "I",
	    "Write 1 to draw triangles; last result, -1 = none");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "hub_interrupts", CTLFLAG_RD,
	    &sc->irqs[V3D_IRQ_HUB], 0, "Interrupts of the hub");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "core_interrupts", CTLFLAG_RD,
	    &sc->irqs[V3D_IRQ_CORE], 0, "Interrupts of the core");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "mmu_faults", CTLFLAG_RD,
	    &sc->faults, 0, "MMU faults");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "late_faults", CTLFLAG_RD,
	    &sc->late_faults, 0,
	    "MMU faults found at the end of a job, before their interrupt");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "resets", CTLFLAG_RD,
	    &sc->resets, 0, "Resets after the power-up");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "jobs", CTLFLAG_RD, &sc->jobs, 0,
	    "Jobs of the render node that succeeded");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "failed_jobs", CTLFLAG_RD,
	    &sc->failed_jobs, 0, "Jobs of the render node that failed");
	SYSCTL_ADD_UINT(ctx, tree, OID_AUTO, "binner_overflows", CTLFLAG_RD,
	    &sc->spills, 0, "How often the binner got more memory");

	clock = SYSCTL_CHILDREN(SYSCTL_ADD_NODE(ctx, tree, OID_AUTO, "clock",
	    CTLFLAG_RD | CTLFLAG_MPSAFE, NULL,
	    "Clock, as told by the firmware"));
	SYSCTL_ADD_UINT(ctx, clock, OID_AUTO, "boosts", CTLFLAG_RD,
	    &sc->boosts, 0, "How often the maximum rate was requested");
	for (i = 0; i < nitems(clocks); i++)
		SYSCTL_ADD_PROC(ctx, clock, OID_AUTO, clocks[i].name,
		    CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc,
		    clocks[i].tag, v3d_clock_sysctl, "IU", clocks[i].descr);

	ident = SYSCTL_CHILDREN(SYSCTL_ADD_NODE(ctx, tree, OID_AUTO, "ident",
	    CTLFLAG_RD | CTLFLAG_MPSAFE, NULL,
	    "Identification registers, 0 if not read"));
	for (i = 0; i < nitems(idents); i++)
		SYSCTL_ADD_PROC(ctx, ident, OID_AUTO, idents[i].name,
		    CTLTYPE_UINT | CTLFLAG_RD | CTLFLAG_MPSAFE, idents[i].val,
		    0, sysctl_handle_int, "IX", "Raw value");
}

/* The power manager may attach later, and the firmware needs interrupts. */
static void
v3d_init(void *arg)
{
	struct v3d_softc *sc;
	int error;

	sc = arg;
	if (v3d_enable != 0) {
		sx_xlock(&sc->lock);
		error = v3d_start(sc);
		sx_xunlock(&sc->lock);
		if (error == 0 && v3d_userdev != 0)
			v3d_dev_create(sc);
		if (error == 0 && v3d_render_node != 0)
			v3d_render_create(sc);
	} else
		device_printf(sc->dev, "not powered up, see hw.v3d.enable\n");
	config_intrhook_disestablish(&sc->hook);
}

/*
 * The status is not checked: the node is disabled unless an overlay is used,
 * and that overlay turns off the framebuffer.
 */
static int
v3d_probe(device_t dev)
{
	if (!ofw_bus_is_compatible(dev, "brcm,2712-v3d") ||
	    !ofw_bus_node_is_compatible(OF_finddevice("/"), "brcm,bcm2712"))
		return (ENXIO);

	device_set_desc(dev, "Broadcom V3D 7.1 GPU");
	return (BUS_PROBE_DEFAULT);
}

static int
v3d_attach(device_t dev)
{
	struct v3d_softc *sc;
	int error;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->state = V3D_DISABLED;
	sc->selftest = -1;
	sc->computetest = -1;
	sc->rendertest = -1;
	sc->triangletest = -1;
	TAILQ_INIT(&sc->queue);
	sx_init(&sc->lock, "v3d");
	mtx_init(&sc->irq_mtx, "v3d interrupt", NULL, MTX_DEF);
	sysctl_ctx_init(&sc->sysctl_ctx);
	v3d_add_sysctls(sc);

	sc->hook.ich_func = v3d_init;
	sc->hook.ich_arg = sc;
	error = config_intrhook_establish(&sc->hook);
	if (error != 0) {
		sysctl_ctx_free(&sc->sysctl_ctx);
		mtx_destroy(&sc->irq_mtx);
		sx_destroy(&sc->lock);
	}
	return (error);
}

static int
v3d_detach(device_t dev)
{
	struct v3d_softc *sc;

	sc = device_get_softc(dev);
	config_intrhook_drain(&sc->hook);
	sx_xlock(&sc->lock);
	if (sc->nclients != 0 || v3d_sync_file_open() ||
	    v3d_dmabuf_file_open()) {
		sx_xunlock(&sc->lock);
		return (EBUSY);
	}
	sc->dying = true;
	sx_xunlock(&sc->lock);
	/* No file is open, and this waits for one that is being opened. */
	if (sc->cdev != NULL)
		destroy_dev(sc->cdev);
	if (sc->render_cdev != NULL)
		destroy_dev(sc->render_cdev);
	if (sc->worker != NULL) {
		sx_xlock(&sc->lock);
		sc->worker_stop = true;
		wakeup(&sc->queue);
		/* It ends without the lock, and then wakes this up. */
		sx_sleep(sc->worker, &sc->lock, 0, "v3dend", 0);
		sx_xunlock(&sc->lock);
	}
	/* This waits for a running self-test. */
	sysctl_ctx_free(&sc->sysctl_ctx);

	sx_xlock(&sc->lock);
	if (sc->state == V3D_READY) {
		device_printf(sc->dev, "%u jobs, %u failed, %u resets\n",
		    sc->jobs, sc->failed_jobs, sc->resets);
		v3d_step(sc, "power-down: caches");
		v3d_irq_disable(sc);
		(void)v3d_cache_clean(sc);
		/* No more accesses to the memory. */
		v3d_step(sc, "power-down: memory accesses");
		v3d_write(sc, V3D_HUB, V3D_GMP_CFG, V3D_GMP_CFG_STOP_REQ);
		(void)v3d_wait(sc, V3D_HUB, V3D_GMP_STATUS,
		    V3D_GMP_STATUS_BUSY, 0, true);
		v3d_stop(sc, V3D_DISABLED);
	}
	sx_xunlock(&sc->lock);

	mtx_destroy(&sc->irq_mtx);
	sx_destroy(&sc->lock);
	return (0);
}

static device_method_t v3d_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		v3d_probe),
	DEVMETHOD(device_attach,	v3d_attach),
	DEVMETHOD(device_detach,	v3d_detach),

	DEVMETHOD_END
};

DEFINE_CLASS_0(v3d, v3d_driver, v3d_methods, sizeof(struct v3d_softc));
DRIVER_MODULE(v3d, simplebus, v3d_driver, 0, 0);
MODULE_VERSION(v3d, 1);
