// SPDX-License-Identifier: GPL-2.0-only
/*
 * Headless replacement for the L4T R16 libnvwsi.so, the window system layer
 * of the NVIDIA libEGL. The original dispatches to a "Null" backend (offscreen
 * windows) and an X11 backend, which claims every native display and fails
 * without the TEGRA-EGL extension of NVIDIA's X driver. This one has no X:
 * displays are left unclaimed, as the original does when no backend wants
 * them, windows are offscreen ones like the original Null backend's, GBM
 * surfaces of the GBM backend in gbm.c or Wayland windows (wayland.c), each
 * with a small swap chain, and pixmaps are dma-bufs described by the EGL
 * proxy (nvwsi_dmabuf.h).
 *
 * The interface was reconstructed from the original's disassembly, see
 * WSI.md.
 */

/* PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "nvmap_abi.h"
#include "nvwsi.h"
#include "nvwsi_dmabuf.h"

pthread_mutex_t nvwsi_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

struct nvwsi_display_caps {
	uint32_t a;
	uint32_t b;
	uint8_t c;
};

EXPORT NvError NvWsiContextCreate(struct nvwsi_context **out, void *rm)
{
	struct nvwsi_context *ctx = calloc(1, sizeof(*ctx));

	if (!ctx)
		return NV_INSUFFICIENT_MEMORY;

	ctx->rm = rm;
	*out = ctx;
	TRACE("(rm %p) = %p", rm, (void *)ctx);
	return NV_SUCCESS;
}

EXPORT void NvWsiContextDestroy(struct nvwsi_context *ctx)
{
	TRACE("(%p)", (void *)ctx);
	free(ctx);
}

EXPORT NvError NvWsiNativeDisplayRef(struct nvwsi_context *ctx, void *native)
{
	ctx->display_refs++;
	if (nvwl_is_display(native))
		ctx->wl_display = native;
	TRACE("(%p, native %p) refs %d%s", (void *)ctx, native, ctx->display_refs,
	      ctx->wl_display ? ", Wayland" : "");
	return NV_SUCCESS;
}

EXPORT void NvWsiNativeDisplayUnref(struct nvwsi_context *ctx)
{
	ctx->display_refs--;
	TRACE("(%p) refs %d", (void *)ctx, ctx->display_refs);
}

/* no backend claimed the display */
EXPORT void *NvWsiGetNativeDisplay(struct nvwsi_context *ctx)
{
	TRACE("(%p)", (void *)ctx);
	return NULL;
}

/* the defaults the original sets before asking the backends */
EXPORT void NvWsiGetDisplayCaps(struct nvwsi_context *ctx,
				struct nvwsi_display_caps *caps)
{
	TRACE("(%p, %p)", (void *)ctx, (void *)caps);
	caps->a = 0;
	caps->b = 1;
	caps->c = 0;
}

/*
 * Offscreen windows, named like the Null backend's: 0xC0000000 | width << 14 |
 * height.
 */
#define OFFSCREEN_TAG(native)		((uintptr_t)(native) >> 28)
#define OFFSCREEN_WIDTH(native)		(((uintptr_t)(native) >> 14) & 0x3fff)
#define OFFSCREEN_HEIGHT(native)	((uintptr_t)(native) & 0x3fff)

_Static_assert(offsetof(struct nvwsi_window, flags) == 0x18, "flags");
_Static_assert(offsetof(struct nvwsi_window, get_buffers) == 0x1c, "get");
_Static_assert(offsetof(struct nvwsi_window, present) == 0x20, "present");
_Static_assert(offsetof(struct nvwsi_window, fn28) == 0x28, "fn28");

static void window_destroy(struct nvwsi_window *win)
{
	int i;

	TRACE("(%p)", (void *)win);
	if (win->wl)
		nvwl_window_destroy(win);
	/* also once the GBM surface is gone, its buffers are still exported */
	pthread_mutex_lock(&nvwsi_lock);
	nvgbm_window_detach(win);
	pthread_mutex_unlock(&nvwsi_lock);
	for (i = 0; i < NUM_BUFFERS; i++)
		if (win->buffers[i].surf.mem)
			NvRmMemHandleFree(win->buffers[i].surf.mem);
	free(win);
}

/*
 * Picks the buffer to render into for a GBM surface: the one being rendered
 * already, or a free one. The others are queued or held by the GBM user.
 */
