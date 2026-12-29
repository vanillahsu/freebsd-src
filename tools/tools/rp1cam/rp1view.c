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
 * Show the picture of a camera with raw output, like the one of rp1_csi(4), in
 * a window of a Wayland desktop.  The conversion is the one of rp1cam, with
 * half the width and height of the frame.  The compositor does the scaling, so
 * this needs no OpenGL.
 */

#include <sys/param.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/videoio.h>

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

#include <wayland-client.h>

#include "camera.h"
#include "convert.h"
#include "png.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#define	NIMAGES		3
#define	BLACK		64
#define	GAMMA		2.2
#define	TARGET		0.18

/* Look at the brightness after this many frames, about five times a second. */
#define	MEASURE_EVERY	6
/* Frames until a new exposure has an effect. */
#define	ADJUST_DELAY	(CAM_NBUFS + 2)
/* Part of the way to the new white balance, against jumps of the colours. */
#define	WB_STEP		0.15
/* Frames until one was exposed completely after the lens has moved. */
#define	FOCUS_DELAY	3

#define	FRAME_TIMEOUT	5.0	/* Seconds */
#define	MESSAGE_TIME	4.0

/* Codes of evdev, by the place of the key. */
#define	KEY_ESC		1
#define	KEY_Q		16
#define	KEY_A		30
#define	KEY_S		31
#define	KEY_F		33

/* An image that the compositor may still read. */
struct image {
	struct wl_buffer	*buffer;
	uint32_t		*data;
	bool			busy;
};

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_subcompositor *subcompositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;
static struct wp_viewporter *viewporter;
static struct xdg_wm_base *shell;
static struct zxdg_decoration_manager_v1 *decorations;

/* The window is black, and the picture is on top of it with its own shape. */
static struct wl_surface *window, *picture;
static struct wl_subsurface *place;
static struct wp_viewport *window_view, *picture_view;
static struct xdg_toplevel *top;
static struct image images[NIMAGES];

static int width, height;		/* Of the window */
static int image_width, image_height;
static bool configured, fullscreen, waiting;
static bool want_focus, want_photo;
static volatile sig_atomic_t stop;

static int fd;
static struct bayer_image frame;
static size_t frame_size;
static struct bayer_params params = { BLACK, 1, 1, GAMMA };
static struct exposure exposure;
static struct exposure_limits limits;
static bool auto_exposure, focusing, have_wb;
static int settle, turn;
static const char *directory;

static char message[128];
static double message_end, last_frame, second_start;
static long received, shown, second_shown;

static void
usage(void)
{
	fprintf(stderr, "usage: rp1view [-af] [-D directory] [-d device] "
	    "[-F flip] [-s widthxheight]\n"
	    "               [-t seconds]\n"
	    "keys: a focus, s save a photo, f full screen, q quit\n");
	exit(1);
}

static void
on_signal(int sig __unused)
{
	stop = 1;
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9);
}

/* Shown in the title for some seconds. */
static void __printflike(1, 2)
say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(message, sizeof(message), fmt, ap);
	va_end(ap);
	message_end = now() + MESSAGE_TIME;
	second_start = 0;
	fprintf(stderr, "%s\n", message);
}

static void
update_title(double t)
{
	char title[256];
	double fps;

	if (t - second_start < 1)
		return;
	fps = second_start == 0 ? 0 : second_shown / (t - second_start);
	if (t < message_end)
		snprintf(title, sizeof(title), "Camera - %s", message);
	else
		snprintf(title, sizeof(title), "Camera %ux%u, %.0f fps - "
		    "A focus, S photo, F full screen, Q quit", frame.width,
		    frame.height, fps);
	/* The message came in the middle of a second, don't show 0 fps then. */
	if (second_start != 0 || t < message_end)
		xdg_toplevel_set_title(top, title);
	second_start = t;
	second_shown = 0;
}

