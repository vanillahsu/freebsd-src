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
 * Test of the display device rpi_kms(4).  Needs hw.rpi_kms.enable=1, and takes
 * the display from the console while it runs.  If v3d(4) has a render node, it
 * also tests buffers that both devices use.
 *
 * usage: kmstest [-m mode] [-s seconds] [card [render node]]
 *	-m	number of the mode, the default is 0
 *	-s	show a pattern for this time, instead of the tests
 */

#include <sys/param.h>
#include <sys/event.h>
#include <sys/fbio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arm64/broadcom/bcm2712/rpi_kms_drm.h>
#include <arm64/broadcom/bcm2712/v3d_drm.h>

#define	FLIPS		120
#define	MODES		8

struct image {
	uint32_t	handle;
	uint32_t	fb;
	uint32_t	pitch;
	size_t		size;
	uint32_t	*p;
};

static const char *card = "/dev/dri/card1";
static const char *node = "/dev/dri/renderD128";
static int failures;
static uint32_t crtc, connector;
static struct kms_mode mode;
static u_int mode_number;
static bool has_cursor;
static uint32_t format;
/* What the display shows, mapped through the console */
static volatile uint32_t *screen;
static size_t screen_stride, screen_size;
/* With page flips, this can also be another framebuffer. */
static uint64_t screen_front;
static uint32_t *screen_copy;

static void __printflike(2, 3)
check(bool ok, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("%s ", ok ? "PASS" : "FAIL");
	vprintf(fmt, ap);
	printf("\n");
	fflush(stdout);
	va_end(ap);
	if (!ok)
		failures++;
}

static int
dev_open(const char *path)
{
	int fd;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd == -1)
		err(1, "%s", path);
	return (fd);
}

/* 0 or the error */
static int
req(int fd, u_long cmd, void *arg)
{
	return (ioctl(fd, cmd, arg) == -1 ? errno : 0);
}

static int64_t
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec * INT64_C(1000000) + ts.tv_nsec / 1000);
}

static int
dumb_create(int fd, uint32_t width, uint32_t height, struct kms_create_dumb *d)
{
	memset(d, 0, sizeof(*d));
	d->width = width;
	d->height = height;
	d->bpp = 32;
	return (req(fd, KMS_CREATE_DUMB, d));
}

static void *
dumb_map(int fd, uint32_t handle, size_t size)
{
	struct kms_map_dumb map = { .handle = handle };

	if (req(fd, KMS_MAP_DUMB, &map) != 0)
		return (MAP_FAILED);
	return (mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    map.offset));
}

static int
dumb_destroy(int fd, uint32_t handle)
{
	return (req(fd, KMS_DESTROY_DUMB, &(struct kms_destroy_dumb){
	    .handle = handle }));
}

static int
fb_add(int fd, uint32_t handle, uint32_t width, uint32_t height, uint32_t pitch,
    uint32_t offset, uint32_t *id)
{
	struct kms_fb_cmd2 arg;
	int error;

	memset(&arg, 0, sizeof(arg));
	arg.width = width;
	arg.height = height;
	arg.pixel_format = format;
	arg.handles[0] = handle;
	arg.pitches[0] = pitch;
	arg.offsets[0] = offset;
	arg.flags = KMS_FB_MODIFIERS;
	error = req(fd, KMS_ADDFB2, &arg);
	*id = arg.fb_id;
	return (error);
}

static int
fb_remove(int fd, uint32_t id)
{
	return (req(fd, KMS_RMFB, &id));
}

static uint32_t
pixel(uint32_t x, uint32_t y, uint32_t seed)
{
	return (((x * 0x010203) ^ (y * 0x050301) ^ seed) & 0xffffff);
}

static void
image_create(int fd, struct image *im, uint32_t seed)
{
	struct kms_create_dumb d;
	uint32_t x, y;

	if (dumb_create(fd, mode.hdisplay, mode.vdisplay, &d) != 0)
		err(1, "buffer");
	im->handle = d.handle;
	im->pitch = d.pitch / 4;
	im->size = d.size;
	im->p = dumb_map(fd, d.handle, d.size);
	if (im->p == MAP_FAILED)
		err(1, "mapping");
	for (y = 0; y < mode.vdisplay; y++)
		for (x = 0; x < mode.hdisplay; x++)
			im->p[y * im->pitch + x] = pixel(x, y, seed);
	if (fb_add(fd, d.handle, mode.hdisplay, mode.vdisplay, d.pitch, 0,
	    &im->fb) != 0)
		err(1, "framebuffer");
}

static void
image_destroy(int fd, struct image *im)
{
	munmap(im->p, im->size);
	if (fb_remove(fd, im->fb) != 0 || dumb_destroy(fd, im->handle) != 0)
		err(1, "removal of an image");
}

static uint64_t
screen_address(void)
{
	uint64_t addr;
	size_t len;

	addr = 0;
	len = sizeof(addr);
	(void)sysctlbyname("hw.rpi_kms.front", &addr, &len, NULL, 0);
	return (addr);
}

/*
 * The framebuffer that is displayed.  Another one than that of the console is
 * not mapped, as it would be cached here and not in the kernel.
 */
static volatile uint32_t *
screen_current(void)
{
	uint64_t addr;
	int fd;

	addr = screen_address();
	if (addr == screen_front)
		return (screen);
	if (screen_copy == NULL && (screen_copy = malloc(screen_size)) == NULL)
		err(1, "malloc");
	fd = open("/dev/mem", O_RDONLY);
	if (fd == -1 || pread(fd, screen_copy, screen_size, addr) !=
	    (ssize_t)screen_size)
		err(1, "/dev/mem at %#jx", (uintmax_t)addr);
	close(fd);
	return (screen_copy);
}

