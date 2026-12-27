/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * wlgles|wlgl [-r word] [-s seconds] [-b bits] [-f] [-i]
 *
 * Test of OpenGL ES (wlgles) or, built with DESKTOP_GL, of the OpenGL of the
 * desktop (wlgl) in a window of Wayland: draws a turning cube until the window
 * is closed, or for some seconds, and counts the images.  Pixels of the first
 * images are read back.
 *	-r	the renderer has to contain this word (default: V3D)
 *	-b	bits of each colour: 8 (default) or 10
 *	-f	the whole screen
 *	-i	do not wait for the display between two images
 */
#include <sys/types.h>
#include <err.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#ifdef DESKTOP_GL
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#else
#include <GLES2/gl2.h>
#endif

#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-client-protocol.h"

static struct wl_compositor *compositor;
static struct xdg_wm_base *shell;
static struct zxdg_decoration_manager_v1 *decorations;
static struct wl_egl_window *window;
static int width = 800, height = 600, failures, resized;
static bool configured, closed, waiting;
static volatile sig_atomic_t stop;

static void
check(bool ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

static void
on_signal(int sig __unused)
{
	stop = 1;
}

static void
ping(void *data __unused, struct xdg_wm_base *base, uint32_t serial)
{
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener shell_listener = { .ping = ping };

static void
global(void *data __unused, struct wl_registry *reg, uint32_t name,
    const char *interface, uint32_t version __unused)
{
	if (strcmp(interface, "wl_compositor") == 0)
		compositor = wl_registry_bind(reg, name,
		    &wl_compositor_interface, 1);
	else if (strcmp(interface, "xdg_wm_base") == 0) {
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

static void
surface_configure(void *data __unused, struct xdg_surface *surface,
    uint32_t serial)
{
	xdg_surface_ack_configure(surface, serial);
	configured = true;
}

static const struct xdg_surface_listener surface_listener = {
	.configure = surface_configure
};

static void
top_configure(void *data __unused, struct xdg_toplevel *top __unused,
    int32_t w, int32_t h, struct wl_array *states __unused)
{
	if (w <= 0 || h <= 0 || (w == width && h == height))
		return;
	width = w;
	height = h;
	if (window != NULL) {
		wl_egl_window_resize(window, w, h, 0, 0);
		resized++;
	}
}

static void
top_close(void *data __unused, struct xdg_toplevel *top __unused)
{
	closed = true;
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

/* Handles what the compositor sent, and waits up to ms milliseconds for more */
static bool
events(struct wl_display *display, int ms)
{
	struct pollfd fd = { .fd = wl_display_get_fd(display),
	    .events = POLLIN };

	while (wl_display_prepare_read(display) != 0)
		if (wl_display_dispatch_pending(display) == -1)
			return (false);
	wl_display_flush(display);
	if (poll(&fd, 1, ms) > 0) {
		if (wl_display_read_events(display) == -1)
			return (false);
	} else
		wl_display_cancel_read(display);
	return (wl_display_dispatch_pending(display) != -1);
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9);
}

#ifdef DESKTOP_GL
#define VERSION "#version 120\n"
#define PRECISION ""
#define API EGL_OPENGL_API
#define API_BIT EGL_OPENGL_BIT
#else
#define VERSION ""
#define PRECISION "precision mediump float;\n"
#define API EGL_OPENGL_ES_API
#define API_BIT EGL_OPENGL_ES2_BIT
#endif

static const char vertex_source[] = VERSION
    "attribute vec3 position;\n"
    "attribute vec3 colour;\n"
    "uniform vec2 turn;\n"
    "uniform float aspect;\n"
    "varying vec3 c;\n"
    "void main() {\n"
    "	vec3 p = position;\n"
    "	p.xz = vec2(p.x * cos(turn.x) + p.z * sin(turn.x),\n"
    "	    p.z * cos(turn.x) - p.x * sin(turn.x));\n"
    "	p.yz = vec2(p.y * cos(turn.y) - p.z * sin(turn.y),\n"
    "	    p.y * sin(turn.y) + p.z * cos(turn.y));\n"
    "	float w = 4.0 - p.z;\n"
    "	gl_Position = vec4(p.x * 1.8 / aspect, p.y * 1.8,\n"
    "	    (2.0 - p.z) * w / 4.0 - w * 0.5, w);\n"
    "	c = colour;\n"
    "}\n";
static const char fragment_source[] = VERSION PRECISION
    "varying vec3 c;\n"
    "void main() { gl_FragColor = vec4(c, 1.0); }\n";

static GLuint
shader(GLuint prog, GLenum type, const char *source)
{
	char log[1024];
	GLuint s;
	GLint ok;

	s = glCreateShader(type);
	glShaderSource(s, 1, &source, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		errx(1, "shader: %s", log);
	}
	glAttachShader(prog, s);
	return (s);
}

/* The faces: x, y, z and the colour of each corner */
static GLfloat cube[6 * 6 * 6];

static void
make_cube(void)
{
	static const float colours[6][3] = {
	    { 1, 0, 0 }, { 0, 1, 1 }, { 0, 1, 0 },
	    { 1, 0, 1 }, { 0, 0, 1 }, { 1, 1, 0 } };
	static const int corners[6][2] = {
	    { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, -1 }, { 1, 1 }, { -1, 1 } };
	GLfloat *p;
	int axis, face, i;

	p = cube;
	for (face = 0; face < 6; face++) {
		axis = face / 2;
		for (i = 0; i < 6; i++) {
			p[axis] = face % 2 == 0 ? 1 : -1;
			p[(axis + 1) % 3] = corners[i][0];
			p[(axis + 2) % 3] = corners[i][1];
			memcpy(p + 3, colours[face], sizeof(colours[face]));
			p += 6;
		}
	}
}

static bool
pixel(int x, int y, int r, int g, int b)
{
	uint8_t p[4];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
	if (abs(p[0] - r) <= 2 && abs(p[1] - g) <= 2 && abs(p[2] - b) <= 2)
		return (true);
	printf("pixel %d,%d is %d %d %d and not %d %d %d\n", x, y, p[0], p[1],
	    p[2], r, g, b);
	return (false);
}

#ifdef DESKTOP_GL
/*
 * What OpenGL ES does not have: fixed functions, glBegin and quads.  Draws a
 * yellow square in the lower left corner, from pixel 10 to 50.
 */
static void
old_square(GLuint prog)
{
	glUseProgram(0);
	glDisable(GL_DEPTH_TEST);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, width, 0, height, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glTranslatef(10, 10, 0);
	glBegin(GL_QUADS);
	glColor3f(1, 1, 0);
	glVertex2f(0, 0);
	glVertex2f(40, 0);
	glVertex2f(40, 40);
	glVertex2f(0, 40);
	glEnd();
	glEnable(GL_DEPTH_TEST);
	glUseProgram(prog);
}
#endif

/* Mesa sorts more bits first, which this display cannot show directly. */
static EGLConfig
choose(EGLDisplay egl, int bits)
{
	static const EGLint attr[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, API_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_DEPTH_SIZE, 16, EGL_NONE
	};
	EGLConfig all[256];
	EGLint alpha, format, i, n, red;

	if (!eglChooseConfig(egl, attr, all, 256, &n))
		n = 0;
	for (i = 0; i < n; i++) {
		eglGetConfigAttrib(egl, all[i], EGL_RED_SIZE, &red);
		eglGetConfigAttrib(egl, all[i], EGL_ALPHA_SIZE, &alpha);
		if (red != bits || alpha != 0)
			continue;
		eglGetConfigAttrib(egl, all[i], EGL_NATIVE_VISUAL_ID, &format);
		printf("format %.4s\n", (const char *)&format);
		return (all[i]);
	}
	errx(1, "no configuration with %d bits", bits);
}

int
main(int argc, char **argv)
{
	static const EGLint context_attr[] = {
#ifdef DESKTOP_GL
		EGL_CONTEXT_MAJOR_VERSION, 2, EGL_CONTEXT_MINOR_VERSION, 1,
#else
		EGL_CONTEXT_CLIENT_VERSION, 2,
#endif
		EGL_NONE
	};
	const char *word = "V3D", *renderer;
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_surface *surface;
	struct xdg_surface *xsurface;
	struct xdg_toplevel *top;
	struct zxdg_toplevel_decoration_v1 *deco = NULL;
	EGLDisplay egl;
	EGLContext context;
	EGLSurface target;
	EGLConfig config;
	GLuint prog;
	GLint ok, turn, aspect;
	double begin, last, longest, t;
	float a;
	long frames;
	int bits = 8, ch, seconds = 0;
	bool full = false, wait = true;

	while ((ch = getopt(argc, argv, "b:fir:s:")) != -1) {
		switch (ch) {
		case 'b': bits = atoi(optarg); break;
		case 'f': full = true; break;
		case 'i': wait = false; break;
		case 'r': word = optarg; break;
		case 's': seconds = atoi(optarg); break;
		default:
			errx(1, "usage: wlgles|wlgl [-r word] [-s seconds] "
			    "[-b bits] [-f] [-i]");
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	if ((display = wl_display_connect(NULL)) == NULL)
		err(1, "no Wayland compositor");
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (compositor == NULL || shell == NULL)
		errx(1, "the compositor has no windows");

	egl = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, NULL);
	if (egl == EGL_NO_DISPLAY || !eglInitialize(egl, NULL, NULL))
		errx(1, "EGL for Wayland: 0x%x", eglGetError());
	eglBindAPI(API);
	config = choose(egl, bits);
	context = eglCreateContext(egl, config, EGL_NO_CONTEXT, context_attr);
	if (context == EGL_NO_CONTEXT)
		errx(1, "context: 0x%x", eglGetError());

	surface = wl_compositor_create_surface(compositor);
	xsurface = xdg_wm_base_get_xdg_surface(shell, surface);
	xdg_surface_add_listener(xsurface, &surface_listener, NULL);
	top = xdg_surface_get_toplevel(xsurface);
	xdg_toplevel_add_listener(top, &top_listener, NULL);
	xdg_toplevel_set_title(top, "wlgles");
	xdg_toplevel_set_app_id(top, "wlgles");
	/* Without this, labwc draws no title and no border to pull at. */
	if (decorations != NULL) {
		deco = zxdg_decoration_manager_v1_get_toplevel_decoration(
		    decorations, top);
		zxdg_toplevel_decoration_v1_set_mode(deco,
		    ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
	if (full)
		xdg_toplevel_set_fullscreen(top, NULL);
	wl_surface_commit(surface);
	while (!configured)
		if (wl_display_dispatch(display) == -1)
			err(1, "compositor");

	window = wl_egl_window_create(surface, width, height);
	target = eglCreatePlatformWindowSurface(egl, config, window, NULL);
	if (target == EGL_NO_SURFACE ||
	    !eglMakeCurrent(egl, target, target, context))
		errx(1, "window: 0x%x", eglGetError());
	/* Mesa would wait without end while the window cannot be seen. */
	eglSwapInterval(egl, 0);
	renderer = (const char *)glGetString(GL_RENDERER);
	if (renderer == NULL)
		errx(1, "no OpenGL, start this with gpu-run");
	printf("%s, %s, %dx%d\n", renderer, glGetString(GL_VERSION), width,
	    height);
	check(strstr(renderer, word) != NULL, "renderer");

	prog = glCreateProgram();
	shader(prog, GL_VERTEX_SHADER, vertex_source);
	shader(prog, GL_FRAGMENT_SHADER, fragment_source);
	glBindAttribLocation(prog, 0, "position");
	glBindAttribLocation(prog, 1, "colour");
	glLinkProgram(prog);
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok)
		errx(1, "program");
	glUseProgram(prog);
	turn = glGetUniformLocation(prog, "turn");
	aspect = glGetUniformLocation(prog, "aspect");
	make_cube();
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 24, cube);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 24, cube + 3);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glEnable(GL_DEPTH_TEST);
	glClearColor(0.2f, 0.2f, 0.2f, 1);

	frames = 0;
	longest = 0;
	begin = last = now();
	while (!stop && !closed && (seconds == 0 || last - begin < seconds)) {
		/* The first images show the blue face from the front. */
		a = frames < 3 ? 0 : (last - begin);
		glViewport(0, 0, width, height);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glUniform2f(turn, a, a * 0.7f);
		glUniform1f(aspect, (float)width / height);
		glDrawArrays(GL_TRIANGLES, 0, 36);
#ifdef DESKTOP_GL
		old_square(prog);
		if (frames < 3)
			check(pixel(30, 30, 255, 255, 0) &&
			    pixel(55, 30, 51, 51, 51), "fixed functions");
#endif
		if (frames < 3)
			check(pixel(width / 2, height / 2, 0, 0, 255) &&
			    pixel(2, 2, 51, 51, 51) &&
			    pixel(width - 3, height - 3, 51, 51, 51),
			    "pixels");
		if (wait) {
			waiting = true;
			wl_callback_add_listener(wl_surface_frame(surface),
			    &frame_listener, NULL);
		}
		if (!eglSwapBuffers(egl, target)) {
			printf("eglSwapBuffers: 0x%x\n", eglGetError());
			failures++;
			break;
		}
		do {
			if (!events(display, waiting ? 100 : 0)) {
				warn("compositor");
				failures++;
				stop = 1;
			}
			t = now();
		} while (waiting && !stop && !closed &&
		    (seconds == 0 || t - begin < seconds));
		if (frames > 0 && t - last > longest)
			longest = t - last;
		last = t;
		frames++;
	}
	check(glGetError() == GL_NO_ERROR, "no error of OpenGL");
	t = last - begin;
	printf("%ld images in %.1f seconds, %.1f per second, longest pause "
	    "%.0f ms, %d changes of the size, last %dx%d\n", frames, t,
	    t > 0 ? frames / t : 0, longest * 1000, resized, width, height);

	eglMakeCurrent(egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(egl, target);
	wl_egl_window_destroy(window);
	eglTerminate(egl);
	if (deco != NULL)
		zxdg_toplevel_decoration_v1_destroy(deco);
	xdg_toplevel_destroy(top);
	xdg_surface_destroy(xsurface);
	wl_surface_destroy(surface);
	wl_display_disconnect(display);
	printf("failures: %d\n", failures);
	return (failures != 0);
}