static void
ping(void *data __unused, struct xdg_wm_base *base, uint32_t serial)
{
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener shell_listener = { .ping = ping };

static void
key_map(void *data __unused, struct wl_keyboard *kbd __unused,
    uint32_t format __unused, int32_t map, uint32_t size __unused)
{
	close(map);
}

static void
key_enter(void *data __unused, struct wl_keyboard *kbd __unused,
    uint32_t serial __unused, struct wl_surface *surface __unused,
    struct wl_array *keys __unused)
{
}

static void
key_leave(void *data __unused, struct wl_keyboard *kbd __unused,
    uint32_t serial __unused, struct wl_surface *surface __unused)
{
}

static void
key_press(void *data __unused, struct wl_keyboard *kbd __unused,
    uint32_t serial __unused, uint32_t t __unused, uint32_t key,
    uint32_t state)
{
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED)
		return;
	switch (key) {
	case KEY_ESC:
		if (fullscreen) {
			xdg_toplevel_unset_fullscreen(top);
			break;
		}
		/* FALLTHROUGH */
	case KEY_Q:
		stop = 1;
		break;
	case KEY_A:
		if (!focusing)
			want_focus = true;
		break;
	case KEY_S:
		want_photo = true;
		break;
	case KEY_F:
		if (fullscreen)
			xdg_toplevel_unset_fullscreen(top);
		else
			xdg_toplevel_set_fullscreen(top, NULL);
		break;
	}
}

static void
key_modifiers(void *data __unused, struct wl_keyboard *kbd __unused,
    uint32_t serial __unused, uint32_t pressed __unused,
    uint32_t latched __unused, uint32_t locked __unused,
    uint32_t group __unused)
{
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = key_map,
	.enter = key_enter,
	.leave = key_leave,
	.key = key_press,
	.modifiers = key_modifiers
};

static void
seat_capabilities(void *data __unused, struct wl_seat *s, uint32_t caps)
{
	bool has;

	has = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
	if (has && keyboard == NULL) {
		keyboard = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
	} else if (!has && keyboard != NULL) {
		wl_keyboard_destroy(keyboard);
		keyboard = NULL;
	}
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities
};

static void
global(void *data __unused, struct wl_registry *reg, uint32_t name,
    const char *interface, uint32_t version)
{
	if (strcmp(interface, "wl_compositor") == 0 && version >= 4)
		compositor = wl_registry_bind(reg, name,
		    &wl_compositor_interface, 4);
	else if (strcmp(interface, "wl_subcompositor") == 0)
		subcompositor = wl_registry_bind(reg, name,
		    &wl_subcompositor_interface, 1);
	else if (strcmp(interface, "wl_shm") == 0)
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (strcmp(interface, "wp_viewporter") == 0)
		viewporter = wl_registry_bind(reg, name,
		    &wp_viewporter_interface, 1);
	else if (strcmp(interface, "wl_seat") == 0 && seat == NULL) {
		seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
		wl_seat_add_listener(seat, &seat_listener, NULL);
	} else if (strcmp(interface, "xdg_wm_base") == 0) {
		shell = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(shell, &shell_listener, NULL);
	} else if (strcmp(interface, "zxdg_decoration_manager_v1") == 0)
		decorations = wl_registry_bind(reg, name,
		    &zxdg_decoration_manager_v1_interface, 1);
}

static void
global_remove(void *data __unused, struct wl_registry *reg __unused,
    uint32_t name __unused)
{
}

static const struct wl_registry_listener registry_listener = {
	.global = global,
	.global_remove = global_remove
};

/* As large as possible in the middle of the window. */
static void
arrange(void)
{
	int h, w;

	w = width;
	h = (int64_t)width * image_height / image_width;
	if (h > height) {
		h = height;
		w = (int64_t)height * image_width / image_height;
	}
	w = MAX(w, 1);
	h = MAX(h, 1);
	wp_viewport_set_destination(window_view, width, height);
	wp_viewport_set_destination(picture_view, w, h);
	wl_subsurface_set_position(place, (width - w) / 2, (height - h) / 2);
	/* The new size of the picture counts from its next commit. */
	wl_surface_commit(picture);
	wl_surface_commit(window);
}

static void
surface_configure(void *data __unused, struct xdg_surface *surface,
    uint32_t serial)
{
	xdg_surface_ack_configure(surface, serial);
	if (configured)
		arrange();
	configured = true;
}

static const struct xdg_surface_listener surface_listener = {
	.configure = surface_configure
};

static void
top_configure(void *data __unused, struct xdg_toplevel *t __unused,
    int32_t w, int32_t h, struct wl_array *states)
{
	uint32_t *state;

	fullscreen = false;
	wl_array_for_each(state, states)
		if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN)
			fullscreen = true;
	/* 0 leaves the choice to us. */
	if (w > 0)
		width = w;
	if (h > 0)
		height = h;
}

static void
top_close(void *data __unused, struct xdg_toplevel *t __unused)
{
	stop = 1;
}

static const struct xdg_toplevel_listener top_listener = {
	.configure = top_configure,
	.close = top_close
};

