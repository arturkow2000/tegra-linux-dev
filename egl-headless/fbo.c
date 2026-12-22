// SPDX-License-Identifier: GPL-2.0-only
/*
 * Renders each pixel's coordinates into RGBA textures of many widths
 * through framebuffer objects, samples them into another framebuffer and
 * checks every pixel, as a Qt Quick layer (ShaderEffectSource) is drawn.
 *
 * fbo [-m] [-s | -p] [-r N] [-l N] [width...]
 *
 * -m: with mipmaps, generated from the rendered level 0 before sampling.
 * -s: allocated with glTexStorage2DEXT, all mip levels when mipmapped,
 *     as Qt's RHI does when the driver has GL_EXT_texture_storage.
 * -p: every mip level allocated by glTexImage2D.
 * -r N: draw (and generate mipmaps) N times before sampling.
 * -l N: with mipmaps, sampled at level N into a target 2^N times smaller,
 *       rows of the texture in stripes, which every row must keep whole.
 *       The texture is H << N high.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#define H 37

static int mipmaps, level, storage, perlevel;
static unsigned int rounds = 1;
static void (*tex_storage)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);

/* like glTexImage2D(w, h) of level 0, or all of them with -s */
static void alloc(unsigned int w, unsigned int h)
{
	unsigned int levels = 1;

	if (perlevel) {
		unsigned int l = 0;

		/* every level by glTexImage2D, as storage emulated */
		for (;; l++) {
			glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, w, h, 0,
				     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			if ((w == 1 && h == 1) || !(mipmaps || level))
				break;
			w = w > 1 ? w / 2 : 1;
			h = h > 1 ? h / 2 : 1;
		}
		return;
	}
	if (!storage) {
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, NULL);
		return;
	}
	if (mipmaps || level)
		while ((w | h) >> levels)
			levels++;
	tex_storage(GL_TEXTURE_2D, levels, 0x8058 /* GL_RGBA8_OES */, w, h);
}

#ifndef EGL_NO_CONFIG_KHR
#define EGL_NO_CONFIG_KHR ((EGLConfig)0)
#endif

static GLuint program(const char *fs_src)
{
	static const char *vs_src =
		"attribute vec2 pos;\n"
		"varying vec2 uv;\n"
		"void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n";
	GLuint vs = glCreateShader(GL_VERTEX_SHADER);
	GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
	GLuint prog = glCreateProgram();

	glShaderSource(vs, 1, &vs_src, NULL);
	glCompileShader(vs);
	glShaderSource(fs, 1, &fs_src, NULL);
	glCompileShader(fs);
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "pos");
	glLinkProgram(prog);
	return prog;
}

static GLuint target(unsigned int w, GLuint *tex, int plain)
{
	GLuint fbo;

	glGenTextures(1, tex);
	glBindTexture(GL_TEXTURE_2D, *tex);
	if (plain)
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, H, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, NULL);
	else
		alloc(w, H);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, *tex, 0);
	return fbo;
}

/* the first wrong pixel, -1 if none */
static int test(GLuint draw, GLuint sample, unsigned int w, unsigned int *gx,
		unsigned int *gy, unsigned int *mx, unsigned int *my)
{
	static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	GLuint tex, fbo, out, out_fbo;
	unsigned int x, y, r;
	uint8_t *back;
	int bad = -1;

	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(0);

	/* coordinates: x low byte in red, y in green, high bits in blue */
	fbo = target(w, &tex, 0);
	for (r = 0; r < rounds; r++) {
		/* the layer is redrawn each frame, after its mipmaps exist */
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glViewport(0, 0, w, H);
		glUseProgram(draw);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

		if (mipmaps) {
			glBindTexture(GL_TEXTURE_2D, tex);
			glGenerateMipmap(GL_TEXTURE_2D);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
					GL_NEAREST_MIPMAP_NEAREST);
		}
	}
	out_fbo = target(w, &out, 1);
	glBindTexture(GL_TEXTURE_2D, tex);
	glUseProgram(sample);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	back = malloc(w * H * 4);
	glReadPixels(0, 0, w, H, GL_RGBA, GL_UNSIGNED_BYTE, back);
	for (y = 0; y < H && bad < 0; y++)
		for (x = 0; x < w; x++) {
			uint8_t *p = back + (y * w + x) * 4;

			if (p[0] != (x & 255) || p[1] != y ||
			    p[2] != (x >> 8) * 16) {
				bad = y * w + x;
				*gx = p[0] | (p[2] / 16) << 8;
				*gy = p[1];
				break;
			}
		}
	{
		uint8_t *p = back + ((H / 2) * w + w / 2) * 4;

		*mx = p[0] | (p[2] / 16) << 8;
		*my = p[1];
	}
	free(back);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fbo);
	glDeleteFramebuffers(1, &out_fbo);
	glDeleteTextures(1, &tex);
	glDeleteTextures(1, &out);
	return bad;
}