/* The number of pixels of the display that differ from the pattern */
static u_int
screen_differs(uint32_t seed)
{
	volatile uint32_t *p;
	uint32_t x, y;
	u_int bad;

	if (screen == NULL)
		return (0);
	p = screen_current();
	bad = 0;
	for (y = 0; y < mode.vdisplay; y++)
		for (x = 0; x < mode.hdisplay; x++)
			bad += (p[y * screen_stride + x] & 0xffffff) !=
			    pixel(x, y, seed);
	return (bad);
}

static void
screen_open(void)
{
	struct fbtype type;
	int fd;

	fd = open("/dev/ttyv0", O_RDWR | O_NOCTTY);
	if (fd == -1 || ioctl(fd, FBIOGTYPE, &type) == -1) {
		warn("cannot read the display through /dev/ttyv0");
		return;
	}
	screen_stride = type.fb_size / type.fb_height / 4;
	screen_size = screen_stride * 4 * type.fb_height;
	screen_front = screen_address();
	screen = mmap(NULL, type.fb_size, PROT_READ, MAP_SHARED, fd, 0);
	if (screen == MAP_FAILED) {
		warn("mapping of the display");
		screen = NULL;
	}
	close(fd);
}

static int
crtc_set(int fd, uint32_t fb, uint32_t x, uint32_t y)
{
	struct kms_crtc arg;

	memset(&arg, 0, sizeof(arg));
	arg.crtc_id = crtc;
	arg.fb_id = fb;
	arg.x = x;
	arg.y = y;
	if (fb != 0) {
		arg.set_connectors_ptr = (uintptr_t)&connector;
		arg.count_connectors = 1;
		arg.mode = mode;
		arg.mode_valid = 1;
	}
	return (req(fd, KMS_SETCRTC, &arg));
}

static int
flip(int fd, uint32_t fb, uint32_t flags, uint64_t data)
{
	struct kms_page_flip arg;

	memset(&arg, 0, sizeof(arg));
	arg.crtc_id = crtc;
	arg.fb_id = fb;
	arg.flags = flags;
	arg.user_data = data;
	return (req(fd, KMS_PAGE_FLIP, &arg));
}

static bool
event_read(int fd, struct kms_event *ev)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	return (poll(&pfd, 1, 5000) == 1 && pfd.revents == POLLIN &&
	    read(fd, ev, sizeof(*ev)) == sizeof(*ev) &&
	    ev->length == sizeof(*ev));
}

static uint64_t
cap(int fd, uint64_t n)
{
	struct v3d_drm_get_cap arg = { .cap = n };

	return (req(fd, V3D_DRM_GET_CAP, &arg) == 0 ? arg.value : UINT64_MAX);
}

/* What is known about the display, which may be nothing */
static void
test_edid(int fd)
{
	struct kms_connector_set_property set;
	struct kms_obj_get_properties props;
	struct kms_get_property prop;
	struct kms_connector conn;
	struct kms_get_blob blob;
	uint8_t edid[1024], sum;
	uint64_t values[2];
	uint32_t i, ids[2], len;
	int error;

	memset(&props, 0, sizeof(props));
	props.obj_id = connector;
	props.obj_type = KMS_OBJECT_CONNECTOR;
	props.count_props = 2;
	props.props_ptr = (uintptr_t)ids;
	props.prop_values_ptr = (uintptr_t)values;
	error = req(fd, KMS_OBJ_GETPROPERTIES, &props);
	memset(&prop, 0, sizeof(prop));
	if (error == 0 && props.count_props == 2) {
		prop.prop_id = ids[1];
		error = req(fd, KMS_GETPROPERTY, &prop);
	}
	check(error == 0 && strcmp(prop.name, "EDID") == 0 &&
	    prop.flags == (KMS_PROP_BLOB | KMS_PROP_IMMUTABLE),
	    "property %s", prop.name);
	if (error != 0)
		return;
	set.connector_id = connector;
	set.prop_id = ids[1];
	set.value = 0;
	check(req(fd, KMS_SETPROPERTY, &set) == EINVAL, "it cannot be set");
	memset(&conn, 0, sizeof(conn));
	conn.connector_id = connector;
	if (req(fd, KMS_GETCONNECTOR, &conn) != 0)
		err(1, "connector");

	memset(&blob, 0, sizeof(blob));
	check(req(fd, KMS_GETPROPBLOB, &blob) == ENOENT, "blob 0");
	if (values[1] == 0) {
		check(conn.mm_width == 0 && conn.mm_height == 0,
		    "the display has no EDID, and no size");
		return;
	}
	blob.blob_id = values[1] + 1;
	check(req(fd, KMS_GETPROPBLOB, &blob) == ENOENT, "another blob");
	blob.blob_id = values[1];
	error = req(fd, KMS_GETPROPBLOB, &blob);
	len = blob.length;
	check(error == 0 && len != 0 && len % 128 == 0 && len <= sizeof(edid),
	    "EDID with %u bytes", len);
	if (error != 0 || len > sizeof(edid))
		return;
	memset(edid, 0x55, sizeof(edid));
	blob.data = (uintptr_t)edid;
	blob.length = len - 1;
	error = req(fd, KMS_GETPROPBLOB, &blob);
	check(error == 0 && blob.length == len && edid[0] == 0x55,
	    "nothing is copied to a buffer with the wrong size");
	blob.data = 0;
	check(req(fd, KMS_GETPROPBLOB, &blob) == EFAULT, "bad address");
	blob.data = (uintptr_t)edid;
	error = req(fd, KMS_GETPROPBLOB, &blob);
	for (sum = 0, i = 0; i < len; i++)
		sum += edid[i];
	check(error == 0 && blob.length == len && sum == 0 && edid[1] == 0xff &&
	    edid[126] == len / 128 - 1 && (len == sizeof(edid) ||
	    edid[len] == 0x55), "its contents");
	check((conn.mm_width == 0) == (conn.mm_height == 0), "%u x %u mm",
	    conn.mm_width, conn.mm_height);
}

