/*
 * Off-screen test of OpenGL ES 2 with EGL and no window system.
 *
 * glestest -r word -o dir	draws all scenes, saves them in dir
 * glestest -t scene ...	draws only this one; -l lists them
 * glestest -s n ...	measures the time of n frames
 * glestest -d n ...	moves all by n pixels, to test the comparison
 * glestest -c dir1 dir2	compares the images of two drivers
 *
 * word has to be in the name of the renderer, so that a fall back to software
 * is not taken for the GPU.
 */
#include <sys/types.h>

#include <err.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#define	W	500
#define	H	300

static int failures;
static const char *only;		/* The one scene to draw */
static float shift;		/* Of all vertices, in pixels of the image */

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
	return (ts.tv_sec * 1e3 + ts.tv_nsec / 1e6);
}

static GLuint
shader(GLenum type, const char *src)
{
	GLuint s;
	GLint ok;
	char log[2000];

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

/* Attributes: 0 = pos, 1 = arg */
static GLuint
program(const char *vs, const char *fs)
{
	GLuint p;
	GLint ok;
	char log[2000], src[4000];

	/* Before the last brace of the vertex shader */
	snprintf(src, sizeof(src), "%.*s gl_Position.xy += vec2(%.9f, %.9f) "
	    "* gl_Position.w; }", (int)(strrchr(vs, '}') - vs), vs,
	    shift * 2 / W, shift * 2 / H);
	p = glCreateProgram();
	glAttachShader(p, shader(GL_VERTEX_SHADER, src));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glBindAttribLocation(p, 0, "pos");
	glBindAttribLocation(p, 1, "arg");
	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		glGetProgramInfoLog(p, sizeof(log), NULL, log);
		errx(1, "program: %s", log);
	}
	glUseProgram(p);
	return (p);
}

static const char vs_plain[] =
    "attribute vec4 pos; attribute vec4 arg; varying vec4 v;\n"
    "void main() { gl_Position = pos; v = arg; }";
static const char fs_colour[] =
    "precision mediump float; varying vec4 v;\n"
    "void main() { gl_FragColor = v; }";
static const char fs_tex[] =
    "precision mediump float; varying vec4 v; uniform sampler2D t;\n"
    "void main() { gl_FragColor = texture2D(t, v.xy); }";

static void
attribs(const float *data, int npos)
{
	glVertexAttribPointer(0, npos, GL_FLOAT, GL_FALSE,
	    (npos + 4) * sizeof(float), data);
	glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE,
	    (npos + 4) * sizeof(float), data + npos);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
}

/* A rectangle; arg goes from (0, 0) to (s, t) */
static void
quad(float x0, float y0, float x1, float y1, float s, float t)
{
	float v[] = {
		x0, y0, 0, 0, 0, 1,	x1, y0, s, 0, 0, 1,
		x0, y1, 0, t, 0, 1,	x1, y1, s, t, 0, 1,
	};

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	attribs(v, 2);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static GLuint
texture(int w, int h, GLenum min, GLenum mag, bool pattern)
{
	uint8_t *p, *q;
	GLuint t;
	int x, y;

	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	p = pattern ? malloc(w * h * 4) : NULL;
	for (q = p, y = 0; pattern && y < h; y++)
		for (x = 0; x < w; x++, q += 4) {
			q[0] = x * 255 / (w - 1);
			q[1] = y * 255 / (h - 1);
			q[2] = ((x / 8) ^ (y / 8)) & 1 ? 220 : 30;
			q[3] = 255;
		}
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
	    GL_UNSIGNED_BYTE, p);
	free(p);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return (t);
}

static GLuint
framebuffer(int w, int h, GLuint *tex)
{
	GLuint f, rb[2];

	glGenFramebuffers(1, &f);
	glBindFramebuffer(GL_FRAMEBUFFER, f);
	*tex = texture(w, h, GL_LINEAR, GL_LINEAR, false);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	    GL_TEXTURE_2D, *tex, 0);
	glGenRenderbuffers(2, rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, w, h);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
	    GL_RENDERBUFFER, rb[0]);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
	    GL_RENDERBUFFER, rb[0]);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
	    GL_FRAMEBUFFER_COMPLETE)
		errx(1, "framebuffer: %#x",
		    glCheckFramebufferStatus(GL_FRAMEBUFFER));
	glViewport(0, 0, w, h);
	return (f);
}