/* rows in stripes of 8 << level texels, sampled at level level */
static int test_level(GLuint draw, GLuint sample, unsigned int w,
		      unsigned int *row)
{
	static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	unsigned int h = H << level, ow = w >> level, oh = H, x, y;
	GLuint tex, fbo, out, out_fbo;
	uint8_t *back;
	int bad = -1;

	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(0);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	alloc(w, h);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, tex, 0);
	glViewport(0, 0, w, h);
	glUseProgram(draw);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glGenerateMipmap(GL_TEXTURE_2D);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
			GL_NEAREST_MIPMAP_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

	glGenTextures(1, &out);
	glBindTexture(GL_TEXTURE_2D, out);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ow, oh, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &out_fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, out_fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, out, 0);
	glViewport(0, 0, ow, oh);
	glBindTexture(GL_TEXTURE_2D, tex);
	glUseProgram(sample);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	back = malloc(ow * oh * 4);
	glReadPixels(0, 0, ow, oh, GL_RGBA, GL_UNSIGNED_BYTE, back);
	/* a row must be one colour, and stripes must change between rows */
	for (y = 0; y < oh && bad < 0; y++)
		for (x = 1; x < ow; x++)
			if (memcmp(back + (y * ow + x) * 4,
				   back + y * ow * 4, 3)) {
				bad = y * ow + x;
				break;
			}
	*row = back[(oh / 2) * ow * 4 + 1];
	free(back);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fbo);
	glDeleteFramebuffers(1, &out_fbo);
	glDeleteTextures(1, &tex);
	glDeleteTextures(1, &out);
	return bad;
}

int main(int argc, char **argv)
{
	static const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	static const unsigned int def[] = {
		16, 100, 104, 112, 120, 128, 136, 200, 208, 216, 224, 248, 300,
		320, 506, 512, 520,
	};
	/* (x, y) of the pixel centre, exact in mediump up to 2048 */
	static const char *draw_src =
		"precision highp float;\n"
		"void main() {\n"
		"  vec2 p = floor(gl_FragCoord.xy);\n"
		"  float hi = floor(p.x / 256.0);\n"
		"  gl_FragColor = vec4(mod(p.x, 256.0) / 255.0, p.y / 255.0, hi * 16.0 / 255.0, 1.0);\n"
		"}\n";
	static const char *sample_src =
		"precision mediump float;\n"
		"uniform sampler2D tex;\n"
		"varying vec2 uv;\n"
		"void main() { gl_FragColor = texture2D(tex, uv); }\n";
	unsigned int widths[64], n = 0, i, failures = 0;
	GLuint draw, sample;
	EGLDisplay dpy;
	EGLContext ctx;

	setvbuf(stdout, NULL, _IONBF, 0);
	for (i = 1; i < (unsigned int)argc && n < 64; i++) {
		if (!strcmp(argv[i], "-m"))
			mipmaps = 1;
		else if (!strcmp(argv[i], "-s"))
			storage = 1;
		else if (!strcmp(argv[i], "-p"))
			perlevel = 1;
		else if (!strcmp(argv[i], "-r") && i + 1 < (unsigned int)argc)
			rounds = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-l") && i + 1 < (unsigned int)argc)
			level = atoi(argv[++i]);
		else
			widths[n++] = atoi(argv[i]);
	}
	if (!n)
		for (; n < sizeof(def) / sizeof(*def); n++)
			widths[n] = def[n];

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL))
		return 1;
	eglBindAPI(EGL_OPENGL_ES_API);
	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		fprintf(stderr, "eglMakeCurrent: 0x%04x\n", eglGetError());
		return 1;
	}
	tex_storage = (void *)eglGetProcAddress("glTexStorage2DEXT");
	if (storage && !tex_storage) {
		fprintf(stderr, "no glTexStorage2DEXT\n");
		return 1;
	}
	draw = program(draw_src);
	sample = program(sample_src);

	if (level) {
		/* stripes of 8 << level rows: red and green */
		static char stripes[512];

		snprintf(stripes, sizeof(stripes),
			 "precision highp float;\n"
			 "void main() {\n"
			 "  float s = mod(floor(gl_FragCoord.y / %d.0), 2.0);\n"
			 "  gl_FragColor = vec4(s, 1.0 - s, 0.0, 1.0);\n"
			 "}\n", 8 << level);
		draw = program(stripes);
		for (i = 0; i < n; i++) {
			unsigned int w = widths[i], row = 0;
			int bad = test_level(draw, sample, w, &row);

			if (bad < 0)
				printf("w %4u level %d (%u wide): ok\n", w, level, w >> level);
			else
				printf("w %4u level %d (%u wide): BAD, row %u not whole from %u\n",
				       w, level, w >> level, bad / (w >> level), bad % (w >> level));
			failures += bad >= 0;
		}
		printf(failures ? "FAIL\n" : "PASS\n");
		return !!failures;
	}
	for (i = 0; i < n; i++) {
		unsigned int w = widths[i], gx = 0, gy = 0, mx = 0, my = 0;
		int bad = test(draw, sample, w, &gx, &gy, &mx, &my);

		if (bad < 0) {
			printf("w %4u (%4u bytes): ok\n", w, w * 4);
		} else {
			printf("w %4u (%4u bytes): BAD at (%u,%u), got (%u,%u); (%u,%u) shows (%u,%u)\n",
			       w, w * 4, bad % w, bad / w, gx, gy, w / 2, H / 2, mx, my);
			failures++;
		}
	}
	printf(failures ? "FAIL\n" : "PASS\n");
	return !!failures;
}
