/*
 * OpenGL ES 2 on the display, with GBM and KMS and no window system.
 *
 * kmsgles [-r word] [-s seconds] [-n] [-w] [-d device]
 *	-r	has to be in the name of the renderer
 *	-s	how long to draw the animation
 *	-n	does not check what the display shows, e.g. if /dev/ttyv0 is busy
 *	-w	like a Wayland compositor based on wlroots, see below
 *
 * First it shows four colors and compares what the framebuffer of the console
 * has with what it has drawn.  Then a textured cube turns at the rate of the
 * display.  The end gives the display back to the console.
 *
 * With -w it makes the same requests as wlroots 0.20 with its legacy interface
 * for the display: it opens the devices by the names that libdrm finds, once
 * for the display, for drawing and for the buffers; the buffers have an explicit
 * modifier, and move as dma-buf files to EGL and to the display; each commit
 * removes the hardware cursor.  A client with its own context draws into a buffer
 * with the layout that the GPU prefers.  The compositor shows it in the middle,
 * and does not wait until the client has finished.
 *
 * Not covered: sessions (seatd), input, clients that draw with the CPU,
 * transparent windows.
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
#include <GLES2/gl2ext.h>

#define	IMAGES		3
#define	CLIENT_SIZE	256

/* A buffer for the display, with -w */
struct image {
	struct gbm_bo	*bo;
	uint32_t	fb;
	GLuint		fbo;
	uint64_t	mod;
};

static bool compositor;
static struct image images[IMAGES];
static int current;		/* The one to draw into */
static bool on;
static PFNGLGETGRAPHICSRESETSTATUSEXTPROC reset_status;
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

static void *
proc(const char *name)
{
	void *p;

	p = (void *)eglGetProcAddress(name);
	if (p == NULL)
		errx(1, "no %s", name);
	return (p);
}

static bool
has_word(const char *list, const char *word)
{
	size_t len = strlen(word);
	const char *p;

	for (p = list; p != NULL && (p = strstr(p, word)) != NULL; p += len)
		if ((p == list || p[-1] == ' ') && (p[len] == ' ' ||
		    p[len] == '\0'))
			return (true);
	return (false);
}

/* wlroots opens the device again for each purpose. */
static int
reopen(const char *what)
{
	drm_magic_t magic;
	char *name;
	int f;

	name = drmGetRenderDeviceNameFromFd(fd);
	if (name == NULL)
		name = drmGetDeviceNameFromFd2(fd);
	if (name == NULL)
		err(1, "no name for %s", what);
	f = open(name, O_RDWR | O_CLOEXEC);
	if (f == -1)
		err(1, "%s for %s", name, what);
	printf("%s with %s\n", what, name);
	if (drmIsMaster(fd) && drmGetNodeTypeFromFd(f) == DRM_NODE_PRIMARY &&
	    (drmGetMagic(f, &magic) != 0 || drmAuthMagic(fd, magic) != 0))
		err(1, "authentication");
	free(name);
	return (f);
}

/* The layouts of a format that the GPU can use, or draw into */
static int
get_modifiers(EGLDisplay dpy, uint32_t format, bool draw, uint64_t *mods,
    int max)
{
	PFNEGLQUERYDMABUFMODIFIERSEXTPROC query;
	EGLuint64KHR all[64];
	EGLBoolean external[64];
	EGLint i, n;
	int count;

	query = (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)
	    proc("eglQueryDmaBufModifiersEXT");
	if (!query(dpy, format, 64, all, external, &n))
		errx(1, "modifiers: %#x", eglGetError());
	for (i = count = 0; i < n && count < max; i++)
		if (!draw || !external[i])
			mods[count++] = all[i];
	return (count);
}