/* Finds the objects, which the other tests need. */
static void
test_objects(int fd)
{
	struct kms_obj_get_properties props;
	struct kms_plane_resources planes;
	struct kms_get_property prop;
	struct v3d_drm_version version;
	struct kms_resources res;
	struct kms_connector conn;
	struct kms_mode modes[MODES];
	struct kms_encoder enc;
	struct kms_plane plane;
	struct kms_crtc c;
	char name[16];
	uint64_t value;
	uint32_t encoder, formats[8], id, plane_ids[4];
	int error;

	memset(name, 0, sizeof(name));
	memset(&version, 0, sizeof(version));
	version.name = name;
	version.name_len = sizeof(name) - 1;
	error = req(fd, V3D_DRM_VERSION, &version);
	check(error == 0 && strcmp(name, "rpi_kms") == 0, "driver %s", name);
	check(cap(fd, KMS_CAP_DUMB_BUFFER) == 1 && cap(fd, V3D_DRM_CAP_PRIME) ==
	    3 && cap(fd, V3D_DRM_CAP_TIMESTAMP_MONOTONIC) == 1 &&
	    cap(fd, 0x999) == UINT64_MAX, "capabilities");

	memset(&res, 0, sizeof(res));
	error = req(fd, KMS_GETRESOURCES, &res);
	check(error == 0 && res.count_crtcs == 1 && res.count_encoders == 1 &&
	    res.count_connectors == 1 && res.count_fbs == 0, "resources");
	res.crtc_id_ptr = (uintptr_t)&crtc;
	res.encoder_id_ptr = (uintptr_t)&encoder;
	res.connector_id_ptr = (uintptr_t)&connector;
	if (req(fd, KMS_GETRESOURCES, &res) != 0)
		err(1, "resources");
	memset(&conn, 0, sizeof(conn));
	conn.connector_id = connector;
	conn.count_modes = MODES;
	conn.modes_ptr = (uintptr_t)modes;
	error = req(fd, KMS_GETCONNECTOR, &conn);
	if (error == 0 && conn.count_modes <= MODES &&
	    mode_number < conn.count_modes)
		mode = modes[mode_number];
	check(conn.connection == KMS_CONNECTED && mode.hdisplay != 0,
	    "mode %u of %u: %ux%u, %u Hz", mode_number, conn.count_modes,
	    mode.hdisplay, mode.vdisplay, mode.vrefresh);
	memset(&enc, 0, sizeof(enc));
	enc.encoder_id = encoder;
	error = req(fd, KMS_GETENCODER, &enc);
	check(error == 0 && enc.possible_crtcs == 1 && enc.crtc_id == 0,
	    "encoder");
	memset(&c, 0, sizeof(c));
	c.crtc_id = crtc;
	error = req(fd, KMS_GETCRTC, &c);
	check(error == 0 && c.mode_valid == 0 && c.fb_id == 0, "crtc is off");
	c.crtc_id = 9999;
	check(req(fd, KMS_GETCRTC, &c) == ENOENT, "unknown crtc");

	memset(&planes, 0, sizeof(planes));
	error = req(fd, KMS_GETPLANERESOURCES, &planes);
	check(error == 0 && planes.count_planes == 0, "no plane is announced");
	check(req(fd, KMS_SET_CLIENT_CAP, &(struct kms_client_cap){
	    .cap = KMS_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1 }) == 0 &&
	    req(fd, KMS_SET_CLIENT_CAP, &(struct kms_client_cap){
	    .cap = 3, .value = 1 }) == EOPNOTSUPP, "client capabilities");
	planes.count_planes = nitems(plane_ids);
	planes.plane_id_ptr = (uintptr_t)plane_ids;
	error = req(fd, KMS_GETPLANERESOURCES, &planes);
	has_cursor = planes.count_planes == 2;
	check(error == 0 && (planes.count_planes == 1 || has_cursor),
	    "%u planes", planes.count_planes);
	memset(&plane, 0, sizeof(plane));
	plane.plane_id = plane_ids[0];
	plane.count_format_types = nitems(formats);
	plane.format_type_ptr = (uintptr_t)formats;
	error = req(fd, KMS_GETPLANE, &plane);
	format = formats[0];
	check(error == 0 && plane.count_format_types == 2, "format %.4s",
	    (char *)&format);
	memset(&props, 0, sizeof(props));
	props.obj_id = plane_ids[0];
	props.obj_type = KMS_OBJECT_PLANE;
	props.count_props = 1;
	props.props_ptr = (uintptr_t)&id;
	props.prop_values_ptr = (uintptr_t)&value;
	error = req(fd, KMS_OBJ_GETPROPERTIES, &props);
	memset(&prop, 0, sizeof(prop));
	prop.prop_id = id;
	if (error == 0)
		error = req(fd, KMS_GETPROPERTY, &prop);
	check(error == 0 && strcmp(prop.name, "type") == 0 && value == 1,
	    "it is the primary plane");
	if (!has_cursor)
		return;
	plane.plane_id = plane_ids[1];
	plane.count_format_types = nitems(formats);
	error = req(fd, KMS_GETPLANE, &plane);
	check(error == 0 && plane.count_format_types == 1 &&
	    formats[0] == (format & 0xffffff00) + 'A',
	    "format of the cursor %.4s", (char *)&formats[0]);
	props.obj_id = plane_ids[1];
	error = req(fd, KMS_OBJ_GETPROPERTIES, &props);
	check(error == 0 && value == 2, "it is the cursor plane");
}

