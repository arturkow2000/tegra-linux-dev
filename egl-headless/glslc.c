// SPDX-License-Identifier: GPL-2.0-only
/*
 * Compiles GLSL ES shaders with the blob and prints the compiler's log:
 * glslc [-v] FILE... (fragment shaders, -v: vertex shaders). Exits 1 if any
 * fails.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

static char *slurp(const char *path)
{
	FILE *f = fopen(path, "rb");
	char *buf;
	long n;

	if (!f) {
		perror(path);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	rewind(f);
	buf = malloc(n + 1);
	if (fread(buf, 1, n, f) != (size_t)n) {
		perror(path);
		fclose(f);
		return NULL;
	}
	buf[n] = 0;
	fclose(f);
	return buf;
}

int main(int argc, char **argv)
{
	static const EGLint config_attrs[] = {
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_NONE,
	};
	static const EGLint pbuffer_attrs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
	static const EGLint context_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	GLenum type = GL_FRAGMENT_SHADER;
	EGLDisplay dpy;
	EGLConfig config;
	EGLSurface surface;
	EGLContext ctx;
	EGLint n;
	int i, failed = 0;

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL) ||
	    !eglChooseConfig(dpy, config_attrs, &config, 1, &n) || !n) {
		fprintf(stderr, "EGL setup failed: 0x%04x\n", eglGetError());
		return 2;
	}
	surface = eglCreatePbufferSurface(dpy, config, pbuffer_attrs);
	ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attrs);
	if (!eglMakeCurrent(dpy, surface, surface, ctx)) {
		fprintf(stderr, "eglMakeCurrent failed: 0x%04x\n", eglGetError());
		return 2;
	}

	for (i = 1; i < argc; i++) {
		const char *src;
		char log[4096] = "";
		GLuint s;
		GLint ok;

		if (!strcmp(argv[i], "-v")) {
			type = GL_VERTEX_SHADER;
			continue;
		}
		src = slurp(argv[i]);
		if (!src)
			return 2;
		s = glCreateShader(type);
		glShaderSource(s, 1, &src, NULL);
		glCompileShader(s);
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		printf("%s: %s\n%s", argv[i], ok ? "ok" : "FAILED", log);
		failed |= !ok;
	}
	return failed;
}
