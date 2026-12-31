/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Vanilla Hsu
 */

/*
 * Registers, firmware file and control messages of the Hailo-8.  There is no
 * public data sheet.  The values were read from Hailo's Linux driver, release
 * 4.24.0 (github.com/hailo-ai/hailort-drivers, branch hailo8); no code was
 * taken from it.  All values are little endian.
 */

#ifndef _DEV_HAILO_HAILOREG_H_
#define	_DEV_HAILO_HAILOREG_H_

#define	HAILO_VENDOR		0x1e60
#define	HAILO_DEVICE_HAILO8	0x2864

/* BAR 0: PCIe bridge of the chip */
#define	HAILO_BRIDGE_ID		0x0098	/* Vendor and device ID */
#define	HAILO_BRIDGE_IMASK	0x0188
#define	HAILO_BRIDGE_ISTATUS	0x018c	/* Write 1 to clear */
#define	 HAILO_INT_SW(status)	((status) >> 24)
#define	 HAILO_INT_SW_ALL	0xff000000u
#define	 HAILO_INT_DMA_IN	0x000000ffu	/* See HAILO_BRIDGE_DMA_IN */
#define	 HAILO_INT_DMA_OUT	0x0000ff00u	/* See HAILO_BRIDGE_DMA_OUT */
/* Channels with an interrupt, a bit for each.  Write 1 to clear. */
#define	HAILO_BRIDGE_DMA_IN	0x0400	/* Channels to the chip */
#define	HAILO_BRIDGE_DMA_OUT	0x0500	/* Channels from the chip */

/*
 * Window 0 shows 4 KB of the chip's address space at the start of BAR 4.  The
 * firmware uses it as well: it moves it to its control area when it runs.
 */
#define	HAILO_WIN0_PARAM	0x0700
#define	HAILO_WIN0_SRC		0x0704
#define	HAILO_WIN0_ADDR_LO	0x0708
#define	HAILO_WIN0_ADDR_HI	0x070c
#define	HAILO_WIN0_TARGET	0x0710
#define	 HAILO_WIN_PARAM_4K	0x17
#define	 HAILO_WIN_TARGET_CHIP	6
#define	HAILO_WIN_SIZE		0x1000u
#define	HAILO_BRIDGE_MINSIZE	0x0714

/*
 * BAR 2: DMA engine.  The first half of the channels goes to the chip, the
 * other half comes from it.  Each has registers for both sides.  The firmware
 * starts and stops the channels, only the number of descriptors that are ready
 * is for the host.  Access with 32 bits.
 */
#define	HAILO_CHANNELS		32
#define	HAILO_CHANNELS_IN	16
#define	HAILO_CHANNEL_HOST(ch)	\
    (((ch) << 5) + ((ch) < HAILO_CHANNELS_IN ? 0 : 0x10))
/* The side of the chip */
#define	HAILO_CHANNEL_CHIP(ch)	(HAILO_CHANNEL_HOST(ch) ^ 0x10)
#define	HAILO_CHANNEL_CONTROL	0x0	/* Control (8 bit), ready (upper 16) */
#define	 HAILO_CHANNEL_ACTIVE	0x00000001u
#define	 HAILO_CHANNEL_PAUSE	0x00000002u	/* Stopped: this alone */
/* Entries of the list as the counts show them: 0 is 65536 */
#define	 HAILO_CHANNEL_SIZE(v)	((1u << ((v) >> 11 & 0x1f)) & 0xfffe)
#define	 HAILO_CHANNEL_READY(v)	((v) >> 16)
#define	 HAILO_CHANNEL_READY_S	16
#define	HAILO_CHANNEL_DONE	0x4	/* Done (16 bit), started (upper 16) */
#define	HAILO_CHANNEL_ERROR	0x8	/* 8 bit */
#define	HAILO_VDMA_MINSIZE	0x400

