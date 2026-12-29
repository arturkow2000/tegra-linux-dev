// SPDX-License-Identifier: GPL-2.0-only
/*
 * libEGL.so.1 proxy in front of the L4T R16 NVIDIA libEGL, adding what newer
 * EGL users (wlroots) need on top of its EGL 1.4. It goes ahead of the blobs
 * in LD_LIBRARY_PATH and loads the real libEGL by path: $NVEGL_LIBRARY, or
 * ../lib/libEGL.so.1 next to its own directory.
 *
 * Everything is forwarded, except:
 *  - EGL_EXT_platform_base, with the GBM platform (EGL_KHR_platform_gbm,
 *    EGL_MESA_platform_gbm) and the Wayland one (EGL_KHR/EXT_platform_wayland):
 *    the display of a gbm_device or wl_display is the blob's eglGetDisplay()
 *    of it, and its windows are gbm_surfaces or wl_egl_windows, all of which
 *    the headless libnvwsi handles. The client extensions are reported by
 *    eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS), which the blob fails.
 *  - EGL_KHR_no_config_context, emulated: a context made without a config
 *    gets a GLES2 renderable 8 bit RGB one without alpha, with depth and
 *    stencil, picked here. That suits users making it current without
 *    surfaces (wlroots) and Mutter's windows; with a surface of a config
 *    with other sizes, the blob refuses it with EGL_BAD_MATCH.
 *  - EGL_KHR_surfaceless_context: the blob's fails with EGL_BAD_ALLOC when a
 *    context is made current without surfaces again, so a hidden 1x1
 *    pbuffer of the context's config is used instead, which
 *    eglGetCurrentSurface() reports as EGL_NO_SURFACE.
 *  - EGL_EXT_image_dma_buf_import(_modifiers), single plane linear only:
 *    eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) becomes the blob's
 *    eglCreateImageKHR(EGL_NATIVE_PIXMAP_KHR) of a dma-buf pixmap, which the
 *    headless libnvwsi imports into nvmap (nvwsi_dmabuf.h).
 *  - eglGetProcAddress() gives the proxy's functions for what it exports.
 *  - eglGetProcAddress("glGetString") gives a wrapper fixing the blob's
 *    GL_SHADING_LANGUAGE_VERSION, "OpenGL ES GLSL 1.00", to the form GLES
 *    2.0 requires, "OpenGL ES GLSL ES 1.00": Mutter's Cogl refuses anything
 *    else (and then crashes). Users taking glGetString from libGLESv2 still
 *    get the blob's.
 *  - EGL_ANDROID_native_fence_sync and EGL_KHR_wait_sync, if nvhook has
 *    explicit sync (crates/nvhook/src/explicit.rs): a native fence sync made
 *    without an fd is the fence of the jobs the thread queued, after a
 *    glFlush(), and waiting for one makes the thread's next jobs wait for it
 *    on the GPU. Other syncs are the blob's EGL_KHR_fence_sync ones, which
 *    eglWaitSyncKHR() waits for on the CPU.
 *  - eglSwapInterval(), which the blob doesn't pass to libnvwsi: the proxy
 *    keeps each surface's interval and tells the headless libnvwsi that of
 *    the surface being swapped (nvegl_swap_interval()). Qt's Wayland
 *    windows ask for 0 and throttle themselves.
 *
 * Errors of the proxy's own are reported by eglGetError() until the next
 * forwarded call.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>

void nvhook_install(void);
int nvhook_explicit_sync(void);
int nvhook_thread_fence(void);
int nvhook_thread_wait(int fd);
#include <libgen.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "../nvwsi-null/nvwsi_dmabuf.h"

#define EXPORT __attribute__((visibility("default")))

#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif
#ifndef EGL_PLATFORM_WAYLAND_KHR
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#endif
#ifndef EGL_NO_CONFIG_KHR
#define EGL_NO_CONFIG_KHR ((EGLConfig)0)
#endif

/* added to the blob's display extensions */
static const char display_extensions[] =
	" EGL_KHR_no_config_context"
	" EGL_EXT_image_dma_buf_import"
	" EGL_EXT_image_dma_buf_import_modifiers";
/* and these with explicit sync */
static const char sync_extensions[] =
	" EGL_KHR_wait_sync"
	" EGL_ANDROID_native_fence_sync";

#define DRM_FORMAT_MOD_LINEAR	0ull
#define DRM_FORMAT_MOD_INVALID	0x00ffffffffffffffull

static const char client_extensions[] =
	"EGL_EXT_client_extensions "
	"EGL_EXT_platform_base "
	"EGL_KHR_platform_gbm "
	"EGL_MESA_platform_gbm "
	"EGL_KHR_platform_wayland "
	"EGL_EXT_platform_wayland";

static void *real;
static __thread EGLint proxy_error = EGL_SUCCESS;

/* NVEGL_DEBUG=1 traces the proxy's own work to stderr */
#define TRACE(fmt, ...) do {						\
	if (getenv("NVEGL_DEBUG"))					\
		fprintf(stderr, "nvegl: %s" fmt "\n", __func__,	\
			##__VA_ARGS__);					\
} while (0)