static void
scene_clear(void)
{
	glEnable(GL_SCISSOR_TEST);
	glScissor(37, 21, 200, 150);
	glClearColor(1, 0.5, 0.25, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_SCISSOR_TEST);
}

static void
scene_triangle(void)
{
	static const float v[] = {
		-0.9, -0.8, 1, 0, 0, 1,
		 0.9, -0.6, 0, 1, 0, 1,
		 0.1,  0.9, 0, 0, 1, 1,
	};

	program(vs_plain, fs_colour);
	attribs(v, 2);
	glDrawArrays(GL_TRIANGLES, 0, 3);
}

static void
scene_texture(void)
{
	/* No edge goes through the centre of a pixel. */
	program(vs_plain, fs_tex);
	texture(64, 64, GL_NEAREST, GL_NEAREST, true);
	quad(-0.953, -0.953, -0.047, -0.047, 1, 1);
	texture(64, 64, GL_LINEAR, GL_LINEAR, true);
	quad(0.047, -0.953, 0.953, -0.047, 1, 1);
	/* Not a power of two */
	texture(117, 75, GL_LINEAR, GL_LINEAR, true);
	quad(-0.953, 0.047, -0.047, 0.953, 1, 1);
	/* Repeated */
	texture(32, 32, GL_NEAREST, GL_NEAREST, true);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_MIRRORED_REPEAT);
	quad(0.047, 0.047, 0.953, 0.953, 3, 3);
}

static void
scene_mipmap(void)
{
	int i;

	program(vs_plain, fs_tex);
	texture(256, 256, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR, true);
	glGenerateMipmap(GL_TEXTURE_2D);
	for (i = 0; i < 6; i++)
		quad(-0.985 + i * 0.33, -0.903, -0.985 + i * 0.33 + 0.6 /
		    (1 << i), -0.903 + 1.0 / (1 << i), 1, 1);
}

static void
scene_depth(void)
{
	static const float v[] = {
		-0.9, -0.9,  0.8, 1, 0, 0, 1,
		 0.9, -0.9, -0.8, 1, 0, 0, 1,
		 0.0,  0.9,  0.0, 1, 0, 0, 1,
		-0.9,  0.5, -0.8, 0, 1, 0, 1,
		 0.9,  0.5,  0.8, 0, 1, 0, 1,
		 0.0, -0.9,  0.1, 0, 1, 0, 1,
	};

	program(vs_plain, fs_colour);
	glEnable(GL_DEPTH_TEST);
	attribs(v, 3);
	glDrawArrays(GL_TRIANGLES, 0, 6);
	glDisable(GL_DEPTH_TEST);
}

