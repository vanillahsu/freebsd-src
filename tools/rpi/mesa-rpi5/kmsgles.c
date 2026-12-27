/*
 * OpenGL ES 2 on the display, with GBM and KMS and no window system.
 *
 * kmsgles [-r word] [-s seconds] [-n] [-d device]
 *	-r	has to be in the name of the renderer
 *	-s	how long to draw the animation
 *	-n	does not check what the display shows, e.g. if /dev/ttyv0 is busy
 *
 * First it shows four colors and compares what the framebuffer of the console
 * has with what it has drawn.  Then a textured cube turns at the rate of the
 * display.  The end gives the display back to the console.
 */
#include <sys/types.h>
#include <sys/fbio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

static int failures, fd;
static uint32_t crtc, connector, plane;
static drmModeModeInfo mode;
static struct gbm_surface *surface;
static struct gbm_bo *shown;
static EGLDisplay display;
static EGLSurface window;

#define	check(ok, ...) do {						\
	bool ok_ = (ok);						\
	printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__);	\
	printf("\n"); fflush(stdout);					\
	if (!ok_) failures++;						\
} while (0)

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9);
}

/* The display, its mode and a format that it can show */
static uint32_t
setup_display(void)
{
	drmModeRes *res;
	drmModeConnector *conn;
	drmModePlaneRes *planes;
	drmModePlane *p;
	uint32_t format;

	res = drmModeGetResources(fd);
	if (res == NULL || res->count_crtcs < 1 || res->count_connectors < 1)
		err(1, "resources of the display");
	crtc = res->crtcs[0];
	connector = res->connectors[0];
	conn = drmModeGetConnector(fd, connector);
	if (conn == NULL || conn->connection != DRM_MODE_CONNECTED ||
	    conn->count_modes < 1)
		errx(1, "no display");
	mode = conn->modes[0];
	if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0)
		err(1, "planes");
	planes = drmModeGetPlaneResources(fd);
	if (planes == NULL || planes->count_planes < 1)
		errx(1, "no plane");
	plane = planes->planes[0];
	p = drmModeGetPlane(fd, plane);
	if (p == NULL || p->count_formats < 1)
		errx(1, "no format");
	format = p->formats[0];
	drmModeFreePlane(p);
	drmModeFreePlaneResources(planes);
	drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	return (format);
}

static void
setup_egl(struct gbm_device *gbm, uint32_t format)
{
	static const EGLint context_attr[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE
	};
	static const EGLint config_attr[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_DEPTH_SIZE, 16, EGL_NONE
	};
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_display;
	EGLConfig configs[64], config;
	EGLContext context;
	EGLint i, id, n;

	get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
	    eglGetProcAddress("eglGetPlatformDisplayEXT");
	display = get_display(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL))
		errx(1, "EGL: %#x", eglGetError());
	eglBindAPI(EGL_OPENGL_ES_API);
	if (!eglChooseConfig(display, config_attr, configs, 64, &n))
		errx(1, "configurations: %#x", eglGetError());
	config = NULL;
	for (i = 0; i < n && config == NULL; i++) {
		if (eglGetConfigAttrib(display, configs[i],
		    EGL_NATIVE_VISUAL_ID, &id) && (uint32_t)id == format)
			config = configs[i];
	}
	if (config == NULL)
		errx(1, "no configuration for the format %.4s",
		    (const char *)&format);
	surface = gbm_surface_create(gbm, mode.hdisplay, mode.vdisplay, format,
	    GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	if (surface == NULL)
		err(1, "GBM surface");
	context = eglCreateContext(display, config, EGL_NO_CONTEXT,
	    context_attr);
	window = eglCreateWindowSurface(display, config,
	    (EGLNativeWindowType)surface, NULL);
	if (context == EGL_NO_CONTEXT || window == EGL_NO_SURFACE ||
	    !eglMakeCurrent(display, window, window, context))
		errx(1, "context: %#x", eglGetError());
}

static void
fb_destroy(struct gbm_bo *bo, void *data)
{
	(void)bo;
	drmModeRmFB(fd, (uint32_t)(uintptr_t)data);
}

static uint32_t
fb_of(struct gbm_bo *bo)
{
	uint32_t handles[4] = { 0 }, id, offsets[4] = { 0 }, pitches[4] = { 0 };

	id = (uint32_t)(uintptr_t)gbm_bo_get_user_data(bo);
	if (id != 0)
		return (id);
	handles[0] = gbm_bo_get_handle(bo).u32;
	pitches[0] = gbm_bo_get_stride(bo);
	offsets[0] = gbm_bo_get_offset(bo, 0);
	if (drmModeAddFB2(fd, gbm_bo_get_width(bo), gbm_bo_get_height(bo),
	    gbm_bo_get_format(bo), handles, pitches, offsets, &id, 0) != 0)
		err(1, "framebuffer");
	gbm_bo_set_user_data(bo, (void *)(uintptr_t)id, fb_destroy);
	return (id);
}

