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
 * The part of the DRM interface that rpi_kms(4) has in addition to what is in
 * v3d_drm.h.  Numbers, layouts and meanings are those of Linux.  Programs take
 * the definitions from libdrm, and not from this file.
 *
 * Requests that return arrays take the size of each array in its counter and
 * return the real number there.
 */

#ifndef _BCM2712_RPI_KMS_DRM_H_
#define	_BCM2712_RPI_KMS_DRM_H_

#include <sys/types.h>
#include <sys/ioccom.h>

/* More of v3d_drm_get_cap.cap */
#define	KMS_CAP_DUMB_BUFFER		0x01
#define	KMS_CAP_DUMB_PREFERRED_DEPTH	0x03
#define	KMS_CAP_DUMB_PREFER_SHADOW	0x04
#define	KMS_CAP_ASYNC_PAGE_FLIP		0x07
#define	KMS_CAP_CURSOR_WIDTH		0x08
#define	KMS_CAP_CURSOR_HEIGHT		0x09
#define	KMS_CAP_ADDFB2_MODIFIERS	0x10
#define	KMS_CAP_CRTC_IN_VBLANK_EVENT	0x12

struct kms_auth {
	uint32_t	magic;
};

struct kms_client_cap {
	uint64_t	cap;
#define	KMS_CLIENT_CAP_UNIVERSAL_PLANES	2
	uint64_t	value;
};

/* The time and the sequence number of a refresh */
union kms_wait_vblank {
	struct {
		uint32_t	type;
#define	KMS_VBLANK_RELATIVE	0x00000001
#define	KMS_VBLANK_EVENT	0x04000000
#define	KMS_VBLANK_NEXTONMISS	0x10000000
		uint32_t	sequence;
		uint64_t	signal;		/* User data of the event */
	} request;
	struct {
		uint32_t	type;
		uint32_t	sequence;
		int64_t		tv_sec;
		int64_t		tv_usec;
	} reply;
};

/* What read(2) returns */
struct kms_event {
	uint32_t	type;
#define	KMS_EVENT_VBLANK		1
#define	KMS_EVENT_FLIP_COMPLETE		2
	uint32_t	length;
	uint64_t	user_data;
	uint32_t	tv_sec;
	uint32_t	tv_usec;
	uint32_t	sequence;
	uint32_t	crtc_id;
};

struct kms_mode {
	uint32_t	clock;		/* kHz */
	uint16_t	hdisplay;
	uint16_t	hsync_start;
	uint16_t	hsync_end;
	uint16_t	htotal;
	uint16_t	hskew;
	uint16_t	vdisplay;
	uint16_t	vsync_start;
	uint16_t	vsync_end;
	uint16_t	vtotal;
	uint16_t	vscan;
	uint32_t	vrefresh;
	uint32_t	flags;
#define	KMS_MODE_PHSYNC		0x01
#define	KMS_MODE_NHSYNC		0x02
#define	KMS_MODE_PVSYNC		0x04
#define	KMS_MODE_NVSYNC		0x08
	uint32_t	type;
#define	KMS_MODE_PREFERRED	0x08
#define	KMS_MODE_DRIVER		0x40
	char		name[32];
};

struct kms_resources {
	uint64_t	fb_id_ptr;
	uint64_t	crtc_id_ptr;
	uint64_t	connector_id_ptr;
	uint64_t	encoder_id_ptr;
	uint32_t	count_fbs;
	uint32_t	count_crtcs;
	uint32_t	count_connectors;
	uint32_t	count_encoders;
	uint32_t	min_width;
	uint32_t	max_width;
	uint32_t	min_height;
	uint32_t	max_height;
};

struct kms_crtc {
	uint64_t	set_connectors_ptr;
	uint32_t	count_connectors;
	uint32_t	crtc_id;
	uint32_t	fb_id;		/* 0: off */
	uint32_t	x;		/* Position in the framebuffer */
	uint32_t	y;
	uint32_t	gamma_size;
	uint32_t	mode_valid;
	struct kms_mode	mode;
};

