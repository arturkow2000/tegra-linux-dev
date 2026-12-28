// SPDX-License-Identifier: GPL-2.0-only
/*
 * Draws a grid of textured quads with glDrawElements, the way Mutter's Cogl
 * batches rectangles (4 vertices and 6 indices, 0 1 2 0 2 3, per quad), into
 * a pbuffer, and checks a pixel inside both triangles of every quad. Each
 * quad's vertices have the quad's color and map its cell of a gradient
 * texture (red = x, green = y), so a vertex taken from elsewhere shows:
 *
 *   quads [-b] [-c] [-o OFFSET] [-n QUADS] [-f FRAMES] [out.ppm]
 *
 * -b: unsigned byte indices (at most 64 quads), else unsigned short
 * -c: indices from a client array, else from an element array buffer
 * -o: the vertices start this many bytes into their buffer object
 * -n: number of quads (default 200), -f: draws to repeat (default 1)
 * -r: draw in runs of this many quads, each starting further into the
 *     indices, like Cogl's journal does within a batch (default: one draw)
 * -a: with -r, point the attributes at each run's vertices and draw from
 *     the start of the indices instead, like Cogl does between batches
 * -m: with -r, refill the vertex buffer before each run like Cogl's journal
 *     does on GLES2: orphan its store (glBufferData(NULL)), map it
 *     (glMapBufferOES) and write only that run's vertices, at the start, so
 *     earlier runs' draws still read the old store
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define GL_WRITE_ONLY_OES 0x88B9

#define W 512
#define H 512
#define COLS 20

static int egl_fail(const char *what)
{
	fprintf(stderr, "%s failed: EGL error 0x%04x\n", what, eglGetError());
	return 1;
}

static GLuint shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok;
	char log[512];

	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		fprintf(stderr, "shader compile failed: %s\n", log);
		return 0;
	}
	return s;
}

struct vertex {
	GLfloat x, y;
	GLubyte rgba[4];
	GLfloat u, v;
};

static void quad_color(int q, GLubyte *c)
{
	c[0] = 40 + (q * 37) % 200;
	c[1] = 40 + (q * 71) % 200;
	c[2] = 40 + (q * 113) % 200;
	c[3] = 255;
}

/* The quad's cell in pixels: left, bottom and size. */
static void quad_cell(int q, int *x, int *y, int *s)
{
	*s = W / COLS;
	*x = (q % COLS) * *s;
	*y = (q / COLS) * *s;
}

