/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Vanilla Hsu
 */

#ifndef _DEV_HAILO_HAILOVAR_H_
#define	_DEV_HAILO_HAILOVAR_H_

struct hailo_channel;
struct hailo_file;

/* Lock order: lock, dma_lock, mtx. */
struct hailo_softc {
	device_t		dev;
	struct resource		*bridge;	/* BAR 0 */
	struct resource		*vdma;		/* BAR 2 */
	struct resource		*fw;		/* BAR 4 */
	struct resource		*irq;
	void			*ih;
	struct sysctl_ctx_list	sysctl_ctx;
	struct cdev		*cdev;

	struct sx		lock;		/* One operation at a time */
	bool			running;	/* The firmware answers */
	bool			polling;	/* No MSI: no bus mastering */
	uint32_t		mismatches;	/* Words that read back wrong */
	struct hailo_identity	id;
	struct hailo_fw_version	core;

	struct mtx		mtx;		/* Events and counters */
	bool			booting;	/* Meaning of the interrupts */
	bool			loading;	/* In hailo_load_firmware() */
	bool			detaching;
	bool			suspended;
	uint32_t		events;		/* Software interrupts */
	uint32_t		channel_events;	/* Channels with interrupts */
	u_int			interrupts;
	u_int			lost_msi;
	u_int			notifications;
	u_int			fw_timeouts;
	u_int			fw_errors;
	u_int			reset_count;
	u_int			opens;
	uint32_t		note_seq;	/* Changes with every new one */
	uint32_t		note_len;
	uint8_t			note[HAILO_IF_MSG_MAX];
	struct timeval		msg_time;	/* Limit for messages */
	int			msg_count;

	/* DMA, see hailo_dma.c */
	struct sx		dma_lock;
	bus_dma_tag_t		page_tag;	/* Pages of programs */
	bus_dmamap_t		spare_map;	/* Finished descriptors */
	bus_addr_t		spare_addr;	/* point to this page */
	void			*spare;
	uint16_t		max_page_size;	/* Of a descriptor */
	struct hailo_file	*owner;		/* May use DMA, also under mtx */
	uint64_t		last_handle;
	bool			used;		/* The chip may do DMA */
	bool			was_reset;	/* No network is active */
	bool			cleared;	/* No network is loaded */
	bool			lost;		/* DMA cannot be stopped */
	bool			reload;		/* Was reset, needs its firmware */
	uint32_t		enabled;	/* Channels, also under mtx */
	struct hailo_channel	*channels[HAILO_CHANNELS];
	LIST_HEAD(, hailo_buffer) buffers;
	LIST_HEAD(, hailo_list)	lists;
	LIST_HEAD(, hailo_orphan) orphans;
	u_long			pinned;		/* Pages */
	u_long			list_bytes;
	u_int			binding_count;
	u_int			buffer_count;	/* These three for sysctl */
	u_int			list_count;
	u_int			transfers;
	u_int			network_resets;
	u_int			forced_stops;
	u_int			channel_stops;
};

/* One open of the device */
struct hailo_file {
	struct hailo_softc	*sc;
	uint32_t		seen;		/* note_seq of the last one */
	bool			off;		/* Wants no notifications */
};

MALLOC_DECLARE(M_HAILO);
SYSCTL_DECL(_hw_hailo);

/* hailo.c */
void	hailo_arm(struct hailo_softc *, bool);
bool	hailo_collect(struct hailo_softc *);
bool	hailo_may_print(struct hailo_softc *);
int	hailo_network_reset(struct hailo_softc *);
bool	hailo_present(struct hailo_softc *);
int	hailo_soft_reset(struct hailo_softc *, bool);
int	hailo_wait(struct hailo_softc *, uint32_t, int, const char *);

/* hailo_dma.c */
int	hailo_dma_attach(struct hailo_softc *);
void	hailo_dma_detach(struct hailo_softc *);
bool	hailo_dma_close(struct hailo_file *);
void	hailo_dma_intr(struct hailo_softc *, uint32_t);
int	hailo_dma_ioctl(struct hailo_file *, u_long, caddr_t);
int	hailo_dma_request(struct hailo_file *, uint32_t, uint8_t *, uint32_t);
void	hailo_dma_response(struct hailo_softc *, uint32_t, uint8_t *, bool);
void	hailo_dma_sysctls(struct hailo_softc *, struct sysctl_oid_list *);

#endif /* _DEV_HAILO_HAILOVAR_H_ */