static void
test_buffers(int fd)
{
	struct kms_create_dumb big, d;
	uint32_t id;
	char *p;
	size_t i;
	int error;

	error = dumb_create(fd, 100, 50, &d);
	check(error == 0 && d.pitch == 448 && d.size == roundup2(448 * 50,
	    PAGE_SIZE), "buffer: pitch %u, %ju bytes", d.pitch,
	    (uintmax_t)d.size);
	p = dumb_map(fd, d.handle, d.size);
	if (p == MAP_FAILED)
		err(1, "mapping");
	for (i = 0; i < d.size && p[i] == 0; i++)
		;
	check(i == d.size, "it is empty");
	check(dumb_map(fd, d.handle, d.size + PAGE_SIZE) == MAP_FAILED &&
	    dumb_map(fd, 77, PAGE_SIZE) == MAP_FAILED, "wrong mappings");
	check(dumb_create(fd, 0, 1, &big) == EINVAL &&
	    dumb_create(fd, 1, UINT32_MAX, &big) == EINVAL &&
	    dumb_create(fd, 16384, 16384, &big) == ENOMEM, "wrong sizes");

	check(fb_add(fd, 77, 100, 50, d.pitch, 0, &id) == ENOENT &&
	    fb_add(fd, d.handle, 100, 50, 396, 0, &id) == EINVAL &&
	    fb_add(fd, d.handle, 100, 50, 0xfffffffc, 0, &id) == EINVAL &&
	    fb_add(fd, d.handle, 100, 50, d.pitch, d.size, &id) == EINVAL &&
	    fb_add(fd, d.handle, 100, 50, d.pitch, 2, &id) == EINVAL &&
	    fb_add(fd, d.handle, 0, 50, d.pitch, 0, &id) == EINVAL &&
	    fb_add(fd, d.handle, 100, 80, d.pitch, 0, &id) == EINVAL,
	    "wrong framebuffers");
	error = fb_add(fd, d.handle, 100, 50, d.pitch, 0, &id);
	check(error == 0, "framebuffer %u", id);
	check(crtc_set(fd, id, 0, 0) == ENOSPC, "it is too small to be shown");
	error = dumb_destroy(fd, d.handle);
	p[0] = 1;
	check(error == 0 && dumb_destroy(fd, d.handle) == EINVAL &&
	    fb_remove(fd, id) == 0 && fb_remove(fd, id) == ENOENT &&
	    p[0] == 1, "removed in any order");
	munmap(p, d.size);
}

static void
test_master(int fd)
{
	struct image im;
	int fd2;

	fd2 = dev_open(card);
	image_create(fd2, &im, 0);
	check(crtc_set(fd2, im.fb, 0, 0) == EACCES &&
	    req(fd2, KMS_SET_MASTER, NULL) == EBUSY,
	    "a second program cannot change the display");
	check(req(fd, KMS_DROP_MASTER, NULL) == 0 &&
	    req(fd2, KMS_SET_MASTER, NULL) == 0 &&
	    crtc_set(fd2, im.fb, 0, 0) == 0 && screen_differs(0) == 0,
	    "it can, once the first one lets it");
	close(fd2);
	check(req(fd, KMS_SET_MASTER, NULL) == 0, "back to the first one");
	munmap(im.p, im.size);
}

static void
test_display(int fd)
{
	struct kms_clip clips[2] = { { 8, 8, 16, 16 }, { 100, 50, 120, 60 } };
	struct kms_dirty dirty;
	struct kms_crtc c;
	struct image im[2];
	int error;

	image_create(fd, &im[0], 0x112233);
	image_create(fd, &im[1], 0xddeeff);
	check(flip(fd, im[0].fb, 0, 0) == EBUSY, "no flip while it is off");
	error = crtc_set(fd, im[0].fb, 0, 0);
	check(error == 0 && screen_differs(0x112233) == 0,
	    "the first image: %d, %u wrong pixels", error,
	    screen_differs(0x112233));
	memset(&c, 0, sizeof(c));
	c.crtc_id = crtc;
	check(req(fd, KMS_GETCRTC, &c) == 0 && c.fb_id == im[0].fb &&
	    c.mode_valid == 1, "crtc is on");
	{
		struct kms_crtc bad, after;

		memset(&bad, 0, sizeof(bad));
		bad.crtc_id = crtc;
		bad.fb_id = im[0].fb;
		bad.set_connectors_ptr = (uintptr_t)&connector;
		bad.count_connectors = 1;
		bad.mode = mode;
		bad.mode.hdisplay += 16;
		bad.mode_valid = 1;
		check(req(fd, KMS_SETCRTC, &bad) == EINVAL,
		    "wrong mode width is refused");
		memset(&after, 0, sizeof(after));
		after.crtc_id = crtc;
		check(req(fd, KMS_GETCRTC, &after) == 0 &&
		    after.mode_valid == 1 && after.fb_id == c.fb_id &&
		    after.x == c.x && after.y == c.y &&
		    memcmp(&after.mode, &c.mode, sizeof(after.mode)) == 0,
		    "crtc is unchanged after refused mode");
	}
	printf("console output does not appear\n");
	(void)system("echo kmstest writes to the console > /dev/ttyv0");
	usleep(200000);
	check(screen_differs(0x112233) == 0, "the console does not draw");

	im[0].p[10 * im[0].pitch + 10] ^= 0xffffff;
	im[0].p[70 * im[0].pitch + 10] ^= 0xffffff;
	memset(&dirty, 0, sizeof(dirty));
	dirty.fb_id = im[0].fb;
	dirty.num_clips = 2;
	dirty.clips_ptr = (uintptr_t)clips;
	usleep(50000);
	check(screen == NULL || screen_differs(0x112233) == 0,
	    "a change is not visible yet");
	error = req(fd, KMS_DIRTYFB, &dirty);
	check(error == 0 && (screen == NULL || screen_differs(0x112233) == 1),
	    "a part is copied: %d", error);
	dirty.num_clips = 0;
	dirty.clips_ptr = 0;
	error = req(fd, KMS_DIRTYFB, &dirty);
	check(error == 0 && (screen == NULL || screen_differs(0x112233) == 2),
	    "all is copied: %d", error);

	error = crtc_set(fd, im[1].fb, 0, 0);
	check(error == 0 && screen_differs(0xddeeff) == 0, "the second image");
	error = crtc_set(fd, 0, 0, 0);
	usleep(500000);
	check(error == 0 && (screen == NULL || screen_differs(0xddeeff) >
	    1000), "the console is back");
	image_destroy(fd, &im[0]);
	image_destroy(fd, &im[1]);
}