static void *real_sym(const char *name)
{
	void *sym;

	if (!real) {
		const char *path = getenv("NVEGL_LIBRARY");
		char buf[PATH_MAX];
		Dl_info info;

		if (!path && dladdr((void *)real_sym, &info) &&
		    snprintf(buf, sizeof(buf), "%s", info.dli_fname) <
		    (int)sizeof(buf)) {
			static char def[PATH_MAX];

			snprintf(def, sizeof(def), "%s/../lib/libEGL.so.1",
				 dirname(buf));
			path = def;
		}
		real = path ? dlopen(path, RTLD_NOW | RTLD_LOCAL) : NULL;
		if (!real) {
			fprintf(stderr, "nvegl: can't load the NVIDIA libEGL %s: %s\n",
				path ? path : "", dlerror());
			abort();
		}
		/* it pulled in libnvrm, keep it off /dev/nvmap and /dev/nvhost-* */
		nvhook_install();
		TRACE("(%s): NVIDIA libEGL %s", name, path);
	}

	sym = dlsym(real, name);
	if (!sym) {
		fprintf(stderr, "nvegl: NVIDIA libEGL lacks %s\n", name);
		abort();
	}
	return sym;
}

static EGLBoolean fail(EGLint error)
{
	proxy_error = error;
	return EGL_FALSE;
}

/* Forwards a function, resolving it at its first call. */
#define FORWARD(ret, name, params, args)				\
	EXPORT ret name params						\
	{								\
		static ret (*fn) params;				\
									\
		if (!fn)						\
			fn = real_sym(#name);				\
		proxy_error = EGL_SUCCESS;				\
		return fn args;						\
	}

FORWARD(EGLDisplay, eglGetDisplay, (EGLNativeDisplayType native), (native))
FORWARD(EGLBoolean, eglInitialize, (EGLDisplay dpy, EGLint *major, EGLint *minor),
	(dpy, major, minor))
FORWARD(EGLBoolean, eglTerminate, (EGLDisplay dpy), (dpy))
FORWARD(EGLBoolean, eglGetConfigs, (EGLDisplay dpy, EGLConfig *configs,
	EGLint size, EGLint *num), (dpy, configs, size, num))
FORWARD(EGLBoolean, eglChooseConfig, (EGLDisplay dpy, const EGLint *attribs,
	EGLConfig *configs, EGLint size, EGLint *num),
	(dpy, attribs, configs, size, num))
FORWARD(EGLBoolean, eglGetConfigAttrib, (EGLDisplay dpy, EGLConfig config,
	EGLint attrib, EGLint *value), (dpy, config, attrib, value))
FORWARD(EGLSurface, eglCreateWindowSurface, (EGLDisplay dpy, EGLConfig config,
	EGLNativeWindowType win, const EGLint *attribs),
	(dpy, config, win, attribs))
FORWARD(EGLSurface, eglCreatePbufferSurface, (EGLDisplay dpy, EGLConfig config,
	const EGLint *attribs), (dpy, config, attribs))
FORWARD(EGLSurface, eglCreatePixmapSurface, (EGLDisplay dpy, EGLConfig config,
	EGLNativePixmapType pixmap, const EGLint *attribs),
	(dpy, config, pixmap, attribs))
FORWARD(EGLBoolean, eglQuerySurface, (EGLDisplay dpy, EGLSurface surface,
	EGLint attrib, EGLint *value), (dpy, surface, attrib, value))
FORWARD(EGLBoolean, eglBindAPI, (EGLenum api), (api))
FORWARD(EGLenum, eglQueryAPI, (void), ())
FORWARD(EGLBoolean, eglWaitClient, (void), ())
FORWARD(EGLBoolean, eglReleaseThread, (void), ())
FORWARD(EGLSurface, eglCreatePbufferFromClientBuffer, (EGLDisplay dpy,
	EGLenum type, EGLClientBuffer buffer, EGLConfig config,
	const EGLint *attribs), (dpy, type, buffer, config, attribs))
FORWARD(EGLBoolean, eglSurfaceAttrib, (EGLDisplay dpy, EGLSurface surface,
	EGLint attrib, EGLint value), (dpy, surface, attrib, value))
FORWARD(EGLBoolean, eglBindTexImage, (EGLDisplay dpy, EGLSurface surface,
	EGLint buffer), (dpy, surface, buffer))
FORWARD(EGLBoolean, eglReleaseTexImage, (EGLDisplay dpy, EGLSurface surface,
	EGLint buffer), (dpy, surface, buffer))
/* the swap intervals of surfaces, which aren't the default 1 */
struct interval {
	EGLSurface surface;
	EGLint interval;
	struct interval *next;
};

static struct interval *intervals;
static pthread_mutex_t intervals_lock = PTHREAD_MUTEX_INITIALIZER;
/* the interval of the surface the thread is swapping */
static __thread EGLint swapping_interval = 1;

/* Sets a surface's interval, or forgets it with the default. */
static void set_interval(EGLSurface surface, EGLint interval)
{
	struct interval **i, *n;

	pthread_mutex_lock(&intervals_lock);
	for (i = &intervals; *i && (*i)->surface != surface; i = &(*i)->next)
		;
	if (*i && interval == 1) {
		n = *i;
		*i = n->next;
		free(n);
	} else if (*i) {
		(*i)->interval = interval;
	} else if (interval != 1 && (n = malloc(sizeof(*n)))) {
		n->surface = surface;
		n->interval = interval;
		n->next = intervals;
		intervals = n;
	}
	pthread_mutex_unlock(&intervals_lock);
}

static EGLint get_interval(EGLSurface surface)
{
	struct interval *i;
	EGLint interval = 1;

	pthread_mutex_lock(&intervals_lock);
	for (i = intervals; i && i->surface != surface; i = i->next)
		;
	if (i)
		interval = i->interval;
	pthread_mutex_unlock(&intervals_lock);
	return interval;
}

/* For the headless libnvwsi, presenting within eglSwapBuffers(). */
EXPORT int nvegl_swap_interval(void)
{
	return swapping_interval;
}

/* Of the current draw surface, once the blob took it. */
EXPORT EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval)
{
	static EGLBoolean (*fn)(EGLDisplay, EGLint);
	static EGLSurface (*get_surface)(EGLint);
	EGLSurface surface;

	if (!fn) {
		fn = real_sym("eglSwapInterval");
		get_surface = real_sym("eglGetCurrentSurface");
	}
	proxy_error = EGL_SUCCESS;
	if (!fn(dpy, interval))
		return EGL_FALSE;
	surface = get_surface(EGL_DRAW);
	if (surface != EGL_NO_SURFACE)
		set_interval(surface, interval < 0 ? 0 : interval);
	TRACE("(%d) surface %p", interval, surface);
	return EGL_TRUE;
}