/* Exports the buffer, as a file for each plane, and imports it in EGL. */
static EGLImageKHR
import_image(EGLDisplay dpy, struct gbm_bo *bo, uint64_t mod)
{
	PFNEGLCREATEIMAGEKHRPROC create;
	EGLImageKHR image;
	EGLint a[50];
	int f, n;

	if (gbm_bo_get_plane_count(bo) != 1)
		errx(1, "%d planes", gbm_bo_get_plane_count(bo));
	f = gbm_bo_get_fd_for_plane(bo, 0);
	if (f < 0)
		err(1, "export");
	n = 0;
	a[n++] = EGL_WIDTH;
	a[n++] = gbm_bo_get_width(bo);
	a[n++] = EGL_HEIGHT;
	a[n++] = gbm_bo_get_height(bo);
	a[n++] = EGL_LINUX_DRM_FOURCC_EXT;
	a[n++] = gbm_bo_get_format(bo);
	a[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
	a[n++] = f;
	a[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
	a[n++] = gbm_bo_get_offset(bo, 0);
	a[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
	a[n++] = gbm_bo_get_stride_for_plane(bo, 0);
	if (mod != DRM_FORMAT_MOD_INVALID) {
		a[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
		a[n++] = mod & 0xffffffff;
		a[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
		a[n++] = mod >> 32;
	}
	a[n++] = EGL_IMAGE_PRESERVED_KHR;
	a[n++] = EGL_TRUE;
	a[n++] = EGL_NONE;
	create = (PFNEGLCREATEIMAGEKHRPROC)proc("eglCreateImageKHR");
	image = create(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
	if (image == EGL_NO_IMAGE_KHR)
		errx(1, "import: %#x", eglGetError());
	close(f);
	return (image);
}

/* The framebuffer keeps the memory, so the handle is not needed after that. */
static uint32_t
import_fb(struct gbm_bo *bo, uint64_t mod)
{
	uint32_t handles[4] = { 0 }, id, offsets[4] = { 0 }, pitches[4] = { 0 };
	uint64_t mods[4] = { 0 };
	int error, f;

	f = gbm_bo_get_fd_for_plane(bo, 0);
	if (f < 0 || drmPrimeFDToHandle(fd, f, &handles[0]) != 0)
		err(1, "import by the display");
	close(f);
	pitches[0] = gbm_bo_get_stride_for_plane(bo, 0);
	offsets[0] = gbm_bo_get_offset(bo, 0);
	mods[0] = mod;
	if (mod != DRM_FORMAT_MOD_INVALID)
		error = drmModeAddFB2WithModifiers(fd, gbm_bo_get_width(bo),
		    gbm_bo_get_height(bo), gbm_bo_get_format(bo), handles,
		    pitches, offsets, mods, &id, DRM_MODE_FB_MODIFIERS);
	else
		error = drmModeAddFB2(fd, gbm_bo_get_width(bo),
		    gbm_bo_get_height(bo), gbm_bo_get_format(bo), handles,
		    pitches, offsets, &id, 0);
	if (error != 0)
		err(1, "framebuffer");
	if (drmCloseBufferHandle(fd, handles[0]) != 0)
		err(1, "handle");
	return (id);
}

/* The context that wlroots asks for */
static EGLContext
create_context(EGLDisplay dpy)
{
	const char *ext = eglQueryString(dpy, EGL_EXTENSIONS);
	EGLint a[7];
	EGLContext context;
	int n = 0;

	a[n++] = EGL_CONTEXT_CLIENT_VERSION;
	a[n++] = 2;
	if (has_word(ext, "EGL_IMG_context_priority")) {
		a[n++] = EGL_CONTEXT_PRIORITY_LEVEL_IMG;
		a[n++] = EGL_CONTEXT_PRIORITY_HIGH_IMG;
	}
	if (has_word(ext, "EGL_EXT_create_context_robustness")) {
		a[n++] = EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT;
		a[n++] = EGL_LOSE_CONTEXT_ON_RESET_EXT;
	}
	a[n++] = EGL_NONE;
	context = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, a);
	if (context == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE,
	    EGL_NO_SURFACE, context))
		errx(1, "context: %#x", eglGetError());
	return (context);
}

static void
setup_compositor(uint32_t format)
{
	static const char *const wanted[] = { "EGL_KHR_image_base",
	    "EGL_EXT_image_dma_buf_import",
	    "EGL_EXT_image_dma_buf_import_modifiers",
	    "EGL_KHR_surfaceless_context" };
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_display;
	PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC target;
	struct gbm_device *gbm;
	const char *ext;
	uint64_t cap, mods[64];
	GLuint depth, rb;
	unsigned int i;
	int n;

	if (drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0)
		printf("note: the device has the atomic interface\n");
	if (drmGetCap(fd, DRM_CAP_PRIME, &cap) != 0 || cap != 3 ||
	    drmGetCap(fd, DRM_CAP_CRTC_IN_VBLANK_EVENT, &cap) != 0 || !cap ||
	    drmGetCap(fd, DRM_CAP_TIMESTAMP_MONOTONIC, &cap) != 0 || !cap ||
	    drmGetCap(fd, DRM_CAP_ADDFB2_MODIFIERS, &cap) != 0 || !cap)
		errx(1, "capabilities");
	gbm = gbm_create_device(reopen("drawing"));
	if (gbm == NULL)
		errx(1, "GBM for drawing");
	get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
	    proc("eglGetPlatformDisplayEXT");
	display = get_display(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL))
		errx(1, "EGL: %#x", eglGetError());
	eglBindAPI(EGL_OPENGL_ES_API);
	ext = eglQueryString(display, EGL_EXTENSIONS);
	for (i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++)
		check(has_word(ext, wanted[i]), "%s", wanted[i]);
	check(has_word(ext, "EGL_KHR_no_config_context") ||
	    has_word(ext, "EGL_MESA_configless_context"),
	    "context without a configuration");
	if (failures != 0)
		exit(1);
	create_context(display);
	ext = (const char *)glGetString(GL_EXTENSIONS);
	check(has_word(ext, "GL_EXT_texture_format_BGRA8888") &&
	    has_word(ext, "GL_EXT_unpack_subimage") &&
	    has_word(ext, "GL_OES_EGL_image"), "extensions of OpenGL ES");

	if (has_word(ext, "GL_KHR_robustness"))
		reset_status = (PFNGLGETGRAPHICSRESETSTATUSEXTPROC)
		    proc("glGetGraphicsResetStatusKHR");
	else if (has_word(ext, "GL_EXT_robustness"))
		reset_status = (PFNGLGETGRAPHICSRESETSTATUSEXTPROC)
		    proc("glGetGraphicsResetStatusEXT");
	printf("resets of the GPU are %sreported\n",
	    reset_status != NULL ? "" : "not ");

	/*
	 * The display only shows linear images.  Like wlroots, assume that they
	 * work if there is no list, e.g. with softpipe.
	 */
	n = get_modifiers(display, format, true, mods, 64);
	for (i = 0; i < (unsigned int)n; i++)
		if (mods[i] == DRM_FORMAT_MOD_LINEAR)
			break;
	check(n == 0 || i < (unsigned int)n, "the GPU draws into linear images"
	    " (%d modifiers)", n);
	if (failures != 0)
		exit(1);
	mods[0] = DRM_FORMAT_MOD_LINEAR;
	mods[1] = DRM_FORMAT_MOD_INVALID;
	gbm = gbm_create_device(reopen("buffers"));
	if (gbm == NULL)
		errx(1, "GBM for buffers");
	target = (PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC)
	    proc("glEGLImageTargetRenderbufferStorageOES");
	glGenRenderbuffers(1, &depth);
	glBindRenderbuffer(GL_RENDERBUFFER, depth);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16,
	    mode.hdisplay, mode.vdisplay);
	for (i = 0; i < IMAGES; i++) {
		images[i].bo = gbm_bo_create_with_modifiers(gbm, mode.hdisplay,
		    mode.vdisplay, format, mods, 2);
		images[i].mod = DRM_FORMAT_MOD_LINEAR;
		if (images[i].bo == NULL) {
			/* Without modifiers from here on */
			images[i].mod = DRM_FORMAT_MOD_INVALID;
			if (i == 0)
				printf("note: no buffer with modifiers: %s\n",
				    strerror(errno));
			images[i].bo = gbm_bo_create(gbm, mode.hdisplay,
			    mode.vdisplay, format, GBM_BO_USE_SCANOUT |
			    GBM_BO_USE_RENDERING);
		}
		if (images[i].bo == NULL)
			err(1, "buffer");
		if (images[i].mod != DRM_FORMAT_MOD_INVALID)
			images[i].mod = gbm_bo_get_modifier(images[i].bo);
		glGenRenderbuffers(1, &rb);
		glBindRenderbuffer(GL_RENDERBUFFER, rb);
		target(GL_RENDERBUFFER, import_image(display, images[i].bo,
		    images[i].mod));
		glGenFramebuffers(1, &images[i].fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, images[i].fbo);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		    GL_RENDERBUFFER, rb);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
		    GL_RENDERBUFFER, depth);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
		    GL_FRAMEBUFFER_COMPLETE)
			errx(1, "the GPU cannot draw into the buffer");
		images[i].fb = import_fb(images[i].bo, images[i].mod);
	}
	check(glGetError() == GL_NO_ERROR, "%d buffers, modifier %#jx", IMAGES,
	    (uintmax_t)images[0].mod);
	glBindFramebuffer(GL_FRAMEBUFFER, images[0].fbo);
	glViewport(0, 0, mode.hdisplay, mode.vdisplay);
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

