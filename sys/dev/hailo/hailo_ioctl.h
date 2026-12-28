/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Vanilla Hsu
 */

/*
 * Interface of /dev/hailo*, for the FreeBSD port of Hailo's library.  Numbers
 * and layouts are the ones of HailoRT 4.24.0, but Hailo's macros name the
 * direction from the view of the driver, here it is the one that ioctl(2)
 * needs.  There are no requests for dma-buf, for buffers of the driver and for
 * time stamps.
 */

#ifndef _DEV_HAILO_HAILO_IOCTL_H_
#define	_DEV_HAILO_HAILO_IOCTL_H_

#include <sys/types.h>
#include <sys/ioccom.h>

/* The library insists on a driver of its own version. */
#define	HAILO_IF_MAJOR		4
#define	HAILO_IF_MINOR		24
#define	HAILO_IF_REVISION	0

#define	HAILO_IF_MSG_MAX	1500
#define	HAILO_IF_LOG_MAX	512

struct hailo_if_properties {
	uint16_t	desc_max_page_size;
	uint32_t	board_type;		/* 0: Hailo-8 */
	uint32_t	allocation_mode;	/* 0: buffers of the program */
	uint32_t	dma_type;		/* 0: PCI Express */
	uint64_t	dma_engines;
	uint8_t		fw_loaded;
} __packed;

struct hailo_if_version {
	uint32_t	major;
	uint32_t	minor;
	uint32_t	revision;
} __packed;

/* The messages start with the opcode and with the status. */
struct hailo_if_control {
	uint32_t	request_len;
	uint8_t		request[HAILO_IF_MSG_MAX + 4];
	uint32_t	response_len;
	uint8_t		response[HAILO_IF_MSG_MAX + 8];
} __packed;

struct hailo_if_notification {
	uint64_t	len;
	uint8_t		data[HAILO_IF_MSG_MAX];
} __packed;

struct hailo_if_log {
	uint8_t		app_cpu;		/* 0: the core CPU */
	uint64_t	size;			/* Wanted */
	uint8_t		data[HAILO_IF_LOG_MAX];
	uint64_t	len;			/* Read */
} __packed;

/*
 * DMA.  There are 32 channels, 0 to 15 go to the chip, 16 to 31 come from it.
 * One open file at a time can use them.
 */
#define	HAILO_IF_ENGINES	3		/* The Hailo-8 has one */
#define	HAILO_IF_CHANNELS	32
#define	HAILO_IF_BUFFERS	8

struct hailo_if_enable {
	uint32_t	channels[HAILO_IF_ENGINES];
	uint8_t		timestamps;		/* Has to be 0 */
} __packed;

struct hailo_if_disable {
	uint32_t	channels[HAILO_IF_ENGINES];
} __packed;

struct hailo_if_channel {
	uint8_t		engine;
	uint8_t		channel;
	uint8_t		done;			/* Transfers, or: */
#define	HAILO_IF_CHANNEL_ERROR		0xfe
#define	HAILO_IF_CHANNEL_INACTIVE	0xff
} __packed;

struct hailo_if_wait {
	uint32_t	channels[HAILO_IF_ENGINES];
	uint8_t		count;			/* 0: one is not enabled */
	struct hailo_if_channel data[HAILO_IF_ENGINES * HAILO_IF_CHANNELS];
} __packed;

/*
 * While a transfer from the chip runs, every page that it touches belongs to the
 * chip: what the program writes next to it in the same page can be lost.
 */
struct hailo_if_map {
	uint64_t	addr;			/* Start of a page */
	uint64_t	size;
	uint32_t	direction;
#define	HAILO_IF_BOTH		0
#define	HAILO_IF_TO_CHIP	1
#define	HAILO_IF_FROM_CHIP	2
	uint32_t	type;			/* 0: memory of the program */
	uint64_t	allocated;		/* Not used */
	uint64_t	handle;			/* Result */
} __packed;

struct hailo_if_handle {
	uint64_t	handle;
} __packed;

struct hailo_if_sync {
	uint64_t	handle;
	uint32_t	type;
#define	HAILO_IF_SYNC_CPU	0
#define	HAILO_IF_SYNC_CHIP	1
	uint64_t	offset;
	uint64_t	size;
} __packed;

struct hailo_if_list {
	uint64_t	count;			/* Descriptors */
	uint16_t	page_size;		/* Of a descriptor */
	uint8_t		circular;
	uint64_t	handle;			/* Result */
} __packed;

/* Who gets an interrupt */
#define	HAILO_IF_INT_CHIP	0x1
#define	HAILO_IF_INT_HOST	0x2

/* "batch" times "size" bytes, each time from a new descriptor on */
struct hailo_if_program {
	uint64_t	buffer;
	uint64_t	size;
	uint64_t	offset;			/* Not used without "bind" */
	uint32_t	batch;
	uint64_t	list;
	uint8_t		channel;
	uint32_t	start;			/* Descriptor */
	uint8_t		bind;			/* 0: only size, interrupts */
	uint32_t	last_int;
	uint8_t		debug;
	uint32_t	stride;			/* 0: the page size */
} __packed;

struct hailo_if_buffer {
	uint32_t	type;			/* 0: address in a mapping */
	uint64_t	addr;
	uint32_t	size;
} __packed;

struct hailo_if_launch {
	uint8_t		engine;
	uint8_t		channel;
	uint64_t	list;
	uint32_t	start;			/* Descriptor */
	uint8_t		bind;
	uint8_t		count;
	struct hailo_if_buffer buffer[HAILO_IF_BUFFERS];
	uint32_t	first_int;
	uint32_t	last_int;
	uint8_t		debug;
} __packed;

#define	HAILO_IOC_PROPERTIES	_IOR('g', 1, struct hailo_if_properties)
#define	HAILO_IOC_VERSION	_IOR('g', 2, struct hailo_if_version)
#define	HAILO_IOC_CONTROL	_IOWR('n', 0, struct hailo_if_control)
/* Waits for the next one.  ECANCELED after HAILO_IOC_NOTIFY_OFF. */
#define	HAILO_IOC_NOTIFY	_IOR('n', 1, struct hailo_if_notification)
#define	HAILO_IOC_NOTIFY_OFF	_IO('n', 2)
#define	HAILO_IOC_LOG		_IOWR('n', 3, struct hailo_if_log)
#define	HAILO_IOC_ENABLE	_IOW('v', 0, struct hailo_if_enable)
#define	HAILO_IOC_DISABLE	_IOW('v', 1, struct hailo_if_disable)
#define	HAILO_IOC_WAIT		_IOWR('v', 2, struct hailo_if_wait)
#define	HAILO_IOC_MAP		_IOWR('v', 4, struct hailo_if_map)
#define	HAILO_IOC_UNMAP		_IOW('v', 5, struct hailo_if_handle)
#define	HAILO_IOC_SYNC		_IOW('v', 6, struct hailo_if_sync)
#define	HAILO_IOC_LIST		_IOWR('v', 7, struct hailo_if_list)
#define	HAILO_IOC_LIST_FREE	_IOW('v', 8, struct hailo_if_handle)
#define	HAILO_IOC_PROGRAM	_IOW('v', 9, struct hailo_if_program)
/* Result: 0, or 1 if another open file uses the DMA */
#define	HAILO_IOC_USE		_IOR('v', 12, uint8_t)
#define	HAILO_IOC_LAUNCH	_IOW('v', 15, struct hailo_if_launch)

#endif /* _DEV_HAILO_HAILO_IOCTL_H_ */