/* An image that is larger than the display */
static void
test_position(int fd)
{
	struct kms_create_dumb d;
	uint32_t fb, *p, x, y;
	int error;

	if (dumb_create(fd, mode.hdisplay + 40, mode.vdisplay + 30, &d) != 0)
		err(1, "buffer");
	p = dumb_map(fd, d.handle, d.size);
	if (p == MAP_FAILED)
		err(1, "mapping");
	for (y = 0; y < mode.vdisplay; y++)
		for (x = 0; x < mode.hdisplay; x++)
			p[(y + 30) * (d.pitch / 4) + x + 40] = pixel(x, y, 5);
	error = fb_add(fd, d.handle, d.width, d.height, d.pitch, 0, &fb);
	check(error == 0 && crtc_set(fd, fb, 41, 30) == ENOSPC &&
	    crtc_set(fd, fb, 0, UINT32_MAX) == ENOSPC, "wrong positions");
	check(crtc_set(fd, fb, 40, 30) == 0 && screen_differs(5) == 0,
	    "a part of a larger image");
	check(fb_remove(fd, fb) == 0 && dumb_destroy(fd, d.handle) == 0,
	    "removal turns the display off");
	munmap(p, d.size);
}

static int
cursor_set(int fd, uint32_t flags, uint32_t id, uint32_t handle)
{
	struct kms_cursor2 c2 = { .cursor = { .flags = flags, .crtc_id = id,
	    .handle = handle, .width = 64, .height = 64 } };
	int error;

	error = req(fd, KMS_CURSOR, &(struct kms_cursor){ .flags = flags,
	    .crtc_id = id, .handle = handle, .width = 64, .height = 64 });
	return (req(fd, KMS_CURSOR2, &c2) == error ? error : -1);
}

/* None in hardware, but it can be removed */
/* The handle of a framebuffer is a new one for the same memory. */
static void
test_getfb(int fd)
{
	struct kms_fb_cmd arg = { .fb_id = 9999 };
	struct kms_create_dumb d;
	uint32_t *p, *q;
	int error, fd2;

	check(req(fd, KMS_GETFB, &arg) == ENOENT, "unknown framebuffer");
	if (dumb_create(fd, 64, 64, &d) != 0 ||
	    fb_add(fd, d.handle, 64, 64, d.pitch, 0, &arg.fb_id) != 0 ||
	    (p = dumb_map(fd, d.handle, d.size)) == MAP_FAILED)
		err(1, "buffer");
	error = req(fd, KMS_GETFB, &arg);
	check(error == 0 && arg.width == 64 && arg.height == 64 &&
	    arg.pitch == d.pitch && arg.bpp == 32 && arg.depth == 24 &&
	    arg.handle != 0 && arg.handle != d.handle, "framebuffer");
	dumb_destroy(fd, d.handle);
	p[5] = 0x12345678;
	q = dumb_map(fd, arg.handle, d.size);
	check(q != MAP_FAILED && q[5] == 0x12345678, "its handle");
	dumb_destroy(fd, arg.handle);
	if (q != MAP_FAILED)
		munmap(q, d.size);
	munmap(p, d.size);
	fd2 = dev_open(card);
	error = req(fd2, KMS_GETFB, &arg);
	check(error == 0 && arg.handle == 0,
	    "no handle for a second program");
	close(fd2);
	check(req(fd, KMS_RMFB, &arg.fb_id) == 0, "it is removed");
}

static void
test_cursor(int fd)
{
	struct kms_create_dumb d;
	int error, fd2;

	check(cursor_set(fd, KMS_CURSOR_BO, crtc, 0) == 0 &&
	    cursor_set(fd, KMS_CURSOR_BO | KMS_CURSOR_MOVE, crtc, 0) == 0,
	    "the cursor is removed");
	if (dumb_create(fd, 64, 64, &d) != 0)
		err(1, "buffer");
	error = has_cursor ? 0 : ENXIO;
	check(cursor_set(fd, KMS_CURSOR_BO, crtc, d.handle) == error &&
	    cursor_set(fd, KMS_CURSOR_MOVE, crtc, 0) == error,
	    has_cursor ? "hardware cursor" : "no hardware cursor");
	if (has_cursor)
		check(cursor_set(fd, KMS_CURSOR_BO, crtc, 9999) == ENOENT &&
		    req(fd, KMS_CURSOR, &(struct kms_cursor){
		    .flags = KMS_CURSOR_BO, .crtc_id = crtc, .width = 65,
		    .height = 64, .handle = d.handle }) == EINVAL &&
		    cursor_set(fd, KMS_CURSOR_BO, crtc, 0) == 0,
		    "bad images for the cursor");
	check(cursor_set(fd, 0, crtc, 0) == EINVAL &&
	    cursor_set(fd, 0x5, crtc, 0) == EINVAL &&
	    cursor_set(fd, KMS_CURSOR_BO, crtc + 1, 0) == ENOENT,
	    "bad requests");
	dumb_destroy(fd, d.handle);
	fd2 = dev_open(card);
	check(cursor_set(fd2, KMS_CURSOR_BO, crtc, 0) == EACCES,
	    "not for a second program");
	close(fd2);
}