EXPORT EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface)
{
	static EGLBoolean (*fn)(EGLDisplay, EGLSurface);

	if (!fn)
		fn = real_sym("eglDestroySurface");
	proxy_error = EGL_SUCCESS;
	set_interval(surface, 1);
	return fn(dpy, surface);
}


FORWARD(EGLContext, eglGetCurrentContext, (void), ())

FORWARD(EGLDisplay, eglGetCurrentDisplay, (void), ())

FORWARD(EGLBoolean, eglWaitGL, (void), ())
FORWARD(EGLBoolean, eglWaitNative, (EGLint engine), (engine))
/*
 * The blob deadlocks when eglCreateContext() runs while another thread is in
 * eglSwapBuffers(): the swap takes a global lock and then the share group's,
 * the creation the share group's and then the global one. Plasma's threaded
 * render loop hits it when a popup appears during the panel's animation.
 * Swaps may still run together; making or destroying a context waits for
 * them. Writers are preferred, so steady swapping cannot starve them.
 */
static pthread_rwlock_t swap_lock;

static void __attribute__((constructor)) init_swap_lock(void)
{
	pthread_rwlockattr_t attr;

	pthread_rwlockattr_init(&attr);
	pthread_rwlockattr_setkind_np(&attr,
		PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
	pthread_rwlock_init(&swap_lock, &attr);
	pthread_rwlockattr_destroy(&attr);
}

EXPORT EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface)
{
	static EGLBoolean (*fn)(EGLDisplay, EGLSurface);
	EGLBoolean ret;

	if (!fn)
		fn = real_sym("eglSwapBuffers");
	proxy_error = EGL_SUCCESS;
	swapping_interval = get_interval(surface);
	pthread_rwlock_rdlock(&swap_lock);
	ret = fn(dpy, surface);
	pthread_rwlock_unlock(&swap_lock);
	return ret;
}
FORWARD(EGLBoolean, eglCopyBuffers, (EGLDisplay dpy, EGLSurface surface,
	EGLNativePixmapType target), (dpy, surface, target))

static EGLSurface hidden_pbuffer(EGLDisplay dpy, EGLContext ctx);

/* Failures are traced with their error, which stays reported. */
/* Traces the sizes of a config, by id, for EGL_BAD_MATCH. */
static void trace_config(EGLDisplay dpy, const char *what, EGLint id)
{
	static const EGLint names[] = {
		EGL_RED_SIZE, EGL_GREEN_SIZE, EGL_BLUE_SIZE, EGL_ALPHA_SIZE,
		EGL_DEPTH_SIZE, EGL_STENCIL_SIZE, EGL_SAMPLES,
		EGL_NATIVE_VISUAL_ID, EGL_SURFACE_TYPE,
	};
	const EGLint attribs[] = { EGL_CONFIG_ID, id, EGL_NONE };
	EGLint v[sizeof(names) / sizeof(names[0])] = { 0 };
	EGLConfig config;
	EGLint n;
	unsigned int i;

	if (!getenv("NVEGL_DEBUG") ||
	    !eglChooseConfig(dpy, attribs, &config, 1, &n) || !n)
		return;
	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		eglGetConfigAttrib(dpy, config, names[i], &v[i]);
	TRACE(": %s config %d: rgba %d%d%d%d depth %d stencil %d samples %d"
	      " visual %#x surfaces %#x", what, id, v[0], v[1], v[2], v[3],
	      v[4], v[5], v[6], v[7], v[8]);
}

EXPORT EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw,
				 EGLSurface read, EGLContext ctx)
{
	static EGLBoolean (*fn)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
	static EGLint (*get_error)(void);
	EGLBoolean ret;

	if (!fn) {
		fn = real_sym("eglMakeCurrent");
		get_error = real_sym("eglGetError");
	}
	/* the blob's surfaceless contexts fail when made current again */
	if (draw == EGL_NO_SURFACE && read == EGL_NO_SURFACE &&
	    ctx != EGL_NO_CONTEXT) {
		EGLSurface pbuffer = hidden_pbuffer(dpy, ctx);

		draw = read = pbuffer;
	}
	proxy_error = EGL_SUCCESS;
	ret = fn(dpy, draw, read, ctx);
	if (!ret) {
		proxy_error = get_error();
		TRACE("(%p, %p, %p, %p) failed: %#x", dpy, draw, read, ctx,
		      proxy_error);
		if (proxy_error == EGL_BAD_MATCH && getenv("NVEGL_DEBUG")) {
			EGLint id = 0;

			if (eglQueryContext(dpy, ctx, EGL_CONFIG_ID, &id))
				trace_config(dpy, "context", id);
			if (draw != EGL_NO_SURFACE &&
			    eglQuerySurface(dpy, draw, EGL_CONFIG_ID, &id))
				trace_config(dpy, "draw", id);
			/* the queries reset it */
			proxy_error = EGL_BAD_MATCH;
		}
	}
	return ret;
}