static void
scene_stencil(void)
{
	program(vs_plain, fs_colour);
	glEnable(GL_STENCIL_TEST);
	glStencilFunc(GL_ALWAYS, 1, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
	quad(-0.8, -0.8, 0.3, 0.3, 1, 1);
	quad(-0.3, -0.3, 0.8, 0.8, 1, 1);
	glStencilFunc(GL_EQUAL, 2, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	quad(-1, -1, 1, 1, 0.2, 0.9);
	glDisable(GL_STENCIL_TEST);
}

static void
scene_blend(void)
{
	GLuint p;
	int i;

	p = program(vs_plain, "precision mediump float; varying vec4 v;\n"
	    "uniform vec4 c;\n"
	    "void main() { gl_FragColor = c * (0.5 + 0.5 * v.x); }");
	glEnable(GL_BLEND);
	for (i = 0; i < 6; i++) {
		glBlendFunc(i % 2 ? GL_ONE : GL_SRC_ALPHA,
		    i % 2 ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA);
		glUniform4f(glGetUniformLocation(p, "c"), i % 3 == 0,
		    i % 3 == 1, i % 3 == 2, 0.5);
		quad(-0.9 + i * 0.2, -0.9 + i * 0.15, i * 0.2, i * 0.15, 1, 1);
	}
	glDisable(GL_BLEND);
}

/* Loops, branches, transcendental functions */
static void
scene_shader(void)
{
	program(vs_plain, "precision highp float; varying vec4 v;\n"
	    "void main() {\n"
	    "  vec2 c = v.xy * vec2(3.0, 2.4) - vec2(2.2, 1.2), z = c;\n"
	    "  int n = 0;\n"
	    "  for (int i = 0; i < 24; i++) {\n"
	    "    if (dot(z, z) > 4.0) break;\n"
	    "    z = vec2(z.x * z.x - z.y * z.y, 2.0 * z.x * z.y) + c;\n"
	    "    n++;\n"
	    "  }\n"
	    "  float f = float(n) / 24.0;\n"
	    "  gl_FragColor = vec4(f, 0.5 + 0.5 * sin(v.x * 20.0),\n"
	    "      sqrt(v.y) * exp(-v.x), 1.0);\n"
	    "}");
	quad(-1, -1, 1, 1, 1, 1);
}

static void
scene_uniforms(void)
{
	float m[16 * 4];
	GLuint p;
	int i, j;

	p = program("attribute vec4 pos; attribute vec4 arg; varying vec4 v;\n"
	    "uniform mat4 m[4];\n"
	    "void main() { gl_Position = m[int(arg.z)] * pos;\n"
	    "  v = arg; gl_PointSize = 21.0; }",
	    "precision mediump float; varying vec4 v; uniform vec3 c[8];\n"
	    "void main() { if (fract(v.x * 8.0) < 0.3) discard;\n"
	    "  int i = int(v.y * 7.99);\n"
	    "  vec3 r = vec3(0.0);\n"
	    "  for (int k = 0; k < 8; k++) if (k == i) r = c[k];\n"
	    "  gl_FragColor = vec4(r, 1.0); }");
	for (i = 0; i < 4; i++)
		for (j = 0; j < 16; j++)
			m[i * 16 + j] = j == 15 ? 1 : j % 5 == 0 ? 0.45 :
			    j == 12 ? (i & 1 ? 0.5 : -0.5) :
			    j == 13 ? (i & 2 ? 0.5 : -0.5) :
			    j == 1 ? 0.1 * i : 0;
	glUniformMatrix4fv(glGetUniformLocation(p, "m"), 4, GL_FALSE, m);
	for (i = 0; i < 8; i++)
		m[i * 3] = i / 7.0, m[i * 3 + 1] = 1 - i / 7.0,
		    m[i * 3 + 2] = i % 2;
	glUniform3fv(glGetUniformLocation(p, "c"), 8, m);
	for (i = 0; i < 4; i++) {
		float v[] = {
			-0.9, -0.9, 0, 0, i, 1,	0.9, -0.9, 1, 0, i, 1,
			-0.9,  0.9, 0, 1, i, 1,	0.9,  0.9, 1, 1, i, 1,
		};
		attribs(v, 2);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	}
}

/* Many triangles with a buffer and indices: the binner needs more memory */
static void
scene_many(void)
{
	enum { NX = 200, NY = 120 };
	static float v[(NX + 1) * (NY + 1) * 6];
	static GLushort idx[NX * NY * 6];
	GLushort *q;
	GLuint b[2];
	float *p;
	int x, y;

	for (p = v, y = 0; y <= NY; y++)
		for (x = 0; x <= NX; x++, p += 6) {
			p[0] = 1.906 * x / NX - 0.953;
			p[1] = 1.9 * y / NY - 0.953 + 0.03 * sinf(x * 0.2);
			p[2] = (float)x / NX;
			p[3] = (float)y / NY;
			p[4] = 0.5 + 0.5 * sinf(x * 0.15) * cosf(y * 0.1);
			p[5] = 1;
		}
	for (q = idx, y = 0; y < NY; y++)
		for (x = 0; x < NX; x++, q += 6) {
			q[0] = y * (NX + 1) + x;
			q[1] = q[3] = q[0] + 1;
			q[2] = q[5] = q[0] + NX + 1;
			q[4] = q[2] + 1;
		}
	program(vs_plain, fs_colour);
	glGenBuffers(2, b);
	glBindBuffer(GL_ARRAY_BUFFER, b[0]);
	glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b[1]);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx,
	    GL_STATIC_DRAW);
	attribs(NULL, 2);
	for (x = 0; x < 4; x++)
		glDrawElements(GL_TRIANGLES, NX * NY * 6, GL_UNSIGNED_SHORT,
		    NULL);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
}

/* An image that is drawn first and then used as a texture */
static void
scene_feedback(void)
{
	GLuint f, t;
	GLint old;

	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old);
	f = framebuffer(200, 120, &t);
	glClearColor(0, 0, 0.5, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
	    GL_STENCIL_BUFFER_BIT);
	scene_triangle();
	glBindFramebuffer(GL_FRAMEBUFFER, old);
	glViewport(0, 0, W, H);
	glBindTexture(GL_TEXTURE_2D, t);
	program(vs_plain, fs_tex);
	quad(-0.9, -0.9, 0.5, 0.5, 1, 1);
	quad(0.0, 0.0, 0.9, 0.9, 1, 1);
	glDeleteFramebuffers(1, &f);
}