static int window_gbm_back(struct nvwsi_window *win)
{
	int i;

	for (i = 0; i < NUM_BUFFERS; i++)
		if (win->buffers[i].state == BUFFER_RENDERING)
			return i;
	for (i = 0; i < NUM_BUFFERS; i++) {
		if (win->buffers[i].state == BUFFER_FREE) {
			win->buffers[i].state = BUFFER_RENDERING;
			return i;
		}
	}
	return -1;
}

/*
 * Hands out the back buffer, with the fence of its last rendering, which the
 * consumer of the presented frame would extend to its own release. GBM
 * buffers are only free again once rendering finished and the user released
 * them, so they need no fence.
 */
static NvError window_get_buffers(struct nvwsi_window *win, NvRmSurface *color,
				  NvRmSurface *aux1, NvRmSurface *aux2,
				  uint8_t a, NvRmFence *fences,
				  uint32_t *num_fences, uint8_t *b)
{
	struct nvwsi_buffer *buf;

	/* waits for a buffer the compositor released, outside the lock */
	if (win->wl) {
		int back = nvwl_get_back(win);

		if (back < 0)
			return NV_INSUFFICIENT_MEMORY;
		win->back = back;
		win->buffers[back].has_fence = 0;
	}

	pthread_mutex_lock(&nvwsi_lock);
	if (win->gbm) {
		int back = window_gbm_back(win);

		if (back < 0) {
			pthread_mutex_unlock(&nvwsi_lock);
			TRACE("(%p) no free buffer", (void *)win);
			return NV_INSUFFICIENT_MEMORY;
		}
		win->back = back;
		win->buffers[back].has_fence = 0;
	}
	buf = &win->buffers[win->back];
	pthread_mutex_unlock(&nvwsi_lock);

	TRACE("(%p, a %u) buffer %u", (void *)win, a, win->back);
	*color = buf->surf;
	memset(aux1, 0, sizeof(*aux1));
	memset(aux2, 0, sizeof(*aux2));
	*num_fences = 0;
	if (buf->has_fence) {
		fences[0] = buf->fence;
		*num_fences = 1;
	}
	if (b)
		*b = 0;
	return NV_SUCCESS;
}

/* NVWSI_DUMP=<dir> writes every presented frame there, as a PPM. */
static void window_dump(struct nvwsi_window *win, struct nvwsi_buffer *buf,
			const char *dir)
{
	NvRmSurface *surf = &buf->surf;
	uint32_t size = surf->pitch * surf->height;
	unsigned char *px;
	char path[256];
	uint32_t x, y;
	FILE *f;

	/* only 32 bpp RGBA-ordered formats are dumped faithfully */
	if ((buf->has_fence &&
	     NvRmFenceWait(win->ctx->rm, &buf->fence, 0xffffffff)) ||
	    NvRmMemMap(surf->mem, surf->offset, size, NVOS_MEM_READ,
		       (void **)&px)) {
		fprintf(stderr, "nvwsi: can't dump frame %u\n", win->frame);
		return;
	}

	snprintf(path, sizeof(path), "%s/frame%03u.ppm", dir, win->frame);
	f = fopen(path, "wb");
	if (f) {
		fprintf(f, "P6\n%u %u\n255\n", surf->width, surf->height);
		for (y = 0; y < surf->height; y++)
			for (x = 0; x < surf->width; x++)
				fwrite(px + y * surf->pitch + x * 4, 1, 3, f);
		fclose(f);
	}
	NvRmMemUnmap(surf->mem, px, size);
}

/* Takes the back buffer, rendering into it finishes at done. */
static NvError window_present(struct nvwsi_window *win, const NvRmFence *done,
			      uint32_t c, uint8_t d, uint8_t e)
{
	struct nvwsi_buffer *buf = &win->buffers[win->back];
	const char *dump = getenv("NVWSI_DUMP");

	TRACE("(%p, fence %u:%u, c %u d %u e %u) buffer %u frame %u",
	      (void *)win, done ? done->syncpt_id : 0, done ? done->value : 0,
	      c, d, e, win->back, win->frame);
	buf->has_fence = done && done->syncpt_id != NV_RM_INVALID_SYNCPT;
	if (buf->has_fence)
		buf->fence = *done;
	/* the buffer is still ours, the GBM user only sees it once queued */
	if (dump)
		window_dump(win, buf, dump);

	if (win->wl) {
		win->frame++;
		return nvwl_present(win, buf);
	}

	pthread_mutex_lock(&nvwsi_lock);
	if (win->gbm) {
		/* for gbm_surface_lock_front_buffer(), in present order */
		buf->state = BUFFER_QUEUED;
		buf->queued = win->frame;
	} else {
		win->back = (win->back + 1) % NUM_BUFFERS;
	}
	win->frame++;
	pthread_mutex_unlock(&nvwsi_lock);
	return NV_SUCCESS;
}

