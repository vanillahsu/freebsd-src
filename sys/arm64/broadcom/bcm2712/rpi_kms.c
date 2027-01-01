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
 * A minimal DRM display device (KMS) on the framebuffer that the firmware has
 * set up for the console.
 *
 * There is one display with one mode, which cannot be changed.  Programs, and
 * v3d(4) on their behalf, draw into buffers in the memory.  A kernel process
 * copies the current one to the framebuffer at a rate of 60 Hz, which is not
 * related to the real refresh, so that images may tear.  Like with other
 * drivers that copy, programs that draw into the current buffer have to tell
 * about it (DIRTYFB).
 *
 * With hw.rpi_kms.vblank=1, images are copied to a second framebuffer while the
 * first one is displayed, and the other way round.  The driver then changes the
 * address in the display list of the firmware, and the interrupt of the pixel
 * valve tells when the new image is displayed.  If anything is not as expected,
 * it goes back to the framebuffer of the console and to copies at 60 Hz.
 *
 * Without that, no hardware is accessed except for the memory of the
 * framebuffer, a DMA channel that copies the images, and a register that tells
 * whether a display is connected, which is only read.
 *
 * Without a DMA channel, or after it has failed, the CPU copies the images.
 * The firmware reads the EDID of the display.  The console does not draw while
 * a program uses the display, except after a panic and in the kernel debugger.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/devctl.h>
#include <sys/event.h>
#include <sys/fbio.h>
#include <sys/fcntl.h>
#include <sys/filio.h>
#include <sys/kdb.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/rman.h>
#include <sys/rwlock.h>
#include <sys/selinfo.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>
#include <sys/time.h>
#include <sys/uio.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>

#include <machine/atomic.h>
#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/vt/vt.h>
#include <dev/vt/hw/fb/vt_fb.h>

#include <arm/broadcom/bcm2835/bcm2835_firmware.h>
#include <arm64/broadcom/bcm2712/bcm2712_dma40.h>
#include <arm64/broadcom/bcm2712/bcm2712_hdmi.h>
#include <arm64/broadcom/bcm2712/rpi_kms_drm.h>
#include <arm64/broadcom/bcm2712/v3d_dmabuf.h>
#include <arm64/broadcom/bcm2712/v3d_drm.h>
#include <arm64/broadcom/bcm2712/v3d_sync.h>

/* Card 0 would get the sysctls of the first render node, see v3d(4). */
#define	KMS_MINOR		1
#define	KMS_RATE		60	/* Hz */
#define	KMS_PERIOD		(SBT_1S / KMS_RATE)
#define	KMS_MAX_SIZE		8192	/* Pixels of a line, and lines */
#define	KMS_MAX_EVENTS		128	/* For each open file */
#define	KMS_MAX_FBS		1024	/* For each open file */
#define	KMS_MAX_HANDLES		4096	/* For each open file */
#define	KMS_PITCH_ALIGN		64
#define	KMS_BYTES		4	/* Of a pixel */
#define	KMS_DMA_MIN		(64 * 1024) /* The CPU copies less than this. */
#define	KMS_DMA_MAX_BLOCKS	16384
#define	KMS_DMA_TIMEOUT		(SBT_1S / 5)
#define	KMS_DMA_PANIC_US	20000	/* A whole image takes 5 ms. */
#define	KMS_EDID_BLOCK		128
#define	KMS_EDID_MAX		(4 * KMS_EDID_BLOCK)
#define	KMS_EDID_TRIES		4	/* Once a second after a connect */
#define	KMS_BLOB_IDS		0x80000000u /* Never those of images */

/* Requests to the firmware.  It numbers HDMI0 as 2 and HDMI1 as 7. */
#define	KMS_FW_GET_DISPLAY_ID	0x00040016
#define	KMS_FW_GET_EDID		0x00030023
#define	KMS_FW_SET_TIMING	0x00048017
#define	KMS_FW_HDMI0		2
#define	KMS_FW_HDMI1		7

/* Registers of an HDMI port, and of the clocks and resets of both */
#define	HDMI_HOTPLUG		0x1c8
#define	 HOTPLUG_CONNECTED	(1u << 0)
#define	DVP_SW_INIT		0x04
#define	 DVP_SW_INIT_PORT(port)	(1u << (1 + (port)))	/* In reset */
#define	DVP_MISC_CONFIG		0x08
#define	 DVP_MISC_NO_CLK(port)	(1u << (3 + (port)))	/* 108 MHz is off */

/*
 * The scaler (HVS), stepping D0.  Its channel is the number of the port.  The
 * display list of a channel has an entry for each plane.
 */
#define	HVS_VERSION		0x00
#define	 HVS_VERSION_D0		0x54
#define	HVS_CTRL0(ch)		(0x100 + (ch) * 0x40)
#define	 HVS_CTRL0_ENB		(1u << 31)
#define	HVS_STATUS(ch)		(0x118 + (ch) * 0x40)
#define	 HVS_STATUS_MODE(x)	((x) >> 13 & 3)
#define	 HVS_MODE_OFF		0
#define	 HVS_MODE_RUN		2
#define	 HVS_STATUS_LINE(x)	((x) & 0x1fff)
#define	HVS_LIST(ch)		(0x11c + (ch) * 0x40)
#define	 HVS_LIST_WORD(x)	((x) & 0xfff)
#define	HVS_CHANNELS		3
#define	HVS_LISTS		0x4000
#define	HVS_LISTS_SIZE		0x4000
#define	PLANE_CTL0		0
#define	 PLANE_CTL0_END		(1u << 31)
#define	 PLANE_CTL0_VALID	(1u << 30)
#define	 PLANE_CTL0_NEXT_MASK	(0x3fu << 24)	/* Words to the next entry */
#define	 PLANE_CTL0_NEXT(x)	((x) >> 24 & 0x3f)
#define	 PLANE_CTL0_OPAQUE	(3u << 18)	/* Ignore alpha */
#define	 PLANE_CTL0_UNITY	(1u << 15)	/* Not scaled */
#define	 PLANE_CTL0_ARGB	(2u << 13 | 7)	/* ARGB8888 */
#define	PLANE_POS0		1
#define	PLANE_CTL2		2
#define	 PLANE_CTL2_PREMULT	(1u << 29)	/* Alpha is in the colors. */
#define	 PLANE_CTL2_ALPHA	(0xfffu << 4)	/* For all pixels */
#define	PLANE_SIZE		3
#define	PLANE_CONTEXT		4	/* The scaler writes it. */
#define	PLANE_PTR0		5
#define	 PLANE_PTR0_UPPER	0xff	/* Address bits 39:32 */
#define	 PLANE_PTR0_BUF(x)	((x) >> 16 & 0x1fff) /* See below */
#define	 PLANE_PTR0_HANDLE(x)	((x) >> 10 & 0x1f)
#define	PLANE_PTR1		6	/* Address bits 31:0 */
#define	PLANE_PITCH		7
#define	PLANE_WORDS		8

/*
 * The scaler reads each plane into a part of its own memory, which has a number
 * and is counted in units of 256 bytes.  The firmware leaves most of it unused:
 * the largest image needs KMS_BUF_PLANE, and each channel has much more.
 */
#define	HVS_BUF_SIZE		1024
#define	HVS_BUF_HANDLES		32
#define	KMS_BUF_PLANE		128
#define	KMS_BUF_CURSOR		4	/* One more than needed */
#define	KMS_BUF_OFFSET		256	/* From that of the console */
#define	KMS_BUF_HANDLE		7	/* The same with numbers */

/*
 * The pixel valve, which takes the image from the scaler to a port.  On
 * stepping D0 it has two pixels per clock, so its horizontal values are halved.
 */
#define	PV_CONTROL		0x00
#define	 PV_CONTROL_ENB		(1u << 0)
#define	PV_HORZA		0x0c	/* Back porch, sync */
#define	PV_HORZB		0x10	/* Front porch, pixels */
#define	PV_VERTA		0x14	/* The same with lines */
#define	PV_VERTB		0x18
#define	 PV_PAIR(high, low)	((uint32_t)(high) << 16 | (low))
#define	PV_INTEN		0x24
#define	PV_INTSTAT		0x28
#define	 PV_INT_VFP_START	(1u << 7)

#define	KMS_VBL_TIMEOUT		(SBT_1S / 10)
#define	KMS_VBL_MAX_BAD		50	/* Interrupts */
#define	KMS_SAFE_LINES		32	/* See kms_hw_show() */
#define	KMS_LISTS		4	/* The firmware uses two. */
#define	KMS_LISTS_TIME		(5 * KMS_PERIOD) /* To see all of them */
#define	KMS_CURSOR_SIZE		64	/* Pixels of a line, and lines */
#define	KMS_CURSOR_PITCH	(KMS_CURSOR_SIZE * KMS_BYTES)
#define	KMS_CURSOR_BYTES	(KMS_CURSOR_SIZE * KMS_CURSOR_PITCH)
#define	KMS_CURSOR_IMAGES	4	/* One is displayed. */
#define	KMS_CURSOR_TRIES	40	/* More than a frame */
#define	KMS_MODE_TRIES		3
#define	KMS_MODE_SETTLE		(SBT_1S)
#define	KMS_MODE_TIMEOUT	(SBT_1S)	/* After that */

/* The names of all objects */
enum kms_id {
	KMS_ID_CRTC = 1,
	KMS_ID_ENCODER,
	KMS_ID_CONNECTOR,
	KMS_ID_PLANE,
	KMS_ID_PROP_TYPE,
	KMS_ID_PROP_DPMS,
	KMS_ID_PROP_EDID,
	KMS_ID_CURSOR,		/* Its plane */
	KMS_ID_FIRST_FB = 64
};

static const struct kms_prop_enum kms_plane_types[] = {
	{ 0, "Overlay" },
	{ 1, "Primary" },
	{ 2, "Cursor" },
};
#define	KMS_PLANE_PRIMARY	1
#define	KMS_PLANE_CURSOR	2

static const struct kms_prop_enum kms_dpms_states[] = {
	{ 0, "On" },
	{ 1, "Standby" },
	{ 2, "Suspend" },
	{ 3, "Off" },
};

/* A buffer, which may come from another device */
struct kms_bo {
	u_int			refs;	/* The handle and framebuffers */
	struct v3d_dmabuf	*db;
	uint32_t		npages;
	bool			imported;
	char			*kva;	/* NULL if it is not mapped */
};

/* An image that can be displayed */
struct kms_fb {
	TAILQ_ENTRY(kms_fb)	link;
	u_int			refs;	/* The list and the display */
	uint32_t		id;
	struct kms_client	*client; /* NULL if it is not in the list */
	struct kms_bo		*bo;
	uint32_t		width;
	uint32_t		height;
	uint32_t		pitch;
	uint32_t		offset;
	uint32_t		depth;	/* 32: with alpha */
};

struct kms_queued {
	TAILQ_ENTRY(kms_queued)	link;
	struct kms_client	*client;
	uint32_t		target;	/* Sequence number to wait for */
	struct kms_event	event;
};
TAILQ_HEAD(kms_queue, kms_queued);

/* An open file */
struct kms_client {
	struct kms_softc	*sc;
	struct v3d_handles	handles;
	u_int			nbos;
	u_int			nfbs;
	bool			planes;	/* Knows about the primary plane */
	/* Protected by event_mtx */
	struct kms_queue	events;
	u_int			nevents; /* With those still to come */
	struct selinfo		sel;
};

/* A mode as the firmware wants it */
struct kms_fw_timing {
	uint8_t			display;
	uint8_t			pad;
	uint16_t		vic;	/* Number of CTA-861 */
	uint32_t		clock;	/* kHz */
	uint16_t		hdisplay;
	uint16_t		hsync_start;
	uint16_t		hsync_end;
	uint16_t		htotal;
	uint16_t		hskew;
	uint16_t		vdisplay;
	uint16_t		vsync_start;
	uint16_t		vsync_end;
	uint16_t		vtotal;
	uint16_t		vscan;
	uint16_t		vrefresh;
	uint16_t		pad2;
	uint32_t		flags;
#define	FW_TIMING_PHSYNC	(1u << 0)
#define	FW_TIMING_PVSYNC	(1u << 1)
#define	FW_TIMING_16_9		(2u << 4)
#define	FW_TIMING_LIMITED	(1u << 8)	/* Levels from 16 to 235 */
};
CTASSERT(sizeof(struct kms_fw_timing) == 36);

/* The first one is that of the console. */
#define	KMS_VIC_720P		4
#define	KMS_FW_FLAGS		(FW_TIMING_PHSYNC | FW_TIMING_PVSYNC |	\
				FW_TIMING_16_9 | FW_TIMING_LIMITED)
static const struct kms_fw_timing kms_timings[] = {
	{
		.vic = 16, .clock = 148500,
		.hdisplay = 1920, .hsync_start = 2008, .hsync_end = 2052,
		.htotal = 2200,
		.vdisplay = 1080, .vsync_start = 1084, .vsync_end = 1089,
		.vtotal = 1125,
		.vrefresh = KMS_RATE, .flags = KMS_FW_FLAGS
	},
	{
		.vic = KMS_VIC_720P, .clock = 74250,
		.hdisplay = 1280, .hsync_start = 1390, .hsync_end = 1430,
		.htotal = 1650,
		.vdisplay = 720, .vsync_start = 725, .vsync_end = 730,
		.vtotal = 750,
		.vrefresh = KMS_RATE, .flags = KMS_FW_FLAGS
	},
};
#define	KMS_MODES		nitems(kms_timings)

struct kms_softc;

/*
 * Backend hook seam for HDMI modeset support.  kms_fb_backend_ops asks the
 * firmware for modes that fit into its framebuffer, if this is wanted.  Without
 * a real vblank, images are copied to this framebuffer.
 */
struct kms_backend_ops {
	uint32_t	(*detect)(struct kms_softc *sc);
	int		(*get_modes)(struct kms_softc *sc,
			    const struct kms_mode **modesp, uint32_t *countp,
			    uint32_t *mm_widthp, uint32_t *mm_heightp);
	int		(*check_mode)(struct kms_softc *sc,
			    const struct kms_mode *mode);
	int		(*set_mode)(struct kms_softc *sc,
			    const struct kms_mode *mode);
	int		(*enable_vblank)(struct kms_softc *sc);
	void		(*disable_vblank)(struct kms_softc *sc);
};

/* Registers that are mapped without a device */
struct kms_regs {
	bus_space_tag_t		bst;
	bus_space_handle_t	bsh;
	bus_size_t		size;	/* 0: not mapped */
};

/* The device of a pixel valve, only for its registers and interrupt */
struct kms_pv_softc {
	int			port;
	struct resource		*mem;
	struct resource		*irq;
};

struct kms_softc {
	struct sx		lock;	/* All that has no other lock */
	struct mtx		event_mtx;
	struct cdev		*cdev;
	struct sysctl_ctx_list	sysctl_ctx;
	bool			dying;
	u_int			nclients;
	struct kms_client	*master; /* May change the display */

	const struct kms_backend_ops *backend;
	struct fb_info		*info;	/* Of the console */
	char			*screen; /* Its framebuffer, see kms_load() */
	uint32_t		width;	/* Of the mode that is set */
	uint32_t		height;
	uint32_t		formats[2];
	struct kms_mode		mode;
	bool			modeset; /* It can be changed. */
	struct kms_mode		modes[KMS_MODES];
	struct sx		mode_lock; /* For registers of the port */
	bool			held;	/* The console does not draw. */
	fb_enter_t		*old_enter; /* See kms_console_enter() */
	volatile bool		shown;	/* It does, for the debugger. */

	TAILQ_HEAD(, kms_fb)	fbs;
	uint32_t		last_id;
	uint64_t		pages;

	struct kms_fb		*fb;	/* On the display, NULL: off */
	uint32_t		x;	/* Its part that is displayed */
	uint32_t		y;
	uint32_t		dpms;
	struct kms_fb		*next;	/* Will replace it */
	struct kms_queued	*next_event;
	bool			copying;
	struct bcm_dma40_chan	*dma;	/* Used by the one that is copying */
	struct mtx		dma_mtx;
	enum { KMS_DMA_IDLE, KMS_DMA_BUSY, KMS_DMA_DONE, KMS_DMA_ERROR }
				dma_state;
	struct kms_queue	waits;	/* Events at a later refresh */
	sbintime_t		start;	/* Of refresh 0, without interrupts */
	struct proc		*worker;
	bool			worker_stop;

	/*
	 * Page flips and vblank interrupts.  Only the one that is copying, or
	 * who holds the lock while nobody is, starts and stops them and changes
	 * the address.  The debugger and a panic do so too.
	 */
	struct mtx		hw_mtx;
	device_t		pv_dev;
	struct resource		*pv_mem;
	struct resource		*pv_irq;
	void			*pv_ih;
	struct kms_regs		hvs;
	char			*second; /* Framebuffer, NULL: no flips */
	uint32_t		second_pa;
	volatile bool		hw_on;
	bool			hw_dead; /* Never again */
	bool			hw_lost; /* It may still use the second one. */
	uint32_t		hw_ctrl0;
	uint32_t		hw_planes[KMS_LISTS]; /* Offsets, see below */
	u_int			hw_nplanes;
	uint32_t		hw_words[PLANE_WORDS];
	volatile uint32_t	hw_addr; /* In the lists */
	volatile bool		hw_shifted; /* See kms_console_enter() */
	/* Protected by hw_mtx */
	bool			hw_armed; /* It is new. */
	bool			hw_broken;
	u_int			hw_early; /* Interrupts that must not be */
	u_int			hw_strays;
	uint32_t		vbl_seq; /* The last refresh */
	sbintime_t		vbl_time;
	u_int			vbl_waiters; /* Protected by the lock */

	/* The cursor.  The worker may draw it without the lock. */
	char			*cursor_mem; /* NULL: there is none */
	uint32_t		cursor_pa;
	u_int			cursor_image; /* The one in use */
	uint32_t		*cursor_pixels; /* A copy of it */
	uint32_t		*cursor_tmp;
	bool			cursor_set; /* The program wants it. */
	int			cursor_x;
	int			cursor_y;
	bool			cursor_soft; /* Draw it into the images. */
	/* Protected by hw_mtx */
	bool			cursor_on; /* It is in the lists. */
	uint32_t		cursor_free; /* First word without it */
	uint32_t		cursor_buf; /* Word with its part of the buffer */
	uint32_t		cursor_words[PLANE_WORDS];

	/* The display.  Only kms_display_update() changes the rest. */
	int			port;	/* HDMI port, -1: not known */
	struct kms_regs		hdmi;
	struct kms_regs		dvp;
	struct timeout_task	display_task;
	u_int			edid_tries;
	bool			connected;
	uint32_t		mm_width;
	uint32_t		mm_height;
	uint32_t		edid_id;	/* 0: there is none */
	uint32_t		edid_len;
	uint8_t			edid[KMS_EDID_MAX];
	bool			has_720p;
};

/* Sleeps until that time, or until somebody wakes it up. */
#define	kms_sleep_until(chan, sc, pri, wmesg, time)			\
	_sleep((chan), &(sc)->lock.lock_object, (pri), (wmesg), (time),	\
	    0, C_ABSOLUTE)

extern struct vt_device *main_vd;	/* The console */

static struct kms_softc kms_softc;

static MALLOC_DEFINE(M_KMS, "rpi_kms", "Raspberry Pi display");

static SYSCTL_NODE(_hw, OID_AUTO, rpi_kms, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "DRM display device");

static int kms_enable = 0;
SYSCTL_INT(_hw_rpi_kms, OID_AUTO, enable, CTLFLAG_RDTUN, &kms_enable, 0,
    "Create a DRM display device for root");