static void
wait_flip(unsigned int *seq)
{
	drmEventContext ev = { .version = 2, .page_flip_handler = on_flip };
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	while (*seq == 0) {
		if (poll(&pfd, 1, 5000) != 1)
			errx(1, "the flip does not end");
		drmHandleEvent(fd, &ev);
	}
}

/* A commit of wlroots.  The display itself waits for the GPU. */
static unsigned int
show_image(void)
{
	drmModeConnector *conn;
	drmModePropertyRes *prop;
	unsigned int seq;
	int i;

	if (reset_status != NULL && reset_status() != GL_NO_ERROR)
		errx(1, "FAIL the GPU was reset");
	glFlush();
	if (!on) {
		conn = drmModeGetConnector(fd, connector);
		if (conn == NULL)
			err(1, "connector");
		for (i = 0; i < conn->count_props; i++) {
			prop = drmModeGetProperty(fd, conn->props[i]);
			if (prop != NULL && strcmp(prop->name, "DPMS") == 0 &&
			    drmModeConnectorSetProperty(fd, connector,
			    prop->prop_id, DRM_MODE_DPMS_ON) != 0)
				err(1, "DPMS");
			drmModeFreeProperty(prop);
		}
		drmModeFreeConnector(conn);
		if (drmModeSetCrtc(fd, crtc, images[current].fb, 0, 0,
		    &connector, 1, &mode) != 0)
			err(1, "display");
		on = true;
	}
	if (drmModeSetCursor(fd, crtc, 0, 0, 0) != 0)
		err(1, "removing the cursor");
	seq = 0;
	if (drmModePageFlip(fd, crtc, images[current].fb,
	    DRM_MODE_PAGE_FLIP_EVENT, &seq) != 0)
		err(1, "flip");
	wait_flip(&seq);
	shown = images[current].bo;
	current = (current + 1) % IMAGES;
	glBindFramebuffer(GL_FRAMEBUFFER, images[current].fbo);
	return (seq);
}