/* not an EGL function, the blob's libraries may look it up in libEGL */
EXPORT void NvEglRegClientApi(void *a, void *b)
{
	static void (*fn)(void *, void *);

	if (!fn)
		fn = real_sym("NvEglRegClientApi");
	fn(a, b);
}

EXPORT EGLint eglGetError(void)
{
	static EGLint (*fn)(void);
	EGLint err = proxy_error;

	if (err != EGL_SUCCESS) {
		proxy_error = EGL_SUCCESS;
		return err;
	}
	if (!fn)
		fn = real_sym("eglGetError");
	return fn();
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/*
 * The client extensions for EGL_NO_DISPLAY, the display extensions with the
 * proxy's, the rest is the blob's.
 */
EXPORT const char *eglQueryString(EGLDisplay dpy, EGLint name)
{
	static const char *(*fn)(EGLDisplay, EGLint);
	static struct {
		EGLDisplay dpy;
		char *exts;
	} cache[4];
	const char *exts;
	unsigned int i;

	proxy_error = EGL_SUCCESS;
	if (dpy == EGL_NO_DISPLAY && name == EGL_EXTENSIONS)
		return client_extensions;
	if (!fn)
		fn = real_sym("eglQueryString");
	exts = fn(dpy, name);
	if (!exts || name != EGL_EXTENSIONS)
		return exts;

	/* the strings stay valid as long as the display, keep them */
	pthread_mutex_lock(&lock);
	for (i = 0; i < sizeof(cache) / sizeof(cache[0]); i++) {
		if (cache[i].dpy == dpy || !cache[i].exts) {
			if (!cache[i].exts &&
			    asprintf(&cache[i].exts, "%s%s%s", exts,
				     display_extensions,
				     nvhook_explicit_sync() > 0 ?
				     sync_extensions : "") < 0)
				cache[i].exts = NULL;
			cache[i].dpy = dpy;
			exts = cache[i].exts ? cache[i].exts : exts;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	return exts;
}

/*
 * The contexts the proxy keeps something for: whether they were made without
 * a config, and their hidden pbuffer. Under lock.
 */
#define MAX_CONTEXTS 64
static struct {
	EGLContext ctx;
	int no_config;
	EGLSurface pbuffer;
} contexts[MAX_CONTEXTS];

/* The entry of ctx, a new one if add, or -1. With lock held. */
static int context_slot(EGLContext ctx, int add)
{
	int i, free_slot = -1;

	for (i = 0; i < MAX_CONTEXTS; i++) {
		if (contexts[i].ctx == ctx)
			return i;
		if (free_slot < 0 && contexts[i].ctx == EGL_NO_CONTEXT)
			free_slot = i;
	}
	if (!add || free_slot < 0) {
		if (add)
			fprintf(stderr, "nvegl: too many contexts\n");
		return -1;
	}
	contexts[free_slot].ctx = ctx;
	contexts[free_slot].no_config = 0;
	contexts[free_slot].pbuffer = EGL_NO_SURFACE;
	return free_slot;
}

static int is_no_config_context(EGLContext ctx)
{
	int i, ret;

	pthread_mutex_lock(&lock);
	i = context_slot(ctx, 0);
	ret = i >= 0 && contexts[i].no_config;
	pthread_mutex_unlock(&lock);
	return ret;
}

/* The context's hidden 1x1 pbuffer, made on first use, or EGL_NO_SURFACE. */
static EGLSurface hidden_pbuffer(EGLDisplay dpy, EGLContext ctx)
{
	static const EGLint size[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
	static EGLBoolean (*query)(EGLDisplay, EGLContext, EGLint, EGLint *);
	static EGLBoolean (*choose)(EGLDisplay, const EGLint *, EGLConfig *,
				    EGLint, EGLint *);
	static EGLSurface (*create)(EGLDisplay, EGLConfig, const EGLint *);
	EGLint attribs[] = { EGL_CONFIG_ID, 0, EGL_NONE }, n;
	EGLSurface pbuffer = EGL_NO_SURFACE;
	EGLConfig config;
	int i;

	if (!query) {
		query = real_sym("eglQueryContext");
		choose = real_sym("eglChooseConfig");
		create = real_sym("eglCreatePbufferSurface");
	}
	pthread_mutex_lock(&lock);
	i = context_slot(ctx, 1);
	if (i >= 0 && contexts[i].pbuffer == EGL_NO_SURFACE &&
	    query(dpy, ctx, EGL_CONFIG_ID, &attribs[1]) &&
	    choose(dpy, attribs, &config, 1, &n) && n) {
		contexts[i].pbuffer = create(dpy, config, size);
		TRACE("(%p, %p) = %p", dpy, ctx, contexts[i].pbuffer);
	}
	if (i >= 0)
		pbuffer = contexts[i].pbuffer;
	pthread_mutex_unlock(&lock);
	return pbuffer;
}

EXPORT EGLSurface eglGetCurrentSurface(EGLint readdraw)
{
	static EGLSurface (*fn)(EGLint);
	EGLSurface surface;
	int i;

	if (!fn)
		fn = real_sym("eglGetCurrentSurface");
	proxy_error = EGL_SUCCESS;
	surface = fn(readdraw);
	pthread_mutex_lock(&lock);
	for (i = 0; surface != EGL_NO_SURFACE && i < MAX_CONTEXTS; i++)
		if (contexts[i].ctx != EGL_NO_CONTEXT &&
		    contexts[i].pbuffer == surface)
			surface = EGL_NO_SURFACE;
	pthread_mutex_unlock(&lock);
	return surface;
}

/*
 * The config for contexts made without one, see the top of the file: the
 * blob makes a context current only with surfaces of the same color, depth
 * and stencil sizes, so this is the one Mutter's windows (XRGB8888 with
 * depth and stencil) have.
 */
static EGLConfig pick_config(EGLDisplay dpy)
{
	static const EGLint attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_DEPTH_SIZE, 1, EGL_STENCIL_SIZE, 1,
		EGL_NONE,
	};
	EGLConfig configs[64];
	EGLint n, i, alpha, id;

	if (!eglChooseConfig(dpy, attribs, configs, 64, &n) || !n)
		return EGL_NO_CONFIG_KHR;
	/* ChooseConfig takes any alpha size, prefer none */
	for (i = 0; i < n; i++)
		if (eglGetConfigAttrib(dpy, configs[i], EGL_ALPHA_SIZE, &alpha) &&
		    !alpha)
			break;
	if (i == n)
		i = 0;
	if (eglGetConfigAttrib(dpy, configs[i], EGL_CONFIG_ID, &id))
		trace_config(dpy, "picked", id);
	return configs[i];
}

EXPORT EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config,
				   EGLContext share, const EGLint *attribs)
{
	static EGLContext (*fn)(EGLDisplay, EGLConfig, EGLContext,
				const EGLint *);
	int no_config = config == EGL_NO_CONFIG_KHR;
	EGLContext ctx;

	if (!fn)
		fn = real_sym("eglCreateContext");
	if (no_config) {
		config = pick_config(dpy);
		TRACE("(%p): no config, picked %p", dpy, config);
		if (config == EGL_NO_CONFIG_KHR) {
			fail(EGL_BAD_MATCH);
			return EGL_NO_CONTEXT;
		}
	}

	proxy_error = EGL_SUCCESS;
	pthread_rwlock_wrlock(&swap_lock);
	ctx = fn(dpy, config, share, attribs);
	pthread_rwlock_unlock(&swap_lock);
	if (ctx != EGL_NO_CONTEXT && no_config) {
		int i;

		pthread_mutex_lock(&lock);
		i = context_slot(ctx, 1);
		if (i >= 0)
			contexts[i].no_config = 1;
		pthread_mutex_unlock(&lock);
	}
	return ctx;
}

EXPORT EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
	static EGLBoolean (*fn)(EGLDisplay, EGLContext);
	EGLBoolean ret;

	if (!fn)
		fn = real_sym("eglDestroyContext");
	static EGLBoolean (*destroy_surface)(EGLDisplay, EGLSurface);
	EGLSurface pbuffer = EGL_NO_SURFACE;
	int i;

	if (!destroy_surface)
		destroy_surface = real_sym("eglDestroySurface");
	proxy_error = EGL_SUCCESS;
	pthread_rwlock_wrlock(&swap_lock);
	ret = fn(dpy, ctx);
	pthread_rwlock_unlock(&swap_lock);
	if (!ret)
		return ret;
	pthread_mutex_lock(&lock);
	i = context_slot(ctx, 0);
	if (i >= 0) {
		pbuffer = contexts[i].pbuffer;
		contexts[i].ctx = EGL_NO_CONTEXT;
	}
	pthread_mutex_unlock(&lock);
	if (pbuffer != EGL_NO_SURFACE)
		destroy_surface(dpy, pbuffer);
	return ret;
}

/* EGL_CONFIG_ID is 0 for contexts made without a config */
EXPORT EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx,
				  EGLint attrib, EGLint *value)
{
	static EGLBoolean (*fn)(EGLDisplay, EGLContext, EGLint, EGLint *);
	EGLBoolean ret;

	if (!fn)
		fn = real_sym("eglQueryContext");
	proxy_error = EGL_SUCCESS;
	ret = fn(dpy, ctx, attrib, value);
	if (ret && attrib == EGL_CONFIG_ID && is_no_config_context(ctx))
		*value = 0;
	return ret;
}