/*
 * limit: percent of the pixels that may differ
 * far: how many pixels an edge may be away, more if an image is enlarged
 */
static const struct {
	const char	*name;
	void		(*draw)(void);
	double		limit;
	int		far;
} scenes[] = {
	{ "clear", scene_clear, 0, 1 },
	{ "triangle", scene_triangle, 0.5, 1 },
	{ "texture", scene_texture, 1, 1 },
	{ "mipmap", scene_mipmap, 1, 1 },
	{ "depth", scene_depth, 0.7, 1 },
	{ "stencil", scene_stencil, 0.5, 1 },
	{ "blend", scene_blend, 0.7, 1 },
	{ "shader", scene_shader, 1.5, 1 },
	{ "uniforms", scene_uniforms, 1.5, 1 },
	{ "many", scene_many, 1, 1 },
	{ "feedback", scene_feedback, 1, 3 },
};
#define	NSCENES	((int)(sizeof(scenes) / sizeof(scenes[0])))

static FILE *
image(const char *dir, const char *name, const char *mode)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s.ppm", dir, name);
	return (fopen(path, mode));
}

static bool
load(const char *dir, const char *name, uint8_t *p)
{
	FILE *f;
	int w, h;
	bool ok;

	f = image(dir, name, "rb");
	if (f == NULL)
		return (false);
	ok = fscanf(f, "P6 %d %d 255", &w, &h) == 2 && fgetc(f) == '\n' &&
	    w == W && h == H && fread(p, W * H * 3, 1, f) == 1;
	fclose(f);
	return (ok);
}

/*
 * If the edge of a triangle or of a texel goes through the centre of a pixel,
 * both sides are right.  Then the pixel is between its neighbours in the other
 * image.
 */
static bool
at_edge(const uint8_t *a, const uint8_t *b, int j, int far)
{
	int hi, k, lo, x, y;

	for (k = 0; k < 3; k++) {
		lo = 255;
		hi = 0;
		for (y = fmax(j / W - far, 0); y <= fmin(j / W + far, H - 1); y++)
			for (x = fmax(j % W - far, 0);
			    x <= fmin(j % W + far, W - 1); x++) {
				lo = fmin(lo, b[(y * W + x) * 3 + k]);
				hi = fmax(hi, b[(y * W + x) * 3 + k]);
			}
		if (a[j * 3 + k] < lo - 6 || a[j * 3 + k] > hi + 6)
			return (false);
	}
	return (true);
}

static int
compare(const char *d1, const char *d2)
{
	static uint8_t a[W * H * 3], b[W * H * 3];
	double part;
	int bad, d, i, j, k, max, wrong;

	for (i = 0; i < NSCENES; i++) {
		if (!load(d1, scenes[i].name, a) ||
		    !load(d2, scenes[i].name, b)) {
			check(false, "%s: no image", scenes[i].name);
			continue;
		}
		for (bad = max = wrong = j = 0; j < W * H; j++) {
			for (d = k = 0; k < 3; k++)
				d = fmax(d, abs(a[j * 3 + k] - b[j * 3 + k]));
			max = fmax(max, d);
			if (d <= 6)
				continue;
			bad++;
			if (!at_edge(a, b, j, scenes[i].far) ||
			    !at_edge(b, a, j, scenes[i].far)) {
				if (wrong++ < 8)
					printf("  %d, %d: %d %d %d, %d %d %d\n",
					    j % W, j / W, a[j * 3],
					    a[j * 3 + 1], a[j * 3 + 2],
					    b[j * 3], b[j * 3 + 1],
					    b[j * 3 + 2]);
			}
		}
		part = 100.0 * bad / (W * H);
		check(part <= scenes[i].limit && wrong == 0, "%s: %.3f%% of "
		    "the pixels differ (limit %.1f%%), at most by %d, %d not "
		    "at an edge", scenes[i].name, part, scenes[i].limit, max,
		    wrong);
	}
	return (failures != 0);
}