static void
frame_done(void *data __unused, struct wl_callback *callback,
    uint32_t t __unused)
{
	wl_callback_destroy(callback);
	waiting = false;
}

static const struct wl_callback_listener frame_listener = {
	.done = frame_done
};

static void
buffer_release(void *data, struct wl_buffer *buffer __unused)
{
	struct image *im;

	im = data;
	im->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {
	.release = buffer_release
};

/* The images, and one black pixel for the window. */
static struct wl_buffer *
make_buffers(void)
{
	struct wl_buffer *black;
	struct wl_shm_pool *pool;
	uint32_t *mem;
	size_t bytes, size;
	int i, mfd;

	bytes = (size_t)image_width * image_height * 4;
	size = bytes * NIMAGES + 4;
	mfd = shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600);
	if (mfd == -1 || ftruncate(mfd, size) != 0)
		err(1, "cannot get shared memory");
	mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (mem == MAP_FAILED)
		err(1, "cannot map shared memory");
	pool = wl_shm_create_pool(shm, mfd, size);
	for (i = 0; i < NIMAGES; i++) {
		images[i].data = mem + bytes / 4 * i;
		images[i].buffer = wl_shm_pool_create_buffer(pool, bytes * i,
		    image_width, image_height, image_width * 4,
		    WL_SHM_FORMAT_XRGB8888);
		wl_buffer_add_listener(images[i].buffer, &buffer_listener,
		    &images[i]);
	}
	black = wl_shm_pool_create_buffer(pool, bytes * NIMAGES, 1, 1, 4,
	    WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	close(mfd);
	return (black);
}

static void
open_window(bool full)
{
	struct wl_registry *registry;
	struct wl_region *empty;
	struct xdg_surface *surface;
	struct zxdg_toplevel_decoration_v1 *deco;

	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (compositor == NULL || subcompositor == NULL || shm == NULL ||
	    viewporter == NULL || shell == NULL)
		errx(1, "this desktop lacks something that is needed");

	window = wl_compositor_create_surface(compositor);
	picture = wl_compositor_create_surface(compositor);
	place = wl_subcompositor_get_subsurface(subcompositor, picture, window);
	/* Otherwise a new picture would wait for a change of the window. */
	wl_subsurface_set_desync(place);
	/* The mouse is for the window only. */
	empty = wl_compositor_create_region(compositor);
	wl_surface_set_input_region(picture, empty);
	wl_region_destroy(empty);
	window_view = wp_viewporter_get_viewport(viewporter, window);
	picture_view = wp_viewporter_get_viewport(viewporter, picture);

	surface = xdg_wm_base_get_xdg_surface(shell, window);
	xdg_surface_add_listener(surface, &surface_listener, NULL);
	top = xdg_surface_get_toplevel(surface);
	xdg_toplevel_add_listener(top, &top_listener, NULL);
	xdg_toplevel_set_title(top, "Camera");
	xdg_toplevel_set_app_id(top, "rp1view");
	xdg_toplevel_set_min_size(top, 160, 90);
	/* Without this, labwc draws no title and no border to pull at. */
	if (decorations != NULL) {
		deco = zxdg_decoration_manager_v1_get_toplevel_decoration(
		    decorations, top);
		zxdg_toplevel_decoration_v1_set_mode(deco,
		    ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
	if (full)
		xdg_toplevel_set_fullscreen(top, NULL);
	wl_surface_commit(window);
	while (!configured)
		if (wl_display_dispatch(display) == -1)
			err(1, "the desktop has ended");
	wl_surface_attach(window, make_buffers(), 0, 0);
	wl_surface_damage_buffer(window, 0, 0, 1, 1);
	arrange();
}

/* Save what is in the frame.  A new file each time. */
static void
save_photo(void)
{
	char name[64], path[PATH_MAX], stamp[32];
	FILE *out;
	uint8_t *rgb;
	time_t t;
	int error, i, pfd;

	t = time(NULL);
	strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&t));
	pfd = -1;
	for (i = 1; i < 100 && pfd == -1; i++) {
		if (i == 1)
			snprintf(name, sizeof(name), "camera-%s.png", stamp);
		else
			snprintf(name, sizeof(name), "camera-%s-%d.png", stamp,
			    i);
		snprintf(path, sizeof(path), "%s/%s", directory, name);
		pfd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
		if (pfd == -1 && errno != EEXIST)
			break;
	}
	if (pfd == -1) {
		say("cannot save in %s: %s", directory, strerror(errno));
		return;
	}
	out = fdopen(pfd, "w");
	rgb = malloc((size_t)image_width * image_height * 3);
	if (out == NULL || rgb == NULL)
		err(1, "cannot save a photo");
	error = bayer_to_rgb(&frame, &params, rgb) != 0 ||
	    png_write(out, rgb, image_width, image_height) != 0;
	if (fclose(out) != 0 || error != 0) {
		say("cannot save %s: %s", name, strerror(errno));
		unlink(path);
	} else
		say("saved %s", name);
	free(rgb);
}

/* Follow the light. */
static void
adjust(void)
{
	struct bayer_stats st;
	double blue, red, step;

	if (settle > 0) {
		settle--;
		return;
	}
	if (++turn % MEASURE_EVERY != 0 && have_wb)
		return;
	bayer_measure(&frame, params.black, &st);
	bayer_white_balance(&st, &red, &blue);
	step = have_wb ? WB_STEP : 1;
	params.red += (red - params.red) * step;
	params.blue += (blue - params.blue) * step;
	have_wb = true;
	if (auto_exposure && exposure_adjust(&st, params.black, TARGET,
	    &limits, &exposure) != 0) {
		cam_set_control(fd, V4L2_CID_EXPOSURE, "the exposure",
		    exposure.lines);
		cam_set_control(fd, V4L2_CID_GAIN, "the gain", exposure.gain);
		settle = ADJUST_DELAY;
	}
}

static void
present(void)
{
	struct image *im;
	int i;

	/* The compositor asks for no new one while the window is hidden. */
	if (waiting)
		return;
	im = NULL;
	for (i = 0; i < NIMAGES; i++)
		if (!images[i].busy)
			im = &images[i];
	if (im == NULL)
		return;
	if (bayer_to_xrgb(&frame, &params, im->data) != 0)
		errx(1, "cannot convert the frame");
	im->busy = waiting = true;
	wl_surface_attach(picture, im->buffer, 0, 0);
	wl_surface_damage_buffer(picture, 0, 0, image_width, image_height);
	wl_callback_add_listener(wl_surface_frame(picture), &frame_listener,
	    NULL);
	wl_surface_commit(picture);
	shown++;
	second_shown++;
}

/* Handle events of the desktop, and wait up to 100 ms for these or a frame. */
static bool
wait_events(void)
{
	struct pollfd pfd[2];
	int n;

	while (wl_display_prepare_read(display) != 0)
		if (wl_display_dispatch_pending(display) == -1)
			errx(1, "the desktop has ended");
	wl_display_flush(display);
	pfd[0].fd = wl_display_get_fd(display);
	pfd[1].fd = fd;
	pfd[0].events = pfd[1].events = POLLIN;
	pfd[0].revents = pfd[1].revents = 0;
	n = poll(pfd, 2, 100);
	if (n > 0 && pfd[0].revents != 0) {
		if (wl_display_read_events(display) == -1)
			errx(1, "the desktop has ended");
	} else
		wl_display_cancel_read(display);
	if (wl_display_dispatch_pending(display) == -1)
		errx(1, "the desktop has ended");
	return (n > 0 && pfd[1].revents != 0);
}

/*
 * Show this many frames, or stop.  Returns the sharpness of the last one if
 * asked for.
 */
static double
show_frames(int count, bool measure)
{
	struct pollfd pfd;
	double sharp, t;
	unsigned int idx, newer;

	sharp = 0;
	while (count > 0 && !stop) {
		if (!wait_events()) {
			t = now();
			update_title(t);
			if (t - last_frame > FRAME_TIMEOUT)
				errx(1, "no frame within %.0f seconds, see "
				    "dmesg(8)", FRAME_TIMEOUT);
			continue;
		}
		idx = cam_get_frame(fd, frame_size);
		received++;
		/* When we are late, show the newest one. */
		while (!focusing) {
			pfd.fd = fd;
			pfd.events = POLLIN;
			if (poll(&pfd, 1, 0) != 1)
				break;
			newer = cam_get_frame(fd, frame_size);
			received++;
			cam_queue(fd, idx);
			idx = newer;
		}
		last_frame = now();
		frame.data = cam_data(idx);
		if (!focusing)
			adjust();
		if (--count == 0 && measure)
			sharp = bayer_sharpness(&frame, params.black);
		present();
		if (want_photo && !focusing && have_wb) {
			want_photo = false;
			save_photo();
		}
		cam_queue(fd, idx);
		update_title(last_frame);
	}
	return (sharp);
}

static void
move_lens(int position)
{
	cam_set_control(fd, V4L2_CID_FOCUS_ABSOLUTE, "the focus", position);
	cam_drop_old(fd, frame_size);
}

static double
measure_focus(void *arg __unused, int position)
{
	if (stop)
		return (0);
	move_lens(position);
	return (show_frames(FOCUS_DELAY + 1, true));
}

/* The picture stays live during this. */
static void
find_focus(void)
{
	struct focus_result res;
	int max, min, old;

	if (!cam_get_control(fd, V4L2_CID_FOCUS_ABSOLUTE, &min, &max, &old)) {
		say("this camera has no lens that can be moved");
		return;
	}
	say("focusing");
	focusing = true;
	if (focus_search(min, max, measure_focus, NULL, &res) == 0 && !stop) {
		/* Come from the same side as in the search. */
		move_lens(MAX(min, res.position - (max - min) / 16));
		show_frames(FOCUS_DELAY, false);
		move_lens(res.position);
		say("focus %d", res.position);
	} else {
		move_lens(old);
		if (!stop)
			say("nothing in the middle to focus on");
	}
	focusing = false;
}

int
main(int argc, char **argv)
{
	struct rusage ru;
	struct v4l2_capability cap;
	const char *device, *flip;
	char *end;
	double begin, cpu, t;
	unsigned int h, w;
	long seconds;
	int ch, type;
	bool full;

	device = "/dev/video0";
	flip = NULL;
	directory = getenv("HOME");
	full = false;
	seconds = 0;
	w = 1920;
	h = 1080;
	while ((ch = getopt(argc, argv, "aD:d:F:fs:t:")) != -1) {
		switch (ch) {
		case 'a':
			want_focus = true;
			break;
		case 'D':
			directory = optarg;
			break;
		case 'd':
			device = optarg;
			break;
		case 'F':
			flip = optarg;
			break;
		case 'f':
			full = true;
			break;
		case 's':
			if (sscanf(optarg, "%ux%u", &w, &h) != 2)
				usage();
			break;
		case 't':
			seconds = strtol(optarg, &end, 10);
			if (*optarg == '\0' || *end != '\0' || seconds < 1)
				usage();
			break;
		default:
			usage();
		}
	}
	if (argc != optind)
		usage();
	if (directory == NULL || *directory == '\0')
		directory = ".";
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	fd = open(device, O_RDWR | O_CLOEXEC);
	if (fd == -1)
		err(1, "%s", device);
	if (cam_ioctl(fd, VIDIOC_QUERYCAP, &cap) != 0)
		err(1, "%s", device);
	if ((cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) == 0 ||
	    (cap.capabilities & V4L2_CAP_STREAMING) == 0)
		errx(1, "%s: not a camera", device);
	/* The driver remembers it.  It has an effect on the format. */
	if (flip != NULL)
		cam_set_flip(fd, flip);
	cam_set_format(fd, w, h, 0, &frame, &frame_size);
	cam_set_control(fd, V4L2_CID_PRIVATE_BASE, "the test pattern", 0);
	auto_exposure = cam_get_control(fd, V4L2_CID_EXPOSURE,
	    &limits.min_lines, &limits.max_lines, &exposure.lines) &&
	    cam_get_control(fd, V4L2_CID_GAIN, &limits.min_gain,
	    &limits.max_gain, &exposure.gain);
	limits.max_gain = MIN(limits.max_gain, 255);
	image_width = width = w / 2;
	image_height = height = h / 2;

	display = wl_display_connect(NULL);
	if (display == NULL)
		errx(1, "no Wayland desktop, start this from a terminal there");
	/* First the camera: without it there is no window to look at. */
	cam_start(fd);
	cam_skip(fd, frame_size, 2);
	open_window(full);

	begin = last_frame = now();
	while (!stop && (seconds == 0 || now() - begin < seconds)) {
		show_frames(1, false);
		/* Not before the exposure is right. */
		if (want_focus && have_wb && settle == 0) {
			want_focus = false;
			find_focus();
		}
	}
	t = now() - begin;
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (cam_ioctl(fd, VIDIOC_STREAMOFF, &type) != 0)
		warn("cannot stop the camera");
	wl_display_disconnect(display);
	getrusage(RUSAGE_SELF, &ru);
	cpu = ru.ru_utime.tv_sec + ru.ru_stime.tv_sec +
	    (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
	printf("%ld frames in %.1f seconds, %ld shown (%.1f per second), "
	    "%.0f%% of a CPU\n", received, t, shown, t > 0 ? shown / t : 0,
	    t > 0 ? cpu / t * 100 : 0);
	return (0);
}