/* EGL_EXT_platform_base */
__attribute__((alias("eglGetPlatformDisplayEXT")))
EXPORT EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native,
					   const EGLint *attribs);
EXPORT EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native,
					   const EGLint *attribs)
{
	TRACE("(%#x, %p)", platform, native);
	if (platform != EGL_PLATFORM_GBM_KHR &&
	    platform != EGL_PLATFORM_WAYLAND_KHR) {
		fail(EGL_BAD_PARAMETER);
		return EGL_NO_DISPLAY;
	}
	/* neither platform defines display attributes */
	if (attribs && attribs[0] != EGL_NONE) {
		fail(EGL_BAD_ATTRIBUTE);
		return EGL_NO_DISPLAY;
	}
	/* EGL_DEFAULT_DISPLAY works too, the headless display */
	return eglGetDisplay((EGLNativeDisplayType)native);
}

/* native_window is the gbm_surface or wl_egl_window itself. */
__attribute__((alias("eglCreatePlatformWindowSurfaceEXT")))
EXPORT EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy,
						    EGLConfig config,
						    void *native_window,
						    const EGLint *attribs);
EXPORT EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy,
						    EGLConfig config,
						    void *native_window,
						    const EGLint *attribs)
{
	TRACE("(%p, %p, %p)", dpy, config, native_window);
	return eglCreateWindowSurface(dpy, config,
				      (EGLNativeWindowType)native_window,
				      attribs);
}

