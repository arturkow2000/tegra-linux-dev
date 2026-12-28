// SPDX-License-Identifier: GPL-2.0-only
/*
 * GPU fill rate: times full-screen layers drawn into a 1280x800 pbuffer, the
 * way a compositor stacks them, in ms per layer:
 *
 *   fill [-n LAYERS]
 *
 * flat: a solid color; -opaque/-opq: without blending, -blend: with; tex: a texture uploaded with glTexImage2D, blended;
 * cogl-opq: tex with Cogl's vec4 coordinates (texture2D(t, c.st));
 * highp-opq: that with Cogl's precision highp float;
 * dep: the same with the coordinates computed in the shader (fract()), a
 * dependent read; dep/4: that, minified 4 times and repeated 4 times across
 * (each pixel steps 4 texels);
 * fbo-tex: a texture rendered into a framebuffer object first, blended;
 * fbo-dep/4: that minified; to-fbo: tex drawn into the framebuffer object;
 * then the time per draw of tiny quads, alone, with a uniform change and with
 * a program change between draws.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define W 1280
#define H 800

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static GLuint shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	char log[512];
	GLint ok;

	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		fprintf(stderr, "shader: %s\n", log);
		exit(1);
	}
	return s;
}

static const char vs2[] =
	"attribute vec2 pos;\n"
	"uniform float scale;\n"
	"varying vec2 uv;\n"
	"void main() {\n"
	"	uv = (pos * 0.5 + 0.5) * scale;\n"
	"	gl_Position = vec4(pos, 0.0, 1.0);\n"
	"}\n";

/* Cogl's way: a vec4 coordinate, of which the sampler takes .st */
static const char vs4[] =
	"attribute vec2 pos;\n"
	"uniform float scale;\n"
	"varying vec4 uv4;\n"
	"void main() {\n"
	"	uv4 = vec4((pos * 0.5 + 0.5) * scale, 0.0, 1.0);\n"
	"	gl_Position = vec4(pos, 0.0, 1.0);\n"
	"}\n";

static GLuint program_vs(const char *vs, const char *fs)
{
	GLuint p = glCreateProgram();

	glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glBindAttribLocation(p, 0, "pos");
	glLinkProgram(p);
	return p;
}

static GLuint program(const char *fs)
{
	return program_vs(vs2, fs);
}

