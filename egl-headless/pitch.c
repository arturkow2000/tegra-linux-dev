// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samples dma-bufs of many widths and pitches through EGL_EXT_image_dma_buf_
 * import, as a compositor does with its clients' buffers, and checks every
 * pixel: XB24, filled by the CPU with each pixel's coordinates.
 *
 * pitch [/dev/dri/cardN] [width[/pitch]...]
 *
 * A width with a pitch tests only that one, and prints what the middle
 * pixel shows.
 */

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm.h>
#include <drm_mode.h>

#define H 37
#define XB24 0x34324258

static PFNEGLCREATEIMAGEKHRPROC create_image;
static PFNEGLDESTROYIMAGEKHRPROC destroy_image;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture;
/* what the middle pixel shows */
static unsigned int mid_x, mid_y;

static GLuint program(void)
{
	static const char *vs_src =
		"attribute vec2 pos;\n"
		"varying vec2 uv;\n"
		"void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n";
	static const char *fs_src =
		"precision mediump float;\n"
		"uniform sampler2D tex;\n"
		"varying vec2 uv;\n"
		"void main() { gl_FragColor = texture2D(tex, uv); }\n";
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

static void pixel(uint8_t *p, unsigned int x, unsigned int y)
{
	p[0] = x;
	p[1] = y;
	p[2] = (x >> 8) | (y >> 8) << 4;
}

/* the first wrong pixel's position in the image, -1 if none */
static int test(int drm, GLuint prog, unsigned int w, unsigned int pitch,
		unsigned int *got_x, unsigned int *got_y)
{
	struct drm_mode_create_dumb dumb = {
		.width = pitch / 4 * H, .height = 1, .bpp = 32,
	};
	struct drm_mode_map_dumb map = { 0 };
	struct drm_mode_destroy_dumb destroy = { 0 };
	struct drm_prime_handle prime = { 0 };
	static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	unsigned int x, y;
	uint8_t *mem, *back;
	GLuint tex, out, fbo;
	EGLImageKHR image;
	int bad = -1;
	EGLint attribs[] = {
		EGL_WIDTH, w, EGL_HEIGHT, H,
		EGL_LINUX_DRM_FOURCC_EXT, XB24,
		EGL_DMA_BUF_PLANE0_FD_EXT, -1,
		EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, pitch,
		EGL_NONE,
	};

	if (ioctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) ||
	    (map.handle = dumb.handle,
	     ioctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &map))) {
		perror("dumb buffer");
		exit(1);
	}
	mem = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm,
		   map.offset);
	memset(mem, 0xff, dumb.size);
	for (y = 0; y < H; y++)
		for (x = 0; x < w; x++)
			pixel(mem + y * pitch + x * 4, x, y);
	munmap(mem, dumb.size);
	prime.handle = dumb.handle;
	prime.flags = DRM_CLOEXEC | DRM_RDWR;
	ioctl(drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);
	attribs[7] = prime.fd;
	image = create_image(eglGetCurrentDisplay(), EGL_NO_CONTEXT,
			     EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
	close(prime.fd);
	if (image == EGL_NO_IMAGE_KHR) {
		fprintf(stderr, "eglCreateImageKHR: 0x%04x\n", eglGetError());
		exit(1);
	}

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	image_target_texture(GL_TEXTURE_2D, image);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glGenTextures(1, &out);
	glBindTexture(GL_TEXTURE_2D, out);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, H, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, out, 0);
	glViewport(0, 0, w, H);
	glBindTexture(GL_TEXTURE_2D, tex);
	glUseProgram(prog);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	back = malloc(w * H * 4);
	glReadPixels(0, 0, w, H, GL_RGBA, GL_UNSIGNED_BYTE, back);
	/* texture row y is GL row y, either way up is fine for this */
	for (y = 0; y < H && bad < 0; y++)
		for (x = 0; x < w; x++) {
			uint8_t want[3], *p = back + (y * w + x) * 4;

			pixel(want, x, y);
			if (memcmp(p, want, 3)) {
				bad = y * w + x;
				*got_x = p[0] | (p[2] & 15) << 8;
				*got_y = p[1] | (p[2] >> 4) << 8;
				break;
			}
		}
	{
		uint8_t *p = back + ((H / 2) * w + w / 2) * 4;

		mid_x = p[0] | (p[2] & 15) << 8;
		mid_y = p[1] | (p[2] >> 4) << 8;
	}
	free(back);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fbo);
	glDeleteTextures(1, &out);
	glDeleteTextures(1, &tex);
	destroy_image(eglGetCurrentDisplay(), image);
	destroy.handle = dumb.handle;
	ioctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
	return bad;
}

int main(int argc, char **argv)
{
	static const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	static const unsigned int def[] = {
		64, 100, 128, 200, 250, 256, 300, 320, 333, 400, 480, 500, 512,
		600, 640, 700, 720, 800, 1000, 1024, 1280,
	};
	static const unsigned int aligns[] = { 4, 16, 32, 64, 256 };
	const char *card = argc > 1 ? argv[1] : "/dev/dri/card0";
	unsigned int widths[64], pitches[64], n = 0, i, a, failures = 0;
	EGLDisplay dpy;
	EGLContext ctx;
	GLuint prog;
	int drm;

	setvbuf(stdout, NULL, _IONBF, 0);
	/* width or width/pitch */
	for (i = 2; i < (unsigned int)argc && n < 64; i++) {
		const char *slash = strchr(argv[i], '/');

		pitches[n] = slash ? atoi(slash + 1) : 0;
		widths[n++] = atoi(argv[i]);
	}
	if (!n)
		for (; n < sizeof(def) / sizeof(*def); n++)
			widths[n] = def[n], pitches[n] = 0;

	drm = open(card, O_RDWR | O_CLOEXEC);
	if (drm < 0) {
		perror(card);
		return 1;
	}
	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL))
		return 1;
	create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	image_target_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
		eglGetProcAddress("glEGLImageTargetTexture2DOES");
	eglBindAPI(EGL_OPENGL_ES_API);
	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		fprintf(stderr, "eglMakeCurrent: 0x%04x\n", eglGetError());
		return 1;
	}
	prog = program();

	for (i = 0; i < n; i++)
		for (a = 0; a < sizeof(aligns) / sizeof(*aligns); a++) {
			unsigned int w = widths[i], al = aligns[a];
			unsigned int pitch = (w * 4 + al - 1) / al * al;
			unsigned int gx = 0, gy = 0;
			int bad;

			if (pitches[i]) {
				if (a)
					continue;
				pitch = pitches[i];
			} else if (a && pitch == (w * 4 + aligns[a - 1] - 1) /
						 aligns[a - 1] * aligns[a - 1]) {
				continue;
			}
			bad = test(drm, prog, w, pitch, &gx, &gy);
			if (pitches[i])
				printf("w %4u pitch %5u: (%u,%u) shows (%u,%u)\n", w, pitch,
				       w / 2, H / 2, mid_x, mid_y);
			if (bad < 0) {
				printf("w %4u pitch %5u (align %3u): ok\n", w, pitch, al);
			} else {
				printf("w %4u pitch %5u (align %3u): BAD at (%u,%u), got (%u,%u)\n",
				       w, pitch, al, bad % w, bad / w, gx, gy);
				failures++;
			}
		}
	printf(failures ? "FAIL\n" : "PASS\n");
	return !!failures;
}