static u_int kms_mem = 256;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, mem, CTLFLAG_RDTUN, &kms_mem, 0,
    "Limit of the memory for buffers (MB)");

static u_int kms_flips;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, flips, CTLFLAG_RD, &kms_flips, 0,
    "Images that were displayed");

static u_int kms_waits;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, waits, CTLFLAG_RD, &kms_waits, 0,
    "Refreshes that an image missed because it was not finished");

static u_int kms_copy_us;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, copy_us, CTLFLAG_RD, &kms_copy_us, 0,
    "Time of the last copy of a whole image (us)");

static int kms_dma = 1;
SYSCTL_INT(_hw_rpi_kms, OID_AUTO, dma, CTLFLAG_RWTUN, &kms_dma, 0,
    "Copy with DMA instead of the CPU");

static u_int kms_dma_copies;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, dma_copies, CTLFLAG_RD, &kms_dma_copies, 0,
    "Copies by DMA");

static u_int kms_dma_errors;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, dma_errors, CTLFLAG_RD, &kms_dma_errors, 0,
    "Copies by DMA that failed");

static int kms_vblank = 0;
SYSCTL_INT(_hw_rpi_kms, OID_AUTO, vblank, CTLFLAG_RDTUN, &kms_vblank, 0,
    "Flip between two framebuffers at the real refresh");

static u_int kms_vblanks;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, vblanks, CTLFLAG_RD, &kms_vblanks, 0,
    "Interrupts at the refresh");

static u_int kms_hw_flips;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, hw_flips, CTLFLAG_RD, &kms_hw_flips, 0,
    "Images that were displayed without a copy to the visible one");

static u_int kms_hw_errors;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, hw_errors, CTLFLAG_RD, &kms_hw_errors, 0,
    "Failures of page flips, after which they are not used any more");

static int kms_cursor = 0;
SYSCTL_INT(_hw_rpi_kms, OID_AUTO, cursor, CTLFLAG_RDTUN, &kms_cursor, 0,
    "Offer a hardware cursor");

static u_int kms_cursor_writes;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, cursor_writes, CTLFLAG_RD,
    &kms_cursor_writes, 0, "Changes of the hardware cursor");

static u_int kms_cursor_errors;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, cursor_errors, CTLFLAG_RD,
    &kms_cursor_errors, 0,
    "Failures of the cursor, after which it is drawn into the images");

static int kms_modeset = 0;
SYSCTL_INT(_hw_rpi_kms, OID_AUTO, modeset, CTLFLAG_RDTUN, &kms_modeset, 0,
    "Offer 1280x720, 1: if the display knows it, 2: always");

static u_int kms_mode_changes;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, mode_changes, CTLFLAG_RD, &kms_mode_changes,
    0, "Changes of the mode");

static u_int kms_mode_errors;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, mode_errors, CTLFLAG_RD, &kms_mode_errors, 0,
    "Changes of the mode that failed");

static int kms_hotplug = 0;
SYSCTL_INT(_hw_rpi_kms, OID_AUTO, hotplug, CTLFLAG_RWTUN, &kms_hotplug, 0,
    "Report when the display is unplugged, 0: it is always connected");

SYSCTL_BOOL(_hw_rpi_kms, OID_AUTO, connected, CTLFLAG_RD,
    &kms_softc.connected, 0, "What is reported about the display");

static u_int kms_hotplugs;
SYSCTL_UINT(_hw_rpi_kms, OID_AUTO, hotplugs, CTLFLAG_RD, &kms_hotplugs, 0,
    "Changes of the display that were reported");

/*
 * Console
 */

/* The framebuffer of the console, if this driver can use it */
static struct fb_info *
kms_console_info(void)
{
	const char *name;

	if (main_vd == NULL || main_vd->vd_driver == NULL ||
	    main_vd->vd_softc == NULL)
		return (NULL);
	/* These use the structure for their framebuffers. */
	name = main_vd->vd_driver->vd_name;
	if (strcmp(name, "efifb") != 0 && strcmp(name, "fb") != 0)
		return (NULL);
	return (main_vd->vd_softc);
}

static uint32_t
kms_hvs_read(struct kms_softc *sc, bus_size_t reg)
{
	return (bus_space_read_4(sc->hvs.bst, sc->hvs.bsh, reg));
}

static void
kms_hvs_write(struct kms_softc *sc, bus_size_t reg, uint32_t val)
{
	bus_space_write_4(sc->hvs.bst, sc->hvs.bsh, reg, val);
}

static uint32_t
kms_hw_list(struct kms_softc *sc)
{
	return (HVS_LISTS +
	    HVS_LIST_WORD(kms_hvs_read(sc, HVS_LIST(sc->port))) * 4);
}

/*
 * Are the lists still those that were found?  The address does not matter.  The
 * firmware uses one list until it has changed the mode for the first time.
 * After that it has two with the same contents, and uses another one in each
 * frame.
 */
static bool
kms_hw_same(struct kms_softc *sc)
{
	uint32_t list;
	u_int i, n;
	bool found;

	if (kms_hvs_read(sc, HVS_CTRL0(sc->port)) != sc->hw_ctrl0)
		return (false);
	list = kms_hw_list(sc);
	found = false;
	for (n = 0; n < sc->hw_nplanes; n++) {
		if (sc->hw_planes[n] == list)
			found = true;
		for (i = 0; i < PLANE_WORDS; i++) {
			if (i != PLANE_CONTEXT && i != PLANE_PTR1 &&
			    kms_hvs_read(sc, sc->hw_planes[n] + i * 4) !=
			    sc->hw_words[i])
				return (false);
		}
	}
	return (found);
}

/* The scaler takes the address once, at the start of a frame. */
static void
kms_hw_set_addr(struct kms_softc *sc, uint32_t addr)
{
	u_int n;

	sc->hw_addr = addr;
	for (n = 0; n < sc->hw_nplanes; n++)
		kms_hvs_write(sc, sc->hw_planes[n] + PLANE_PTR1 * 4, addr);
}

static bool
kms_hw_has_addr(struct kms_softc *sc, uint32_t addr)
{
	u_int n;

	for (n = 0; n < sc->hw_nplanes; n++) {
		if (kms_hvs_read(sc, sc->hw_planes[n] + PLANE_PTR1 * 4) != addr)
			return (false);
	}
	return (true);
}

/* Undoes what kms_console_enter() has done to the address. */
static void
kms_hw_unshift(struct kms_softc *sc)
{
	if (!sc->hw_shifted)
		return;
	mtx_lock_spin(&sc->hw_mtx);
	if (kms_hw_same(sc))
		kms_hw_set_addr(sc, sc->info->fb_pbase);
	sc->hw_shifted = false;
	mtx_unlock_spin(&sc->hw_mtx);
}

/* The entry of the cursor in a list, which is the one after the console */
static bus_size_t
kms_cursor_entry(struct kms_softc *sc, u_int n)
{
	return (sc->hw_planes[n] +
	    PLANE_CTL0_NEXT(sc->hw_words[PLANE_CTL0]) * 4);
}

/* Is the cursor in all lists as it was written? */
static bool
kms_cursor_same(struct kms_softc *sc)
{
	u_int i, n;

	for (n = 0; n < sc->hw_nplanes; n++) {
		for (i = 0; i < PLANE_WORDS; i++) {
			if (i != PLANE_CONTEXT && kms_hvs_read(sc,
			    kms_cursor_entry(sc, n) + i * 4) !=
			    sc->cursor_words[i])
				return (false);
		}
	}
	return (true);
}

/* Also for a panic.  Leaves entries alone that are not its own any more. */
static void
kms_cursor_hide(struct kms_softc *sc)
{
	bus_size_t entry;
	u_int n;

	if (!sc->cursor_on)
		return;
	for (n = 0; n < sc->hw_nplanes; n++) {
		entry = kms_cursor_entry(sc, n);
		if (kms_hvs_read(sc, entry) == sc->cursor_words[PLANE_CTL0] &&
		    kms_hvs_read(sc, entry + PLANE_PTR1 * 4) ==
		    sc->cursor_words[PLANE_PTR1])
			kms_hvs_write(sc, entry, sc->cursor_free);
	}
	sc->cursor_on = false;
}

static void
kms_console_hold(struct kms_softc *sc)
{
	sc->held = true;
	atomic_set_32(&sc->info->fb_flags, FB_FLAG_NOWRITE);
}

static void
kms_console_release(struct kms_softc *sc)
{
	struct vt_device *vd;

	if (!sc->held)
		return;
	/* A panic or the debugger can come between any of these. */
	sc->shown = false;
	memset(sc->screen, 0, sc->info->fb_size);
	wmb();
	sc->backend->disable_vblank(sc);
	atomic_clear_32(&sc->info->fb_flags, FB_FLAG_NOWRITE);
	sc->held = false;
	sc->shown = false;
	/* Draws all of it again. */
	vd = main_vd;
	VT_LOCK(vd);
	vd->vd_flags |= VDF_INVALID;
	VT_UNLOCK(vd);
	if (vd->vd_curwindow != NULL)
		vt_resume_flush_timer(vd->vd_curwindow, 0);
}

/*
 * vt(4) calls this when it switches to another terminal, and when the kernel
 * debugger or a panic takes the console.  Only the latter matter here: the text
 * has to be visible then.  At that time the other CPUs are stopped, maybe while
 * they hold any lock or copy an image, so this must not lock or sleep.
 *
 * The mode cannot be changed here.  If it is smaller than the console, the last
 * lines are displayed, as the message is most likely there.
 */
static int
kms_console_enter(void *arg __unused)
{
	struct kms_softc *sc;
	uint32_t hidden;

	sc = &kms_softc;
	if (!sc->held || (!KERNEL_PANICKED() && !kdb_active))
		return (0);
	if (!KERNEL_PANICKED() && main_vd->vd_grabwindow == NULL) {
		/* The debugger ends.  See kms_redraw() for the rest. */
		if (sc->shown)
			atomic_set_32(&sc->info->fb_flags, FB_FLAG_NOWRITE);
		return (0);
	}
	/* Draws all of the text. */
	main_vd->vd_flags |= VDF_INVALID;
	if ((sc->info->fb_flags & FB_FLAG_NOWRITE) == 0)
		return (0);
	/* The DMA goes on without the CPUs, and would overwrite the text. */
	if (sc->dma_state == KMS_DMA_BUSY)
		DELAY(KMS_DMA_PANIC_US);
	sc->shown = true;
	atomic_clear_32(&sc->info->fb_flags, FB_FLAG_NOWRITE);
	memset(sc->screen, 0, sc->info->fb_size);
	wmb();
	kms_cursor_hide(sc);
	hidden = sc->info->fb_height - sc->height;
	if ((sc->hw_on || hidden != 0) && kms_hw_same(sc)) {
		kms_hw_set_addr(sc, sc->info->fb_pbase +
		    hidden * sc->info->fb_stride);
		sc->hw_shifted = hidden != 0;
	}
	return (0);
}

static void
kms_console_hook(struct kms_softc *sc)
{
	if (main_vd->vd_driver->vd_postswitch == NULL)
		printf("rpi_kms: this console cannot show a panic while a "
		    "program uses the display\n");
	sc->old_enter = sc->info->enter;
	sc->info->enter = kms_console_enter;
}

static void
kms_console_unhook(struct kms_softc *sc)
{
	atomic_store_ptr(&sc->info->enter, sc->old_enter);
	/* Somebody may be about to call it, and this can be a module. */
	vt_fb_postswitch_drain();
}

/*
 * Buffers and framebuffers
 */
static void
kms_bo_put(struct kms_softc *sc, struct kms_bo *bo)
{
	sx_assert(&sc->lock, SA_XLOCKED);

	if (--bo->refs != 0)
		return;
	if (bo->kva != NULL) {
		pmap_qremove(bo->kva, bo->npages);
		kva_free(bo->kva, ptoa((vm_size_t)bo->npages));
	}
	if (!bo->imported)
		sc->pages -= bo->npages;
	v3d_dmabuf_put(bo->db);
	free(bo, M_KMS);
}

/* Maps the memory with its own attribute, as it is not cached. */
static int
kms_bo_map(struct kms_bo *bo)
{
	vm_object_t obj;
	vm_page_t *pages;
	uint32_t i;

	if (bo->kva != NULL)
		return (0);
	pages = mallocarray(bo->npages, sizeof(*pages), M_KMS, M_WAITOK);
	obj = v3d_dmabuf_object(bo->db);
	VM_OBJECT_RLOCK(obj);
	for (i = 0; i < bo->npages; i++) {
		pages[i] = vm_page_lookup(obj, i);
		KASSERT(pages[i] != NULL, ("rpi_kms: no page %u", i));
	}
	VM_OBJECT_RUNLOCK(obj);
	bo->kva = kva_alloc(ptoa((vm_size_t)bo->npages));
	if (bo->kva != NULL)
		pmap_qenter(bo->kva, pages, bo->npages);
	free(pages, M_KMS);
	return (bo->kva != NULL ? 0 : ENOMEM);
}

static struct kms_fb *
kms_fb_find(struct kms_softc *sc, uint32_t id)
{
	struct kms_fb *fb;

	TAILQ_FOREACH(fb, &sc->fbs, link) {
		if (fb->id == id)
			break;
	}
	return (fb);
}

static void
kms_fb_put(struct kms_softc *sc, struct kms_fb *fb)
{
	sx_assert(&sc->lock, SA_XLOCKED);

	if (fb == NULL || --fb->refs != 0)
		return;
	KASSERT(fb->client == NULL, ("rpi_kms: framebuffer in use"));
	kms_bo_put(sc, fb->bo);
	free(fb, M_KMS);
}

static void
kms_fb_unlink(struct kms_softc *sc, struct kms_fb *fb)
{
	TAILQ_REMOVE(&sc->fbs, fb, link);
	fb->client->nfbs--;
	fb->client = NULL;
	kms_fb_put(sc, fb);
}

/*
 * Refresh.  Its number goes on when the interrupts start and stop.
 */

/* The number of the last one */
static uint32_t
kms_seq(struct kms_softc *sc)
{
	uint32_t seq;

	mtx_lock_spin(&sc->hw_mtx);
	seq = sc->hw_on ? sc->vbl_seq :
	    (sbinuptime() - sc->start) / KMS_PERIOD;
	mtx_unlock_spin(&sc->hw_mtx);
	return (seq);
}

static sbintime_t
kms_seq_time(struct kms_softc *sc, uint32_t seq)
{
	sbintime_t time;

	mtx_lock_spin(&sc->hw_mtx);
	time = sc->hw_on ?
	    sc->vbl_time + (int32_t)(seq - sc->vbl_seq) * KMS_PERIOD :
	    sc->start + seq * KMS_PERIOD;
	mtx_unlock_spin(&sc->hw_mtx);
	return (time);
}

/*
 * Events
 */

/* Reserves the space for an event. */
static struct kms_queued *
kms_event_alloc(struct kms_client *client, uint32_t type, uint64_t user_data)
{
	struct kms_softc *sc;
	struct kms_queued *q;
	bool full;

	sc = client->sc;
	q = malloc(sizeof(*q), M_KMS, M_WAITOK | M_ZERO);
	q->client = client;
	q->event.type = type;
	q->event.length = sizeof(q->event);
	q->event.user_data = user_data;
	q->event.crtc_id = KMS_ID_CRTC;
	mtx_lock(&sc->event_mtx);
	full = client->nevents >= KMS_MAX_EVENTS;
	if (!full)
		client->nevents++;
	mtx_unlock(&sc->event_mtx);
	if (full) {
		free(q, M_KMS);
		return (NULL);
	}
	return (q);
}

/* Lets the program read the event. */
static void
kms_event_send(struct kms_softc *sc, struct kms_queued *q, uint32_t seq)
{
	struct kms_client *client;
	struct timeval tv;

	tv = sbttotv(kms_seq_time(sc, seq));
	q->event.tv_sec = tv.tv_sec;
	q->event.tv_usec = tv.tv_usec;
	q->event.sequence = seq;
	client = q->client;
	mtx_lock(&sc->event_mtx);
	TAILQ_INSERT_TAIL(&client->events, q, link);
	KNOTE_LOCKED(&client->sel.si_note, 0);
	selwakeup(&client->sel);
	wakeup(&client->events);
	mtx_unlock(&sc->event_mtx);
}

/*
 * Display
 */

static void
kms_dma_done(void *arg, bool error)
{
	struct kms_softc *sc;

	sc = arg;
	mtx_lock(&sc->dma_mtx);
	if (sc->dma_state == KMS_DMA_BUSY) {
		sc->dma_state = error ? KMS_DMA_ERROR : KMS_DMA_DONE;
		wakeup(&sc->dma_state);
	}
	mtx_unlock(&sc->dma_mtx);
}

/* Any DMA controller will do.  It is no error if there is none. */
static void
kms_dma_init(struct kms_softc *sc)
{
	devclass_t dc;
	device_t dev;
	u_int n;
	int error, i;

	/* At worst, each line of the display begins and ends within pages. */
	n = sc->height * (howmany(sc->width * KMS_BYTES, PAGE_SIZE) + 1);
	n = MIN(n, KMS_DMA_MAX_BLOCKS);
	sc->dma = NULL;
	sc->dma_state = KMS_DMA_IDLE;
	error = ENXIO;
	bus_topo_lock();
	dc = devclass_find("bcm2712_dma40");
	for (i = 0; dc != NULL && i < devclass_get_maxunit(dc); i++) {
		dev = devclass_get_device(dc, i);
		if (dev == NULL || !device_is_attached(dev))
			continue;
		error = bcm_dma40_alloc_copy(dev, n, kms_dma_done, sc,
		    &sc->dma);
		if (error == 0)
			break;
		sc->dma = NULL;
	}
	bus_topo_unlock();
	if (sc->dma == NULL)
		printf("rpi_kms: no DMA channel (%d), the CPU copies\n", error);
}

static void
kms_dma_free(struct kms_softc *sc)
{
	if (sc->dma != NULL)
		bcm_dma40_free(sc->dma);
	sc->dma = NULL;
}

/*
 * Copies lines with DMA.  Neither the image nor the framebuffer is cached.
 * Returns false if it did not work, so that the CPU has to do it.
 */
static bool
kms_dma_copy(struct kms_softc *sc, vm_paddr_t dst, const char *src,
    uint32_t pitch, uint32_t len, uint32_t lines)
{
	uint32_t i, n, y;
	int state, timeouts;

	if (kms_dma == 0 || sc->dma == NULL ||
	    (uint64_t)len * lines < KMS_DMA_MIN)
		return (false);

	bcm_dma40_copy_reset(sc->dma);
	for (y = 0; y < lines; y++) {
		for (i = 0; i < len; i += n) {
			n = MIN(len - i,
			    PAGE_SIZE - ((vm_offset_t)(src + i) & PAGE_MASK));
			if (!bcm_dma40_copy_add(sc->dma, dst + i,
			    pmap_kextract((vm_offset_t)(src + i)), n))
				return (false);
		}
		src += pitch;
		dst += sc->info->fb_stride;
	}

	mtx_lock(&sc->dma_mtx);
	sc->dma_state = KMS_DMA_BUSY;
	mtx_unlock(&sc->dma_mtx);
	bcm_dma40_copy_start(sc->dma);
	mtx_lock(&sc->dma_mtx);
	/*
	 * After the kernel debugger, the time can be over before the interrupt
	 * has been handled, so the first time does not count.
	 */
	timeouts = 0;
	while (sc->dma_state == KMS_DMA_BUSY && timeouts < 2) {
		if (msleep_sbt(&sc->dma_state, &sc->dma_mtx, 0, "kmsdma",
		    KMS_DMA_TIMEOUT, 0, 0) == EWOULDBLOCK)
			timeouts++;
	}
	state = sc->dma_state;
	sc->dma_state = KMS_DMA_IDLE;
	mtx_unlock(&sc->dma_mtx);
	if (state == KMS_DMA_DONE) {
		kms_dma_copies++;
		return (true);
	}
	/* This also stops the channel. */
	kms_dma_errors++;
	kms_dma_free(sc);
	printf("rpi_kms: DMA %s, from now on the CPU copies\n",
	    state == KMS_DMA_ERROR ? "error" : "does not end");
	return (false);
}