static void
on_flip(int f, unsigned int seq, unsigned int sec, unsigned int usec, void *arg)
{
	unsigned int *seqp = arg;

	(void)f; (void)sec; (void)usec;
	*seqp = seq;
}

/* Shows what was drawn, and returns the number of the refresh. */
static unsigned int
show(void)
{
	drmEventContext ev = { .version = 2, .page_flip_handler = on_flip };
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	struct gbm_bo *bo;
	unsigned int seq;

	if (!eglSwapBuffers(display, window))
		errx(1, "swap: %#x", eglGetError());
	bo = gbm_surface_lock_front_buffer(surface);
	if (bo == NULL)
		err(1, "front buffer");
	seq = 0;
	if (shown == NULL) {
		if (drmModeSetCrtc(fd, crtc, fb_of(bo), 0, 0, &connector, 1,
		    &mode) != 0)
			err(1, "display");
	} else {
		if (drmModePageFlip(fd, crtc, fb_of(bo),
		    DRM_MODE_PAGE_FLIP_EVENT, &seq) != 0)
			err(1, "flip");
		while (seq == 0) {
			if (poll(&pfd, 1, 5000) != 1)
				errx(1, "the flip does not end");
			drmHandleEvent(fd, &ev);
		}
		gbm_surface_release_buffer(surface, shown);
	}
	shown = bo;
	return (seq);
}

/* Four rectangles, each cleared with its color, the first at the top left */
static void
test_colors(bool verify)
{
	static const uint32_t colors[4] = { 0xff0000, 0x00ff00, 0x0000ff,
	    0xffff00 };
	volatile uint32_t *screen;
	struct fbtype type;
	uint32_t c, got[4], order, x, y;
	size_t stride;
	unsigned int bad;
	int h, i, tty, w;

	w = mode.hdisplay;
	h = mode.vdisplay;
	glEnable(GL_SCISSOR_TEST);
	for (i = 0; i < 4; i++) {
		c = colors[i];
		glScissor(i % 2 * (w / 2), (1 - i / 2) * (h / 2), w / 2, h / 2);
		glClearColor((c >> 16) / 255.0f, (c >> 8 & 0xff) / 255.0f,
		    (c & 0xff) / 255.0f, 1);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	glDisable(GL_SCISSOR_TEST);
	show();
	check(glGetError() == GL_NO_ERROR, "the first image is shown");
	if (!verify)
		return;
	tty = open("/dev/ttyv0", O_RDWR | O_NOCTTY);
	if (tty == -1 || ioctl(tty, FBIOGTYPE, &type) == -1)
		err(1, "/dev/ttyv0");
	screen = mmap(NULL, type.fb_size, PROT_READ, MAP_SHARED, tty, 0);
	if (screen == MAP_FAILED)
		err(1, "framebuffer of the console");
	stride = type.fb_size / type.fb_height / 4;
	order = gbm_bo_get_format(shown);
	bad = 0;
	for (y = 0; y < (uint32_t)h / 2 * 2; y++)
		for (x = 0; x < (uint32_t)w / 2 * 2; x++) {
			c = colors[y / (h / 2) * 2 + x / (w / 2)];
			if (order == DRM_FORMAT_XBGR8888 ||
			    order == DRM_FORMAT_ABGR8888)
				c = c >> 16 | (c & 0xff00) | (c & 0xff) << 16;
			bad += (screen[y * stride + x] & 0xffffff) != c;
		}
	for (i = 0; i < 4; i++)
		got[i] = screen[(h / 4 + i / 2 * (h / 2)) * stride + w / 4 +
		    i % 2 * (w / 2)] & 0xffffff;
	check(bad == 0, "the display shows it: %u wrong pixels, "
	    "%06x %06x %06x %06x", bad, got[0], got[1], got[2], got[3]);
	munmap(__DEVOLATILE(void *, screen), type.fb_size);
	close(tty);
}

static GLuint
shader(GLenum type, const char *src)
{
	char log[1000];
	GLuint s;
	GLint ok;

	s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		errx(1, "shader: %s", log);
	}
	return (s);
}