/* EGL_KHR_platform_gbm: there are no GBM pixmaps */
EXPORT EGLSurface eglCreatePlatformPixmapSurfaceEXT(EGLDisplay dpy,
						    EGLConfig config,
						    void *native_pixmap,
						    const EGLint *attribs)
{
	TRACE("(%p, %p, %p)", dpy, config, native_pixmap);
	(void)attribs;
	fail(EGL_BAD_PARAMETER);
	return EGL_NO_SURFACE;
}

/* EGL_EXT_image_dma_buf_import */

static void *real_proc(const char *name)
{
	static __eglMustCastToProperFunctionPointerType (*fn)(const char *);
	void *proc;

	if (!fn)
		fn = real_sym("eglGetProcAddress");
	proc = (void *)fn(name);
	if (!proc) {
		fprintf(stderr, "nvegl: NVIDIA libEGL lacks %s\n", name);
		abort();
	}
	return proc;
}

/* Fills pix from the attributes, returns an EGL error or EGL_SUCCESS. */
static EGLint parse_dmabuf(const EGLint *attribs,
			   struct nvwsi_dmabuf_pixmap *pix)
{
	uint64_t modifier = DRM_FORMAT_MOD_INVALID;
	int have_fd = 0, have_pitch = 0;

	pix->magic = NVWSI_DMABUF_PIXMAP_MAGIC;
	for (; attribs && attribs[0] != EGL_NONE; attribs += 2) {
		EGLint value = attribs[1];

		switch (attribs[0]) {
		case EGL_WIDTH:
			pix->width = value;
			break;
		case EGL_HEIGHT:
			pix->height = value;
			break;
		case EGL_LINUX_DRM_FOURCC_EXT:
			pix->drm_format = value;
			break;
		case EGL_DMA_BUF_PLANE0_FD_EXT:
			pix->fd = value;
			have_fd = 1;
			break;
		case EGL_DMA_BUF_PLANE0_OFFSET_EXT:
			pix->offset = value;
			break;
		case EGL_DMA_BUF_PLANE0_PITCH_EXT:
			pix->pitch = value;
			have_pitch = 1;
			break;
		case EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT:
			modifier = (modifier & ~0xffffffffull) | (uint32_t)value;
			break;
		case EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT:
			modifier = (modifier & 0xffffffffull) |
				   (uint64_t)(uint32_t)value << 32;
			break;
		/* hints for YUV formats, which aren't supported anyway */
		case EGL_YUV_COLOR_SPACE_HINT_EXT:
		case EGL_SAMPLE_RANGE_HINT_EXT:
		case EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT:
		case EGL_YUV_CHROMA_VERTICAL_SITING_HINT_EXT:
		case EGL_IMAGE_PRESERVED_KHR:
			break;
		/* the other planes: all formats are single plane */
		case EGL_DMA_BUF_PLANE1_FD_EXT:
		case EGL_DMA_BUF_PLANE2_FD_EXT:
		case EGL_DMA_BUF_PLANE3_FD_EXT:
			return EGL_BAD_MATCH;
		default:
			return EGL_BAD_ATTRIBUTE;
		}
	}

	if (!pix->width || !pix->height || !pix->drm_format || !have_fd ||
	    !have_pitch)
		return EGL_BAD_PARAMETER;
	if (!nvwsi_dmabuf_color_format(pix->drm_format) ||
	    (modifier != DRM_FORMAT_MOD_LINEAR &&
	     modifier != DRM_FORMAT_MOD_INVALID))
		return EGL_BAD_MATCH;
	/*
	 * The blobs would ignore any other pitch and show the image sheared,
	 * so fail instead: the client or compositor can then copy.
	 */
	if (pix->pitch != nvwsi_dmabuf_pitch(pix->drm_format, pix->width)) {
		TRACE(": pitch %u of a %ux%u %.4s dma-buf unsupported, need %u",
		      pix->pitch, pix->width, pix->height,
		      (char *)&pix->drm_format,
		      nvwsi_dmabuf_pitch(pix->drm_format, pix->width));
		return EGL_BAD_MATCH;
	}
	return EGL_SUCCESS;
}

__attribute__((alias("eglCreateImageKHR")))
EXPORT EGLImageKHR eglCreateImage(EGLDisplay dpy, EGLContext ctx,
				     EGLenum target, EGLClientBuffer buffer,
				     const EGLint *attribs);

EXPORT EGLImageKHR eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx,
				     EGLenum target, EGLClientBuffer buffer,
				     const EGLint *attribs)
{
	static PFNEGLCREATEIMAGEKHRPROC fn;
	struct nvwsi_dmabuf_pixmap pix = { 0 };
	EGLint err;

	if (!fn)
		fn = real_proc("eglCreateImageKHR");
	if (target != EGL_LINUX_DMA_BUF_EXT) {
		proxy_error = EGL_SUCCESS;
		return fn(dpy, ctx, target, buffer, attribs);
	}

	if (ctx != EGL_NO_CONTEXT || buffer)
		err = EGL_BAD_PARAMETER;
	else
		err = parse_dmabuf(attribs, &pix);
	TRACE("(%p, fd %d, %ux%u %.4s pitch %u offset %u) = %#x", dpy, pix.fd,
	      pix.width, pix.height, (char *)&pix.drm_format, pix.pitch,
	      pix.offset, err);
	if (err != EGL_SUCCESS) {
		fail(err);
		return EGL_NO_IMAGE_KHR;
	}

	/* the blob passes the pixmap to NvWsiPixmapCreate(), see nvwsi.c */
	proxy_error = EGL_SUCCESS;
	return fn(dpy, EGL_NO_CONTEXT, EGL_NATIVE_PIXMAP_KHR,
		  (EGLClientBuffer)&pix, NULL);
}

