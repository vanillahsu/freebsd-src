/*
 * Speed of the GPU when the CPUs have little to do.
 *
 * gpubench [-r word] [-s seconds] [-l loops] [-w seconds]
 *	-r	has to be in the name of the renderer
 *	-s	how long to draw each test
 *	-l	size of the loop in the shader of the first test
 *	-w	how long to wait before each test
 *
 * Draws off the screen, 1920x1080: with a long shader, and by copying a
 * texture.  Shows the clock rates meanwhile.
 */
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

#include <err.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#define	W	1920
#define	H	1080

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9);
}

/* Seconds that all CPUs together were busy: what powerd looks at */
static double
cpu_time(void)
{
	long t[CPUSTATES];
	size_t len;

	len = sizeof(t);
	if (sysctlbyname("kern.cp_time", t, &len, NULL, 0) != 0)
		err(1, "kern.cp_time");
	return ((double)(t[CP_USER] + t[CP_NICE] + t[CP_SYS] + t[CP_INTR]) /
	    sysconf(_SC_CLK_TCK));
}

/* In MHz, 0 if it is not known */
static double
rate(const char *name)
{
	uint32_t val;
	size_t len;

	len = sizeof(val);
	if (sysctlbyname(name, &val, &len, NULL, 0) != 0 || len != sizeof(val))
		return (0);
	return (val / 1e6);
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

static void
use_program(const char *fs)
{
	static const float corners[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	GLuint p;
	GLint ok;

	p = glCreateProgram();
	glAttachShader(p, shader(GL_VERTEX_SHADER,
	    "attribute vec2 pos; varying vec2 v;\n"
	    "void main() { gl_Position = vec4(pos, 0, 1); v = pos * .5 + .5; }"));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glBindAttribLocation(p, 0, "pos");
	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok)
		errx(1, "program");
	glUseProgram(p);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corners);
	glEnableVertexAttribArray(0);
}

static GLuint
texture(void)
{
	GLuint t;

	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA,
	    GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return (t);
}

static void
frame(int draws)
{
	while (draws-- > 0)
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glFinish();
}

/*
 * The program was compiled with the first frame.  Then powerd needs up to 10
 * seconds to lower the clock of the CPUs.  The rates are read twice per second,
 * which is little work.
 */
static void
run(const char *name, int draws, double seconds, int settle)
{
	double arm, arm_high, arm_low, cpu, high, low, next, start, sum, t, v3d;
	int frames, n;

	frame(draws);
	sleep(settle);
	frame(draws);
	sum = high = arm_high = 0;
	low = arm_low = 1e9;
	frames = n = 0;
	cpu = cpu_time();
	start = now();
	next = start + .5;
	do {
		frame(draws);
		frames++;
		t = now();
		if (t >= next) {
			next = t + .5;
			v3d = rate("dev.rpi_throttle.0.clock.v3d");
			arm = rate("dev.rpi_throttle.0.clock.arm");
			sum += v3d;
			low = v3d < low ? v3d : low;
			high = v3d > high ? v3d : high;
			arm_low = arm < arm_low ? arm : arm_low;
			arm_high = arm > arm_high ? arm : arm_high;
			n++;
		}
	} while (t < start + seconds);
	t -= start;
	if (glGetError() != GL_NO_ERROR)
		errx(1, "%s: OpenGL error", name);
	if (n == 0)
		low = arm_low = n = 1;
	printf("%-7s %7.2f ms per frame, V3D %.0f MHz (%.0f to %.0f), "
	    "ARM %.0f to %.0f MHz, load %.0f%% of a CPU\n", name,
	    t * 1e3 / frames, sum / n, low, high, arm_low, arm_high,
	    (cpu_time() - cpu) * 100 / t);
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	static const EGLint context_attr[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE
	};
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_display;
	const char *renderer, *word = "";
	char src[500];
	EGLDisplay d;
	EGLContext context;
	GLuint fb, from, to;
	double seconds = 8;
	int ch, loops = 60, settle = 12;

	while ((ch = getopt(argc, argv, "l:r:s:w:")) != -1) {
		switch (ch) {
		case 'l': loops = atoi(optarg); break;
		case 'r': word = optarg; break;
		case 's': seconds = atof(optarg); break;
		case 'w': settle = atoi(optarg); break;
		default: errx(1, "usage: gpubench [-r word] [-s seconds] "
		    "[-l loops] [-w seconds]");
		}
	}
	get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
	    eglGetProcAddress("eglGetPlatformDisplayEXT");
	if (get_display == NULL)
		errx(1, "no eglGetPlatformDisplayEXT");
	d = get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY,
	    NULL);
	if (d == EGL_NO_DISPLAY || !eglInitialize(d, NULL, NULL))
		errx(1, "EGL: %#x", eglGetError());
	eglBindAPI(EGL_OPENGL_ES_API);
	context = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT,
	    context_attr);
	if (context == EGL_NO_CONTEXT || !eglMakeCurrent(d, EGL_NO_SURFACE,
	    EGL_NO_SURFACE, context))
		errx(1, "context: %#x", eglGetError());
	renderer = (const char *)glGetString(GL_RENDERER);
	if (strstr(renderer, word) == NULL)
		errx(1, "renderer: %s", renderer);

	from = texture();
	to = texture();
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glViewport(0, 0, W, H);
	glDisable(GL_DITHER);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	    GL_TEXTURE_2D, from, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
	    GL_FRAMEBUFFER_COMPLETE)
		errx(1, "framebuffer");
	snprintf(src, sizeof(src), "precision highp float; varying vec2 v;\n"
	    "void main() { vec2 z = v;\n"
	    " for (int i = 0; i < %d; i++)\n"
	    "  z = vec2(z.x * z.x - z.y * z.y, 2. * z.x * z.y) * .7 + v * .3;\n"
	    " gl_FragColor = vec4(z, v.x, 1); }", loops);
	use_program(src);
	run("shader", 1, seconds, settle);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	    GL_TEXTURE_2D, to, 0);
	glBindTexture(GL_TEXTURE_2D, from);
	use_program("precision mediump float; varying vec2 v;\n"
	    "uniform sampler2D t;\n"
	    "void main() { gl_FragColor = texture2D(t, v); }");
	run("copy", 8, seconds, settle);
	eglTerminate(d);
	return (0);
}