struct kms_cursor {
	uint32_t	flags;
#define	KMS_CURSOR_BO		0x01	/* Set or remove the image */
#define	KMS_CURSOR_MOVE		0x02
	uint32_t	crtc_id;
	int32_t		x;
	int32_t		y;
	uint32_t	width;
	uint32_t	height;
	uint32_t	handle;		/* 0: no cursor */
};

struct kms_cursor2 {
	struct kms_cursor	cursor;
	int32_t			hot_x;
	int32_t			hot_y;
};

struct kms_encoder {
	uint32_t	encoder_id;
	uint32_t	encoder_type;
#define	KMS_ENCODER_TMDS	2
	uint32_t	crtc_id;
	uint32_t	possible_crtcs;
	uint32_t	possible_clones;
};

struct kms_connector {
	uint64_t	encoders_ptr;
	uint64_t	modes_ptr;
	uint64_t	props_ptr;
	uint64_t	prop_values_ptr;
	uint32_t	count_modes;
	uint32_t	count_props;
	uint32_t	count_encoders;
	uint32_t	encoder_id;	/* The current one */
	uint32_t	connector_id;
	uint32_t	connector_type;
#define	KMS_CONNECTOR_HDMIA	11
	uint32_t	connector_type_id;
	uint32_t	connection;
#define	KMS_CONNECTED		1
#define	KMS_DISCONNECTED	2
	uint32_t	mm_width;
	uint32_t	mm_height;
	uint32_t	subpixel;
#define	KMS_SUBPIXEL_UNKNOWN	1
	uint32_t	pad;
};

struct kms_prop_enum {
	uint64_t	value;
	char		name[32];
};

struct kms_get_property {
	uint64_t	values_ptr;
	uint64_t	enum_blob_ptr;
	uint32_t	prop_id;
	uint32_t	flags;
#define	KMS_PROP_IMMUTABLE	0x04
#define	KMS_PROP_ENUM		0x08
#define	KMS_PROP_BLOB		0x10
	char		name[32];
	uint32_t	count_values;
	uint32_t	count_enum_blobs;
};

struct kms_get_blob {
	uint32_t	blob_id;
	uint32_t	length;		/* Nothing is copied if it is wrong. */
	uint64_t	data;
};

struct kms_connector_set_property {
	uint64_t	value;
	uint32_t	prop_id;
	uint32_t	connector_id;
};

struct kms_obj_get_properties {
	uint64_t	props_ptr;
	uint64_t	prop_values_ptr;
	uint32_t	count_props;
	uint32_t	obj_id;
	uint32_t	obj_type;	/* 0: any */
#define	KMS_OBJECT_CRTC		0xcccccccc
#define	KMS_OBJECT_CONNECTOR	0xc0c0c0c0
#define	KMS_OBJECT_PLANE	0xeeeeeeee
};

struct kms_obj_set_property {
	uint64_t	value;
	uint32_t	prop_id;
	uint32_t	obj_id;
	uint32_t	obj_type;
};

struct kms_plane_resources {
	uint64_t	plane_id_ptr;
	uint32_t	count_planes;
};

struct kms_plane {
	uint32_t	plane_id;
	uint32_t	crtc_id;
	uint32_t	fb_id;
	uint32_t	possible_crtcs;
	uint32_t	gamma_size;
	uint32_t	count_format_types;
	uint64_t	format_type_ptr;
};

struct kms_fb_cmd {
	uint32_t	fb_id;		/* Returned */
	uint32_t	width;
	uint32_t	height;
	uint32_t	pitch;
	uint32_t	bpp;
	uint32_t	depth;
	uint32_t	handle;
};

struct kms_fb_cmd2 {
	uint32_t	fb_id;		/* Returned */
	uint32_t	width;
	uint32_t	height;
	uint32_t	pixel_format;
	uint32_t	flags;
#define	KMS_FB_MODIFIERS	0x02
	uint32_t	handles[4];
	uint32_t	pitches[4];
	uint32_t	offsets[4];
	uint64_t	modifier[4];	/* Only 0, a linear image */
};