/* The framebuffer that is displayed */
static char *
kms_front(struct kms_softc *sc)
{
	return (sc->hw_on && sc->hw_addr == sc->second_pa ? sc->second :
	    sc->screen);
}

/* Draws a part of the cursor over an image, if the hardware does not. */
static void
kms_cursor_draw(struct kms_softc *sc, char *screen, int x1, int y1, int x2,
    int y2)
{
	volatile uint32_t *dst;
	uint32_t alpha, even, odd, pixel;
	int cx, cy, x, y;

	if (!sc->cursor_set || (!sc->cursor_soft && !sc->hw_dead))
		return;
	cx = sc->cursor_x;
	cy = sc->cursor_y;
	for (y = MAX(y1, cy); y < MIN(y2, cy + KMS_CURSOR_SIZE); y++) {
		dst = (volatile uint32_t *)(screen +
		    (size_t)y * sc->info->fb_stride);
		for (x = MAX(x1, cx); x < MIN(x2, cx + KMS_CURSOR_SIZE); x++) {
			pixel = sc->cursor_pixels[(y - cy) * KMS_CURSOR_SIZE +
			    x - cx];
			alpha = 256 - (pixel >> 24) - (pixel >> 31);
			if (alpha == 256)
				continue;
			if (alpha != 0) {
				even = (dst[x] & 0xff00ff) * alpha >> 8;
				odd = (dst[x] >> 8 & 0xff) * alpha;
				pixel += (even & 0xff00ff) | (odd & 0xff00);
			}
			dst[x] = pixel;
		}
	}
	wmb();
}

/*
 * Copies a part of the display to one of the framebuffers, with the limits x2
 * and y2 outside.
 */
static void
kms_copy(struct kms_softc *sc, char *screen, struct kms_fb *fb, uint32_t x1,
    uint32_t y1, uint32_t x2, uint32_t y2)
{
	const char *src;
	vm_paddr_t pa;
	char *dst;
	uint32_t y;

	src = fb->bo->kva + fb->offset +
	    (size_t)(sc->y + y1) * fb->pitch + (sc->x + x1) * KMS_BYTES;
	dst = screen + (size_t)y1 * sc->info->fb_stride + x1 * KMS_BYTES;
	pa = screen == sc->screen ? sc->info->fb_pbase : sc->second_pa;
	if (!kms_dma_copy(sc, pa + (dst - screen), src, fb->pitch,
	    (x2 - x1) * KMS_BYTES, y2 - y1)) {
		for (y = y1; y < y2; y++) {
			memcpy(dst, src, (x2 - x1) * KMS_BYTES);
			src += fb->pitch;
			dst += sc->info->fb_stride;
		}
		wmb();
	}
	kms_cursor_draw(sc, screen, x1, y1, x2, y2);
}

/*
 * Page flips.  The firmware has set up the scaler, and does not change the
 * lists while the mode stays the same.
 */

static int
kms_pv_filter(void *arg)
{
	struct kms_softc *sc;
	sbintime_t now;

	sc = arg;
	mtx_lock_spin(&sc->hw_mtx);
	if ((bus_read_4(sc->pv_mem, PV_INTSTAT) & PV_INT_VFP_START) == 0) {
		if (++sc->hw_strays >= KMS_VBL_MAX_BAD) {
			bus_write_4(sc->pv_mem, PV_INTEN, 0);
			sc->hw_broken = true;
		}
		mtx_unlock_spin(&sc->hw_mtx);
		return (FILTER_STRAY);
	}
	bus_write_4(sc->pv_mem, PV_INTSTAT, PV_INT_VFP_START);
	now = sbinuptime();
	kms_vblanks++;
	if (now - sc->vbl_time >= KMS_PERIOD / 4)
		sc->hw_early = 0;
	else if (++sc->hw_early >= KMS_VBL_MAX_BAD) {
		bus_write_4(sc->pv_mem, PV_INTEN, 0);
		sc->hw_broken = true;
	}
	/* Some may have been missed, for example in the debugger. */
	sc->vbl_seq += MAX(1, (now - sc->vbl_time + KMS_PERIOD / 2) /
	    KMS_PERIOD);
	sc->vbl_time = now;
	sc->hw_armed = false;
	mtx_unlock_spin(&sc->hw_mtx);
	return (FILTER_SCHEDULE_THREAD);
}

static void
kms_pv_intr(void *arg)
{
	struct kms_softc *sc;

	sc = arg;
	mtx_lock_spin(&sc->hw_mtx);
	wakeup(&sc->vbl_seq);
	mtx_unlock_spin(&sc->hw_mtx);
}

/*
 * Waits for an interrupt.  After the kernel debugger, the time can be over
 * before it has been handled, so the first time does not count.
 */
static void
kms_hw_sleep(struct kms_softc *sc, u_int *timeouts)
{
	mtx_assert(&sc->hw_mtx, MA_OWNED);

	if (msleep_spin_sbt(&sc->vbl_seq, &sc->hw_mtx, "kmsvbl",
	    KMS_VBL_TIMEOUT, 0, 0) == EWOULDBLOCK && ++*timeouts == 2)
		sc->hw_broken = true;
}

/* Waits for the next refresh, without the lock. */
static void
kms_hw_wait(struct kms_softc *sc)
{
	uint32_t seq;
	u_int timeouts;

	sx_assert(&sc->lock, SA_XLOCKED);

	sx_xunlock(&sc->lock);
	timeouts = 0;
	mtx_lock_spin(&sc->hw_mtx);
	seq = sc->vbl_seq;
	while (sc->hw_on && !sc->hw_broken && sc->vbl_seq == seq)
		kms_hw_sleep(sc, &timeouts);
	mtx_unlock_spin(&sc->hw_mtx);
	sx_xlock(&sc->lock);
}

/* Waits long enough to see all lists that are in use. */
static const char *
kms_hw_find_lists(struct kms_softc *sc)
{
	sbintime_t end;
	uint32_t list;
	u_int n;

	sc->hw_nplanes = 0;
	end = sbinuptime() + KMS_LISTS_TIME;
	do {
		list = kms_hw_list(sc);
		if (list + PLANE_WORDS * 4 > HVS_LISTS + HVS_LISTS_SIZE)
			return ("no display list");
		for (n = 0; n < sc->hw_nplanes; n++) {
			if (sc->hw_planes[n] == list)
				break;
		}
		if (n == KMS_LISTS)
			return ("too many display lists");
		if (n == sc->hw_nplanes) {
			sc->hw_planes[n] = list;
			sc->hw_nplanes = n + 1;
		}
		pause_sbt("kmslst", SBT_1MS, 0, 0);
	} while (sbinuptime() < end);
	return (NULL);
}

/* Is this the entry of the console?  Its size does not matter. */
static const char *
kms_hw_check_words(struct kms_softc *sc, const uint32_t *words)
{
	if ((words[PLANE_CTL0] & (PLANE_CTL0_VALID | PLANE_CTL0_END)) !=
	    PLANE_CTL0_VALID || words[PLANE_POS0] != 0 ||
	    words[PLANE_PITCH] != sc->info->fb_stride)
		return ("the console does not fill the display");
	if ((words[PLANE_PTR0] & PLANE_PTR0_UPPER) != 0 ||
	    words[PLANE_PTR1] != sc->info->fb_pbase)
		return ("the display does not show the console");
	return (NULL);
}

static void
kms_hw_read_words(struct kms_softc *sc, u_int n, uint32_t *words)
{
	u_int i;

	for (i = 0; i < PLANE_WORDS; i++)
		words[i] = kms_hvs_read(sc, sc->hw_planes[n] + i * 4);
}

#define	PLANE_DIM(width, height)	(((height) - 1) << 16 | ((width) - 1))

/* Finds the console in the display lists.  Returns what is wrong, or NULL. */
static const char *
kms_hw_check(struct kms_softc *sc)
{
	const char *why;
	u_int n;

	if ((kms_hvs_read(sc, HVS_VERSION) & 0xff) != HVS_VERSION_D0)
		return ("unknown version of the scaler");
	sc->hw_ctrl0 = kms_hvs_read(sc, HVS_CTRL0(sc->port));
	if ((sc->hw_ctrl0 & HVS_CTRL0_ENB) == 0 ||
	    HVS_STATUS_MODE(kms_hvs_read(sc, HVS_STATUS(sc->port))) ==
	    HVS_MODE_OFF)
		return ("the scaler is off");
	why = kms_hw_find_lists(sc);
	for (n = 0; why == NULL && n < sc->hw_nplanes; n++) {
		kms_hw_read_words(sc, n, sc->hw_words);
		why = kms_hw_check_words(sc, sc->hw_words);
		if (why == NULL && sc->hw_words[PLANE_SIZE] !=
		    PLANE_DIM(sc->width, sc->height))
			why = "the console does not fill the display";
	}
	if (why != NULL)
		return (why);
	if (!kms_hw_same(sc))
		return ("the display lists differ");
	if ((bus_read_4(sc->pv_mem, PV_CONTROL) & PV_CONTROL_ENB) == 0)
		return ("the pixel valve is off");
	return (NULL);
}

/*
 * The cursor.  The lists of the firmware have entries of the same size for more
 * planes, and those without a plane are skipped.  The one after the console is
 * displayed above it.
 */

/* Is a plane in this list, other than the console or the cursor? */
static const char *
kms_cursor_check_list(struct kms_softc *sc, bus_size_t entry, bool own)
{
	uint32_t buf, ctl0, used;
	int i;

	for (i = 0; i < HVS_LISTS_SIZE / 4 / PLANE_WORDS; i++) {
		if (entry + PLANE_WORDS * 4 > HVS_LISTS + HVS_LISTS_SIZE)
			break;
		ctl0 = kms_hvs_read(sc, entry);
		if ((ctl0 & PLANE_CTL0_END) != 0)
			return (NULL);
		if ((ctl0 & PLANE_CTL0_VALID) != 0) {
			if (own)
				return ("there are other planes");
			/* With scaling, there is one more word before it. */
			used = kms_hvs_read(sc, entry + (PLANE_PTR0 +
			    ((ctl0 & PLANE_CTL0_UNITY) == 0)) * 4);
			buf = PLANE_PTR0_BUF(sc->cursor_buf);
			if (PLANE_PTR0_HANDLE(used) ==
			    PLANE_PTR0_HANDLE(sc->cursor_buf) ||
			    (PLANE_PTR0_BUF(used) < buf + KMS_BUF_CURSOR &&
			    buf < PLANE_PTR0_BUF(used) + KMS_BUF_PLANE))
				return ("its buffer is in use");
		}
		if (PLANE_CTL0_NEXT(ctl0) < PLANE_WORDS)
			break;
		entry += PLANE_CTL0_NEXT(ctl0) * 4;
	}
	return ("a display list has no end");
}

/* Finds the entries.  Returns what is wrong, or NULL. */
static const char *
kms_cursor_find(struct kms_softc *sc)
{
	const char *why;
	bus_size_t entry;
	uint32_t buf, ctl0, handle, word;
	u_int ch, n;

	ctl0 = sc->hw_words[PLANE_CTL0];
	if ((ctl0 & ~PLANE_CTL0_NEXT_MASK) != (PLANE_CTL0_VALID |
	    PLANE_CTL0_OPAQUE | PLANE_CTL0_UNITY | PLANE_CTL0_ARGB) ||
	    sc->hw_words[PLANE_CTL2] != PLANE_CTL2_ALPHA)
		return ("the console has an unknown format");
	if (PLANE_CTL0_NEXT(ctl0) < PLANE_WORDS)
		return ("no space in the display list");
	buf = PLANE_PTR0_BUF(sc->hw_words[PLANE_PTR0]) + KMS_BUF_OFFSET;
	handle = PLANE_PTR0_HANDLE(sc->hw_words[PLANE_PTR0]) + KMS_BUF_HANDLE;
	if (buf + KMS_BUF_CURSOR > HVS_BUF_SIZE || handle >= HVS_BUF_HANDLES)
		return ("no buffer");
	sc->cursor_buf = buf << 16 | handle << 10;
	for (n = 0; n < sc->hw_nplanes; n++) {
		entry = kms_cursor_entry(sc, n);
		if (entry + PLANE_WORDS * 4 > HVS_LISTS + HVS_LISTS_SIZE)
			return ("no space in the display list");
		word = kms_hvs_read(sc, entry);
		if ((word & (PLANE_CTL0_VALID | PLANE_CTL0_END)) != 0 ||
		    PLANE_CTL0_NEXT(word) < PLANE_WORDS)
			return ("no free entry in the display list");
		if (n != 0 && word != sc->cursor_free)
			return ("the display lists differ");
		sc->cursor_free = word;
		why = kms_cursor_check_list(sc, entry, true);
		if (why != NULL)
			return (why);
	}
	/* The other channels share the buffer. */
	for (ch = 0; ch < HVS_CHANNELS; ch++) {
		if (ch == sc->port ||
		    (kms_hvs_read(sc, HVS_CTRL0(ch)) & HVS_CTRL0_ENB) == 0)
			continue;
		why = kms_cursor_check_list(sc, HVS_LISTS +
		    HVS_LIST_WORD(kms_hvs_read(sc, HVS_LIST(ch))) * 4, false);
		if (why != NULL)
			return (why);
	}
	return (NULL);
}

/* The entry for the part of the cursor that is on the display, if any is. */
static bool
kms_cursor_place(struct kms_softc *sc, uint32_t *words)
{
	int x1, x2, y1, y2;

	x1 = MAX(sc->cursor_x, 0);
	y1 = MAX(sc->cursor_y, 0);
	x2 = MIN(sc->cursor_x + KMS_CURSOR_SIZE, (int)sc->width);
	y2 = MIN(sc->cursor_y + KMS_CURSOR_SIZE, (int)sc->height);
	if (x1 >= x2 || y1 >= y2)
		return (false);
	words[PLANE_CTL0] = (sc->cursor_free & PLANE_CTL0_NEXT_MASK) |
	    PLANE_CTL0_VALID | PLANE_CTL0_UNITY | PLANE_CTL0_ARGB;
	words[PLANE_POS0] = y1 << 16 | x1;
	words[PLANE_CTL2] = PLANE_CTL2_PREMULT | PLANE_CTL2_ALPHA;
	words[PLANE_SIZE] = PLANE_DIM(x2 - x1, y2 - y1);
	words[PLANE_CONTEXT] = 0;
	words[PLANE_PTR0] = sc->cursor_buf;
	words[PLANE_PTR1] = sc->cursor_pa +
	    sc->cursor_image * KMS_CURSOR_BYTES +
	    (y1 - sc->cursor_y) * KMS_CURSOR_PITCH +
	    (x1 - sc->cursor_x) * KMS_BYTES;
	words[PLANE_PITCH] = KMS_CURSOR_PITCH;
	return (true);
}

/*
 * Is the scaler far from the lines of this entry?  While the words are written,
 * the old position can come with the new size, so this takes the largest one.
 */
static bool
kms_cursor_far(const uint32_t *words, uint32_t line)
{
	uint32_t first;

	first = words[PLANE_POS0] >> 16;
	return (line + KMS_SAFE_LINES / 2 < first ||
	    line > first + KMS_CURSOR_SIZE + KMS_SAFE_LINES / 2);
}

/*
 * Brings the lists up to date.  Nobody knows when the scaler reads which word,
 * so this waits until it is neither at the cursor nor near the start of a
 * frame.  EAGAIN: try again soon.
 */
static int
kms_cursor_write(struct kms_softc *sc, bool wait)
{
	uint32_t line, status, words[PLANE_WORDS];
	u_int i, n;

	mtx_assert(&sc->hw_mtx, MA_OWNED);

	if (!sc->hw_on || sc->hw_broken || sc->cursor_soft)
		return (0);
	if (!kms_hw_same(sc) || (sc->cursor_on && !kms_cursor_same(sc)))
		return (EIO);
	if (!sc->cursor_set || sc->dpms != 0 || sc->fb == NULL ||
	    !kms_cursor_place(sc, words)) {
		kms_cursor_hide(sc);
		return (0);
	}
	if (sc->cursor_on &&
	    memcmp(words, sc->cursor_words, sizeof(words)) == 0)
		return (0);
	status = kms_hvs_read(sc, HVS_STATUS(sc->port));
	line = HVS_STATUS_LINE(status);
	if (wait && (HVS_STATUS_MODE(status) != HVS_MODE_RUN ||
	    line < KMS_SAFE_LINES || line + KMS_SAFE_LINES >= sc->height ||
	    !kms_cursor_far(words, line) ||
	    (sc->cursor_on && !kms_cursor_far(sc->cursor_words, line))))
		return (EAGAIN);
	for (n = 0; n < sc->hw_nplanes; n++) {
		/* The first word, which makes the entry valid, is the last. */
		for (i = PLANE_WORDS; i-- > 0;) {
			if (!sc->cursor_on || words[i] != sc->cursor_words[i])
				kms_hvs_write(sc, kms_cursor_entry(sc, n) +
				    i * 4, words[i]);
		}
	}
	memcpy(sc->cursor_words, words, sizeof(words));
	sc->cursor_on = true;
	kms_cursor_writes++;
	return (0);
}

static void
kms_cursor_update(struct kms_softc *sc)
{
	int error, tries;

	sx_assert(&sc->lock, SA_XLOCKED);

	if (sc->cursor_mem == NULL)
		return;
	for (tries = 0;; tries++) {
		mtx_lock_spin(&sc->hw_mtx);
		error = kms_cursor_write(sc, tries < KMS_CURSOR_TRIES);
		if (error == EIO) {
			kms_cursor_hide(sc);
			sc->cursor_soft = true;
		}
		mtx_unlock_spin(&sc->hw_mtx);
		if (error != EAGAIN)
			break;
		pause_sbt("kmscur", SBT_1MS / 2, 0, 0);
	}
	if (error == EIO) {
		kms_cursor_errors++;
		printf("rpi_kms: the hardware cursor does not work, from now "
		    "on it is drawn into the images\n");
	}
}

/* Starts the interrupts.  The framebuffer of the console is displayed. */
static int
kms_hw_start(struct kms_softc *sc)
{
	const char *why;
	uint32_t seq;

	sx_assert(&sc->lock, SA_XLOCKED);

	if (sc->second == NULL || sc->hw_dead)
		return (EOPNOTSUPP);
	KASSERT(!sc->hw_on, ("rpi_kms: vblank is on"));
	why = kms_hw_check(sc);
	if (why != NULL) {
		printf("rpi_kms: no page flips: %s\n", why);
		kms_hw_errors++;
		sc->hw_dead = true;
		return (ENXIO);
	}
	if (sc->cursor_mem != NULL) {
		why = kms_cursor_find(sc);
		sc->cursor_soft = why != NULL;
		if (why != NULL) {
			printf("rpi_kms: no hardware cursor: %s\n", why);
			kms_cursor_errors++;
		}
	}
	seq = kms_seq(sc);
	mtx_lock_spin(&sc->hw_mtx);
	sc->vbl_seq = seq;
	sc->vbl_time = sc->start + seq * KMS_PERIOD;
	sc->hw_addr = sc->info->fb_pbase;
	sc->hw_armed = sc->hw_broken = false;
	sc->hw_early = sc->hw_strays = 0;
	sc->hw_on = true;
	bus_write_4(sc->pv_mem, PV_INTSTAT, PV_INT_VFP_START);
	bus_write_4(sc->pv_mem, PV_INTEN, PV_INT_VFP_START);
	mtx_unlock_spin(&sc->hw_mtx);
	return (0);
}