static void
draw(const char *dir)
{
	static uint8_t p[W * H * 4];
	uint8_t *q;
	GLenum e;
	GLuint t;
	FILE *f;
	double start, t1;
	int i, j, n;

	for (i = 0; i < NSCENES; i++) {
		if (only != NULL && strcmp(only, scenes[i].name) != 0)
			continue;
		start = now();
		framebuffer(W, H, &t);
		glClearColor(0.2, 0.2, 0.2, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
		    GL_STENCIL_BUFFER_BIT);
		scenes[i].draw();
		t1 = now();
		memset(p, 0, sizeof(p));
		glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, p);
		e = glGetError();
		/* Something other than the background has to be there. */
		for (n = j = 0; j < W * H; j++)
			n += p[j * 4] != 51 || p[j * 4 + 1] != 51 ||
			    p[j * 4 + 2] != 51;
		check(e == 0 && n > 1000 && n < W * H + 1, "%s: error %#x, "
		    "%d pixels drawn, %.1f + %.1f ms", scenes[i].name, e, n,
		    t1 - start, now() - t1);
		f = image(dir, scenes[i].name, "wb");
		if (f == NULL)
			err(1, "%s", dir);
		fprintf(f, "P6\n%d %d\n255\n", W, H);
		for (j = H - 1; j >= 0; j--)
			for (q = p + j * W * 4, n = 0; n < W; n++, q += 4)
				fwrite(q, 3, 1, f);
		fclose(f);
	}

	/* The clear needs no comparison. */
	framebuffer(W, H, &t);
	glClearColor(0, 0, 0, 0);
	glClear(GL_COLOR_BUFFER_BIT);
	scene_clear();
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, p);
	for (n = j = 0; j < W * H; j++) {
		bool in = j % W >= 37 && j % W < 237 && j / W >= 21 &&
		    j / W < 171;
		n += p[j * 4] != (in ? 255 : 0) || p[j * 4 + 3] !=
		    (in ? 255 : 0) || abs(p[j * 4 + 1] - (in ? 128 : 0)) > 1;
	}
	check(n == 0, "cleared rectangle: %d wrong", n);
}

static void
speed(int frames)
{
	double start;
	GLuint t;
	int i;

	framebuffer(1920, 1080, &t);
	program(vs_plain, fs_tex);
	texture(256, 256, GL_LINEAR, GL_LINEAR, true);
	start = now();
	for (i = 0; i < frames; i++) {
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		quad(-1, -1, 1, 1, 1, 1);
		glFlush();
	}
	glFinish();
	printf("1920 x 1080 with a texture: %.2f ms per frame\n",
	    (now() - start) / frames);
}

int
main(int argc, char **argv)
{
	static const EGLint attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2,
	    EGL_NONE };
	PFNEGLGETPLATFORMDISPLAYEXTPROC get;
	const char *dir, *name, *word;
	EGLDisplay d;
	EGLContext c;
	EGLint major, minor;
	int ch, frames, i;

	dir = word = NULL;
	frames = 0;
	while ((ch = getopt(argc, argv, "cd:lo:r:s:t:")) != -1)
		switch (ch) {
		case 'c':
			if (argc - optind != 2)
				errx(1, "two directories needed");
			ch = compare(argv[optind], argv[optind + 1]);
			printf("failures: %d\n", failures);
			return (ch);
		case 'd':
			shift = atof(optarg);
			break;
		case 'l':
			for (i = 0; i < NSCENES; i++)
				printf("%s\n", scenes[i].name);
			return (0);
		case 't':
			only = optarg;
			break;
		case 'o':
			dir = optarg;
			break;
		case 'r':
			word = optarg;
			break;
		case 's':
			frames = atoi(optarg);
			break;
		default:
			return (1);
		}

	get = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress(
	    "eglGetPlatformDisplayEXT");
	if (get == NULL)
		errx(1, "no eglGetPlatformDisplayEXT");
	d = get(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	if (!eglInitialize(d, &major, &minor))
		errx(1, "eglInitialize: %#x", eglGetError());
	eglBindAPI(EGL_OPENGL_ES_API);
	c = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attr);
	if (c == EGL_NO_CONTEXT)
		errx(1, "eglCreateContext: %#x", eglGetError());
	if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
		errx(1, "eglMakeCurrent: %#x", eglGetError());
	name = (const char *)glGetString(GL_RENDERER);
	printf("EGL %d.%d, %s, %s\n", major, minor, name,
	    glGetString(GL_VERSION));
	if (word != NULL)
		check(strstr(name, word) != NULL, "the renderer is %s", word);
	if (failures == 0 && dir != NULL)
		draw(dir);
	if (failures == 0 && frames != 0)
		speed(frames);
	eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(d, c);
	eglTerminate(d);
	printf("failures: %d\n", failures);
	return (failures != 0);
}