#define	KMS_FOURCC(a, b, c, d)						\
	((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 |	\
	(uint32_t)(d) << 24)

struct kms_clip {
	uint16_t	x1;
	uint16_t	y1;
	uint16_t	x2;
	uint16_t	y2;
};

struct kms_dirty {
	uint32_t	fb_id;
	uint32_t	flags;		/* 0 */
	uint32_t	color;
	uint32_t	num_clips;	/* 0: everything */
#define	KMS_DIRTY_MAX_CLIPS	256
	uint64_t	clips_ptr;
};

struct kms_page_flip {
	uint32_t	crtc_id;
	uint32_t	fb_id;
	uint32_t	flags;
#define	KMS_PAGE_FLIP_EVENT	0x01
	uint32_t	reserved;	/* 0 */
	uint64_t	user_data;
};

struct kms_create_dumb {
	uint32_t	height;
	uint32_t	width;
	uint32_t	bpp;
	uint32_t	flags;		/* 0 */
	uint32_t	handle;		/* The rest is returned. */
	uint32_t	pitch;
	uint64_t	size;
};

struct kms_map_dumb {
	uint32_t	handle;
	uint32_t	pad;
	uint64_t	offset;		/* Returned, for mmap(2) */
};

struct kms_destroy_dumb {
	uint32_t	handle;
};

#define	KMS_GET_MAGIC		_IOR('d', 0x02, struct kms_auth)
#define	KMS_SET_CLIENT_CAP	_IOW('d', 0x0d, struct kms_client_cap)
#define	KMS_AUTH_MAGIC		_IOW('d', 0x11, struct kms_auth)
#define	KMS_SET_MASTER		_IO('d', 0x1e)
#define	KMS_DROP_MASTER		_IO('d', 0x1f)
#define	KMS_WAIT_VBLANK		_IOWR('d', 0x3a, union kms_wait_vblank)
#define	KMS_GETRESOURCES	_IOWR('d', 0xa0, struct kms_resources)
#define	KMS_GETCRTC		_IOWR('d', 0xa1, struct kms_crtc)
#define	KMS_SETCRTC		_IOWR('d', 0xa2, struct kms_crtc)
#define	KMS_CURSOR		_IOWR('d', 0xa3, struct kms_cursor)
#define	KMS_GETENCODER		_IOWR('d', 0xa6, struct kms_encoder)
#define	KMS_GETCONNECTOR	_IOWR('d', 0xa7, struct kms_connector)
#define	KMS_GETPROPERTY		_IOWR('d', 0xaa, struct kms_get_property)
#define	KMS_SETPROPERTY							\
	_IOWR('d', 0xab, struct kms_connector_set_property)
#define	KMS_GETPROPBLOB		_IOWR('d', 0xac, struct kms_get_blob)
#define	KMS_GETFB		_IOWR('d', 0xad, struct kms_fb_cmd)
#define	KMS_ADDFB		_IOWR('d', 0xae, struct kms_fb_cmd)
#define	KMS_RMFB		_IOWR('d', 0xaf, unsigned int)
#define	KMS_PAGE_FLIP		_IOWR('d', 0xb0, struct kms_page_flip)
#define	KMS_DIRTYFB		_IOWR('d', 0xb1, struct kms_dirty)
#define	KMS_CREATE_DUMB		_IOWR('d', 0xb2, struct kms_create_dumb)
#define	KMS_MAP_DUMB		_IOWR('d', 0xb3, struct kms_map_dumb)
#define	KMS_DESTROY_DUMB	_IOWR('d', 0xb4, struct kms_destroy_dumb)
#define	KMS_GETPLANERESOURCES	_IOWR('d', 0xb5, struct kms_plane_resources)
#define	KMS_GETPLANE		_IOWR('d', 0xb6, struct kms_plane)
#define	KMS_ADDFB2		_IOWR('d', 0xb8, struct kms_fb_cmd2)
#define	KMS_OBJ_GETPROPERTIES						\
	_IOWR('d', 0xb9, struct kms_obj_get_properties)
#define	KMS_OBJ_SETPROPERTY	_IOWR('d', 0xba, struct kms_obj_set_property)
#define	KMS_CURSOR2		_IOWR('d', 0xbb, struct kms_cursor2)

#endif /* !_BCM2712_RPI_KMS_DRM_H_ */