static void layers(GLuint prog, float scale, int n)
{
	int i;

	glUseProgram(prog);
	glUniform1f(glGetUniformLocation(prog, "scale"), scale);
	for (i = 0; i < n; i++)
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void bench(const char *what, GLuint prog, float scale, int n)
{
	double t;

	layers(prog, scale, 2);
	glFinish();
	t = now();
	layers(prog, scale, n);
	glFinish();
	t = now() - t;
	printf("%-10s %6.2f ms/layer, %6.1f Mpixel/s\n", what, t * 1e3 / n,
	       (double)W * H * n / t / 1e6);
}

int main(int argc, char **argv)
{
	static const EGLint config_attrs[] = {
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_NONE,
	};
	static const EGLint pbuffer_attrs[] = {
		EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE,
	};
	static const EGLint context_attrs[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE,
	};
	static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	int n = argc > 2 && argv[1][0] == '-' ? atoi(argv[2]) : 20;
	GLuint flat, tex, cogl, coglhp, dep, fbo, rendered, textures[2];
	EGLDisplay dpy;
	EGLConfig config;
	EGLSurface surface;
	EGLContext ctx;
	uint32_t *pixels;
	EGLint count;
	int i;

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL) ||
	    !eglChooseConfig(dpy, config_attrs, &config, 1, &count) || !count) {
		fprintf(stderr, "EGL setup failed\n");
		return 1;
	}
	surface = eglCreatePbufferSurface(dpy, config, pbuffer_attrs);
	ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attrs);
	if (!eglMakeCurrent(dpy, surface, surface, ctx)) {
		fprintf(stderr, "eglMakeCurrent failed\n");
		return 1;
	}

	pixels = malloc(W * H * 4);
	for (i = 0; i < W * H; i++)
		pixels[i] = 0x80000000 | (i * 2654435761u >> 8);
	glGenTextures(2, textures);
	tex = textures[0];
	rendered = textures[1];
	glBindTexture(GL_TEXTURE_2D, rendered);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rendered, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		fprintf(stderr, "incomplete framebuffer\n");
		return 1;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(0);
	glViewport(0, 0, W, H);
	flat = program("precision mediump float;\n"
		       "varying vec2 uv;\n"
		       "void main() { gl_FragColor = vec4(uv, 0.5, 1.0); }\n");
	tex = program("precision mediump float;\n"
		      "uniform sampler2D t;\n"
		      "varying vec2 uv;\n"
		      "void main() { gl_FragColor = texture2D(t, uv); }\n");
	cogl = program_vs(vs4, "precision mediump float;\n"
			  "uniform sampler2D t;\n"
			  "varying vec4 uv4;\n"
			  "vec4 lookup(sampler2D s, vec4 c) { return texture2D(s, c.st); }\n"
			  "void main() { gl_FragColor = lookup(t, uv4); }\n");
	/* Cogl's precision */
	coglhp = program_vs(vs4, "precision highp float;\n"
			    "uniform sampler2D t;\n"
			    "varying vec4 uv4;\n"
			    "vec4 lookup(sampler2D s, vec4 c) { return texture2D(s, c.st); }\n"
			    "void main() { gl_FragColor = lookup(t, uv4); }\n");
	/* a dependent read, the coordinates computed in the shader */
	dep = program("precision mediump float;\n"
		      "uniform sampler2D t;\n"
		      "varying vec2 uv;\n"
		      "void main() { gl_FragColor = texture2D(t, fract(uv)); }\n");

	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	bench("flat", flat, 1, n);
	glBindTexture(GL_TEXTURE_2D, textures[0]);
	bench("tex-opaque", tex, 1, n);
	bench("cogl-opq", cogl, 1, n);
	bench("highp-opq", coglhp, 1, n);
	bench("dep-opaque", dep, 1, n);
	bench("dep/4-opq", dep, 4, n);
	glEnable(GL_BLEND);
	bench("flat-blend", flat, 1, n);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	glBindTexture(GL_TEXTURE_2D, textures[0]);
	bench("tex", tex, 1, n);
	bench("dep/4", dep, 4, n);

	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	bench("to-fbo", tex, 1, n);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glBindTexture(GL_TEXTURE_2D, rendered);
	bench("fbo-tex", tex, 1, n);
	bench("fbo-dep/4", dep, 4, n);
	/* per-draw cost: tiny quads, one draw each */
	{
		static const GLfloat tiny[] = { -1, -1, -0.99f, -1, -1, -0.99f, -0.99f, -0.99f };
		double t, c;

		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tiny);
		glUseProgram(tex);
		glFinish();
		t = now();
		for (i = 0; i < 1000; i++)
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		c = now();
		glFinish();
		printf("tiny draws %6.1f us/draw (%.1f on the CPU)\n", (now() - t) * 1e3,
		       (c - t) * 1e3);
		t = now();
		for (i = 0; i < 1000; i++) {
			glUniform1f(glGetUniformLocation(tex, "scale"), 1.0f + (i & 1));
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		}
		glFinish();
		printf("+uniform  %6.1f us/draw\n", (now() - t) * 1e3);
		t = now();
		for (i = 0; i < 1000; i++) {
			glUseProgram(i & 1 ? tex : flat);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		}
		c = now();
		glFinish();
		printf("+program  %6.1f us/draw (%.1f on the CPU)\n", (now() - t) * 1e3,
		       (c - t) * 1e3);
	}
	if (glGetError())
		printf("GL error\n");
	return 0;
}