/* Displays the framebuffer of the console, and stops the interrupts. */
static void
kms_hw_stop(struct kms_softc *sc)
{
	bool moved, second;

	kms_hw_unshift(sc);
	if (!sc->hw_on)
		return;
	mtx_lock_spin(&sc->hw_mtx);
	bus_write_4(sc->pv_mem, PV_INTEN, 0);
	bus_write_4(sc->pv_mem, PV_INTSTAT, PV_INT_VFP_START);
	kms_cursor_hide(sc);
	second = sc->hw_addr == sc->second_pa;
	moved = sc->hw_addr != sc->info->fb_pbase;
	if (moved && kms_hw_same(sc))
		kms_hw_set_addr(sc, sc->info->fb_pbase);
	else if (moved) {
		sc->hw_dead = true;
		sc->hw_lost = second;
	}
	sc->start = sc->vbl_time - sc->vbl_seq * KMS_PERIOD;
	sc->hw_armed = false;
	sc->hw_on = false;
	wakeup(&sc->vbl_seq);
	mtx_unlock_spin(&sc->hw_mtx);
	/* From now on, these have to wait by the time. */
	wakeup(&sc->waits);
	/* The scaler reads the second one until the end of the frame. */
	if (second)
		pause_sbt("kmshvs", 2 * KMS_PERIOD, 0, 0);
}

/*
 * Writes the address of an image that is complete.  Near the start of a frame,
 * nobody can tell whether the scaler takes it for this frame or for the next
 * one, and thus which interrupt means that it is displayed.  EAGAIN: try again
 * soon.
 */
static int
kms_hw_show(struct kms_softc *sc, uint32_t addr)
{
	uint32_t line, status;
	int error;

	mtx_lock_spin(&sc->hw_mtx);
	status = kms_hvs_read(sc, HVS_STATUS(sc->port));
	line = HVS_STATUS_LINE(status);
	if (sc->hw_broken || !kms_hw_same(sc) ||
	    !kms_hw_has_addr(sc, sc->hw_addr))
		error = EIO;
	else if (HVS_STATUS_MODE(status) != HVS_MODE_RUN ||
	    line < KMS_SAFE_LINES || line + KMS_SAFE_LINES >= sc->height ||
	    (bus_read_4(sc->pv_mem, PV_INTSTAT) & PV_INT_VFP_START) != 0)
		error = EAGAIN;
	else {
		kms_hw_set_addr(sc, addr);
		sc->hw_armed = true;
		error = 0;
	}
	mtx_unlock_spin(&sc->hw_mtx);
	return (error);
}

/* Goes back to copies, with this image.  Only the worker does this. */
static void
kms_hw_fail(struct kms_softc *sc, struct kms_fb *fb)
{
	printf("rpi_kms: page flips do not work, from now on images are "
	    "copied\n");
	kms_hw_errors++;
	sc->hw_dead = true;
	if (fb == NULL || sc->dpms != 0) {
		memset(sc->screen, 0, sc->info->fb_size);
		wmb();
	} else
		kms_copy(sc, sc->screen, fb, 0, 0, sc->width, sc->height);
	kms_hw_stop(sc);
}

/* Displays an image, and returns when it is on the display. */
static void
kms_hw_flip(struct kms_softc *sc, struct kms_fb *fb)
{
	sbintime_t time;
	char *back;
	u_int timeouts, tries;
	int error;
	bool shown;

	back = kms_front(sc) == sc->screen ? sc->second : sc->screen;
	time = sbinuptime();
	kms_copy(sc, back, fb, 0, 0, sc->width, sc->height);
	kms_copy_us = sbttous(sbinuptime() - time);

	tries = 0;
	while ((error = kms_hw_show(sc, back == sc->screen ?
	    sc->info->fb_pbase : sc->second_pa)) == EAGAIN && ++tries < 200)
		pause_sbt("kmsline", SBT_1MS / 2, 0, 0);
	shown = false;
	if (error == 0) {
		timeouts = 0;
		mtx_lock_spin(&sc->hw_mtx);
		while (sc->hw_armed && !sc->hw_broken)
			kms_hw_sleep(sc, &timeouts);
		shown = !sc->hw_broken;
		mtx_unlock_spin(&sc->hw_mtx);
	}
	if (shown)
		kms_hw_flips++;
	else
		kms_hw_fail(sc, fb);
}

/* Starts to write to the display, without the lock from then on. */
static void
kms_copy_begin(struct kms_softc *sc)
{
	sx_assert(&sc->lock, SA_XLOCKED);

	while (sc->copying)
		sx_sleep(&sc->copying, &sc->lock, 0, "kmscpy", 0);
	sc->copying = true;
	sx_xunlock(&sc->lock);
}

static void
kms_copy_end(struct kms_softc *sc)
{
	sx_xlock(&sc->lock);
	sc->copying = false;
	wakeup(&sc->copying);
}

/* Waits until the display does not change, which may drop the lock. */
static void
kms_wait_idle(struct kms_softc *sc)
{
	sx_assert(&sc->lock, SA_XLOCKED);

	while (sc->next != NULL || sc->copying)
		sx_sleep(&sc->copying, &sc->lock, 0, "kmsidl", 0);
}

static void
kms_clear(struct kms_softc *sc)
{
	memset(kms_front(sc), 0, sc->info->fb_stride * sc->height);
	wmb();
}

/*
 * Displays the next image at this refresh, or with page flips at the first one
 * that is possible.
 */
static void
kms_flip(struct kms_softc *sc, uint32_t seq)
{
	struct kms_fb *old;
	sbintime_t time;

	kms_copy_begin(sc);
	if (sc->dpms == 0 && sc->hw_on) {
		kms_hw_flip(sc, sc->next);
		seq = kms_seq(sc);
	} else if (sc->dpms == 0) {
		time = sbinuptime();
		kms_copy(sc, sc->screen, sc->next, 0, 0, sc->width, sc->height);
		kms_copy_us = sbttous(sbinuptime() - time);
	}
	kms_copy_end(sc);
	old = sc->fb;
	sc->fb = sc->next;
	sc->next = NULL;
	kms_flips++;
	if (sc->next_event != NULL) {
		kms_event_send(sc, sc->next_event, seq);
		sc->next_event = NULL;
	}
	kms_fb_put(sc, old);
}

/*
 * Displays the image again, after the debugger has used the display.  vt(4) does
 * not always tell when the debugger ends.
 */
static void
kms_redraw(struct kms_softc *sc)
{
	struct kms_fb *fb;

	if (sc->copying) {
		sx_sleep(&sc->copying, &sc->lock, 0, "kmscpy", 0);
		return;
	}
	if (sc->held)
		atomic_set_32(&sc->info->fb_flags, FB_FLAG_NOWRITE);
	sc->shown = false;
	kms_hw_unshift(sc);
	kms_cursor_update(sc);
	fb = sc->fb;
	/* The next image covers all, and the position may be for that one. */
	if (fb == NULL || (sc->next != NULL && sc->dpms == 0))
		return;
	fb->refs++;
	kms_copy_begin(sc);
	if (sc->dpms != 0)
		kms_clear(sc);
	else
		kms_copy(sc, kms_front(sc), fb, 0, 0, sc->width, sc->height);
	kms_copy_end(sc);
	kms_fb_put(sc, fb);
}

/* Tells the programs that wait for this refresh. */
static void
kms_refreshed(struct kms_softc *sc, uint32_t seq)
{
	struct kms_queued *q, *tmp;

	TAILQ_FOREACH_SAFE(q, &sc->waits, link, tmp) {
		if ((int32_t)(seq - q->target) >= 0) {
			TAILQ_REMOVE(&sc->waits, q, link);
			kms_event_send(sc, q, seq);
		}
	}
	if (sc->vbl_waiters != 0)
		wakeup(&sc->waits);
}

/*
 * Programs need not wait for the end of their jobs.  With page flips, a copy
 * that starts at once can still be ready for the next refresh.
 */
static bool
kms_next_ready(struct kms_softc *sc)
{
	struct v3d_dmabuf *db;
	struct v3d_fence *fence;

	db = sc->next->bo->db;
	if (sc->hw_on && !v3d_dmabuf_idle(db) &&
	    (fence = v3d_dmabuf_get_fence(db)) != NULL) {
		/* Nobody else removes the next image. */
		sx_xunlock(&sc->lock);
		(void)v3d_fence_wait(fence, sbinuptime() + KMS_PERIOD);
		v3d_fence_put(fence);
		sx_xlock(&sc->lock);
	}
	return (v3d_dmabuf_idle(db));
}

static void
kms_worker(void *arg)
{
	struct kms_softc *sc;
	uint32_t seq;

	sc = arg;
	sx_xlock(&sc->lock);
	while (!sc->worker_stop) {
		if (sc->shown && !kdb_active && !KERNEL_PANICKED()) {
			kms_redraw(sc);
			continue;
		}
		if (sc->hw_on && sc->hw_broken) {
			kms_copy_begin(sc);
			if (sc->hw_on)
				kms_hw_fail(sc, sc->fb);
			kms_copy_end(sc);
			continue;
		}
		if (sc->next == NULL && TAILQ_EMPTY(&sc->waits) &&
		    (!sc->hw_on || sc->vbl_waiters == 0)) {
			/* The debugger cannot wake this up. */
			sx_sleep(&sc->worker, &sc->lock, 0, "kmswrk",
			    sc->held ? hz : 0);
			continue;
		}
		if (sc->hw_on && (sc->next == NULL || sc->dpms != 0))
			kms_hw_wait(sc);
		else if (!sc->hw_on) {
			seq = kms_seq(sc) + 1;
			(void)kms_sleep_until(&sc->start, sc, 0, "kmsvbl",
			    sc->start + seq * KMS_PERIOD);
		}
		seq = kms_seq(sc);
		kms_refreshed(sc, seq);
		if (sc->next == NULL)
			continue;
		if (kms_next_ready(sc)) {
			kms_flip(sc, seq);
			if (sc->hw_on)
				kms_refreshed(sc, kms_seq(sc));
		} else
			kms_waits++;
	}
	sx_xunlock(&sc->lock);
	kproc_exit(0);
}

/* Queues an image.  The caller has made sure that there is no other one. */
static void
kms_set_next(struct kms_softc *sc, struct kms_fb *fb, struct kms_queued *event)
{
	fb->refs++;
	sc->next = fb;
	sc->next_event = event;
	wakeup(&sc->worker);
}

/* Gives the display back to the console. */
static void
kms_off(struct kms_softc *sc)
{
	struct kms_fb *fb;

	kms_wait_idle(sc);
	fb = sc->fb;
	sc->fb = NULL;
	sc->dpms = 0;
	sc->cursor_set = false;
	kms_cursor_update(sc);
	/* All of the text has to be visible. */
	if (sc->modeset)
		(void)sc->backend->set_mode(sc, &sc->modes[0]);
	kms_console_release(sc);
	kms_fb_put(sc, fb);
}

/* Whether the image covers a display of this size from this position on */
static bool
kms_fb_covers(const struct kms_fb *fb, uint32_t width, uint32_t height,
    uint32_t x, uint32_t y)
{
	return (fb->width >= width && x <= fb->width - width &&
	    fb->height >= height && y <= fb->height - height);
}

/*
 * Requests.  The lock is held, except for those of buffers.
 */

/* Returns an array if there is space for all of it, and always its size. */
static int
kms_array_out(uint64_t ptr, uint32_t *count, const void *array, uint32_t n,
    size_t size)
{
	int error;

	error = 0;
	if (ptr != 0 && *count >= n && n != 0)
		error = copyout(array, (void *)(uintptr_t)ptr, n * size);
	*count = n;
	return (error);
}

static int
kms_string_out(const char *str, char *buf, uint64_t *len)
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
kms_version(struct v3d_drm_version *arg)
{
	int error;

	arg->major = 1;
	arg->minor = 0;
	arg->patchlevel = 0;
	error = kms_string_out("rpi_kms", arg->name, &arg->name_len);
	if (error == 0)
		error = kms_string_out("0", arg->date, &arg->date_len);
	if (error == 0)
		error = kms_string_out("Raspberry Pi firmware framebuffer",
		    arg->desc, &arg->desc_len);
	return (error);
}

static int
kms_get_cap(struct v3d_drm_get_cap *arg)
{
	switch (arg->cap) {
	case KMS_CAP_DUMB_BUFFER:
	case KMS_CAP_ADDFB2_MODIFIERS:
	case KMS_CAP_CRTC_IN_VBLANK_EVENT:
	case V3D_DRM_CAP_TIMESTAMP_MONOTONIC:
	/* Reading the memory is slow. */
	case KMS_CAP_DUMB_PREFER_SHADOW:
		arg->value = 1;
		return (0);
	case KMS_CAP_DUMB_PREFERRED_DEPTH:
		arg->value = 24;
		return (0);
	case KMS_CAP_CURSOR_WIDTH:
	case KMS_CAP_CURSOR_HEIGHT:
		arg->value = KMS_CURSOR_SIZE;
		return (0);
	case V3D_DRM_CAP_PRIME:
		arg->value = V3D_DRM_PRIME_IMPORT | V3D_DRM_PRIME_EXPORT;
		return (0);
	case KMS_CAP_ASYNC_PAGE_FLIP:
	case V3D_DRM_CAP_SYNCOBJ:
	case V3D_DRM_CAP_SYNCOBJ_TIMELINE:
		arg->value = 0;
		return (0);
	default:
		return (EINVAL);
	}
}

static int
kms_create_dumb(struct kms_client *client, struct kms_create_dumb *arg)
{
	struct kms_softc *sc;
	struct kms_bo *bo;
	vm_object_t obj;
	uint64_t limit, npages;
	int error;

	if (arg->flags != 0 || arg->width == 0 || arg->height == 0 ||
	    arg->bpp == 0)
		return (EINVAL);
	if (arg->width > 2 * KMS_MAX_SIZE || arg->height > 2 * KMS_MAX_SIZE ||
	    arg->bpp > 64)
		return (EINVAL);
	arg->pitch = roundup2(howmany(arg->width * arg->bpp, NBBY),
	    KMS_PITCH_ALIGN);
	arg->size = round_page((uint64_t)arg->pitch * arg->height);
	npages = atop(arg->size);

	sc = client->sc;
	limit = ((uint64_t)kms_mem << 20) >> PAGE_SHIFT;
	sx_xlock(&sc->lock);
	if (client->nbos >= KMS_MAX_HANDLES || npages > limit ||
	    sc->pages > limit - npages) {
		sx_xunlock(&sc->lock);
		return (ENOMEM);
	}
	client->nbos++;
	sc->pages += npages;
	sx_xunlock(&sc->lock);

	error = v3d_mem_alloc(npages, &obj);
	if (error != 0) {
		sx_xlock(&sc->lock);
		client->nbos--;
		sc->pages -= npages;
		sx_xunlock(&sc->lock);
		return (error);
	}
	bo = malloc(sizeof(*bo), M_KMS, M_WAITOK | M_ZERO);
	bo->refs = 1;
	bo->npages = npages;
	bo->db = v3d_dmabuf_create(obj, npages);
	vm_object_deallocate(obj);
	sx_xlock(&sc->lock);
	arg->handle = v3d_handle_alloc(&client->handles, bo);
	sx_xunlock(&sc->lock);
	return (0);
}

static int
kms_close_handle(struct kms_client *client, uint32_t handle)
{
	struct kms_softc *sc;
	struct kms_bo *bo;

	sc = client->sc;
	sx_xlock(&sc->lock);
	bo = v3d_handle_remove(&client->handles, handle);
	if (bo != NULL) {
		client->nbos--;
		kms_bo_put(sc, bo);
	}
	sx_xunlock(&sc->lock);
	return (bo != NULL ? 0 : EINVAL);
}

static int
kms_prime_to_fd(struct kms_client *client, struct v3d_drm_prime_handle *arg,
    struct thread *td)
{
	struct v3d_dmabuf *db;
	struct kms_softc *sc;
	struct kms_bo *bo;
	int error;

	if ((arg->flags & ~(O_CLOEXEC | O_RDWR)) != 0)
		return (EINVAL);
	sc = client->sc;
	sx_xlock(&sc->lock);
	bo = v3d_handle_find(&client->handles, arg->handle);
	db = bo != NULL ? v3d_dmabuf_ref(bo->db) : NULL;
	sx_xunlock(&sc->lock);
	if (db == NULL)
		return (ENOENT);
	error = v3d_dmabuf_file_create(td, db, arg->flags, &arg->fd);
	v3d_dmabuf_put(db);
	return (error);
}

/* A buffer has only one handle in each client. */
static int
kms_prime_from_fd(struct kms_client *client, struct v3d_drm_prime_handle *arg,
    struct thread *td)
{
	struct v3d_dmabuf *db;
	struct kms_softc *sc;
	struct kms_bo *bo;
	uint32_t i;
	int error;

	error = v3d_dmabuf_file_get(td, arg->fd, &db);
	if (error != 0)
		return (error);
	sc = client->sc;
	sx_xlock(&sc->lock);
	for (i = 1; i < client->handles.size; i++) {
		bo = client->handles.table[i];
		if (bo != NULL && bo->db == db)
			break;
	}
	if (i < client->handles.size)
		arg->handle = i;
	else if (client->nbos >= KMS_MAX_HANDLES)
		error = ENOMEM;
	else {
		client->nbos++;
		bo = malloc(sizeof(*bo), M_KMS, M_WAITOK | M_ZERO);
		bo->refs = 1;
		bo->npages = v3d_dmabuf_npages(db);
		bo->db = v3d_dmabuf_ref(db);
		bo->imported = true;
		arg->handle = v3d_handle_alloc(&client->handles, bo);
	}
	sx_xunlock(&sc->lock);
	v3d_dmabuf_put(db);
	return (error);
}

static int
kms_get_resources(struct kms_client *client, struct kms_resources *arg)
{
	static const uint32_t crtc = KMS_ID_CRTC, encoder = KMS_ID_ENCODER,
	    connector = KMS_ID_CONNECTOR;
	struct kms_softc *sc;
	struct kms_fb *fb;
	uint32_t *ids, n;
	int error;

	sc = client->sc;
	ids = mallocarray(client->nfbs + 1, sizeof(*ids), M_KMS, M_WAITOK);
	n = 0;
	TAILQ_FOREACH(fb, &sc->fbs, link) {
		if (fb->client == client)
			ids[n++] = fb->id;
	}
	error = kms_array_out(arg->fb_id_ptr, &arg->count_fbs, ids, n,
	    sizeof(*ids));
	free(ids, M_KMS);
	if (error == 0)
		error = kms_array_out(arg->crtc_id_ptr, &arg->count_crtcs,
		    &crtc, 1, sizeof(crtc));
	if (error == 0)
		error = kms_array_out(arg->encoder_id_ptr,
		    &arg->count_encoders, &encoder, 1, sizeof(encoder));
	if (error == 0)
		error = kms_array_out(arg->connector_id_ptr,
		    &arg->count_connectors, &connector, 1, sizeof(connector));
	arg->min_width = arg->min_height = 1;
	arg->max_width = arg->max_height = KMS_MAX_SIZE;
	return (error);
}