/* only called for surfaces with NVIDIA's scaling configuration */
static NvError window_fn28(struct nvwsi_window *win, void *out)
{
	TRACE("(%p, %p)", (void *)win, out);
	return NV_NOT_SUPPORTED;
}

NvError nvwsi_alloc_buffer(struct nvwsi_window *win, NvRmSurface *surf,
			   uint32_t width, uint32_t height, uint32_t color_format)
{
	NvRmDeviceHandle rm = win->ctx->rm;
	uint32_t size, align;
	NvError err;

	memset(surf, 0, sizeof(*surf));
	surf->width = width;
	surf->height = height;
	surf->color_format = color_format;
	surf->layout = NV_RM_SURFACE_LAYOUT_PITCH;
	NvRmSurfaceComputePitch(rm, 0, surf);
	/*
	 * The pitch is aligned to 32 bytes, but the blobs sample imported
	 * dma-bufs (EGL_EXT_image_dma_buf_import, e.g. in the compositor) as
	 * if it were aligned to 64, whatever pitch they were given, see the
	 * pitch test.
	 */
	surf->pitch = (surf->pitch + 63) & ~63u;
	size = NvRmSurfaceComputeSize(surf);
	align = NvRmSurfaceComputeAlignment(rm, surf);
	if (!size)
		return NV_INSUFFICIENT_MEMORY;

	err = NvRmMemHandleCreate(rm, &surf->mem, size);
	if (err)
		return err;
	err = NvRmMemAlloc(surf->mem, NULL, 0, align, 0);
	if (err) {
		NvRmMemHandleFree(surf->mem);
		surf->mem = NULL;
	}
	return err;
}

/*
 * Windows are offscreen ones, GBM surfaces from our GBM backend, or, for
 * Wayland displays, wl_egl_windows.
 */
EXPORT NvError NvWsiWindowCreate(struct nvwsi_context *ctx, void *native,
				 uint32_t color_format, uint8_t flag,
				 uint32_t extra, struct nvwsi_window **out)
{
	uint32_t width = OFFSCREEN_WIDTH(native);
	uint32_t height = OFFSCREEN_HEIGHT(native);
	struct nvgbm_surface *gbm = NULL;
	struct nvwsi_window *win;
	NvError err;
	int i;

	TRACE("(%p, native %p, format %#x, flag %u, extra %#x)", (void *)ctx,
	      native, color_format, flag, extra);
	win = calloc(1, sizeof(*win));
	if (!win)
		return NV_INSUFFICIENT_MEMORY;

	win->destroy = window_destroy;
	win->flags = 1;			/* as the Null backend's */
	win->get_buffers = window_get_buffers;
	win->present = window_present;
	win->fn28 = window_fn28;
	win->ctx = ctx;

	if (OFFSCREEN_TAG(native) == 0xc) {
		;
	} else if (ctx->wl_display) {
		if (nvwl_window_create(win, native, &width, &height)) {
			window_destroy(win);
			return NV_NOT_SUPPORTED;
		}
	} else if ((gbm = nvgbm_surface_from_native(native))) {
		nvgbm_surface_size(gbm, &width, &height);
	} else {
		free(win);
		return NV_NOT_SUPPORTED;
	}
	if (!width || !height) {
		window_destroy(win);
		return NV_NOT_SUPPORTED;
	}

	for (i = 0; i < NUM_BUFFERS; i++) {
		err = nvwsi_alloc_buffer(win, &win->buffers[i].surf, width,
					 height, color_format);
		if (err) {
			window_destroy(win);
			return err;
		}
	}

	/* shares the buffers with the GBM user */
	if (gbm) {
		pthread_mutex_lock(&nvwsi_lock);
		err = nvgbm_window_attach(gbm, win) ? NV_INSUFFICIENT_MEMORY : 0;
		pthread_mutex_unlock(&nvwsi_lock);
		if (err) {
			window_destroy(win);
			return err;
		}
	}

	TRACE(" = %p, %ux%u pitch %u%s", (void *)win, width, height,
	      win->buffers[0].surf.pitch, gbm ? ", GBM" : win->wl ? ", Wayland" : "");
	*out = win;
	return NV_SUCCESS;
}