/* A cube with a face for each color, and a pattern on it */
static void
cube(double seconds)
{
	static const float corner[6][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 },
	    { -1, -1 }, { 1, 1 }, { -1, 1 } };
	float data[36][8], angle, late;
	uint8_t pixels[64 * 64 * 3];
	GLuint p, tex, vbo;
	GLint uangle, uaspect;
	double end, last, most, start, t;
	unsigned int seq, prev;
	int axis, face, frames, i, missed, side, x, y;

	p = glCreateProgram();
	glAttachShader(p, shader(GL_VERTEX_SHADER,
	    "attribute vec3 pos; attribute vec3 col; attribute vec2 uv;\n"
	    "uniform float angle, aspect; varying vec3 c; varying vec2 t;\n"
	    "void main() {\n"
	    " float s = sin(angle), k = cos(angle);\n"
	    " float u = sin(angle * .7), w = cos(angle * .7);\n"
	    " vec3 a = vec3(k * pos.x + s * pos.z, pos.y, k * pos.z - s * pos.x);\n"
	    " vec3 b = vec3(a.x, w * a.y - u * a.z, u * a.y + w * a.z - 5.);\n"
	    " gl_Position = vec4(b.x * 2. / aspect, b.y * 2., -b.z * 1.2 - 2.2, -b.z);\n"
	    " c = col; t = uv; }"));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER,
	    "precision mediump float; varying vec3 c; varying vec2 t;\n"
	    "uniform sampler2D tex;\n"
	    "void main() { gl_FragColor = vec4(c * texture2D(tex, t).rgb, 1); }"));
	glBindAttribLocation(p, 0, "pos");
	glBindAttribLocation(p, 1, "col");
	glBindAttribLocation(p, 2, "uv");
	glLinkProgram(p);
	glUseProgram(p);
	uangle = glGetUniformLocation(p, "angle");
	uaspect = glGetUniformLocation(p, "aspect");
	for (i = face = 0; face < 6; face++) {
		axis = face / 2;
		side = face % 2 * 2 - 1;
		for (x = 0; x < 6; x++, i++) {
			data[i][axis] = side;
			data[i][(axis + 1) % 3] = corner[x][0];
			data[i][(axis + 2) % 3] = corner[x][1];
			for (y = 0; y < 3; y++)
				data[i][3 + y] = (face + 1) >> y & 1 ? 1 : .25;
			data[i][6] = corner[x][0] / 2 + .5;
			data[i][7] = corner[x][1] / 2 + .5;
		}
	}
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(data), data, GL_STATIC_DRAW);
	for (i = 0; i < 3; i++) {
		glVertexAttribPointer(i, i == 2 ? 2 : 3, GL_FLOAT, GL_FALSE,
		    sizeof(data[0]), (void *)(i * 3 * sizeof(float)));
		glEnableVertexAttribArray(i);
	}
	for (y = 0; y < 64; y++)
		for (x = 0; x < 64; x++)
			memset(&pixels[(y * 64 + x) * 3], (x / 8 + y / 8) % 2 ?
			    255 : 140, 3);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 64, 64, 0, GL_RGB,
	    GL_UNSIGNED_BYTE, pixels);
	glGenerateMipmap(GL_TEXTURE_2D);
	glEnable(GL_DEPTH_TEST);
	glClearColor(.1, .1, .2, 1);

	start = last = now();
	end = start + seconds;
	prev = 0;
	frames = missed = 0;
	most = 0;
	do {
		angle = (now() - start) * .8;
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glUniform1f(uangle, angle);
		glUniform1f(uaspect, (float)mode.hdisplay / mode.vdisplay);
		glDrawArrays(GL_TRIANGLES, 0, 36);
		seq = show();
		if (prev != 0)
			missed += seq - prev - 1;
		prev = seq;
		t = now();
		late = t - last;
		last = t;
		if (frames++ > 0 && late > most)
			most = late;
	} while (last < end);
	check(glGetError() == GL_NO_ERROR, "%d frames, %.1f per second, "
	    "%d refreshes missed, longest frame %.1f ms", frames,
	    frames / (last - start), missed, most * 1e3);
}

int
main(int argc, char **argv)
{
	const char *device = "/dev/dri/card1", *renderer, *word = "";
	struct gbm_device *gbm;
	double seconds = 5;
	uint32_t format;
	bool verify = true;
	int ch;

	while ((ch = getopt(argc, argv, "d:nr:s:")) != -1) {
		switch (ch) {
		case 'd': device = optarg; break;
		case 'n': verify = false; break;
		case 'r': word = optarg; break;
		case 's': seconds = atof(optarg); break;
		default: errx(1, "usage: kmsgles [-r word] [-s seconds] [-n] "
		    "[-d device]");
		}
	}
	fd = open(device, O_RDWR | O_CLOEXEC);
	if (fd == -1)
		err(1, "%s", device);
	format = setup_display();
	gbm = gbm_create_device(fd);
	if (gbm == NULL)
		errx(1, "GBM");
	setup_egl(gbm, format);
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("%s: %s, %dx%d, %d Hz, %.4s, buffers of %s\n", device, renderer,
	    mode.hdisplay, mode.vdisplay, mode.vrefresh, (const char *)&format,
	    gbm_device_get_backend_name(gbm));
	check(strstr(renderer, word) != NULL, "renderer");
	if (failures != 0)
		return (1);
	test_colors(verify);
	if (seconds > 0)
		cube(seconds);
	drmModeSetCrtc(fd, crtc, 0, 0, 0, NULL, 0, NULL);
	printf("failures: %d\n", failures);
	return (failures != 0);
}