static int
kms_get_crtc(struct kms_softc *sc, struct kms_crtc *arg)
{
	if (arg->crtc_id != KMS_ID_CRTC)
		return (ENOENT);
	arg->gamma_size = 0;
	arg->x = sc->x;
	arg->y = sc->y;
	arg->fb_id = sc->fb != NULL && sc->fb->client != NULL ? sc->fb->id : 0;
	arg->mode_valid = sc->fb != NULL;
	if (sc->fb != NULL)
		arg->mode = sc->mode;
	else
		memset(&arg->mode, 0, sizeof(arg->mode));
	return (0);
}

/*
 * Display
 */

static int
kms_fw_property(uint32_t tag, void *data, size_t len)
{
	device_t firmware;

	firmware = devclass_get_device(devclass_find("bcm2835_firmware"), 0);
	if (firmware == NULL)
		return (ENXIO);
	return (bcm2835_firmware_property_quiet(firmware, tag, data, len));
}

static int
kms_fw_clock(uint32_t tag, uint32_t id, uint32_t *val)
{
	union msg_clock_state_body msg;
	int error;

	/* The messages for the state and for the rates look the same. */
	memset(&msg, 0, sizeof(msg));
	msg.req.clock_id = id;
	error = kms_fw_property(tag, &msg, sizeof(msg));
	if (error == 0)
		*val = msg.resp.state;
	return (error);
}

/*
 * An access to a port without a clock can hang the system.  These are the
 * checks of bcm2712_hdmi_audio(4), which has read the register of ports with
 * and without a display after them.
 */
static bool
kms_hdmi_readable(struct kms_softc *sc)
{
	uint32_t val;

	if (sc->hdmi.size == 0)
		return (false);
	/* Old firmware may not know the state. */
	if (kms_fw_clock(BCM2835_FIRMWARE_TAG_GET_CLOCK_STATE,
	    BCM2835_FIRMWARE_CLOCK_ID_M2MC, &val) == 0 &&
	    (val & (BCM2835_FIRMWARE_CLOCK_STATE_ON |
	    BCM2835_FIRMWARE_CLOCK_STATE_NO_CLOCK)) !=
	    BCM2835_FIRMWARE_CLOCK_STATE_ON)
		return (false);
	if (kms_fw_clock(BCM2835_FIRMWARE_TAG_GET_CLOCK_RATE,
	    BCM2835_FIRMWARE_CLOCK_ID_M2MC, &val) != 0)
		return (false);
	/* The rate is 0 if only the firmware uses the clock. */
	if (val == 0 &&
	    (kms_fw_clock(BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED,
	    BCM2835_FIRMWARE_CLOCK_ID_M2MC, &val) != 0 ||
	    val == 0))
		return (false);
	return ((bus_space_read_4(sc->dvp.bst, sc->dvp.bsh, DVP_SW_INIT) &
	    DVP_SW_INIT_PORT(sc->port)) == 0 &&
	    (bus_space_read_4(sc->dvp.bst, sc->dvp.bsh, DVP_MISC_CONFIG) &
	    DVP_MISC_NO_CLK(sc->port)) == 0);
}