EXPORT EGLBoolean eglDestroyImage(EGLDisplay display, EGLImage image)
{
	static PFNEGLDESTROYIMAGEKHRPROC fn;
	if (!fn)
		fn = real_proc("eglDestroyImageKHR");
	return fn(display, image);
}

/* EGL_EXT_image_dma_buf_import_modifiers: linear only, not external only */

EXPORT EGLBoolean eglQueryDmaBufFormatsEXT(EGLDisplay dpy, EGLint max,
					   EGLint *formats, EGLint *num)
{
	EGLint i;

	(void)dpy;
	if (max < 0 || (max && !formats) || !num)
		return fail(EGL_BAD_PARAMETER);
	proxy_error = EGL_SUCCESS;
	*num = NVWSI_DMABUF_NUM_FORMATS;
	for (i = 0; i < max && i < *num; i++)
		formats[i] = nvwsi_dmabuf_formats[i].drm_format;
	if (max)
		*num = i;
	return EGL_TRUE;
}

EXPORT EGLBoolean eglQueryDmaBufModifiersEXT(EGLDisplay dpy, EGLint format,
					     EGLint max, EGLuint64KHR *modifiers,
					     EGLBoolean *external_only,
					     EGLint *num)
{
	(void)dpy;
	if (max < 0 || (max && !modifiers) || !num ||
	    !nvwsi_dmabuf_color_format(format))
		return fail(EGL_BAD_PARAMETER);
	proxy_error = EGL_SUCCESS;
	*num = 1;
	if (max) {
		modifiers[0] = DRM_FORMAT_MOD_LINEAR;
		if (external_only)
			external_only[0] = EGL_FALSE;
	}
	return EGL_TRUE;
}

/*
 * EGL_ANDROID_native_fence_sync: the proxy's syncs hold a sync_file. They're
 * told from the blob's by their address in this list. Under lock.
 */
struct native_sync {
	int fd;
	struct native_sync *next;
};

static struct native_sync *native_syncs;

static struct native_sync *find_native(EGLSyncKHR sync)
{
	struct native_sync *n;

	pthread_mutex_lock(&lock);
	for (n = native_syncs; n && (EGLSyncKHR)n != sync; n = n->next)
		;
	pthread_mutex_unlock(&lock);
	return n;
}

/* The blob's sync functions, of its EGL_KHR_fence_sync. */
#define REAL_PROC(name) ({						\
	static __typeof__(&name) fn;					\
									\
	if (!fn)							\
		fn = (__typeof__(&name))real_proc(#name);		\
	fn;								\
})

static void gl_flush(void)
{
	static void (*fn)(void);

	if (!fn)
		fn = (void (*)(void))dlsym(RTLD_DEFAULT, "glFlush");
	if (fn)
		fn();
}

/* Waits for a sync_file, -1 forever. 1 when signalled, 0 timed out. */
static int poll_fence(int fd, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int ret;

	do
		ret = poll(&pfd, 1, timeout_ms);
	while (ret < 0 && errno == EINTR);
	return ret > 0;
}

EXPORT EGLSyncKHR eglCreateSyncKHR(EGLDisplay dpy, EGLenum type,
				   const EGLint *attribs)
{
	struct native_sync *n;
	int fd = EGL_NO_NATIVE_FENCE_FD_ANDROID;

	if (type != EGL_SYNC_NATIVE_FENCE_ANDROID) {
		proxy_error = EGL_SUCCESS;
		return REAL_PROC(eglCreateSyncKHR)(dpy, type, attribs);
	}
	for (; attribs && *attribs != EGL_NONE; attribs += 2) {
		if (attribs[0] != EGL_SYNC_NATIVE_FENCE_FD_ANDROID) {
			proxy_error = EGL_BAD_ATTRIBUTE;
			return EGL_NO_SYNC_KHR;
		}
		fd = attribs[1];
	}
	if (nvhook_explicit_sync() <= 0) {
		proxy_error = EGL_BAD_ATTRIBUTE;
		return EGL_NO_SYNC_KHR;
	}

	n = calloc(1, sizeof(*n));
	if (!n) {
		proxy_error = EGL_BAD_ALLOC;
		return EGL_NO_SYNC_KHR;
	}
	if (fd == EGL_NO_NATIVE_FENCE_FD_ANDROID) {
		/* the commands so far, queued as jobs */
		gl_flush();
		fd = nvhook_thread_fence();
		if (fd < 0) {
			free(n);
			proxy_error = EGL_BAD_ALLOC;
			return EGL_NO_SYNC_KHR;
		}
	}
	/* the sync owns an fd it's given */
	n->fd = fd;
	pthread_mutex_lock(&lock);
	n->next = native_syncs;
	native_syncs = n;
	pthread_mutex_unlock(&lock);
	TRACE("() fd %d", fd);
	proxy_error = EGL_SUCCESS;
	return (EGLSyncKHR)n;
}