/* Descriptor of the DMA engine */
struct hailo_desc {
	uint32_t	control;	/* Flags, size */
#define	HAILO_DESC_STATUS	0x01	/* Write the status */
#define	HAILO_DESC_VALID	0x02
#define	HAILO_DESC_INT_DONE	0x04
#define	HAILO_DESC_INT_ERR	0x08
#define	HAILO_DESC_INT_CHIP	0x10
#define	HAILO_DESC_INT_HOST	0x20
#define	HAILO_DESC_SIZE_S	8
	uint32_t	addr_lo;	/* Multiple of 64, below: 0 */
	uint32_t	addr_hi;
	uint32_t	status;
#define	HAILO_DESC_ST_DONE	0x01
#define	HAILO_DESC_ST_ERROR	0x02
};
#define	HAILO_DESC_MAX		65536u	/* In a list */
#define	HAILO_DESC_PAGE_MIN	64
#define	HAILO_DESC_PAGE_MAX	4096
#define	HAILO_LIST_ALIGN	0x10000

/* BAR 4, while the firmware runs */
#define	HAILO_FW_REQUEST	0x0000	/* Length, then the message */
#define	HAILO_FW_RESPONSE	0x0640	/* Length, then the message */
#define	HAILO_FW_NOTIFY		0x0c80	/* In use (16 bit), length (16 bit) */
#define	 HAILO_FW_NOTIFY_INUSE	0x0000ffffu
#define	 HAILO_FW_NOTIFY_LEN(v)	((v) >> 16)
#define	HAILO_FW_DOORBELL	0x1684
#define	 HAILO_BELL_APP_CPU	0x1	/* Control message */
#define	 HAILO_BELL_CORE_CPU	0x2	/* Control message */
#define	 HAILO_BELL_HOST_DOWN	0x4	/* Stop all DMA */
#define	 HAILO_BELL_SOFT_RESET	0x8
/* Logs, ring buffers: offset of the reader, offset of the writer, data */
#define	HAILO_FW_LOG_APP	0x2000
#define	HAILO_FW_LOG_CORE	0x3000
#define	HAILO_LOG_HOST		0
#define	HAILO_LOG_CHIP		4
#define	HAILO_LOG_DATA		8
#define	HAILO_LOG_SIZE		(0x1000 - HAILO_LOG_DATA)
#define	HAILO_FW_MINSIZE	0x4000

/* Software interrupts.  The boot code and the firmware use them differently. */
#define	HAILO_BOOT_INT_RESET	0x1	/* Soft reset is done */
#define	HAILO_BOOT_INT_RUNNING	0x2	/* The firmware has started */
#define	HAILO_FW_INT_NOTIFY	0x2
#define	HAILO_FW_INT_CONTROL	0x4	/* The response is there */
#define	HAILO_FW_INT_DOWN	0x8	/* All DMA has stopped */

/* Addresses in the chip */
#define	HAILO_ADDR_APP_CODE	0x00060000
#define	HAILO_ADDR_CORE_HEADER	0x000a0000
#define	HAILO_ADDR_CORE_CODE	0x000c0000
#define	HAILO_ADDR_BOOT_STATUS	0x000e0000
#define	 HAILO_BOOT_WAITING	1	/* Boot code waits for the firmware */
#define	HAILO_ADDR_APP_HEADER	0x000e0030
#define	HAILO_ADDR_KEY_CERT	0x000e0048
#define	HAILO_ADDR_CONTENT_CERT	0x000e0390
#define	HAILO_ADDR_BOOT_START	0x000e0980
#define	HAILO_ADDR_CONTROL	0x60000000

/*
 * Firmware file: header and code for the application CPU, two certificates,
 * header and code for the core CPU.
 */
#define	HAILO_FW_MAXSIZE	0x50000
#define	HAILO_FW_MAGIC		0x1dd89de0
#define	HAILO_FW_CODE_MIN	80
/* Older firmware has a checksum in front of every control message. */
#define	HAILO_FW_MAJOR_MIN	4
#define	HAILO_FW_MINOR_MIN	24
#define	HAILO_FW_APP_CODE_MAX	0x40000
#define	HAILO_FW_CORE_CODE_MAX	0x20000
/* The space in the chip; the file format would allow 0x1000 for both. */
#define	HAILO_FW_KEY_MAX	(HAILO_ADDR_CONTENT_CERT - HAILO_ADDR_KEY_CERT)
#define	HAILO_FW_CONTENT_MAX	(HAILO_ADDR_BOOT_START - HAILO_ADDR_CONTENT_CERT)

struct hailo_fw_header {
	uint32_t	magic;
	uint32_t	header_version;		/* 0 */
	uint32_t	major;
	uint32_t	minor;
	uint32_t	revision;
	uint32_t	code_size;
} __packed;