/*
 * The pixmap object libEGL keeps, e.g. for EGL images. Only the members up to
 * num_surfaces are the interface; the methods in between are optional.
 */
struct nvwsi_pixmap {
	void (*destroy)(struct nvwsi_pixmap *pix);
	void *methods[5];
	uint32_t flags;
	NvRmSurface surfaces[3];
	uint32_t num_surfaces;
};

_Static_assert(offsetof(struct nvwsi_pixmap, flags) == 0x18, "flags");
_Static_assert(offsetof(struct nvwsi_pixmap, surfaces) == 0x1c, "surfaces");
_Static_assert(offsetof(struct nvwsi_pixmap, num_surfaces) == 0x7c, "num");

NvError NvRmMemHandleFromId(uint32_t id, NvRmMemHandle *mem);

static void pixmap_destroy(struct nvwsi_pixmap *pix)
{
	TRACE("(%p)", (void *)pix);
	NvRmMemHandleFree(pix->surfaces[0].mem);
	free(pix);
}

/* Our own nvmap client, for importing and exporting. With nvwsi_lock held. */
static int nvwsi_nvmap(void)
{
	static int nvmap = -1;

	if (nvmap < 0)
		nvmap = nvhook_open("/dev/nvmap", O_RDWR | O_CLOEXEC);
	return nvmap;
}

/* A dma-buf of a libnvrm handle, through our nvmap client, or -1. */
int nvwsi_share_buffer(NvRmMemHandle mem)
{
	struct nvmap_create_handle ref = { .id = NvRmMemGetId(mem) }, share;
	int nvmap, fd = -1;

	pthread_mutex_lock(&nvwsi_lock);
	nvmap = nvwsi_nvmap();
	/* libnvrm's NvRmMemGetId() made the handle global */
	if (nvmap >= 0 && !nvhook_ioctl(nvmap, NVMAP_IOC_FROM_ID, &ref)) {
		share = (struct nvmap_create_handle){ .handle = ref.handle };
		if (!nvhook_ioctl(nvmap, NVMAP_IOC_SHARE, &share))
			fd = share.fd;
		/* the dma-buf holds the memory */
		nvhook_ioctl(nvmap, NVMAP_IOC_FREE, (void *)(uintptr_t)ref.handle);
	}
	pthread_mutex_unlock(&nvwsi_lock);
	return fd;
}

/*
 * A libnvrm handle of a dma-buf: imported into an nvmap client of our own,
 * which makes it global, and opened by ID in libnvrm's, like the original's
 * X11 backend opens the X server's pixmaps.
 */
static NvError pixmap_import(int fd, NvRmMemHandle *mem)
{
	struct nvmap_create_handle imp = { .fd = fd };
	NvError err = NV_SUCCESS;
	int nvmap;

	pthread_mutex_lock(&nvwsi_lock);
	nvmap = nvwsi_nvmap();
	if (nvmap < 0 || nvhook_ioctl(nvmap, NVMAP_IOC_FROM_FD, &imp)) {
		fprintf(stderr, "nvwsi: importing dma-buf %d failed: %s\n", fd,
			strerror(errno));
		pthread_mutex_unlock(&nvwsi_lock);
		return NV_NOT_SUPPORTED;
	}
	/* the handle value is its global ID */
	if (NvRmMemHandleFromId(imp.handle, mem))
		err = NV_NOT_SUPPORTED;
	/* libnvrm's client holds it now */
	nvhook_ioctl(nvmap, NVMAP_IOC_FREE, (void *)(uintptr_t)imp.handle);
	pthread_mutex_unlock(&nvwsi_lock);
	return err;
}