EXPORT EGLBoolean eglDestroySyncKHR(EGLDisplay dpy, EGLSyncKHR sync)
{
	struct native_sync **i, *n = NULL;

	pthread_mutex_lock(&lock);
	for (i = &native_syncs; *i; i = &(*i)->next) {
		if ((EGLSyncKHR)*i == sync) {
			n = *i;
			*i = n->next;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	if (!n) {
		proxy_error = EGL_SUCCESS;
		return REAL_PROC(eglDestroySyncKHR)(dpy, sync);
	}
	close(n->fd);
	free(n);
	proxy_error = EGL_SUCCESS;
	return EGL_TRUE;
}

EXPORT EGLint eglClientWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync,
				   EGLint flags, EGLTimeKHR timeout)
{
	struct native_sync *n = find_native(sync);
	int ms;

	proxy_error = EGL_SUCCESS;
	if (!n)
		return REAL_PROC(eglClientWaitSyncKHR)(dpy, sync, flags, timeout);
	if (flags & EGL_SYNC_FLUSH_COMMANDS_BIT_KHR)
		gl_flush();
	if (timeout == EGL_FOREVER_KHR || timeout / 1000000 > INT_MAX)
		ms = -1;
	else
		ms = (timeout + 999999) / 1000000;
	return poll_fence(n->fd, ms) ? EGL_CONDITION_SATISFIED_KHR :
				       EGL_TIMEOUT_EXPIRED_KHR;
}

EXPORT EGLBoolean eglGetSyncAttribKHR(EGLDisplay dpy, EGLSyncKHR sync,
				      EGLint attribute, EGLint *value)
{
	struct native_sync *n = find_native(sync);

	proxy_error = EGL_SUCCESS;
	if (!n)
		return REAL_PROC(eglGetSyncAttribKHR)(dpy, sync, attribute, value);
	switch (attribute) {
	case EGL_SYNC_TYPE_KHR:
		*value = EGL_SYNC_NATIVE_FENCE_ANDROID;
		return EGL_TRUE;
	case EGL_SYNC_STATUS_KHR:
		*value = poll_fence(n->fd, 0) ? EGL_SIGNALED_KHR :
						EGL_UNSIGNALED_KHR;
		return EGL_TRUE;
	case EGL_SYNC_CONDITION_KHR:
		*value = EGL_SYNC_NATIVE_FENCE_SIGNALED_ANDROID;
		return EGL_TRUE;
	}
	return fail(EGL_BAD_ATTRIBUTE);
}

/* EGL_KHR_wait_sync, which the blob doesn't have */
EXPORT EGLint eglWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags)
{
	struct native_sync *n = find_native(sync);

	proxy_error = EGL_SUCCESS;
	if (flags)
		return fail(EGL_BAD_PARAMETER);
	if (!n)
		return REAL_PROC(eglClientWaitSyncKHR)(dpy, sync, 0,
						       EGL_FOREVER_KHR) ==
		       EGL_CONDITION_SATISFIED_KHR ? EGL_TRUE : EGL_FALSE;
	if (nvhook_thread_wait(n->fd) < 0) {
		/* shortcut: the GPU wait failed, wait here */
		poll_fence(n->fd, -1);
	}
	return EGL_TRUE;
}

EXPORT EGLint eglDupNativeFenceFDANDROID(EGLDisplay dpy, EGLSyncKHR sync)
{
	struct native_sync *n = find_native(sync);
	int fd;

	(void)dpy;
	if (!n) {
		proxy_error = EGL_BAD_PARAMETER;
		return EGL_NO_NATIVE_FENCE_FD_ANDROID;
	}
	fd = fcntl(n->fd, F_DUPFD_CLOEXEC, 0);
	proxy_error = fd < 0 ? EGL_BAD_PARAMETER : EGL_SUCCESS;
	return fd < 0 ? EGL_NO_NATIVE_FENCE_FD_ANDROID : fd;
}

#define GL_SHADING_LANGUAGE_VERSION 0x8B8C

/* Core GL, not from the blob's eglGetProcAddress(), which has none. */
static void *gles_sym(const char *name)
{
	void *gles = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_LOCAL);
	void *sym = gles ? dlsym(gles, name) : NULL;

	if (!sym) {
		fprintf(stderr, "nvegl: no %s in libGLESv2.so.2\n", name);
		abort();
	}
	return sym;
}

static const unsigned char *gl_get_string(unsigned int name)
{
	static const unsigned char *(*fn)(unsigned int);
	static const char blob_prefix[] = "OpenGL ES GLSL ";
	static __thread char fixed[64];
	const char *s;

	if (!fn)
		fn = (const unsigned char *(*)(unsigned int))gles_sym("glGetString");
	s = (const char *)fn(name);
	if (name != GL_SHADING_LANGUAGE_VERSION || !s ||
	    strncmp(s, blob_prefix, sizeof(blob_prefix) - 1) ||
	    !strncmp(s + sizeof(blob_prefix) - 1, "ES ", 3))
		return (const unsigned char *)s;
	snprintf(fixed, sizeof(fixed), "OpenGL ES GLSL ES %s",
		 s + sizeof(blob_prefix) - 1);
	return (const unsigned char *)fixed;
}

/* The proxy's functions by name, the blob's for the rest. */
EXPORT __eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name)
{
	static __eglMustCastToProperFunctionPointerType (*fn)(const char *);
	static void *self;
	Dl_info info;
	void *own;

	proxy_error = EGL_SUCCESS;
	if (!name)
		return NULL;
	/*
	 * The proxy's own handle, which looks only at it and its dependencies.
	 * Found by a static function: a preloaded wrapper, such as apitrace's
	 * egltrace.so, interposes eglGetProcAddress itself.
	 */
	if (!self && dladdr((void *)real_sym, &info))
		self = dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD);
	if (self && !strncmp(name, "egl", 3)) {
		own = dlsym(self, name);
		if (own)
			return (__eglMustCastToProperFunctionPointerType)own;
	}
	if (!strcmp(name, "glGetString"))
		return (__eglMustCastToProperFunctionPointerType)gl_get_string;
	if (!fn)
		fn = real_sym("eglGetProcAddress");
	return fn(name);
}