static void
test_flips(int fd)
{
	struct timespec limit = { 5, 0 };
	union kms_wait_vblank vbl;
	struct kms_event ev;
	struct kevent kev;
	struct image im[2];
	uint64_t t, last;
	uint32_t seq;
	int bad, error, i, kq, skipped;

	image_create(fd, &im[0], 1);
	image_create(fd, &im[1], 2);
	if (crtc_set(fd, im[0].fb, 0, 0) != 0)
		err(1, "display");
	check(flip(fd, im[1].fb, 0x80, 0) == EINVAL &&
	    flip(fd, 9999, 0, 0) == ENOENT, "wrong flips");
	error = flip(fd, im[1].fb, KMS_PAGE_FLIP_EVENT, 42);
	i = flip(fd, im[0].fb, KMS_PAGE_FLIP_EVENT, 43);
	check(error == 0 && i == EBUSY, "only one flip at a time: %d, %d",
	    error, i);
	check(event_read(fd, &ev) && ev.type == KMS_EVENT_FLIP_COMPLETE &&
	    ev.user_data == 42 && ev.crtc_id == crtc && screen_differs(2) == 0,
	    "its event, and the image");

	kq = kqueue();
	EV_SET(&kev, fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
	limit.tv_sec = 0;
	i = kevent(kq, &kev, 1, &kev, 1, &limit);
	error = flip(fd, im[0].fb, KMS_PAGE_FLIP_EVENT, 44);
	limit.tv_sec = 5;
	check(i == 0 && error == 0 && kevent(kq, NULL, 0, &kev, 1, &limit) ==
	    1 && kev.data == sizeof(ev) && event_read(fd, &ev) &&
	    ev.user_data == 44, "kevent");
	close(kq);
	(void)fcntl(fd, F_SETFL, O_NONBLOCK);
	check(read(fd, &ev, sizeof(ev)) == -1 && errno == EAGAIN,
	    "no more events");
	(void)fcntl(fd, F_SETFL, 0);

	bad = skipped = 0;
	seq = ev.sequence;
	last = ev.tv_sec * 1000000ull + ev.tv_usec;
	t = now();
	for (i = 0; i < FLIPS; i++) {
		if (flip(fd, im[i % 2].fb, KMS_PAGE_FLIP_EVENT, i) != 0 ||
		    !event_read(fd, &ev) || ev.user_data != (uint64_t)i)
			bad++;
		if (i == 0) {
			seq = ev.sequence;
			t = now();
		} else {
			skipped += ev.sequence - seq - 1;
			seq = ev.sequence;
		}
		if (ev.tv_sec * 1000000ull + ev.tv_usec <= last)
			bad++;
		last = ev.tv_sec * 1000000ull + ev.tv_usec;
	}
	t = now() - t;
	check(bad == 0, "%d flips, %.1f per second, %d refreshes missed", FLIPS,
	    (FLIPS - 1) * 1e6 / t, skipped);
	check(llabs((long long)(now() - last)) < 1000000,
	    "the times are those of CLOCK_MONOTONIC");

	memset(&vbl, 0, sizeof(vbl));
	vbl.request.type = KMS_VBLANK_RELATIVE;
	vbl.request.sequence = 30;
	t = now();
	error = req(fd, KMS_WAIT_VBLANK, &vbl);
	t = now() - t;
	check(error == 0 && t > 450000 && t < 700000,
	    "30 refreshes: %ju us", (uintmax_t)t);
	seq = vbl.reply.sequence;
	memset(&vbl, 0, sizeof(vbl));
	vbl.request.type = KMS_VBLANK_EVENT;
	vbl.request.sequence = seq + 10;
	vbl.request.signal = 45;
	error = req(fd, KMS_WAIT_VBLANK, &vbl);
	check(error == 0 && event_read(fd, &ev) && ev.type ==
	    KMS_EVENT_VBLANK && ev.user_data == 45 && ev.sequence >= seq + 10,
	    "event of a refresh");

	/* im[1] is on the display. */
	error = flip(fd, im[0].fb, KMS_PAGE_FLIP_EVENT, 46);
	image_destroy(fd, &im[0]);
	check(error == 0 && event_read(fd, &ev) && ev.user_data == 46,
	    "removal of an image that is about to be shown: %d", error);
	image_destroy(fd, &im[1]);
}

static int
prime_export(int fd, uint32_t handle, uint32_t flags, int *file)
{
	struct v3d_drm_prime_handle arg = { .handle = handle, .flags = flags };
	int error;

	error = req(fd, V3D_DRM_PRIME_TO_FD, &arg);
	*file = arg.fd;
	return (error);
}

static int
prime_import(int fd, int file, uint32_t *handle)
{
	struct v3d_drm_prime_handle arg = { .fd = file };
	int error;

	error = req(fd, V3D_DRM_PRIME_FROM_FD, &arg);
	*handle = arg.handle;
	return (error);
}

/* A descriptor, and another file of the same device */
static void
test_prime(int fd)
{
	struct v3d_drm_dmabuf_sync_file sync;
	struct kms_create_dumb d;
	struct pollfd pfd;
	struct stat st;
	uint32_t a = 0, b = 0, *p, *p2;
	uint64_t flags;
	int error, fd2, file, file2, ro = -1;

	if (dumb_create(fd, 64, 64, &d) != 0)
		err(1, "buffer");
	check(prime_export(fd, 77, 0, &file) == ENOENT &&
	    prime_export(fd, d.handle, 0x10000000, &file) == EINVAL &&
	    prime_import(fd, 0, &a) == EINVAL, "wrong use of descriptors");
	error = prime_export(fd, d.handle, O_CLOEXEC | O_RDWR, &file);
	check(error == 0 && fcntl(file, F_GETFD) == FD_CLOEXEC,
	    "descriptor of a buffer: %d", error);
	error = prime_import(fd, file, &a);
	check(error == 0 && a == d.handle, "it has the same handle here");
	check(lseek(file, 0, SEEK_END) == (off_t)d.size &&
	    lseek(file, 0, SEEK_SET) == 0 && fstat(file, &st) == 0 &&
	    st.st_size == (off_t)d.size, "its size");

	fd2 = dev_open(card);
	error = prime_import(fd2, file, &a);
	if (error == 0)
		error = prime_import(fd2, file, &b);
	check(error == 0 && a == b, "one handle in another file: %u, %u", a, b);
	p = dumb_map(fd, d.handle, d.size);
	p2 = dumb_map(fd2, a, d.size);
	if (p == MAP_FAILED || p2 == MAP_FAILED)
		err(1, "mapping");
	p[17] = 0x12345678;
	check(p2[17] == 0x12345678, "both see the same memory");
	munmap(p2, d.size);
	munmap(p, d.size);
	close(fd2);
	check(dumb_destroy(fd, d.handle) == 0, "the buffer is destroyed");
	p = mmap(NULL, d.size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
	check(p != MAP_FAILED && p[17] == 0x12345678,
	    "but the descriptor still has it");
	check(mmap(NULL, d.size + PAGE_SIZE, PROT_READ, MAP_SHARED, file, 0) ==
	    MAP_FAILED, "a mapping that is too large");

	flags = V3D_DRM_DMABUF_SYNC_RW;
	error = req(file, V3D_DRM_DMABUF_SYNC, &flags);
	flags |= V3D_DRM_DMABUF_SYNC_END;
	check(error == 0 && req(file, V3D_DRM_DMABUF_SYNC, &flags) == 0,
	    "access of the CPU");
	memset(&pfd, 0, sizeof(pfd));
	pfd.fd = file;
	pfd.events = POLLIN | POLLOUT;
	check(poll(&pfd, 1, 0) == 1 && pfd.revents == (POLLIN | POLLOUT),
	    "nobody uses it");
	sync.flags = V3D_DRM_DMABUF_SYNC_RW;
	error = req(file, V3D_DRM_DMABUF_EXPORT_SYNC, &sync);
	pfd.fd = sync.fd;
	pfd.events = POLLIN;
	check(error == 0 && poll(&pfd, 1, 0) == 1 &&
	    req(file, V3D_DRM_DMABUF_IMPORT_SYNC, &sync) == 0,
	    "its fence as a file");
	close(sync.fd);

	/* The memory comes back with a new handle. */
	error = prime_import(fd, file, &a);
	if (error == 0)
		error = prime_export(fd, a, O_CLOEXEC, &ro);
	check(error == 0 && mmap(NULL, d.size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES,
	    "a descriptor that is only for reading");
	close(ro);
	file2 = dup(file);
	close(file);
	check(dumb_destroy(fd, a) == 0 && p[17] == 0x12345678, "all closed");
	close(file2);
	munmap(p, d.size);
}

/* The way of Mesa: the display allocates, the GPU imports, and vice versa. */
static void
test_render(int fd)
{
	struct v3d_drm_get_bo_offset off;
	struct v3d_drm_create_bo bo;
	struct v3d_drm_mmap_bo map;
	struct image im;
	uint32_t fb = 0, handle = 0, *p, pitch, x, y;
	size_t size;
	int error, file, v3d;

	v3d = open(node, O_RDWR | O_CLOEXEC);
	if (v3d == -1) {
		printf("no %s, no tests with it\n", node);
		return;
	}
	check(cap(v3d, V3D_DRM_CAP_PRIME) == 3, "v3d shares buffers");
	image_create(fd, &im, 7);
	error = prime_export(fd, im.handle, O_CLOEXEC | O_RDWR, &file);
	if (error == 0)
		error = prime_import(v3d, file, &handle);
	close(file);
	check(error == 0, "v3d gets an image of the display: %d", error);
	memset(&off, 0, sizeof(off));
	off.handle = handle;
	memset(&map, 0, sizeof(map));
	map.handle = handle;
	check(req(v3d, V3D_DRM_GET_BO_OFFSET, &off) == 0 && off.offset != 0 &&
	    req(v3d, V3D_DRM_MMAP_BO, &map) == 0, "at address %#x", off.offset);
	p = mmap(NULL, im.size, PROT_READ | PROT_WRITE, MAP_SHARED, v3d,
	    map.offset);
	if (p == MAP_FAILED)
		err(1, "mapping of v3d");
	check(p[5] == pixel(5, 0, 7), "with the same content");
	munmap(p, im.size);
	image_destroy(fd, &im);
	check(req(v3d, V3D_DRM_GEM_CLOSE, &handle) == 0, "closed");

	pitch = roundup2(mode.hdisplay, 64) * 4;
	size = (size_t)pitch * mode.vdisplay;
	memset(&bo, 0, sizeof(bo));
	bo.size = size;
	if (req(v3d, V3D_DRM_CREATE_BO, &bo) != 0)
		err(1, "buffer of v3d");
	error = prime_export(v3d, bo.handle, O_CLOEXEC | O_RDWR, &file);
	if (error == 0)
		error = prime_import(fd, file, &handle);
	if (error == 0)
		error = fb_add(fd, handle, mode.hdisplay, mode.vdisplay, pitch,
		    0, &fb);
	check(error == 0, "the display gets a buffer of v3d: %d", error);
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
	if (p == MAP_FAILED)
		err(1, "mapping of a descriptor");
	close(file);
	for (y = 0; y < mode.vdisplay; y++)
		for (x = 0; x < mode.hdisplay; x++)
			p[y * (pitch / 4) + x] = pixel(x, y, 8);
	close(v3d);
	error = crtc_set(fd, fb, 0, 0);
	check(error == 0 && screen_differs(8) == 0, "and shows it: %d", error);
	munmap(p, size);
	check(fb_remove(fd, fb) == 0 && dumb_destroy(fd, handle) == 0,
	    "it is removed");
}

/* Off and on again without a new image */
static void
test_dpms(int fd)
{
	struct kms_connector_set_property set;
	struct kms_connector conn;
	struct image im;
	uint64_t values[2];
	uint32_t ids[2];
	int error;

	image_create(fd, &im, 9);
	if (crtc_set(fd, im.fb, 0, 0) != 0)
		err(1, "display");
	memset(&conn, 0, sizeof(conn));
	conn.connector_id = connector;
	conn.count_props = 2;
	conn.props_ptr = (uintptr_t)ids;
	conn.prop_values_ptr = (uintptr_t)values;
	error = req(fd, KMS_GETCONNECTOR, &conn);
	check(error == 0 && conn.count_props == 2 && values[0] == 0,
	    "DPMS is on");
	set.connector_id = connector;
	set.prop_id = ids[0];
	set.value = 3;
	error = req(fd, KMS_SETPROPERTY, &set);
	check(error == 0 && (screen == NULL || (screen_current()[0] |
	    screen_current()[999]) == 0),
	    "off");
	set.value = 0;
	error = req(fd, KMS_SETPROPERTY, &set);
	check(error == 0 && screen_differs(9) == 0, "and on again");
	image_destroy(fd, &im);
}

/* Programs that end at any time */
static void
test_kills(void)
{
	struct image im[2];
	u_int bad;
	int fd, i, j, status;
	pid_t pid;

	bad = 0;
	for (i = 0; i < 20; i++) {
		pid = fork();
		if (pid == -1)
			err(1, "fork");
		if (pid == 0) {
			fd = dev_open(card);
			image_create(fd, &im[0], i);
			image_create(fd, &im[1], ~i);
			if (crtc_set(fd, im[0].fb, 0, 0) != 0)
				_exit(1);
			for (j = 1;; j++)
				(void)flip(fd, im[j % 2].fb,
				    KMS_PAGE_FLIP_EVENT, j);
		}
		usleep(150000 + arc4random_uniform(50000));
		kill(pid, SIGKILL);
		if (waitpid(pid, &status, 0) != pid || !WIFSIGNALED(status))
			bad++;
	}
	check(bad == 0, "20 programs killed, %u failed", bad);
	usleep(300000);
	check(screen == NULL || screen_differs(~19) > 1000,
	    "the console is back");
}

/* Colors in their places, a frame at the edge, and a bar that moves */
static void
show(int fd, int seconds)
{
	static const uint32_t bars[] = { 0xffffff, 0xffff00, 0x00ffff,
	    0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000 };
	struct kms_event ev;
	struct image im[2];
	uint32_t c, h, w, x, y;
	int64_t end;
	int i, pos;

	w = mode.hdisplay;
	h = mode.vdisplay;
	image_create(fd, &im[0], 0);
	image_create(fd, &im[1], 0);
	if (crtc_set(fd, im[0].fb, 0, 0) != 0)
		err(1, "display");
	end = now() + seconds * INT64_C(1000000);
	for (i = 1, pos = 0; now() < end; i ^= 1, pos = (pos + 4) % w) {
		for (y = 0; y < h; y++)
			for (x = 0; x < w; x++) {
				c = y < h * 3 / 4 ? bars[x * 8 / w] :
				    x * 255 / w * 0x010101;
				if (x < 4 || y < 4 || x >= w - 4 || y >= h - 4)
					c = 0xffffff;
				if (x - pos < 16 && y > h / 2)
					c = 0xff8000;
				im[i].p[y * im[i].pitch + x] = c;
			}
		if (flip(fd, im[i].fb, KMS_PAGE_FLIP_EVENT, 0) != 0 ||
		    !event_read(fd, &ev))
			err(1, "flip");
	}
}

int
main(int argc, char **argv)
{
	int ch, fd, seconds;

	seconds = 0;
	while ((ch = getopt(argc, argv, "m:s:")) != -1) {
		if (ch == 'm')
			mode_number = atoi(optarg);
		else if (ch != 's' || (seconds = atoi(optarg)) < 1)
			errx(1, "usage: kmstest [-m mode] [-s seconds] "
			    "[card [render node]]");
	}
	if (optind < argc)
		card = argv[optind++];
	if (optind < argc)
		node = argv[optind];
	fd = dev_open(card);
	test_objects(fd);
	if (failures != 0)
		errx(1, "failures: %d", failures);
	if (seconds != 0) {
		show(fd, seconds);
		return (0);
	}
	screen_open();
	test_edid(fd);
	test_buffers(fd);
	test_master(fd);
	test_display(fd);
	test_position(fd);
	test_getfb(fd);
	test_cursor(fd);
	test_flips(fd);
	test_prime(fd);
	test_render(fd);
	test_dpms(fd);
	close(fd);
	test_kills();
	printf("failures: %d\n", failures);
	return (failures != 0);
}