struct hailo_fw_certs {
	uint32_t	key_size;
	uint32_t	content_size;
} __packed;

/* Control messages.  A request is the opcode and its parameters. */
#define	HAILO_OP_IDENTIFY	0
#define	HAILO_OP_POWER		9
#define	HAILO_OP_POWER_SET	10
#define	HAILO_OP_POWER_GET	11
#define	HAILO_OP_POWER_START	12
#define	HAILO_OP_POWER_STOP	13
#define	HAILO_OP_EXAMINE_CONFIG	18
#define	HAILO_OP_READ_CONFIG	19
#define	HAILO_OP_NETWORK_HEADER	32	/* For the core CPU */
#define	HAILO_OP_NETWORK_CONTEXT 33	/* For the core CPU */
#define	HAILO_OP_IDLE_TIME	35
#define	HAILO_OP_NETWORK_STATE	37	/* For the core CPU */
#define	HAILO_OP_APP_STATE	40
#define	HAILO_OP_CORE_IDENTIFY	42	/* For the core CPU */
#define	HAILO_OP_TEMPERATURE	46
#define	HAILO_OP_BOARD_CONFIG	47
#define	HAILO_OP_INFORMATION	51
#define	HAILO_OP_HEALTH		62
#define	HAILO_OP_THROTTLING	64
#define	HAILO_OP_OVERCURRENT	67
#define	HAILO_OP_CORE_STATE	68	/* For the core CPU */
#define	HAILO_OP_NETWORK_CLEAR	71	/* For the core CPU */
#define	HAILO_OP_NETWORK_CONSTS	72	/* For the core CPU */

#define	HAILO_MSG_MAXSIZE	1500

/* Announces a network.  The rest is for the firmware. */
struct hailo_network_header {
	uint32_t	opcode;
	uint8_t		unused1[11];
	uint32_t	host_list;	/* Address of actions in the host */
	uint8_t		unused2[12];
	uint8_t		channels;	/* Used below */
#define	HAILO_NETWORK_CHANNELS	4
	uint8_t		channel[HAILO_NETWORK_CHANNELS];
} __packed;

/* A part of a network: programs for the sequencer of the chip */
#define	HAILO_CONTEXT_LISTS	32
#define	HAILO_CONTEXT_DATA	976
struct hailo_network_context {
	uint32_t	opcode;
	uint8_t		lists;
	uint64_t	handle[HAILO_CONTEXT_LISTS];
	uint64_t	addr[HAILO_CONTEXT_LISTS];	/* From the driver */
	uint8_t		first;
	uint8_t		last;
	uint8_t		type;
	uint32_t	data_len;
	uint8_t		data[];
} __packed;

struct hailo_network_state {
	uint32_t	opcode;
	uint8_t		state;
#define	HAILO_NETWORK_RESET	0
#define	HAILO_NETWORK_ENABLED	1
	uint8_t		network;
#define	HAILO_NETWORK_NONE	0xff
	uint8_t		unused[4];
} __packed;

struct hailo_status {			/* Start of every response */
	uint32_t	major;		/* 0: no error */
	uint32_t	minor;
} __packed;

struct hailo_fw_version {
	uint32_t	major;
	uint32_t	minor;
	uint32_t	revision;	/* With flags, see below */
} __packed;

#define	HAILO_REV_NUMBER(rev)	((rev) & 0x07ffffff)
#define	HAILO_REV_CORE		0x08000000	/* For the core CPU */

struct hailo_identity {
	struct hailo_status	status;
	uint32_t	protocol;
	struct hailo_fw_version fw;
	uint32_t	logger;
	uint32_t	board_len;
	uint8_t		board[32];
	uint32_t	arch;
	uint32_t	serial_len;
	uint8_t		serial[16];
	uint32_t	part_len;
	uint8_t		part[16];
	uint32_t	product_len;
	uint8_t		product[42];
} __packed;

struct hailo_core_identity {
	struct hailo_status	status;
	struct hailo_fw_version fw;
} __packed;

struct hailo_temperature {
	struct hailo_status	status;
	uint32_t	sensor[2];	/* Degrees Celsius, IEEE 754 single */
	uint16_t	samples;
} __packed;

#endif /* _DEV_HAILO_HAILOREG_H_ */