/* Shows what was drawn, and returns the number of the refresh. */
static unsigned int
show(void)
{
	struct gbm_bo *bo;
	unsigned int seq;

	if (compositor)
		return (show_image());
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
		wait_flip(&seq);
		gbm_surface_release_buffer(surface, shown);
	}
	shown = bo;
	return (seq);
}

static uint32_t
client_color(int x, int y)
{
	return (x << 16 | y << 8 | ((x ^ y) & 0xff));
}

static GLuint shader(GLenum type, const char *src);

static GLuint
program(const char *vertex, const char *fragment)
{
	GLuint p;
	GLint ok;

	p = glCreateProgram();
	glAttachShader(p, shader(GL_VERTEX_SHADER, vertex));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fragment));
	glBindAttribLocation(p, 0, "pos");
	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok)
		errx(1, "program");
	glUseProgram(p);
	return (p);
}

/* A square from (0, 0) to (1, 1) */
static void
draw_square(void)
{
	static const float pos[4][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } };

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/*
 * The client draws its image, and takes long for that on purpose: "zero" is 0,
 * but the compiler does not know, so that each step reads the texture again.
 */
static void
client_render(EGLDisplay client, struct gbm_bo *bo, uint64_t mod)
{
	static uint8_t pixels[CLIENT_SIZE * CLIENT_SIZE * 4];
	PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC target;
	GLuint fbo, prog, rb, tex;
	uint32_t c;
	int x, y;

	for (y = 0; y < CLIENT_SIZE; y++)
		for (x = 0; x < CLIENT_SIZE; x++) {
			c = client_color(x, y);
			pixels[(y * CLIENT_SIZE + x) * 4] = c >> 16;
			pixels[(y * CLIENT_SIZE + x) * 4 + 1] = c >> 8;
			pixels[(y * CLIENT_SIZE + x) * 4 + 2] = c;
			pixels[(y * CLIENT_SIZE + x) * 4 + 3] = 255;
		}
	create_context(client);
	target = (PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC)
	    proc("glEGLImageTargetRenderbufferStorageOES");
	glGenRenderbuffers(1, &rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);
	target(GL_RENDERBUFFER, import_image(client, bo, mod));
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	    GL_RENDERBUFFER, rb);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
	    GL_FRAMEBUFFER_COMPLETE)
		errx(1, "the client cannot draw into its buffer");
	glViewport(0, 0, CLIENT_SIZE, CLIENT_SIZE);
	/* Wrong if it is shown too early */
	glClearColor(1, 1, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, CLIENT_SIZE, CLIENT_SIZE, 0,
	    GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	prog = program("attribute vec2 pos; varying vec2 t;\n"
	    "void main() { t = pos; gl_Position = vec4(pos * 2. - 1., 0, 1); }",
	    "precision highp float; varying vec2 t; uniform sampler2D tex;\n"
	    "uniform float zero;\n"
	    "void main() { vec4 c = vec4(0);\n"
	    " for (int i = 0; i < 100; i++)\n"
	    "  c = max(c, texture2D(tex, t + zero * float(i)));\n"
	    " gl_FragColor = c; }");
	glUniform1f(glGetUniformLocation(prog, "zero"), 0);
	draw_square();
	check(glGetError() == GL_NO_ERROR, "a client draws");
	glFlush();
}