/* Reads the good blocks of the EDID.  Returns their length. */
static uint32_t
kms_edid_read(struct kms_softc *sc, uint8_t *edid)
{
	static const uint8_t header[8] =
	    { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	struct {
		uint32_t	block;
		uint32_t	display; /* In the answer: 0 or an error */
		uint8_t		data[KMS_EDID_BLOCK];
	} msg;
	uint32_t i, n, blocks;
	uint8_t sum;

	blocks = 1;
	for (n = 0; n < blocks; n++) {
		memset(&msg, 0, sizeof(msg));
		msg.block = n;
		msg.display = sc->port == 0 ? KMS_FW_HDMI0 : KMS_FW_HDMI1;
		if (kms_fw_property(KMS_FW_GET_EDID, &msg, sizeof(msg)) != 0 ||
		    msg.display != 0)
			break;
		for (sum = 0, i = 0; i < KMS_EDID_BLOCK; i++)
			sum += msg.data[i];
		if (sum != 0 || (n == 0 &&
		    memcmp(msg.data, header, sizeof(header)) != 0))
			break;
		memcpy(edid + n * KMS_EDID_BLOCK, msg.data, KMS_EDID_BLOCK);
		if (n == 0)
			blocks = MIN(1 + msg.data[126],
			    KMS_EDID_MAX / KMS_EDID_BLOCK);
	}
	/* The first block has the number of the others, and a checksum. */
	if (n != 0 && edid[126] != n - 1) {
		edid[127] += edid[126] - (n - 1);
		edid[126] = n - 1;
	}
	return (n * KMS_EDID_BLOCK);
}

/* The size of the image in mm, or 0 */
static void
kms_edid_size(const uint8_t *edid, uint32_t *width, uint32_t *height)
{
	const uint8_t *timing;

	timing = edid + 54;
	*width = *height = 0;
	if (timing[0] != 0 || timing[1] != 0) {
		*width = timing[12] | (timing[14] & 0xf0) << 4;
		*height = timing[13] | (timing[14] & 0x0f) << 8;
	}
	/* In cm.  Only one of them is 0 if this is an aspect ratio. */
	if ((*width == 0 || *height == 0) && edid[21] != 0 && edid[22] != 0) {
		*width = edid[21] * 10;
		*height = edid[22] * 10;
	}
	if (*width == 0 || *height == 0)
		*width = *height = 0;
}

/* Does the display know 1280x720 at 60 Hz? */
static bool
kms_edid_720p(const uint8_t *edid, uint32_t len)
{
	const uint8_t *ext;
	uint32_t first, i, j, n, off;

#define	DTD_720P(d)							\
	((d)[0] == (7425 & 0xff) && (d)[1] == 7425 >> 8 &&		\
	((d)[2] | ((d)[4] & 0xf0) << 4) == 1280 &&			\
	((d)[3] | ((d)[4] & 0x0f) << 8) == 1650 - 1280 &&		\
	((d)[5] | ((d)[7] & 0xf0) << 4) == 720 && ((d)[17] & 0x80) == 0)
	if (len == 0)
		return (false);
	for (i = 54; i < 126; i += 18) {
		if (DTD_720P(&edid[i]))
			return (true);
	}
	/* Standard timings: pixels / 8 - 31, 16:9 and the rate - 60 */
	for (i = 38; i < 54; i += 2) {
		if (edid[i] == 1280 / 8 - 31 && edid[i + 1] == 3 << 6)
			return (true);
	}
	for (off = KMS_EDID_BLOCK; off < len; off += KMS_EDID_BLOCK) {
		ext = edid + off;
		if (ext[0] != 2 || ext[1] < 3 || ext[2] < 4)
			continue;
		first = MIN(ext[2], KMS_EDID_BLOCK - 1);
		for (i = 4; i < first; i += n + 1) {
			n = ext[i] & 0x1f;
			if (ext[i] >> 5 != 2)
				continue;
			/* The highest bit marks a native mode. */
			for (j = i + 1; j <= i + n && j < first; j++) {
				if ((ext[j] & 0x7f) == KMS_VIC_720P)
					return (true);
			}
		}
		for (i = first; i + 18 < KMS_EDID_BLOCK; i += 18) {
			if (DTD_720P(&ext[i]))
				return (true);
		}
	}
#undef DTD_720P
	return (false);
}

/*
 * Finds out what has changed.  A display counts as connected if this is not
 * known, or not wanted.  One that is replaced by another in less than a second
 * is not noticed.  The caller must not hold the lock: the firmware is slow.
 */
static bool
kms_display_update(struct kms_softc *sc)
{
	uint8_t edid[KMS_EDID_MAX];
	uint32_t height, len, width;
	bool connected;

	/* The port may have no clock while the mode changes. */
	sx_xlock(&sc->mode_lock);
	connected = kms_hotplug == 0 || !kms_hdmi_readable(sc) ||
	    (bus_space_read_4(sc->hdmi.bst, sc->hdmi.bsh, HDMI_HOTPLUG) &
	    HOTPLUG_CONNECTED) != 0;
	sx_xunlock(&sc->mode_lock);
	if (!connected)
		sc->edid_tries = 0;
	if (connected == sc->connected)
		return (false);

	len = width = height = 0;
	if (connected) {
		len = kms_edid_read(sc, edid);
		/* It may not be ready yet. */
		if (len == 0 && ++sc->edid_tries < KMS_EDID_TRIES)
			return (false);
		if (len != 0)
			kms_edid_size(edid, &width, &height);
	}
	sx_xlock(&sc->lock);
	sc->connected = connected;
	sc->mm_width = width;
	sc->mm_height = height;
	sc->edid_len = len;
	memcpy(sc->edid, edid, len);
	sc->has_720p = kms_edid_720p(edid, len);
	/* Another EDID gets another number. */
	sc->edid_id = len == 0 ? 0 : KMS_BLOB_IDS | (kms_hotplugs + 1);
	sx_xunlock(&sc->lock);
	return (true);
}

static void
kms_display_poll(void *arg, int pending __unused)
{
	struct kms_softc *sc;
	char data[48];

	sc = arg;
	if (kms_display_update(sc)) {
		kms_hotplugs++;
		printf("rpi_kms: HDMI%d %s\n", sc->port,
		    sc->connected ? "connected" : "disconnected");
		/* The same event as from drm-kmod, libudev-devd knows it. */
		snprintf(data, sizeof(data), "cdev=dri/card%d connector=%d",
		    KMS_MINOR, KMS_ID_CONNECTOR);
		devctl_notify("DRM", "CONNECTOR", "HOTPLUG", data);
	}
	taskqueue_enqueue_timeout(taskqueue_thread, &sc->display_task, hz);
}

static void
kms_regs_unmap(struct kms_regs *regs)
{
	if (regs->size != 0)
		bus_space_unmap(regs->bst, regs->bsh, regs->size);
	regs->size = 0;
}

/* The nodes are disabled unless Linux shall use them, which doesn't matter. */
static void
kms_regs_map(struct kms_softc *sc)
{
	pcell_t resets[2];
	phandle_t dvp, node;
	int idx;

	node = ofw_bus_find_compatible(OF_finddevice("/"), sc->port == 0 ?
	    "brcm,bcm2712-hdmi0" : "brcm,bcm2712-hdmi1");
	if (node == 0 || OF_getencprop(node, "resets", resets,
	    sizeof(resets)) != sizeof(resets) || resets[1] != 1 + sc->port ||
	    ofw_bus_find_string_index(node, "reg-names", "hdmi", &idx) != 0)
		return;
	dvp = OF_node_from_xref(resets[0]);
	if (!ofw_bus_node_is_compatible(dvp, "brcm,brcm2711-dvp"))
		return;
	if (OF_decode_addr(dvp, 0, &sc->dvp.bst, &sc->dvp.bsh,
	    &sc->dvp.size) != 0) {
		sc->dvp.size = 0;
		return;
	}
	if (OF_decode_addr(node, idx, &sc->hdmi.bst, &sc->hdmi.bsh,
	    &sc->hdmi.size) != 0)
		sc->hdmi.size = 0;
	if (sc->hdmi.size < HDMI_HOTPLUG + 4 ||
	    sc->dvp.size < DVP_MISC_CONFIG + 4) {
		kms_regs_unmap(&sc->hdmi);
		kms_regs_unmap(&sc->dvp);
	}
}

/* Asks the firmware which port has the console. */
static void
kms_display_init(struct kms_softc *sc)
{
	uint32_t id;

	TIMEOUT_TASK_INIT(taskqueue_thread, &sc->display_task, 0,
	    kms_display_poll, sc);
	sc->port = -1;
	id = 0;
	if (kms_fw_property(KMS_FW_GET_DISPLAY_ID, &id, sizeof(id)) == 0 &&
	    (id == KMS_FW_HDMI0 || id == KMS_FW_HDMI1))
		sc->port = id == KMS_FW_HDMI0 ? 0 : 1;
	sc->connected = sc->port == -1;
	if (sc->port == -1)
		return;
	kms_regs_map(sc);
	/* It had enough time to get ready. */
	sc->edid_tries = KMS_EDID_TRIES - 1;
	(void)kms_display_update(sc);
	if (sc->edid_len != 0)
		printf("rpi_kms: HDMI%d, %c%c%c %02x%02x, %ux%u mm\n",
		    sc->port, '@' + (sc->edid[8] >> 2 & 31),
		    '@' + ((sc->edid[8] << 3 | sc->edid[9] >> 5) & 31),
		    '@' + (sc->edid[9] & 31), sc->edid[11], sc->edid[10],
		    sc->mm_width, sc->mm_height);
	else
		printf("rpi_kms: HDMI%d, no information about the display\n",
		    sc->port);
}

static void
kms_display_start(struct kms_softc *sc)
{
	if (sc->port != -1)
		taskqueue_enqueue_timeout(taskqueue_thread, &sc->display_task,
		    hz);
}

static void
kms_display_free(struct kms_softc *sc)
{
	/* It does not start again after this. */
	taskqueue_drain_timeout(taskqueue_thread, &sc->display_task);
	kms_regs_unmap(&sc->hdmi);
	kms_regs_unmap(&sc->dvp);
}

/*
 * Modes.  The framebuffers keep their size and pitch.  A smaller mode displays
 * their first lines and columns.
 */

/* Does the hardware use this mode? */
static bool
kms_mode_is_set(struct kms_softc *sc, const struct kms_fw_timing *t)
{
	return ((bus_read_4(sc->pv_mem, PV_CONTROL) & PV_CONTROL_ENB) != 0 &&
	    bus_read_4(sc->pv_mem, PV_HORZA) ==
	    PV_PAIR((t->htotal - t->hsync_end) / 2,
	    (t->hsync_end - t->hsync_start) / 2) &&
	    bus_read_4(sc->pv_mem, PV_HORZB) ==
	    PV_PAIR((t->hsync_start - t->hdisplay) / 2, t->hdisplay / 2) &&
	    bus_read_4(sc->pv_mem, PV_VERTA) ==
	    PV_PAIR(t->vtotal - t->vsync_end, t->vsync_end - t->vsync_start) &&
	    bus_read_4(sc->pv_mem, PV_VERTB) ==
	    PV_PAIR(t->vsync_start - t->vdisplay, t->vdisplay) &&
	    kms_hvs_read(sc, HVS_CTRL0(sc->port)) ==
	    (HVS_CTRL0_ENB | (t->hdisplay - 1) << 16 | (t->vdisplay - 1)) &&
	    HVS_STATUS_MODE(kms_hvs_read(sc, HVS_STATUS(sc->port))) !=
	    HVS_MODE_OFF);
}

/* The firmware leaves the size of the console in the lists as it is. */
static const char *
kms_mode_resize(struct kms_softc *sc)
{
	uint32_t words[PLANE_WORDS];
	const char *why;
	u_int n;
	int tries;

	for (tries = 0; tries < KMS_MODE_TRIES; tries++) {
		kms_hw_unshift(sc);
		why = kms_hw_find_lists(sc);
		for (n = 0; why == NULL && n < sc->hw_nplanes; n++) {
			kms_hw_read_words(sc, n, words);
			why = kms_hw_check_words(sc, words);
			if (why == NULL && words[PLANE_SIZE] !=
			    PLANE_DIM(sc->width, sc->height))
				kms_hvs_write(sc, sc->hw_planes[n] +
				    PLANE_SIZE * 4,
				    PLANE_DIM(sc->width, sc->height));
		}
		if (why == NULL)
			why = kms_hw_check(sc);
		if (why == NULL) {
			/* All lists show the console, so this is over. */
			sc->hw_lost = false;
			break;
		}
	}
	return (why);
}

static void
kms_mode_store(struct kms_softc *sc, u_int mode)
{
	sc->mode = sc->modes[mode];
	sc->width = sc->mode.hdisplay;
	sc->height = sc->mode.vdisplay;
}

/* Returns what is wrong, or NULL.  Then the lists are also right. */
static const char *
kms_mode_apply(struct kms_softc *sc, u_int mode)
{
	struct kms_fw_timing timing;
	sbintime_t end;
	bool set;

	timing = kms_timings[mode];
	timing.display = sc->port == 0 ? KMS_FW_HDMI0 : KMS_FW_HDMI1;
	EVENTHANDLER_INVOKE(bcm2712_hdmi_mode, sc->port, true);
	sx_xlock(&sc->mode_lock);
	/* This returns an error even if it has worked. */
	(void)kms_fw_property(KMS_FW_SET_TIMING, &timing, sizeof(timing));
	/* The display needs longer than this to show the image again. */
	pause_sbt("kmsmod", KMS_MODE_SETTLE, 0, 0);
	end = sbinuptime() + KMS_MODE_TIMEOUT;
	while (!(set = kms_mode_is_set(sc, &timing)) && sbinuptime() < end)
		pause_sbt("kmsmod", 10 * SBT_1MS, 0, 0);
	sx_xunlock(&sc->mode_lock);
	EVENTHANDLER_INVOKE(bcm2712_hdmi_mode, sc->port, false);
	if (!set)
		return ("the firmware did not set it");
	kms_mode_store(sc, mode);
	return (kms_mode_resize(sc));
}

static void
kms_mode_convert(struct kms_mode *mode, const struct kms_fw_timing *t)
{
	memset(mode, 0, sizeof(*mode));
	mode->clock = t->clock;
	mode->hdisplay = t->hdisplay;
	mode->hsync_start = t->hsync_start;
	mode->hsync_end = t->hsync_end;
	mode->htotal = t->htotal;
	mode->vdisplay = t->vdisplay;
	mode->vsync_start = t->vsync_start;
	mode->vsync_end = t->vsync_end;
	mode->vtotal = t->vtotal;
	mode->vrefresh = t->vrefresh;
	mode->flags = KMS_MODE_PHSYNC | KMS_MODE_PVSYNC;
	mode->type = KMS_MODE_DRIVER;
	snprintf(mode->name, sizeof(mode->name), "%ux%u", t->hdisplay,
	    t->vdisplay);
}

/* Needs all that page flips need.  It is no error if it does not work. */
static void
kms_modeset_init(struct kms_softc *sc)
{
	u_int i;

	if (kms_modeset == 0)
		return;
	if (sc->width != kms_timings[0].hdisplay ||
	    sc->height != kms_timings[0].vdisplay ||
	    !kms_mode_is_set(sc, &kms_timings[0])) {
		printf("rpi_kms: no other modes: the display is not at %ux%u, "
		    "%u Hz\n", kms_timings[0].hdisplay,
		    kms_timings[0].vdisplay, KMS_RATE);
		return;
	}
	for (i = 0; i < KMS_MODES; i++)
		kms_mode_convert(&sc->modes[i], &kms_timings[i]);
	sc->modes[0].type |= KMS_MODE_PREFERRED;
	kms_mode_store(sc, 0);
	sc->modeset = true;
	if (kms_modeset == 1 && !sc->has_720p)
		printf("rpi_kms: the display does not know %s\n",
		    sc->modes[1].name);
}

/* This also needs page flips, and it is no error if it does not work. */
static void
kms_cursor_init(struct kms_softc *sc)
{
	const char *why;

	if (kms_cursor == 0)
		return;
	why = kms_cursor_find(sc);
	if (why == NULL) {
		sc->cursor_mem = kmem_alloc_contig(KMS_CURSOR_IMAGES *
		    KMS_CURSOR_BYTES, M_NOWAIT | M_ZERO, 0,
		    BUS_SPACE_MAXADDR_32BIT, PAGE_SIZE, 0,
		    VM_MEMATTR_WRITE_COMBINING);
		if (sc->cursor_mem == NULL)
			why = "no memory";
	}
	if (why != NULL) {
		printf("rpi_kms: no hardware cursor: %s\n", why);
		kms_cursor_errors++;
		return;
	}
	sc->cursor_pa = pmap_kextract((vm_offset_t)sc->cursor_mem);
	sc->cursor_pixels = malloc(KMS_CURSOR_BYTES, M_KMS, M_WAITOK | M_ZERO);
	sc->cursor_tmp = malloc(KMS_CURSOR_BYTES, M_KMS, M_WAITOK);
	printf("rpi_kms: hardware cursor\n");
}

static void
kms_cursor_free(struct kms_softc *sc)
{
	if (sc->cursor_mem == NULL)
		return;
	/* The scaler may read it until the end of the frame. */
	pause_sbt("kmshvs", 2 * KMS_PERIOD, 0, 0);
	kmem_free(sc->cursor_mem, KMS_CURSOR_IMAGES * KMS_CURSOR_BYTES);
	sc->cursor_mem = NULL;
	free(sc->cursor_pixels, M_KMS);
	free(sc->cursor_tmp, M_KMS);
}

/*
 * Gets the registers, the interrupt and the second framebuffer.  It is no error
 * if that does not work.
 */
static void
kms_hw_init(struct kms_softc *sc)
{
	struct kms_pv_softc *psc;
	const char *why;
	devclass_t dc;
	vm_size_t size;
	device_t dev;
	phandle_t node;
	uint32_t val;
	int i;

	if (kms_vblank == 0) {
		if (kms_modeset != 0)
			printf("rpi_kms: no other modes: hw.rpi_kms.vblank is "
			    "0\n");
		if (kms_cursor != 0)
			printf("rpi_kms: no hardware cursor: hw.rpi_kms.vblank "
			    "is 0\n");
		return;
	}
	why = NULL;
	psc = NULL;
	dev = NULL;
	bus_topo_lock();
	dc = devclass_find("rpi_kms_pv");
	for (i = 0; dc != NULL && i < devclass_get_maxunit(dc); i++) {
		dev = devclass_get_device(dc, i);
		if (dev == NULL || !device_is_attached(dev))
			continue;
		psc = device_get_softc(dev);
		if (psc->port == sc->port)
			break;
		psc = NULL;
	}
	if (psc == NULL) {
		why = "no pixel valve";
		goto fail;
	}
	node = ofw_bus_find_compatible(OF_finddevice("/"),
	    "brcm,bcm2712-hvs");
	if (node == 0 || OF_decode_addr(node, 0, &sc->hvs.bst, &sc->hvs.bsh,
	    &sc->hvs.size) != 0) {
		sc->hvs.size = 0;
		why = "no scaler";
		goto fail;
	}
	/*
	 * A read without a clock can hang the system.  Only the measured rate
	 * tells whether a clock of the firmware runs.
	 */
	if (sc->hvs.size < HVS_LISTS + HVS_LISTS_SIZE ||
	    kms_fw_clock(BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED,
	    BCM2835_FIRMWARE_CLOCK_ID_CORE, &val) != 0 || val == 0 ||
	    kms_fw_clock(BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED,
	    BCM2835_FIRMWARE_CLOCK_ID_DISP, &val) != 0 || val == 0) {
		why = "the scaler has no clock";
		goto fail;
	}
	sc->pv_dev = dev;
	sc->pv_mem = psc->mem;
	sc->pv_irq = psc->irq;
	why = kms_hw_check(sc);
	if (why != NULL)
		goto fail;
	if (bus_read_4(sc->pv_mem, PV_INTEN) != 0) {
		why = "the interrupt is in use";
		goto fail;
	}
	/* The address has more bits, but this is what has been tested. */
	size = round_page((vm_size_t)sc->info->fb_stride * sc->height);
	sc->second = kmem_alloc_contig(size, M_NOWAIT, 0,
	    BUS_SPACE_MAXADDR_32BIT, PAGE_SIZE, 0, VM_MEMATTR_WRITE_COMBINING);
	if (sc->second == NULL) {
		why = "no memory";
		goto fail;
	}
	sc->second_pa = pmap_kextract((vm_offset_t)sc->second);
	memset(sc->second, 0, size);
	if (bus_setup_intr(dev, sc->pv_irq, INTR_TYPE_AV | INTR_MPSAFE,
	    kms_pv_filter, kms_pv_intr, sc, &sc->pv_ih) != 0) {
		kmem_free(sc->second, size);
		sc->second = NULL;
		why = "no interrupt";
		goto fail;
	}
	bus_topo_unlock();
	printf("rpi_kms: HDMI%d, page flips at the refresh\n", sc->port);
	kms_cursor_init(sc);
	kms_modeset_init(sc);
	return;
fail:
	kms_regs_unmap(&sc->hvs);
	bus_topo_unlock();
	kms_hw_errors++;
	printf("rpi_kms: no page flips: %s\n", why);
}

/* The display is not in use. */
static void
kms_hw_free(struct kms_softc *sc)
{
	if (sc->second == NULL)
		return;
	KASSERT(!sc->hw_on, ("rpi_kms: vblank is on"));
	bus_teardown_intr(sc->pv_dev, sc->pv_irq, sc->pv_ih);
	kms_cursor_free(sc);
	if (sc->hw_lost)
		printf("rpi_kms: the display may use %#x, which is not freed\n",
		    sc->second_pa);
	else
		kmem_free(sc->second, round_page(
		    (vm_size_t)sc->info->fb_stride * sc->info->fb_height));
	sc->second = NULL;
	sc->modeset = false;
	kms_regs_unmap(&sc->hvs);
}

static uint32_t
kms_fb_detect(struct kms_softc *sc)
{
	return (sc->connected ? KMS_CONNECTED : KMS_DISCONNECTED);
}

/* The console has the first mode. */
static u_int
kms_mode_count(struct kms_softc *sc)
{
	return (sc->modeset && (sc->has_720p || kms_modeset > 1) ? KMS_MODES :
	    1);
}

static int
kms_fb_get_modes(struct kms_softc *sc, const struct kms_mode **modesp,
    uint32_t *countp, uint32_t *mm_widthp, uint32_t *mm_heightp)
{
	*modesp = sc->modeset ? sc->modes : &sc->mode;
	*countp = sc->connected ? kms_mode_count(sc) : 0;
	*mm_widthp = sc->mm_width;
	*mm_heightp = sc->mm_height;
	return (0);
}

static int
kms_fb_check_mode(struct kms_softc *sc, const struct kms_mode *mode)
{
	const struct kms_mode *modes;
	u_int i;

	modes = sc->modeset ? sc->modes : &sc->mode;
	for (i = 0; i < kms_mode_count(sc); i++) {
		if (mode->hdisplay != modes[i].hdisplay ||
		    mode->vdisplay != modes[i].vdisplay)
			continue;
		/* The rate of the first one has never been checked. */
		return (i == 0 || mode->vrefresh == 0 ||
		    mode->vrefresh == KMS_RATE ? 0 : EINVAL);
	}
	return (EINVAL);
}

/*
 * Changes the mode if it is another one.  The caller holds the lock, nobody is
 * copying, and the console does not draw.  After an error the display has the
 * mode of the console, if that is possible at all.
 */
static int
kms_fb_set_mode(struct kms_softc *sc, const struct kms_mode *mode)
{
	const char *why;
	u_int i, target;
	int tries;

	sx_assert(&sc->lock, SA_XLOCKED);

	if (mode->hdisplay == sc->width && mode->vdisplay == sc->height)
		return (0);
	if (!sc->modeset)
		return (EINVAL);
	for (target = 0; target < KMS_MODES; target++) {
		if (mode->hdisplay == sc->modes[target].hdisplay &&
		    mode->vdisplay == sc->modes[target].vdisplay)
			break;
	}
	if (target == KMS_MODES)
		return (EINVAL);

	/* Nobody shall see an old image, or parts of one that is too large. */
	memset(sc->screen, 0, sc->info->fb_size);
	wmb();
	kms_hw_stop(sc);
	kms_mode_changes++;
	why = kms_mode_apply(sc, target);
	if (why == NULL)
		return (0);
	kms_mode_errors++;
	printf("rpi_kms: cannot change to %s: %s\n", sc->modes[target].name,
	    why);
	for (tries = 0; why != NULL && tries < KMS_MODE_TRIES; tries++)
		why = kms_mode_apply(sc, 0);
	if (why == NULL)
		return (target == 0 ? 0 : EIO);

	printf("rpi_kms: the mode of the console is lost: %s\n", why);
	sc->modeset = false;
	sc->hw_dead = true;
	for (i = 0; i < KMS_MODES; i++) {
		if (kms_mode_is_set(sc, &kms_timings[i]))
			kms_mode_store(sc, i);
	}
	return (EIO);
}

static const struct kms_backend_ops kms_fb_backend_ops = {
	.detect = kms_fb_detect,
	.get_modes = kms_fb_get_modes,
	.check_mode = kms_fb_check_mode,
	.set_mode = kms_fb_set_mode,
	.enable_vblank = kms_hw_start,
	.disable_vblank = kms_hw_stop,
};

static int
kms_set_crtc(struct kms_client *client, struct kms_crtc *arg)
{
	struct kms_softc *sc;
	struct kms_fb *fb, *old;
	uint32_t connector, height, width;
	int error;

	sc = client->sc;
	if (sc->master != client)
		return (EACCES);
	if (arg->crtc_id != KMS_ID_CRTC)
		return (ENOENT);
	if (arg->mode_valid == 0) {
		if (arg->count_connectors != 0)
			return (EINVAL);
		kms_off(sc);
		return (0);
	}
	if (arg->count_connectors != 1)
		return (EINVAL);
	error = sc->backend->check_mode(sc, &arg->mode);
	if (error != 0)
		return (error);
	error = copyin((void *)(uintptr_t)arg->set_connectors_ptr, &connector,
	    sizeof(connector));
	if (error != 0)
		return (error);
	if (connector != KMS_ID_CONNECTOR)
		return (ENOENT);
	fb = arg->fb_id == UINT32_MAX ? sc->fb : kms_fb_find(sc, arg->fb_id);
	if (fb == NULL)
		return (arg->fb_id == UINT32_MAX ? EINVAL : ENOENT);
	if (!kms_fb_covers(fb, arg->mode.hdisplay, arg->mode.vdisplay, arg->x,
	    arg->y))
		return (ENOSPC);

	fb->refs++;
	kms_wait_idle(sc);
	/* The lock may have been dropped. */
	if (sc->master != client)
		error = EACCES;
	else {
		width = sc->width;
		height = sc->height;
		if (!sc->held)
			kms_console_hold(sc);
		error = sc->backend->set_mode(sc, &arg->mode);
		/* The old image may be too small now. */
		if (sc->width != width || sc->height != height) {
			old = sc->fb;
			sc->fb = NULL;
			kms_fb_put(sc, old);
		}
		if (error == 0) {
			sc->x = arg->x;
			sc->y = arg->y;
			sc->dpms = 0;
		}
		if (error == 0 || sc->fb != NULL) {
			/* Without it, images are copied. */
			if (!sc->hw_on)
				(void)sc->backend->enable_vblank(sc);
			kms_set_next(sc, error == 0 ? fb : sc->fb, NULL);
			kms_wait_idle(sc);
			kms_cursor_update(sc);
		} else {
			sc->dpms = 0;
			kms_console_release(sc);
		}
	}
	kms_fb_put(sc, fb);
	return (error);
}

static int
kms_page_flip(struct kms_client *client, struct kms_page_flip *arg)
{
	struct kms_queued *event;
	struct kms_softc *sc;
	struct kms_fb *fb;

	sc = client->sc;
	if (sc->master != client)
		return (EACCES);
	if ((arg->flags & ~KMS_PAGE_FLIP_EVENT) != 0 || arg->reserved != 0)
		return (EINVAL);
	if (arg->crtc_id != KMS_ID_CRTC)
		return (ENOENT);
	fb = kms_fb_find(sc, arg->fb_id);
	if (fb == NULL)
		return (ENOENT);
	if (sc->fb == NULL || sc->next != NULL)
		return (EBUSY);
	if (!kms_fb_covers(fb, sc->width, sc->height, sc->x, sc->y))
		return (ENOSPC);
	event = NULL;
	if ((arg->flags & KMS_PAGE_FLIP_EVENT) != 0) {
		event = kms_event_alloc(client, KMS_EVENT_FLIP_COMPLETE,
		    arg->user_data);
		if (event == NULL)
			return (ENOMEM);
	}
	kms_set_next(sc, fb, event);
	return (0);
}

static int
kms_dirty(struct kms_client *client, struct kms_dirty *arg)
{
	struct v3d_fence *fence;
	struct kms_clip *clips;
	struct kms_softc *sc;
	struct kms_fb *fb;
	uint32_t i, x1, x2, y1, y2;
	int error;

	sc = client->sc;
	if (sc->master != client)
		return (EACCES);
	fb = kms_fb_find(sc, arg->fb_id);
	if (fb == NULL)
		return (ENOENT);
	if (arg->num_clips > KMS_DIRTY_MAX_CLIPS ||
	    (arg->num_clips != 0) != (arg->clips_ptr != 0))
		return (EINVAL);
	/* The smallest rectangle with all clips, in terms of the image */
	x1 = arg->num_clips == 0 ? 0 : UINT16_MAX;
	y1 = x1;
	x2 = arg->num_clips == 0 ? UINT16_MAX : 0;
	y2 = x2;
	if (arg->num_clips != 0) {
		clips = mallocarray(arg->num_clips, sizeof(*clips), M_KMS,
		    M_WAITOK);
		error = copyin((void *)(uintptr_t)arg->clips_ptr, clips,
		    arg->num_clips * sizeof(*clips));
		for (i = 0; error == 0 && i < arg->num_clips; i++) {
			x1 = MIN(x1, clips[i].x1);
			y1 = MIN(y1, clips[i].y1);
			x2 = MAX(x2, clips[i].x2);
			y2 = MAX(y2, clips[i].y2);
		}
		free(clips, M_KMS);
		if (error != 0)
			return (error);
	}

	error = 0;
	fb->refs++;
	fence = v3d_dmabuf_get_fence(fb->bo->db);
	if (fence != NULL) {
		sx_xunlock(&sc->lock);
		error = v3d_fence_wait(fence, SBT_MAX);
		v3d_fence_put(fence);
		sx_xlock(&sc->lock);
	}
	kms_wait_idle(sc);
	/* An image that is not displayed will be copied as a whole. */
	if (error == 0 && sc->fb == fb && sc->dpms == 0) {
		x1 = MAX(x1, sc->x) - sc->x;
		y1 = MAX(y1, sc->y) - sc->y;
		x2 = MIN(MAX(x2, sc->x) - sc->x, sc->width);
		y2 = MIN(MAX(y2, sc->y) - sc->y, sc->height);
		if (x1 < x2 && y1 < y2) {
			kms_copy_begin(sc);
			kms_copy(sc, kms_front(sc), fb, x1, y1, x2, y2);
			kms_copy_end(sc);
		}
	}
	kms_fb_put(sc, fb);
	return (error);
}

/* Takes over an image.  The colors are already multiplied by alpha. */
static int
kms_cursor_load(struct kms_client *client, uint32_t handle, uint32_t width,
    uint32_t height)
{
	struct v3d_fence *fence;
	struct kms_softc *sc;
	struct kms_bo *bo;
	uint32_t *swap, y;
	int error;

	sc = client->sc;
	if (width == 0 || width > KMS_CURSOR_SIZE || height == 0 ||
	    height > KMS_CURSOR_SIZE)
		return (EINVAL);
	bo = v3d_handle_find(&client->handles, handle);
	if (bo == NULL)
		return (ENOENT);
	if (width * height * KMS_BYTES > ptoa((uint64_t)bo->npages))
		return (EINVAL);
	error = kms_bo_map(bo);
	if (error != 0)
		return (error);
	bo->refs++;
	fence = v3d_dmabuf_get_fence(bo->db);
	if (fence != NULL) {
		sx_xunlock(&sc->lock);
		error = v3d_fence_wait(fence, SBT_MAX);
		v3d_fence_put(fence);
		sx_xlock(&sc->lock);
		if (error == 0 && sc->master != client)
			error = EACCES;
	}
	if (error == 0) {
		memset(sc->cursor_tmp, 0, KMS_CURSOR_BYTES);
		for (y = 0; y < height; y++)
			memcpy(sc->cursor_tmp + y * KMS_CURSOR_SIZE,
			    bo->kva + y * width * KMS_BYTES, width * KMS_BYTES);
		/* Programs set the same image again and again. */
		if (memcmp(sc->cursor_tmp, sc->cursor_pixels,
		    KMS_CURSOR_BYTES) != 0) {
			sc->cursor_image = (sc->cursor_image + 1) %
			    KMS_CURSOR_IMAGES;
			memcpy(sc->cursor_mem + sc->cursor_image *
			    KMS_CURSOR_BYTES, sc->cursor_tmp, KMS_CURSOR_BYTES);
			wmb();
			swap = sc->cursor_pixels;
			sc->cursor_pixels = sc->cursor_tmp;
			sc->cursor_tmp = swap;
		}
	}
	kms_bo_put(sc, bo);
	return (error);
}

/*
 * Removing the cursor works even if there is none: wlroots does so with each
 * image, and gives up if that fails.  For the same reason it is no error if the
 * hardware cursor has failed: then it is in the next image.
 */
static int
kms_set_cursor(struct kms_client *client, struct kms_cursor *arg)
{
	struct kms_softc *sc;
	int error;

	sc = client->sc;
	if (sc->master != client)
		return (EACCES);
	if (arg->flags == 0 ||
	    (arg->flags & ~(KMS_CURSOR_BO | KMS_CURSOR_MOVE)) != 0)
		return (EINVAL);
	if (arg->crtc_id != KMS_ID_CRTC)
		return (ENOENT);
	if (sc->cursor_mem == NULL)
		return ((arg->flags & KMS_CURSOR_BO) == 0 || arg->handle != 0 ?
		    ENXIO : 0);
	if ((arg->flags & KMS_CURSOR_BO) != 0) {
		if (arg->handle != 0) {
			error = kms_cursor_load(client, arg->handle,
			    arg->width, arg->height);
			if (error != 0)
				return (error);
		}
		sc->cursor_set = arg->handle != 0;
	}
	if ((arg->flags & KMS_CURSOR_MOVE) != 0) {
		/* Farther away it is not visible either. */
		sc->cursor_x = MAX(MIN(arg->x, KMS_MAX_SIZE), -KMS_MAX_SIZE);
		sc->cursor_y = MAX(MIN(arg->y, KMS_MAX_SIZE), -KMS_MAX_SIZE);
	}
	kms_cursor_update(sc);
	return (0);
}

static int
kms_get_encoder(struct kms_softc *sc, struct kms_encoder *arg)
{
	if (arg->encoder_id != KMS_ID_ENCODER)
		return (ENOENT);
	arg->encoder_type = KMS_ENCODER_TMDS;
	arg->crtc_id = sc->fb != NULL ? KMS_ID_CRTC : 0;
	arg->possible_crtcs = 1;
	arg->possible_clones = 0;
	return (0);
}

static const uint32_t kms_connector_props[] = {
	KMS_ID_PROP_DPMS,
	KMS_ID_PROP_EDID,
};
#define	KMS_CONNECTOR_PROPS	nitems(kms_connector_props)

static void
kms_connector_values(struct kms_softc *sc, uint64_t *values)
{
	values[0] = sc->dpms;
	values[1] = sc->edid_id;
}

static int
kms_get_connector(struct kms_softc *sc, struct kms_connector *arg)
{
	static const uint32_t encoder = KMS_ID_ENCODER;
	const struct kms_mode *modes;
	uint32_t count, mm_height, mm_width, nmodes;
	uint64_t values[KMS_CONNECTOR_PROPS];
	int error;

	if (arg->connector_id != KMS_ID_CONNECTOR)
		return (ENOENT);
	error = sc->backend->get_modes(sc, &modes, &nmodes, &mm_width,
	    &mm_height);
	if (error != 0)
		return (error);
	kms_connector_values(sc, values);
	count = arg->count_props;
	error = kms_array_out(arg->modes_ptr, &arg->count_modes, modes, nmodes,
	    sizeof(*modes));
	if (error == 0)
		error = kms_array_out(arg->encoders_ptr, &arg->count_encoders,
		    &encoder, 1, sizeof(encoder));
	if (error == 0)
		error = kms_array_out(arg->props_ptr, &arg->count_props,
		    kms_connector_props, KMS_CONNECTOR_PROPS,
		    sizeof(kms_connector_props[0]));
	if (error == 0)
		error = kms_array_out(arg->prop_values_ptr, &count, values,
		    KMS_CONNECTOR_PROPS, sizeof(values[0]));
	arg->encoder_id = sc->fb != NULL ? KMS_ID_ENCODER : 0;
	arg->connector_type = KMS_CONNECTOR_HDMIA;
	arg->connector_type_id = 1;
	arg->connection = sc->backend->detect(sc);
	arg->mm_width = mm_width;
	arg->mm_height = mm_height;
	arg->subpixel = KMS_SUBPIXEL_UNKNOWN;
	arg->pad = 0;
	return (error);
}

static int
kms_get_property(struct kms_get_property *arg)
{
	const struct kms_prop_enum *enums;
	uint64_t values[nitems(kms_dpms_states)];
	uint32_t i, n;
	int error;

	memset(arg->name, 0, sizeof(arg->name));
	arg->flags = KMS_PROP_ENUM;
	switch (arg->prop_id) {
	case KMS_ID_PROP_TYPE:
		strlcpy(arg->name, "type", sizeof(arg->name));
		arg->flags |= KMS_PROP_IMMUTABLE;
		enums = kms_plane_types;
		n = nitems(kms_plane_types);
		break;
	case KMS_ID_PROP_DPMS:
		strlcpy(arg->name, "DPMS", sizeof(arg->name));
		enums = kms_dpms_states;
		n = nitems(kms_dpms_states);
		break;
	case KMS_ID_PROP_EDID:
		strlcpy(arg->name, "EDID", sizeof(arg->name));
		arg->flags = KMS_PROP_BLOB | KMS_PROP_IMMUTABLE;
		arg->count_values = arg->count_enum_blobs = 0;
		return (0);
	default:
		return (ENOENT);
	}
	for (i = 0; i < n; i++)
		values[i] = enums[i].value;
	error = kms_array_out(arg->values_ptr, &arg->count_values, values, n,
	    sizeof(values[0]));
	if (error == 0)
		error = kms_array_out(arg->enum_blob_ptr,
		    &arg->count_enum_blobs, enums, n, sizeof(*enums));
	return (error);
}

/* The caller asks for the length first. */
static int
kms_get_blob(struct kms_softc *sc, struct kms_get_blob *arg)
{
	int error;

	if (arg->blob_id == 0 || arg->blob_id != sc->edid_id)
		return (ENOENT);
	error = 0;
	if (arg->length == sc->edid_len)
		error = copyout(sc->edid, (void *)(uintptr_t)arg->data,
		    sc->edid_len);
	arg->length = sc->edid_len;
	return (error);
}

static int
kms_obj_get_properties(struct kms_softc *sc,
    struct kms_obj_get_properties *arg)
{
	uint64_t value, values[KMS_CONNECTOR_PROPS];
	const uint64_t *valuep;
	const uint32_t *propp;
	uint32_t count, n, prop, type;
	int error;

	n = 1;
	value = 0;
	valuep = &value;
	prop = 0;
	propp = &prop;
	switch (arg->obj_id) {
	case KMS_ID_CRTC:
		type = KMS_OBJECT_CRTC;
		n = 0;
		break;
	case KMS_ID_CONNECTOR:
		type = KMS_OBJECT_CONNECTOR;
		n = KMS_CONNECTOR_PROPS;
		propp = kms_connector_props;
		kms_connector_values(sc, values);
		valuep = values;
		break;
	case KMS_ID_PLANE:
	case KMS_ID_CURSOR:
		type = KMS_OBJECT_PLANE;
		prop = KMS_ID_PROP_TYPE;
		value = arg->obj_id == KMS_ID_PLANE ? KMS_PLANE_PRIMARY :
		    KMS_PLANE_CURSOR;
		break;
	default:
		return (ENOENT);
	}
	if (arg->obj_type != 0 && arg->obj_type != type)
		return (ENOENT);
	count = arg->count_props;
	error = kms_array_out(arg->props_ptr, &arg->count_props, propp, n,
	    sizeof(prop));
	if (error == 0)
		error = kms_array_out(arg->prop_values_ptr, &count, valuep, n,
		    sizeof(value));
	return (error);
}

/* Off only makes the display black. */
static int
kms_set_property(struct kms_client *client, uint32_t obj, uint32_t prop,
    uint64_t value)
{
	struct kms_softc *sc;
	struct kms_fb *fb;

	sc = client->sc;
	if (sc->master != client)
		return (EACCES);
	if (obj != KMS_ID_CONNECTOR || prop != KMS_ID_PROP_DPMS)
		return (((obj == KMS_ID_PLANE || obj == KMS_ID_CURSOR) &&
		    prop == KMS_ID_PROP_TYPE) ||
		    (obj == KMS_ID_CONNECTOR && prop == KMS_ID_PROP_EDID) ?
		    EINVAL : ENOENT);
	if (value >= nitems(kms_dpms_states))
		return (EINVAL);
	kms_wait_idle(sc);
	if (sc->fb == NULL || (sc->dpms != 0) == (value != 0)) {
		if (sc->fb != NULL)
			sc->dpms = value;
		return (0);
	}
	sc->dpms = value;
	kms_cursor_update(sc);
	fb = sc->fb;
	fb->refs++;
	kms_copy_begin(sc);
	if (value != 0)
		kms_clear(sc);
	else
		kms_copy(sc, kms_front(sc), fb, 0, 0, sc->width, sc->height);
	kms_copy_end(sc);
	kms_fb_put(sc, fb);
	return (0);
}

static int
kms_get_planes(struct kms_client *client, struct kms_plane_resources *arg)
{
	static const uint32_t planes[] = { KMS_ID_PLANE, KMS_ID_CURSOR };
	struct kms_softc *sc;
	uint32_t n;

	sc = client->sc;
	if (!client->planes)
		n = 0;
	else if (sc->cursor_mem == NULL || sc->cursor_soft || sc->hw_dead)
		n = 1;
	else
		n = 2;
	return (kms_array_out(arg->plane_id_ptr, &arg->count_planes, planes, n,
	    sizeof(planes[0])));
}

static int
kms_get_plane(struct kms_softc *sc, struct kms_plane *arg)
{
	if (arg->plane_id == KMS_ID_CURSOR) {
		arg->crtc_id = sc->cursor_set ? KMS_ID_CRTC : 0;
		arg->fb_id = 0;
		arg->possible_crtcs = 1;
		arg->gamma_size = 0;
		return (kms_array_out(arg->format_type_ptr,
		    &arg->count_format_types, &sc->formats[1], 1,
		    sizeof(sc->formats[1])));
	}
	if (arg->plane_id != KMS_ID_PLANE)
		return (ENOENT);
	arg->crtc_id = sc->fb != NULL ? KMS_ID_CRTC : 0;
	arg->fb_id = sc->fb != NULL && sc->fb->client != NULL ? sc->fb->id : 0;
	arg->possible_crtcs = 1;
	arg->gamma_size = 0;
	return (kms_array_out(arg->format_type_ptr, &arg->count_format_types,
	    sc->formats, nitems(sc->formats), sizeof(sc->formats[0])));
}

static int
kms_add_fb(struct kms_client *client, uint32_t handle, uint32_t width,
    uint32_t height, uint32_t pitch, uint32_t offset, uint32_t format,
    uint32_t *id)
{
	struct kms_softc *sc;
	struct kms_bo *bo;
	struct kms_fb *fb;
	int error;

	sc = client->sc;
	if (format != sc->formats[0] && format != sc->formats[1])
		return (EINVAL);
	if (width == 0 || height == 0 || width > KMS_MAX_SIZE ||
	    height > KMS_MAX_SIZE || pitch < width * KMS_BYTES ||
	    pitch % KMS_BYTES != 0 || offset % KMS_BYTES != 0)
		return (EINVAL);
	bo = v3d_handle_find(&client->handles, handle);
	if (bo == NULL)
		return (ENOENT);
	if (offset + (uint64_t)pitch * (height - 1) + width * KMS_BYTES >
	    ptoa((uint64_t)bo->npages))
		return (EINVAL);
	if (client->nfbs >= KMS_MAX_FBS)
		return (ENOMEM);
	error = kms_bo_map(bo);
	if (error != 0)
		return (error);

	fb = malloc(sizeof(*fb), M_KMS, M_WAITOK | M_ZERO);
	fb->refs = 1;
	fb->client = client;
	bo->refs++;
	fb->bo = bo;
	fb->width = width;
	fb->height = height;
	fb->pitch = pitch;
	fb->offset = offset;
	fb->depth = format == sc->formats[1] ? 32 : 24;
	do {
		if (++sc->last_id < KMS_ID_FIRST_FB || sc->last_id > INT32_MAX)
			sc->last_id = KMS_ID_FIRST_FB;
	} while (kms_fb_find(sc, sc->last_id) != NULL);
	fb->id = sc->last_id;
	TAILQ_INSERT_TAIL(&sc->fbs, fb, link);
	client->nfbs++;
	*id = fb->id;
	return (0);
}

static int
kms_add_fb1(struct kms_client *client, struct kms_fb_cmd *arg)
{
	if (arg->bpp != 32 || (arg->depth != 24 && arg->depth != 32))
		return (EINVAL);
	/* The format of this request has a fixed order of the colors. */
	return (kms_add_fb(client, arg->handle, arg->width, arg->height,
	    arg->pitch, 0, KMS_FOURCC(arg->depth == 24 ? 'X' : 'A', 'R', '2',
	    '4'), &arg->fb_id));
}

static int
kms_add_fb2(struct kms_client *client, struct kms_fb_cmd2 *arg)
{
	int i;

	if ((arg->flags & ~KMS_FB_MODIFIERS) != 0)
		return (EINVAL);
	for (i = 0; i < nitems(arg->handles); i++) {
		if (i != 0 && (arg->handles[i] != 0 || arg->pitches[i] != 0 ||
		    arg->offsets[i] != 0))
			return (EINVAL);
		if ((arg->flags & KMS_FB_MODIFIERS) != 0 &&
		    arg->modifier[i] != 0)
			return (EINVAL);
	}
	return (kms_add_fb(client, arg->handles[0], arg->width, arg->height,
	    arg->pitches[0], arg->offsets[0], arg->pixel_format, &arg->fb_id));
}

/* Who may change the display also gets a new handle for the buffer. */
static int
kms_get_fb(struct kms_client *client, struct kms_fb_cmd *arg)
{
	struct kms_fb *fb;

	fb = kms_fb_find(client->sc, arg->fb_id);
	if (fb == NULL)
		return (ENOENT);
	arg->width = fb->width;
	arg->height = fb->height;
	arg->pitch = fb->pitch;
	arg->bpp = KMS_BYTES * NBBY;
	arg->depth = fb->depth;
	arg->handle = 0;
	if (client->sc->master != client)
		return (0);
	if (client->nbos >= KMS_MAX_HANDLES)
		return (ENOMEM);
	client->nbos++;
	fb->bo->refs++;
	arg->handle = v3d_handle_alloc(&client->handles, fb->bo);
	return (0);
}

static int
kms_rm_fb(struct kms_client *client, uint32_t id)
{
	struct kms_softc *sc;
	struct kms_fb *fb;

	sc = client->sc;
	fb = kms_fb_find(sc, id);
	if (fb == NULL || fb->client != client)
		return (ENOENT);
	fb->refs++;
	if (sc->next == fb)
		kms_wait_idle(sc);
	if (sc->fb == fb)
		kms_off(sc);
	/* Another thread may have removed it meanwhile. */
	if (fb->client != NULL)
		kms_fb_unlink(sc, fb);
	kms_fb_put(sc, fb);
	return (0);
}

static int
kms_wait_vblank(struct kms_client *client, union kms_wait_vblank *arg)
{
	struct kms_queued *q;
	struct kms_softc *sc;
	struct timeval tv;
	uint32_t seq, target, type;
	int error;

	sc = client->sc;
	type = arg->request.type;
	if ((type & ~(KMS_VBLANK_RELATIVE | KMS_VBLANK_EVENT |
	    KMS_VBLANK_NEXTONMISS)) != 0 || sc->fb == NULL)
		return (EINVAL);
	seq = kms_seq(sc);
	target = arg->request.sequence;
	if ((type & KMS_VBLANK_RELATIVE) != 0)
		target += seq;
	if ((type & KMS_VBLANK_NEXTONMISS) != 0 &&
	    (int32_t)(seq - target) >= 0)
		target = seq + 1;

	if ((type & KMS_VBLANK_EVENT) != 0) {
		q = kms_event_alloc(client, KMS_EVENT_VBLANK,
		    arg->request.signal);
		if (q == NULL)
			return (ENOMEM);
		q->target = target;
		if ((int32_t)(seq - target) >= 0)
			kms_event_send(sc, q, seq);
		else {
			TAILQ_INSERT_TAIL(&sc->waits, q, link);
			wakeup(&sc->worker);
		}
		arg->reply.sequence = target;
		return (0);
	}

	error = 0;
	while ((int32_t)(seq - target) < 0 && error == 0) {
		if (sc->hw_on) {
			/* The worker waits for the interrupt. */
			sc->vbl_waiters++;
			wakeup(&sc->worker);
			error = sx_sleep(&sc->waits, &sc->lock, PCATCH,
			    "kmswvb", hz);
			sc->vbl_waiters--;
		} else
			error = kms_sleep_until(&sc->waits, sc, PCATCH,
			    "kmswvb", sc->start + (seq + 1) * KMS_PERIOD);
		if (error == EWOULDBLOCK)
			error = 0;
		seq = kms_seq(sc);
	}
	tv = sbttotv(kms_seq_time(sc, seq));
	arg->reply.type = type;
	arg->reply.sequence = seq;
	arg->reply.tv_sec = tv.tv_sec;
	arg->reply.tv_usec = tv.tv_usec;
	return (error);
}

/* The master is the first one that opens the device. */
static int
kms_set_master(struct kms_client *client, bool set)
{
	struct kms_softc *sc;

	sc = client->sc;
	if (set) {
		if (sc->master != NULL && sc->master != client)
			return (EBUSY);
		sc->master = client;
		return (0);
	}
	if (sc->master != client)
		return (EINVAL);
	/* The next master has to set up the display again. */
	kms_off(sc);
	if (sc->master == client)
		sc->master = NULL;
	return (0);
}

static int
kms_ioctl_locked(struct kms_client *client, u_long cmd, caddr_t data)
{
	struct kms_connector_set_property *cprop;
	struct kms_obj_set_property *oprop;
	struct kms_client_cap *cap;
	struct kms_softc *sc;

	sc = client->sc;
	switch (cmd) {
	case KMS_GET_MAGIC:
		/* Who may open the device is trusted. */
		((struct kms_auth *)data)->magic = 1;
		return (0);
	case KMS_AUTH_MAGIC:
		if (sc->master != client)
			return (EACCES);
		return (((struct kms_auth *)data)->magic == 1 ? 0 : EINVAL);
	case KMS_SET_CLIENT_CAP:
		cap = (struct kms_client_cap *)data;
		if (cap->cap != KMS_CLIENT_CAP_UNIVERSAL_PLANES)
			return (EOPNOTSUPP);
		if (cap->value > 1)
			return (EINVAL);
		client->planes = cap->value != 0;
		return (0);
	case KMS_SET_MASTER:
		return (kms_set_master(client, true));
	case KMS_DROP_MASTER:
		return (kms_set_master(client, false));
	case KMS_WAIT_VBLANK:
		return (kms_wait_vblank(client,
		    (union kms_wait_vblank *)data));
	case KMS_GETRESOURCES:
		return (kms_get_resources(client,
		    (struct kms_resources *)data));
	case KMS_GETCRTC:
		return (kms_get_crtc(sc, (struct kms_crtc *)data));
	case KMS_SETCRTC:
		return (kms_set_crtc(client, (struct kms_crtc *)data));
	case KMS_CURSOR:
		return (kms_set_cursor(client, (struct kms_cursor *)data));
	case KMS_CURSOR2:
		return (kms_set_cursor(client,
		    &((struct kms_cursor2 *)data)->cursor));
	case KMS_GETENCODER:
		return (kms_get_encoder(sc, (struct kms_encoder *)data));
	case KMS_GETCONNECTOR:
		return (kms_get_connector(sc, (struct kms_connector *)data));
	case KMS_GETPROPERTY:
		return (kms_get_property((struct kms_get_property *)data));
	case KMS_GETPROPBLOB:
		return (kms_get_blob(sc, (struct kms_get_blob *)data));
	case KMS_SETPROPERTY:
		cprop = (struct kms_connector_set_property *)data;
		return (kms_set_property(client, cprop->connector_id,
		    cprop->prop_id, cprop->value));
	case KMS_OBJ_GETPROPERTIES:
		return (kms_obj_get_properties(sc,
		    (struct kms_obj_get_properties *)data));
	case KMS_OBJ_SETPROPERTY:
		oprop = (struct kms_obj_set_property *)data;
		return (kms_set_property(client, oprop->obj_id, oprop->prop_id,
		    oprop->value));
	case KMS_ADDFB:
		return (kms_add_fb1(client, (struct kms_fb_cmd *)data));
	case KMS_ADDFB2:
		return (kms_add_fb2(client, (struct kms_fb_cmd2 *)data));
	case KMS_GETFB:
		return (kms_get_fb(client, (struct kms_fb_cmd *)data));
	case KMS_RMFB:
		return (kms_rm_fb(client, *(uint32_t *)data));
	case KMS_PAGE_FLIP:
		return (kms_page_flip(client, (struct kms_page_flip *)data));
	case KMS_DIRTYFB:
		return (kms_dirty(client, (struct kms_dirty *)data));
	case KMS_GETPLANERESOURCES:
		return (kms_get_planes(client,
		    (struct kms_plane_resources *)data));
	case KMS_GETPLANE:
		return (kms_get_plane(sc, (struct kms_plane *)data));
	default:
		return (EINVAL);
	}
}

/* EAGAIN must not be returned: libdrm repeats the request until it ends. */
static int
kms_ioctl(struct cdev *cdev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct kms_map_dumb *map;
	struct kms_client *client;
	struct kms_softc *sc;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	sc = client->sc;
	switch (cmd) {
	case FIONBIO:
	case FIOASYNC:
		return (0);
	case V3D_DRM_VERSION:
		return (kms_version((struct v3d_drm_version *)data));
	case V3D_DRM_GET_CAP:
		return (kms_get_cap((struct v3d_drm_get_cap *)data));
	case V3D_DRM_GEM_CLOSE:
		return (kms_close_handle(client,
		    ((struct v3d_drm_gem_close *)data)->handle));
	case V3D_DRM_PRIME_TO_FD:
		return (kms_prime_to_fd(client,
		    (struct v3d_drm_prime_handle *)data, td));
	case V3D_DRM_PRIME_FROM_FD:
		return (kms_prime_from_fd(client,
		    (struct v3d_drm_prime_handle *)data, td));
	case KMS_CREATE_DUMB:
		return (kms_create_dumb(client,
		    (struct kms_create_dumb *)data));
	case KMS_DESTROY_DUMB:
		return (kms_close_handle(client,
		    ((struct kms_destroy_dumb *)data)->handle));
	case KMS_MAP_DUMB:
		map = (struct kms_map_dumb *)data;
		map->offset = (uint64_t)map->handle << 32;
		sx_xlock(&sc->lock);
		if (v3d_handle_find(&client->handles, map->handle) == NULL)
			error = ENOENT;
		sx_xunlock(&sc->lock);
		return (error);
	default:
		sx_xlock(&sc->lock);
		error = kms_ioctl_locked(client, cmd, data);
		sx_xunlock(&sc->lock);
		return (error);
	}
}

static int
kms_mmap_single(struct cdev *cdev, vm_ooffset_t *offset, vm_size_t size,
    struct vm_object **objp, int nprot)
{
	struct kms_client *client;
	struct kms_softc *sc;
	struct kms_bo *bo;
	uint64_t len, start;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	if ((nprot & VM_PROT_EXECUTE) != 0)
		return (EACCES);
	if (*offset < 0)
		return (EINVAL);

	sc = client->sc;
	start = (uint32_t)*offset;
	sx_xlock(&sc->lock);
	bo = v3d_handle_find(&client->handles, *offset >> 32);
	len = bo != NULL ? ptoa((uint64_t)bo->npages) : 0;
	if (start >= len || size > len - start)
		error = EINVAL;
	else {
		*objp = v3d_dmabuf_object(bo->db);
		vm_object_reference(*objp);
		*offset = start;
	}
	sx_xunlock(&sc->lock);
	return (error);
}

/* Returns as many whole events as fit. */
static int
kms_read(struct cdev *cdev, struct uio *uio, int ioflag)
{
	struct kms_client *client;
	struct kms_softc *sc;
	struct kms_queued *q;
	bool some;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	sc = client->sc;
	some = false;
	while (error == 0 && uio->uio_resid >= sizeof(q->event)) {
		mtx_lock(&sc->event_mtx);
		while ((q = TAILQ_FIRST(&client->events)) == NULL && !some &&
		    error == 0) {
			if ((ioflag & O_NONBLOCK) != 0)
				error = EWOULDBLOCK;
			else
				error = msleep(&client->events, &sc->event_mtx,
				    PCATCH, "kmsrd", 0);
		}
		if (q != NULL) {
			TAILQ_REMOVE(&client->events, q, link);
			client->nevents--;
		}
		mtx_unlock(&sc->event_mtx);
		if (q == NULL)
			break;
		error = uiomove(&q->event, sizeof(q->event), uio);
		free(q, M_KMS);
		some = true;
	}
	return (error);
}

static int
kms_poll(struct cdev *cdev, int events, struct thread *td)
{
	struct kms_client *client;
	struct kms_softc *sc;
	int revents;

	if (devfs_get_cdevpriv((void **)&client) != 0)
		return (POLLHUP);
	sc = client->sc;
	revents = 0;
	mtx_lock(&sc->event_mtx);
	if (!TAILQ_EMPTY(&client->events))
		revents = events & (POLLIN | POLLRDNORM);
	else if ((events & (POLLIN | POLLRDNORM)) != 0)
		selrecord(td, &client->sel);
	mtx_unlock(&sc->event_mtx);
	return (revents);
}

static void
kms_filt_detach(struct knote *kn)
{
	struct kms_client *client;

	client = kn->kn_hook;
	knlist_remove(&client->sel.si_note, kn, 0);
}

static int
kms_filt_event(struct knote *kn, long hint)
{
	struct kms_client *client;

	client = kn->kn_hook;
	mtx_assert(&client->sc->event_mtx, MA_OWNED);
	kn->kn_data = TAILQ_EMPTY(&client->events) ? 0 :
	    sizeof(struct kms_event);
	return (kn->kn_data != 0);
}

static const struct filterops kms_filterops = {
	.f_isfd =	1,
	.f_detach =	kms_filt_detach,
	.f_event =	kms_filt_event,
	.f_copy =	knote_triv_copy,
};

static int
kms_kqfilter(struct cdev *cdev, struct knote *kn)
{
	struct kms_client *client;
	int error;

	error = devfs_get_cdevpriv((void **)&client);
	if (error != 0)
		return (error);
	if (kn->kn_filter != EVFILT_READ)
		return (EINVAL);
	kn->kn_fop = &kms_filterops;
	kn->kn_hook = client;
	knlist_add(&client->sel.si_note, kn, 0);
	return (0);
}

/* The last close of the file */
static void
kms_client_dtor(void *arg)
{
	struct kms_queued *q, *qtmp;
	struct kms_client *client;
	struct kms_fb *fb, *ftmp;
	struct kms_softc *sc;
	uint32_t i;

	client = arg;
	sc = client->sc;
	sx_xlock(&sc->lock);
	/* The next image may be from this file, or have an event for it. */
	kms_wait_idle(sc);
	if (sc->master == client ||
	    (sc->fb != NULL && sc->fb->client == client))
		kms_off(sc);
	if (sc->master == client)
		sc->master = NULL;
	TAILQ_FOREACH_SAFE(q, &sc->waits, link, qtmp) {
		if (q->client == client) {
			TAILQ_REMOVE(&sc->waits, q, link);
			free(q, M_KMS);
		}
	}
	TAILQ_FOREACH_SAFE(fb, &sc->fbs, link, ftmp) {
		if (fb->client == client)
			kms_fb_unlink(sc, fb);
	}
	for (i = 0; i < client->handles.size; i++) {
		if (client->handles.table[i] != NULL)
			kms_bo_put(sc, client->handles.table[i]);
	}
	sc->nclients--;
	sx_xunlock(&sc->lock);

	while ((q = TAILQ_FIRST(&client->events)) != NULL) {
		TAILQ_REMOVE(&client->events, q, link);
		free(q, M_KMS);
	}
	seldrain(&client->sel);
	knlist_clear(&client->sel.si_note, 0);
	knlist_destroy(&client->sel.si_note);
	v3d_handles_free(&client->handles);
	free(client, M_KMS);
}

static int
kms_open(struct cdev *cdev, int oflags, int devtype, struct thread *td)
{
	struct kms_client *client;
	struct kms_softc *sc;
	int error;

	if ((oflags & (FREAD | FWRITE)) != (FREAD | FWRITE))
		return (EACCES);
	sc = cdev->si_drv1;
	client = malloc(sizeof(*client), M_KMS, M_WAITOK | M_ZERO);
	client->sc = sc;
	TAILQ_INIT(&client->events);
	knlist_init_mtx(&client->sel.si_note, &sc->event_mtx);
	sx_xlock(&sc->lock);
	error = sc->dying ? ENXIO : 0;
	if (error == 0) {
		sc->nclients++;
		if (sc->master == NULL)
			sc->master = client;
	}
	sx_xunlock(&sc->lock);
	if (error != 0) {
		knlist_destroy(&client->sel.si_note);
		free(client, M_KMS);
		return (error);
	}
	error = devfs_set_cdevpriv(client, kms_client_dtor);
	if (error != 0)
		kms_client_dtor(client);
	return (error);
}

static struct cdevsw kms_cdevsw = {
	.d_version =	D_VERSION,
	.d_open =	kms_open,
	.d_read =	kms_read,
	.d_ioctl =	kms_ioctl,
	.d_poll =	kms_poll,
	.d_kqfilter =	kms_kqfilter,
	.d_mmap_single = kms_mmap_single,
	.d_name =	"rpi_kms",
};

/*
 * Module
 */

/* The firmware does not tell the timing, so this is a common one. */
static void
kms_mode_init(struct kms_softc *sc)
{
	struct kms_mode *mode;

	mode = &sc->mode;
	mode->hdisplay = sc->width;
	mode->hsync_start = mode->hdisplay + 48;
	mode->hsync_end = mode->hsync_start + 32;
	mode->htotal = mode->hsync_end + 80;
	mode->vdisplay = sc->height;
	mode->vsync_start = mode->vdisplay + 3;
	mode->vsync_end = mode->vsync_start + 5;
	mode->vtotal = mode->vsync_end + 23;
	mode->clock = (uint32_t)mode->htotal * mode->vtotal * KMS_RATE / 1000;
	mode->vrefresh = KMS_RATE;
	mode->flags = KMS_MODE_NHSYNC | KMS_MODE_NVSYNC;
	mode->type = KMS_MODE_PREFERRED | KMS_MODE_DRIVER;
	snprintf(mode->name, sizeof(mode->name), "%ux%u", sc->width,
	    sc->height);
}

static int
kms_check_console(struct kms_softc *sc)
{
	struct fb_info *info;

	info = kms_console_info();
	if (info == NULL || info->fb_vbase == 0 || info->fb_pbase == 0) {
		printf("rpi_kms: the console has no framebuffer\n");
		return (ENXIO);
	}
	if (info->fb_bpp != 32 || info->fb_width <= 0 ||
	    info->fb_height <= 0 || info->fb_width > KMS_MAX_SIZE ||
	    info->fb_height > KMS_MAX_SIZE ||
	    info->fb_stride < info->fb_width * KMS_BYTES ||
	    (uint64_t)info->fb_stride * info->fb_height >
	    (uint64_t)info->fb_size) {
		printf("rpi_kms: %dx%d with %d bits is not supported\n",
		    info->fb_width, info->fb_height, info->fb_bpp);
		return (ENXIO);
	}
	if (info->fb_rgboffs.red == 16 && info->fb_rgboffs.green == 8 &&
	    info->fb_rgboffs.blue == 0) {
		sc->formats[0] = KMS_FOURCC('X', 'R', '2', '4');
		sc->formats[1] = KMS_FOURCC('A', 'R', '2', '4');
	} else if (info->fb_rgboffs.red == 0 && info->fb_rgboffs.green == 8 &&
	    info->fb_rgboffs.blue == 16) {
		sc->formats[0] = KMS_FOURCC('X', 'B', '2', '4');
		sc->formats[1] = KMS_FOURCC('A', 'B', '2', '4');
	} else {
		printf("rpi_kms: unknown order of the colors\n");
		return (ENXIO);
	}
	sc->info = info;
	sc->width = info->fb_width;
	sc->height = info->fb_height;
	return (0);
}

static int
kms_sysctl_front(SYSCTL_HANDLER_ARGS)
{
	struct kms_softc *sc;
	uint64_t addr;

	sc = arg1;
	sx_slock(&sc->lock);
	addr = kms_front(sc) == sc->screen ? sc->info->fb_pbase :
	    sc->second_pa;
	sx_sunlock(&sc->lock);
	return (sysctl_handle_64(oidp, &addr, 0, req));
}

/* Tells libdrm what the device is, see v3d(4). */
static void
kms_add_sysctls(struct kms_softc *sc)
{
	struct sysctl_oid *oid;
	char name[8];

	sysctl_ctx_init(&sc->sysctl_ctx);
	oid = SYSCTL_ADD_NODE(&sc->sysctl_ctx, SYSCTL_STATIC_CHILDREN(_hw),
	    OID_AUTO, "dri", CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, "DRI Graphics");
	snprintf(name, sizeof(name), "%d", KMS_MINOR);
	oid = SYSCTL_ADD_NODE(&sc->sysctl_ctx, SYSCTL_CHILDREN(oid), OID_AUTO,
	    name, CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, "Display device");
	SYSCTL_ADD_STRING(&sc->sysctl_ctx, SYSCTL_CHILDREN(oid), OID_AUTO,
	    "busid", CTLFLAG_RD, "platform:/rpi_kms", 0,
	    "Bus and name of the device");
	SYSCTL_ADD_STRING(&sc->sysctl_ctx, SYSCTL_CHILDREN(oid), OID_AUTO,
	    "compatible", CTLFLAG_RD, "freebsd,rpi-kms", 0,
	    "Compatible strings of the device");
	SYSCTL_ADD_PROC(&sc->sysctl_ctx, SYSCTL_STATIC_CHILDREN(_hw_rpi_kms),
	    OID_AUTO, "front", CTLTYPE_U64 | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    kms_sysctl_front, "QU",
	    "Address of the framebuffer that is displayed");
}

static int
kms_load(struct kms_softc *sc)
{
	struct make_dev_args args;
	int error;

	if (kms_enable == 0) {
		printf("rpi_kms: disabled, see hw.rpi_kms.enable\n");
		return (0);
	}
	error = kms_check_console(sc);
	if (error != 0)
		return (error);
	/*
	 * The mapping of the console can be that of device memory, which
	 * memset() and memcpy() must not be used with: it does not allow
	 * DC ZVA, nor accesses that are not aligned.
	 */
	sc->screen = pmap_mapdev_attr(sc->info->fb_pbase, sc->info->fb_size,
	    VM_MEMATTR_WRITE_COMBINING);
	if (sc->screen == NULL)
		return (ENOMEM);
	sc->backend = &kms_fb_backend_ops;
	kms_mode_init(sc);
	sx_init(&sc->lock, "rpi_kms");
	sx_init(&sc->mode_lock, "rpi_kms mode");
	mtx_init(&sc->event_mtx, "rpi_kms events", NULL, MTX_DEF);
	mtx_init(&sc->dma_mtx, "rpi_kms DMA", NULL, MTX_DEF);
	mtx_init(&sc->hw_mtx, "rpi_kms vblank", NULL, MTX_SPIN);
	kms_dma_init(sc);
	kms_display_init(sc);
	kms_hw_init(sc);
	TAILQ_INIT(&sc->fbs);
	TAILQ_INIT(&sc->waits);
	sc->start = sbinuptime();
	error = kproc_create(kms_worker, sc, &sc->worker, 0, 0, "rpi_kms");
	if (error != 0)
		goto fail;
	kms_add_sysctls(sc);
	kms_console_hook(sc);

	make_dev_args_init(&args);
	args.mda_flags = MAKEDEV_CHECKNAME | MAKEDEV_WAITOK;
	args.mda_devsw = &kms_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_WHEEL;
	args.mda_mode = 0600;
	args.mda_si_drv1 = sc;
	error = make_dev_s(&args, &sc->cdev, "dri/card%d", KMS_MINOR);
	if (error == 0) {
		printf("rpi_kms: %ux%u, copied to the framebuffer at %#jx\n",
		    sc->width, sc->height, (uintmax_t)sc->info->fb_pbase);
		kms_display_start(sc);
		return (0);
	}
	sc->cdev = NULL;
	kms_console_unhook(sc);
	sysctl_ctx_free(&sc->sysctl_ctx);
	sx_xlock(&sc->lock);
	sc->worker_stop = true;
	wakeup(&sc->worker);
	sx_sleep(sc->worker, &sc->lock, 0, "kmsend", 0);
	sx_xunlock(&sc->lock);
fail:
	printf("rpi_kms: cannot create the device: %d\n", error);
	kms_display_free(sc);
	kms_hw_free(sc);
	kms_dma_free(sc);
	mtx_destroy(&sc->hw_mtx);
	mtx_destroy(&sc->dma_mtx);
	mtx_destroy(&sc->event_mtx);
	sx_destroy(&sc->mode_lock);
	sx_destroy(&sc->lock);
	pmap_unmapdev(sc->screen, sc->info->fb_size);
	return (error);
}

static int
kms_unload(struct kms_softc *sc)
{
	if (sc->cdev == NULL)
		return (0);
	sx_xlock(&sc->lock);
	if (sc->nclients != 0) {
		sx_xunlock(&sc->lock);
		return (EBUSY);
	}
	sc->dying = true;
	sx_xunlock(&sc->lock);
	kms_display_free(sc);
	destroy_dev(sc->cdev);
	kms_console_unhook(sc);
	sysctl_ctx_free(&sc->sysctl_ctx);
	sx_xlock(&sc->lock);
	sc->worker_stop = true;
	wakeup(&sc->worker);
	/* It ends without the lock, and then wakes this up. */
	sx_sleep(sc->worker, &sc->lock, 0, "kmsend", 0);
	sx_xunlock(&sc->lock);
	kms_hw_free(sc);
	kms_dma_free(sc);
	mtx_destroy(&sc->hw_mtx);
	mtx_destroy(&sc->dma_mtx);
	mtx_destroy(&sc->event_mtx);
	sx_destroy(&sc->mode_lock);
	sx_destroy(&sc->lock);
	pmap_unmapdev(sc->screen, sc->info->fb_size);
	return (0);
}

/*
 * The device of a pixel valve.  This driver is unloaded before the rest, so it
 * takes the page flips with it.
 */
static int
kms_pv_probe(device_t dev)
{
	/* The node is disabled unless Linux shall use it. */
	if (!ofw_bus_is_compatible(dev, "brcm,bcm2712-pixelvalve0") &&
	    !ofw_bus_is_compatible(dev, "brcm,bcm2712-pixelvalve1"))
		return (ENXIO);
	device_set_desc(dev, "Pixel valve");
	device_quiet(dev);
	return (BUS_PROBE_DEFAULT);
}

static int
kms_pv_attach(device_t dev)
{
	struct kms_pv_softc *psc;
	int rid;

	psc = device_get_softc(dev);
	psc->port = ofw_bus_is_compatible(dev, "brcm,bcm2712-pixelvalve1");
	rid = 0;
	psc->mem = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	rid = 0;
	psc->irq = bus_alloc_resource_any(dev, SYS_RES_IRQ, &rid, RF_ACTIVE);
	if (psc->mem != NULL && psc->irq != NULL)
		return (0);
	device_printf(dev, "no registers or interrupt\n");
	if (psc->irq != NULL)
		bus_release_resource(dev, psc->irq);
	if (psc->mem != NULL)
		bus_release_resource(dev, psc->mem);
	return (ENXIO);
}

static int
kms_pv_detach(device_t dev)
{
	struct kms_pv_softc *psc;
	struct kms_softc *sc;
	bool busy;

	sc = &kms_softc;
	if (sc->second != NULL && sc->pv_dev == dev) {
		sx_xlock(&sc->lock);
		busy = sc->held;
		if (!busy)
			kms_hw_free(sc);
		sx_xunlock(&sc->lock);
		if (busy)
			return (EBUSY);
	}
	psc = device_get_softc(dev);
	bus_release_resource(dev, psc->irq);
	bus_release_resource(dev, psc->mem);
	return (0);
}

static device_method_t kms_pv_methods[] = {
	DEVMETHOD(device_probe,		kms_pv_probe),
	DEVMETHOD(device_attach,	kms_pv_attach),
	DEVMETHOD(device_detach,	kms_pv_detach),
	DEVMETHOD_END
};

static driver_t kms_pv_driver = {
	"rpi_kms_pv",
	kms_pv_methods,
	sizeof(struct kms_pv_softc)
};
DRIVER_MODULE(rpi_kms_pv, simplebus, kms_pv_driver, 0, 0);

static int
kms_quiesce(struct kms_softc *sc)
{
	bool busy;

	if (sc->cdev == NULL)
		return (0);
	sx_xlock(&sc->lock);
	busy = sc->nclients != 0;
	sx_xunlock(&sc->lock);
	return (busy ? EBUSY : 0);
}

static int
kms_modevent(module_t mod, int what, void *arg)
{
	switch (what) {
	case MOD_QUIESCE:
		return (kms_quiesce(&kms_softc));
	case MOD_LOAD:
		return (kms_load(&kms_softc));
	case MOD_UNLOAD:
		return (kms_unload(&kms_softc));
	default:
		return (EOPNOTSUPP);
	}
}

/* After the console and v3d(4), if this is not a module */
DEV_MODULE_ORDERED(rpi_kms, kms_modevent, NULL, SI_ORDER_ANY);
MODULE_VERSION(rpi_kms, 1);
MODULE_DEPEND(rpi_kms, v3d, 1, 1, 1);
MODULE_DEPEND(rpi_kms, bcm2712_dma40, 1, 1, 1);
