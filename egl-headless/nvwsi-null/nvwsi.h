/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared between the headless libnvwsi (nvwsi.c) and its GBM backend
 * (gbm.c). See WSI.md for the interface with libEGL.
 */
#ifndef NVWSI_H
#define NVWSI_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define EXPORT __attribute__((visibility("default")))

/* NVWSI_DEBUG=1 traces every call to stderr */
#define TRACE(fmt, ...) do {						\
	if (getenv("NVWSI_DEBUG"))					\
		fprintf(stderr, "nvwsi: %s" fmt "\n", __func__,	\
			##__VA_ARGS__);					\
} while (0)

/* NvError values the original returns */
#define NV_SUCCESS		0
#define NV_NOT_SUPPORTED	2
#define NV_INSUFFICIENT_MEMORY	6

typedef uint32_t NvError;
typedef void *NvRmDeviceHandle;
typedef void *NvRmMemHandle;

typedef struct {
	uint32_t syncpt_id;
	uint32_t value;
} NvRmFence;

typedef struct {
	uint32_t width;
	uint32_t height;
	uint32_t color_format;
	uint32_t layout;
	uint32_t pitch;
	NvRmMemHandle mem;
	uint32_t offset;
	void *base;
} NvRmSurface;

/* fences on it are already reached, libEGL passes them after a glFinish() */
#define NV_RM_INVALID_SYNCPT		0xffffffffu

#define NV_RM_SURFACE_LAYOUT_PITCH	1
#define NVOS_MEM_READ			1

/* libnvrm and libnvrm_graphics */
void NvRmSurfaceComputePitch(NvRmDeviceHandle rm, uint32_t flags,
			     NvRmSurface *surf);
uint32_t NvRmSurfaceComputeSize(NvRmSurface *surf);
uint32_t NvRmSurfaceComputeAlignment(NvRmDeviceHandle rm, NvRmSurface *surf);
NvError NvRmMemHandleCreate(NvRmDeviceHandle rm, NvRmMemHandle *mem,
			    uint32_t size);
NvError NvRmMemAlloc(NvRmMemHandle mem, const void *heaps, uint32_t num_heaps,
		     uint32_t align, uint32_t coherency);
void NvRmMemHandleFree(NvRmMemHandle mem);
uint32_t NvRmMemGetId(NvRmMemHandle mem);
NvError NvRmMemMap(NvRmMemHandle mem, uint32_t offset, uint32_t size,
		   uint32_t flags, void **ptr);
void NvRmMemUnmap(NvRmMemHandle mem, void *ptr, uint32_t size);
NvError NvRmFenceWait(NvRmDeviceHandle rm, const NvRmFence *fence,
		      uint32_t timeout);

/*
 * libnvhook's emulated nvmap, the blobs' (see crates/nvhook), which has the
 * kernel module's NVMAP_IOC_SHARE and FROM_FD for dma-bufs
 */
int nvhook_open(const char *path, int flags);
int nvhook_ioctl(int fd, unsigned long request, void *arg);
int nvhook_close(int fd);

/* its explicit sync, see crates/nvhook/src/explicit.rs */
int nvhook_explicit_sync(void);
int nvhook_drm_fd(void);
int nvhook_fence_sync_file(uint32_t syncpt, uint32_t value);
int nvhook_thread_wait(int fd);

/* DRM/GBM fourccs */
#define FOURCC(a, b, c, d) \
	((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define DRM_FORMAT_XRGB8888	FOURCC('X', 'R', '2', '4')
#define DRM_FORMAT_ARGB8888	FOURCC('A', 'R', '2', '4')
#define DRM_FORMAT_XBGR8888	FOURCC('X', 'B', '2', '4')
#define DRM_FORMAT_ABGR8888	FOURCC('A', 'B', '2', '4')
#define DRM_FORMAT_RGB565	FOURCC('R', 'G', '1', '6')

/*
 * Only what the exported functions read back; libEGL treats the context as
 * opaque. The original's is 0x68 bytes.
 */
struct nvwsi_context {
	void *rm;
	int display_refs;
	void *callbacks[4];
	struct wl_display *wl_display;	/* the native display, if Wayland */
};

#define NUM_BUFFERS 3

enum nvwsi_buffer_state {
	BUFFER_FREE,
	BUFFER_RENDERING,	/* handed to libEGL by get_buffers */
	BUFFER_QUEUED,		/* presented, rendering may still run */
	BUFFER_LOCKED,		/* held by the GBM user, e.g. on screen */
};

struct nvgbm_bo;
struct nvgbm_surface;
struct nvwl_window;
struct wl_buffer;
struct wl_display;

struct nvwsi_buffer {
	NvRmSurface surf;
	NvRmFence fence;		/* rendering into it finished */
	int has_fence;
	enum nvwsi_buffer_state state;	/* GBM surfaces only */
	unsigned int queued;		/* present order, GBM surfaces only */
	struct nvgbm_bo *bo;		/* GBM surfaces only */
	struct wl_buffer *wl;		/* Wayland windows only */
	uint64_t release;		/* its release point, if explicitly synced */
};

/*
 * The window object libEGL calls through. Only the members up to fn30 are
 * the interface, at the offsets checked in nvwsi.c.
 */
struct nvwsi_window {
	void (*destroy)(struct nvwsi_window *win);
	void *unused[5];
	uint32_t flags;
	NvError (*get_buffers)(struct nvwsi_window *win, NvRmSurface *color,
			       NvRmSurface *aux1, NvRmSurface *aux2, uint8_t a,
			       NvRmFence *fences, uint32_t *num_fences,
			       uint8_t *b);
	NvError (*present)(struct nvwsi_window *win, const NvRmFence *done,
			   uint32_t c, uint8_t d, uint8_t e);
	void *fn24;
	NvError (*fn28)(struct nvwsi_window *win, void *out);
	void *fn2c;
	void *fn30;

	struct nvwsi_context *ctx;
	struct nvgbm_surface *gbm;	/* GBM windows only */
	struct nvwl_window *wl;		/* Wayland windows only */
	struct nvwsi_buffer buffers[NUM_BUFFERS];
	unsigned int back;		/* buffer handed out for rendering */
	unsigned int frame;
};

/*
 * Protects the buffer states of windows and the links between GBM surfaces
 * and windows, used by EGL and by GBM users, maybe from different threads.
 * Recursive, as GBM user data destructors run under it.
 */
extern pthread_mutex_t nvwsi_lock;

/* nvwsi.c */
uint32_t nvwsi_drm_format(uint32_t color_format);
NvError nvwsi_alloc_buffer(struct nvwsi_window *win, NvRmSurface *surf,
			   uint32_t width, uint32_t height,
			   uint32_t color_format);
int nvwsi_share_buffer(NvRmMemHandle mem);

/* gbm.c, the window functions with nvwsi_lock held */
struct nvgbm_surface *nvgbm_surface_from_native(void *native);
void nvgbm_surface_size(struct nvgbm_surface *surf, uint32_t *width,
			uint32_t *height);
int nvgbm_window_attach(struct nvgbm_surface *surf, struct nvwsi_window *win);
void nvgbm_window_detach(struct nvwsi_window *win);

/* wayland.c, for windows of Wayland displays */
int nvwl_is_display(void *native);
NvError nvwl_window_create(struct nvwsi_window *win, void *native,
			   uint32_t *width, uint32_t *height);
int nvwl_get_back(struct nvwsi_window *win);
NvError nvwl_present(struct nvwsi_window *win, struct nvwsi_buffer *buf);
void nvwl_window_destroy(struct nvwsi_window *win);

#endif