/* Shows the buffer of another user of the GPU. */
static void
draw_client(uint32_t format, int left, int top)
{
	PFNEGLQUERYDEVICESTRINGEXTPROC query_device;
	PFNEGLQUERYDISPLAYATTRIBEXTPROC query_display;
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target;
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_display;
	struct gbm_device *gbm;
	struct gbm_bo *bo;
	const char *name;
	EGLContext mine;
	EGLDisplay client;
	EGLAttrib device;
	uint64_t mod, mods[64];
	GLuint prog, tex;
	int f, n;

	/* What the compositor tells its clients */
	query_display = (PFNEGLQUERYDISPLAYATTRIBEXTPROC)
	    proc("eglQueryDisplayAttribEXT");
	query_device = (PFNEGLQUERYDEVICESTRINGEXTPROC)
	    proc("eglQueryDeviceStringEXT");
	name = NULL;
	if (query_display(display, EGL_DEVICE_EXT, &device))
		name = query_device((EGLDeviceEXT)device,
		    EGL_DRM_RENDER_NODE_FILE_EXT);
	printf("device for clients: %s\n", name != NULL ? name : "none");
	f = name != NULL ? open(name, O_RDWR | O_CLOEXEC) : reopen("a client");
	if (f == -1)
		err(1, "%s", name);
	gbm = gbm_create_device(f);
	if (gbm == NULL)
		errx(1, "GBM for a client");
	mine = eglGetCurrentContext();
	get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
	    proc("eglGetPlatformDisplayEXT");
	client = get_display(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	if (client == EGL_NO_DISPLAY || !eglInitialize(client, NULL, NULL))
		errx(1, "EGL for a client: %#x", eglGetError());
	n = get_modifiers(client, format, true, mods, 64);
	bo = n == 0 ? NULL : gbm_bo_create_with_modifiers2(gbm, CLIENT_SIZE,
	    CLIENT_SIZE, format, mods, n, GBM_BO_USE_RENDERING);
	if (bo == NULL) {
		printf("note: no client buffer with %d modifiers: %s\n", n,
		    strerror(errno));
		n = 0;
		bo = gbm_bo_create(gbm, CLIENT_SIZE, CLIENT_SIZE, format,
		    GBM_BO_USE_RENDERING);
	}
	if (bo == NULL)
		err(1, "client buffer");
	mod = n == 0 ? DRM_FORMAT_MOD_INVALID : gbm_bo_get_modifier(bo);
	client_render(client, bo, mod);
	if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, mine))
		errx(1, "context: %#x", eglGetError());

	target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
	    proc("glEGLImageTargetTexture2DOES");
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	target(GL_TEXTURE_2D, import_image(display, bo, mod));
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	check(glGetError() == GL_NO_ERROR, "client buffer, modifier %#jx",
	    (uintmax_t)mod);

	prog = program(
	    "attribute vec2 pos; varying vec2 t; uniform vec4 place;\n"
	    "void main() { t = pos;\n"
	    " gl_Position = vec4(place.xy + pos * place.zw, 0, 1); }",
	    "precision highp float; varying vec2 t; uniform sampler2D tex;\n"
	    "void main() { gl_FragColor = vec4(texture2D(tex, t).rgb, 1); }");
	glUniform4f(glGetUniformLocation(prog, "place"),
	    left * 2.0f / mode.hdisplay - 1, top * 2.0f / mode.vdisplay - 1,
	    CLIENT_SIZE * 2.0f / mode.hdisplay,
	    CLIENT_SIZE * 2.0f / mode.vdisplay);
	draw_square();
	/* The images in EGL keep the memory. */
	gbm_bo_destroy(bo);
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
	unsigned int bad, bad_client;
	int cx, cy, h, i, left, top, tty, w;

	w = mode.hdisplay;
	h = mode.vdisplay;
	left = (w - CLIENT_SIZE) / 2;
	top = (h - CLIENT_SIZE) / 2;
	glEnable(GL_SCISSOR_TEST);
	for (i = 0; i < 4; i++) {
		c = colors[i];
		/* The first line of a buffer is the lowest one of OpenGL. */
		glScissor(i % 2 * (w / 2), (compositor ? i / 2 : 1 - i / 2) *
		    (h / 2), w / 2, h / 2);
		glClearColor((c >> 16) / 255.0f, (c >> 8 & 0xff) / 255.0f,
		    (c & 0xff) / 255.0f, 1);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	glDisable(GL_SCISSOR_TEST);
	if (compositor)
		draw_client(gbm_bo_get_format(images[0].bo), left, top);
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
	bad = bad_client = 0;
	for (y = 0; y < (uint32_t)h / 2 * 2; y++)
		for (x = 0; x < (uint32_t)w / 2 * 2; x++) {
			cx = (int)x - left;
			cy = (int)y - top;
			c = colors[y / (h / 2) * 2 + x / (w / 2)];
			if (compositor && cx >= 0 && cx < CLIENT_SIZE &&
			    cy >= 0 && cy < CLIENT_SIZE)
				c = client_color(cx, cy);
			if (order == DRM_FORMAT_XBGR8888 ||
			    order == DRM_FORMAT_ABGR8888)
				c = c >> 16 | (c & 0xff00) | (c & 0xff) << 16;
			if ((screen[y * stride + x] & 0xffffff) == c)
				continue;
			if (compositor && cx >= 0 && cx < CLIENT_SIZE &&
			    cy >= 0 && cy < CLIENT_SIZE)
				bad_client++;
			else
				bad++;
		}
	for (i = 0; i < 4; i++)
		got[i] = screen[(h / 4 + i / 2 * (h / 2)) * stride + w / 4 +
		    i % 2 * (w / 2)] & 0xffffff;
	check(bad == 0, "the display shows it: %u wrong pixels, "
	    "%06x %06x %06x %06x", bad, got[0], got[1], got[2], got[3]);
	if (compositor)
		check(bad_client == 0, "and the client buffer: %u wrong pixels",
		    bad_client);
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
	    "uniform float angle, aspect, up; varying vec3 c; varying vec2 t;\n"
	    "void main() {\n"
	    " float s = sin(angle), k = cos(angle);\n"
	    " float u = sin(angle * .7), w = cos(angle * .7);\n"
	    " vec3 a = vec3(k * pos.x + s * pos.z, pos.y, k * pos.z - s * pos.x);\n"
	    " vec3 b = vec3(a.x, w * a.y - u * a.z, u * a.y + w * a.z - 5.);\n"
	    " gl_Position = vec4(b.x * 2. / aspect, b.y * 2. * up, -b.z * 1.2 - 2.2, -b.z);\n"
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
	glUniform1f(glGetUniformLocation(p, "up"), compositor ? -1 : 1);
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

	while ((ch = getopt(argc, argv, "d:nr:s:w")) != -1) {
		switch (ch) {
		case 'd': device = optarg; break;
		case 'n': verify = false; break;
		case 'r': word = optarg; break;
		case 's': seconds = atof(optarg); break;
		case 'w': compositor = true; break;
		default: errx(1, "usage: kmsgles [-r word] [-s seconds] [-n] "
		    "[-w] [-d device]");
		}
	}
	fd = open(device, O_RDWR | O_CLOEXEC);
	if (fd == -1)
		err(1, "%s", device);
	format = setup_display();
	gbm = NULL;
	if (compositor)
		setup_compositor(format);
	else {
		gbm = gbm_create_device(fd);
		if (gbm == NULL)
			errx(1, "GBM");
		setup_egl(gbm, format);
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("%s: %s, %dx%d, %d Hz, %.4s, buffers of %s\n", device, renderer,
	    mode.hdisplay, mode.vdisplay, mode.vrefresh, (const char *)&format,
	    gbm != NULL ? gbm_device_get_backend_name(gbm) : "GBM, by file");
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