int main(int argc, char **argv)
{
	static const EGLint config_attrs[] = {
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8,
		EGL_NONE,
	};
	static const EGLint pbuffer_attrs[] = {
		EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE,
	};
	static const EGLint context_attrs[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE,
	};
	static const char *vs_src =
		"attribute vec2 pos;\n"
		"attribute vec4 color;\n"
		"attribute vec2 uv;\n"
		"varying vec4 v_color;\n"
		"varying vec2 v_uv;\n"
		"void main() {\n"
		"	v_color = color;\n"
		"	v_uv = uv;\n"
		"	gl_Position = vec4(pos, 0.0, 1.0);\n"
		"}\n";
	static const char *fs_src =
		"precision mediump float;\n"
		"uniform sampler2D tex;\n"
		"varying vec4 v_color;\n"
		"varying vec2 v_uv;\n"
		"void main() {\n"
		"	vec4 t = texture2D(tex, v_uv);\n"
		"	gl_FragColor = vec4(t.rg, v_color.b, 1.0);\n"
		"}\n";
	static unsigned char px[W * H * 4];
	int byte = 0, client = 0, offset = 0, n = 200, frames = 1, run = 0, rebind = 0, remap = 0;
	const char *path = "quads.ppm";
	void *(*map_buffer)(GLenum, GLenum);
	GLboolean (*unmap_buffer)(GLenum);
	struct vertex *verts;
	void *indices;
	size_t isize, vsize;
	GLuint vs, fs, prog, vbo, ibo = 0;
	EGLSurface surface;
	EGLDisplay dpy;
	EGLContext ctx;
	EGLConfig config;
	EGLint cn;
	int opt, q, i, f, bad = 0;
	FILE *out;

	while ((opt = getopt(argc, argv, "abcmo:n:f:r:")) != -1) {
		switch (opt) {
		case 'a': rebind = 1; break;
		case 'b': byte = 1; break;
		case 'm': remap = 1; break;
		case 'c': client = 1; break;
		case 'o': offset = atoi(optarg); break;
		case 'n': n = atoi(optarg); break;
		case 'f': frames = atoi(optarg); break;
		case 'r': run = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-b] [-c] [-o OFFSET] [-n QUADS] [-f FRAMES] [-r RUN] [out.ppm]\n",
				argv[0]);
			return 2;
		}
	}
	if (optind < argc)
		path = argv[optind];
	if (remap)
		rebind = 1;
	if (n < 1 || n > COLS * COLS || (byte && n > 64)) {
		fprintf(stderr, "1..%d quads, 64 with -b\n", COLS * COLS);
		return 2;
	}

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (dpy == EGL_NO_DISPLAY)
		return egl_fail("eglGetDisplay");
	if (!eglInitialize(dpy, NULL, NULL))
		return egl_fail("eglInitialize");
	if (!eglBindAPI(EGL_OPENGL_ES_API))
		return egl_fail("eglBindAPI");
	if (!eglChooseConfig(dpy, config_attrs, &config, 1, &cn) || !cn)
		return egl_fail("eglChooseConfig");
	surface = eglCreatePbufferSurface(dpy, config, pbuffer_attrs);
	if (surface == EGL_NO_SURFACE)
		return egl_fail("eglCreatePbufferSurface");
	ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attrs);
	if (ctx == EGL_NO_CONTEXT)
		return egl_fail("eglCreateContext");
	if (!eglMakeCurrent(dpy, surface, surface, ctx))
		return egl_fail("eglMakeCurrent");

	map_buffer = (void *(*)(GLenum, GLenum))eglGetProcAddress("glMapBufferOES");
	unmap_buffer = (GLboolean (*)(GLenum))eglGetProcAddress("glUnmapBufferOES");
	if (remap && (!map_buffer || !unmap_buffer)) {
		fprintf(stderr, "no GL_OES_mapbuffer\n");
		return 1;
	}

	vs = shader(GL_VERTEX_SHADER, vs_src);
	fs = shader(GL_FRAGMENT_SHADER, fs_src);
	if (!vs || !fs)
		return 1;
	prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "pos");
	glBindAttribLocation(prog, 1, "color");
	glBindAttribLocation(prog, 2, "uv");
	glLinkProgram(prog);
	glUseProgram(prog);

	/* per quad: top left, bottom left, bottom right, top right */
	vsize = offset + n * 4 * sizeof(*verts);
	verts = calloc(1, vsize);
	verts = (struct vertex *)((char *)verts + offset);
	for (q = 0; q < n; q++) {
		int x, y, s;
		GLfloat x0, y0, x1, y1;

		quad_cell(q, &x, &y, &s);
		/* a pixel of margin around each quad */
		x0 = (x + 1) * 2.0f / W - 1;
		x1 = (x + s - 1) * 2.0f / W - 1;
		y0 = (y + 1) * 2.0f / H - 1;
		y1 = (y + s - 1) * 2.0f / H - 1;
		verts[q * 4 + 0] = (struct vertex){ x0, y1, { 0 }, (x0 + 1) / 2, (y1 + 1) / 2 };
		verts[q * 4 + 1] = (struct vertex){ x0, y0, { 0 }, (x0 + 1) / 2, (y0 + 1) / 2 };
		verts[q * 4 + 2] = (struct vertex){ x1, y0, { 0 }, (x1 + 1) / 2, (y0 + 1) / 2 };
		verts[q * 4 + 3] = (struct vertex){ x1, y1, { 0 }, (x1 + 1) / 2, (y1 + 1) / 2 };
		for (i = 0; i < 4; i++)
			quad_color(q, verts[q * 4 + i].rgba);
	}

	isize = n * 6 * (byte ? 1 : 2);
	indices = malloc(isize);
	for (q = 0; q < n; q++) {
		static const int pattern[6] = { 0, 1, 2, 0, 2, 3 };

		for (i = 0; i < 6; i++) {
			if (byte)
				((uint8_t *)indices)[q * 6 + i] = q * 4 + pattern[i];
			else
				((uint16_t *)indices)[q * 6 + i] = q * 4 + pattern[i];
		}
	}

	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, vsize, (char *)verts - offset, GL_STATIC_DRAW);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(*verts),
			      (void *)(uintptr_t)offset);
	glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(*verts),
			      (void *)(uintptr_t)(offset + 2 * sizeof(GLfloat)));
	glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(*verts),
			      (void *)(uintptr_t)(offset + 3 * sizeof(GLfloat)));
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glEnableVertexAttribArray(2);

	/* the gradient: red = x / 2, green = y / 2 */
	{
		static GLubyte texels[256 * 256 * 4];
		GLuint tex;
		int x, y;

		for (y = 0; y < 256; y++)
			for (x = 0; x < 256; x++) {
				GLubyte *t = texels + (y * 256 + x) * 4;

				t[0] = x;
				t[1] = y;
				t[2] = 0;
				t[3] = 255;
			}
		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, texels);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glUniform1i(glGetUniformLocation(prog, "tex"), 0);
	}
	if (!client) {
		glGenBuffers(1, &ibo);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, isize, indices, GL_STATIC_DRAW);
	}

	glViewport(0, 0, W, H);
	for (f = 0; f < frames; f++) {
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		for (q = 0; q < n; q += run ? run : n) {
			int len = run && n - q > run ? run : n - q;
			size_t at = q * 6 * (byte ? 1 : 2);

			if (remap) {
				size_t bytes = len * 4 * sizeof(*verts);
				void *m;

				glBufferData(GL_ARRAY_BUFFER, offset + bytes, NULL,
					     GL_STREAM_DRAW);
				m = map_buffer(GL_ARRAY_BUFFER, GL_WRITE_ONLY_OES);
				if (!m) {
					fprintf(stderr, "glMapBufferOES failed\n");
					return 1;
				}
				memcpy((char *)m + offset, verts + q * 4, bytes);
				unmap_buffer(GL_ARRAY_BUFFER);
			}
			if (rebind) {
				size_t v = offset + (remap ? 0 : q * 4 * sizeof(*verts));

				glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE,
						      sizeof(*verts),
						      (void *)(uintptr_t)v);
				glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE,
						      GL_TRUE, sizeof(*verts),
						      (void *)(uintptr_t)(v + 2 * sizeof(GLfloat)));
				glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE,
						      sizeof(*verts),
						      (void *)(uintptr_t)(v + 3 * sizeof(GLfloat)));
				at = 0;
			}

			glDrawElements(GL_TRIANGLES, len * 6,
				       byte ? GL_UNSIGNED_BYTE : GL_UNSIGNED_SHORT,
				       (char *)(client ? indices : NULL) + at);
		}
		glFinish();

		glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
		if (glGetError() != GL_NO_ERROR) {
			fprintf(stderr, "GL error\n");
			return 1;
		}

		/* one pixel in each triangle: bottom left and top right */
		for (q = 0; q < n; q++) {
			static const int at[2][2] = { { 1, 3 }, { 3, 1 } };
			GLubyte c[4];
			int x, y, s, t;

			quad_cell(q, &x, &y, &s);
			for (t = 0; t < 2; t++) {
				int px_x = x + s * at[t][0] / 4;
				int px_y = y + s * at[t][1] / 4;
				const unsigned char *p = px + (px_y * W + px_x) * 4;

				quad_color(q, c);
				c[0] = px_x / 2;
				c[1] = px_y / 2;

				if (abs(p[0] - c[0]) > 3 || abs(p[1] - c[1]) > 3 ||
				    abs(p[2] - c[2]) > 2) {
					if (bad < 10)
						fprintf(stderr, "frame %d quad %d triangle %d: %u,%u,%u, expected %u,%u,%u\n",
							f, q, t, p[0], p[1], p[2],
							c[0], c[1], c[2]);
					bad++;
				}
			}
		}
	}

	out = fopen(path, "wb");
	if (out) {
		int y;

		fprintf(out, "P6\n%d %d\n255\n", W, H);
		for (y = H - 1; y >= 0; y--) {
			int x;

			for (x = 0; x < W; x++)
				fwrite(px + (y * W + x) * 4, 1, 3, out);
		}
		fclose(out);
	}
	printf("%d quads in runs of %d%s, %s indices from %s, vertex offset %d, %d frames: %d bad triangles\n",
	       n, run ? run : n, rebind ? " (rebinding)" : "", byte ? "byte" : "short",
	       client ? "a client array" : "a buffer", offset, frames, bad);
	printf("%s\n", bad ? "FAIL" : "PASS");

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surface);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	return bad != 0;
}