/* Pixmaps are dma-bufs described by the EGL proxy, see nvwsi_dmabuf.h. */
EXPORT NvError NvWsiPixmapCreate(struct nvwsi_context *ctx, void *native,
				 uint32_t arg, struct nvwsi_pixmap **out)
{
	const struct nvwsi_dmabuf_pixmap *dmabuf = native;
	struct nvwsi_pixmap *pix;
	uint32_t color_format;
	NvError err;

	/* X11 pixmap IDs are small, anything else must be ours */
	if ((uintptr_t)native < 0x10000 ||
	    dmabuf->magic != NVWSI_DMABUF_PIXMAP_MAGIC) {
		TRACE("(%p, %p) = not supported", (void *)ctx, native);
		return NV_NOT_SUPPORTED;
	}
	color_format = nvwsi_dmabuf_color_format(dmabuf->drm_format);
	TRACE("(%p, fd %d, %ux%u %.4s pitch %u offset %u, arg %#x)",
	      (void *)ctx, dmabuf->fd, dmabuf->width, dmabuf->height,
	      (const char *)&dmabuf->drm_format, dmabuf->pitch,
	      dmabuf->offset, arg);
	if (!color_format)
		return NV_NOT_SUPPORTED;

	pix = calloc(1, sizeof(*pix));
	if (!pix)
		return NV_INSUFFICIENT_MEMORY;

	err = pixmap_import(dmabuf->fd, &pix->surfaces[0].mem);
	if (err) {
		free(pix);
		return err;
	}

	pix->destroy = pixmap_destroy;
	pix->flags = 1;			/* as the X11 backend's */
	pix->surfaces[0].width = dmabuf->width;
	pix->surfaces[0].height = dmabuf->height;
	pix->surfaces[0].color_format = color_format;
	pix->surfaces[0].layout = NV_RM_SURFACE_LAYOUT_PITCH;
	pix->surfaces[0].pitch = dmabuf->pitch;
	pix->surfaces[0].offset = dmabuf->offset;
	pix->num_surfaces = 1;
	*out = pix;
	return NV_SUCCESS;
}

/*
 * The colour formats of the EGL configs. Both 32 bpp ones are R, G, B, A in
 * memory, DRM's ABGR8888, but apps ask for XRGB8888 (kmscube hardcodes it),
 * so they are offered under both names: libEGL duplicates a config whose
 * alternative visual differs. The GBM backend reports the real layout of the
 * buffers (nvwsi_drm_format()), so that framebuffers get the right format.
 */
static const struct {
	uint32_t color_format;
	uint32_t visual;
	uint32_t alt_visual;
} nvwsi_visuals[] = {
	{ 0x201a5314, DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888 }, /* RGBX */
	{ 0x20105314, DRM_FORMAT_ARGB8888, DRM_FORMAT_ABGR8888 }, /* RGBA */
	{ 0x101a880a, DRM_FORMAT_RGB565, DRM_FORMAT_RGB565 },
};

/* The DRM format of buffers of an EGL colour format, 0 if unknown. */
uint32_t nvwsi_drm_format(uint32_t color_format)
{
	switch (color_format) {
	case 0x201a5314:
		return DRM_FORMAT_XBGR8888;
	case 0x20105314:
		return DRM_FORMAT_ABGR8888;
	case 0x101a880a:
		return DRM_FORMAT_RGB565;
	default:
		return 0;
	}
}

/*
 * Called for each window capable config; sets its EGL_NATIVE_VISUAL_ID and,
 * if alt_visual_id differs, a copy of it with that visual. The visual type is
 * left at EGL_NONE.
 */
EXPORT NvError NvWsiGetNativeVisual(struct nvwsi_context *ctx,
				    uint32_t color_format, int32_t *visual_type,
				    int32_t *visual_id, int32_t *alt_visual_id)
{
	unsigned int i;

	(void)visual_type;
	for (i = 0; i < sizeof(nvwsi_visuals) / sizeof(nvwsi_visuals[0]); i++) {
		if (nvwsi_visuals[i].color_format != color_format)
			continue;
		*visual_id = nvwsi_visuals[i].visual;
		*alt_visual_id = nvwsi_visuals[i].alt_visual;
		TRACE("(%p, format %#x) = %.4s, %.4s", (void *)ctx,
		      color_format, (char *)visual_id, (char *)alt_visual_id);
		return NV_SUCCESS;
	}

	TRACE("(%p, format %#x) = not supported", (void *)ctx, color_format);
	return NV_NOT_SUPPORTED;
}

EXPORT NvError NvWsiFreeResources(struct nvwsi_context *ctx)
{
	TRACE("(%p)", (void *)ctx);
	return NV_SUCCESS;
}

EXPORT int NvWsiGetDeviceIndex(void)
{
	TRACE("()");
	return 0;
}

EXPORT void NvWsiSetCallbacks(struct nvwsi_context *ctx, void *a, void *b,
			      void *c, void *d)
{
	ctx->callbacks[0] = a;
	ctx->callbacks[1] = b;
	ctx->callbacks[2] = c;
	ctx->callbacks[3] = d;
	TRACE("(%p, %p, %p, %p, %p)", (void *)ctx, a, b, c, d);
}
