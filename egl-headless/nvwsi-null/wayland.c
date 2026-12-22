// SPDX-License-Identifier: GPL-2.0-only
/*
 * Wayland windows for the headless libnvwsi: a wl_egl_window of a Wayland
 * display becomes a window whose buffers go to the compositor as dma-bufs
 * through zwp_linux_dmabuf_v1, exported from nvmap like GBM ones.
 *
 * Everything runs on an event queue of our own, with wrappers of the app's
 * display and surface, so EGL never dispatches the app's events. A buffer is
 * free until handed out for rendering (get_buffers), attached and committed
 * on present, and free again once the compositor releases it.
 *
 * With the compositor's wp_linux_drm_syncobj_manager_v1 and nvhook's explicit
 * sync, each frame comes with an acquire point of the window's timeline
 * syncobj, the fence of its rendering, and a release point, which the jobs
 * rendering into the buffer again wait for on the GPU. Without them,
 * presenting waits for the rendering. Presenting waits, at swap interval 1, for the
 * previous frame's callback. At 0, which Qt asks
 * for and throttles itself, it doesn't: compositors don't call back hidden
 * surfaces. Buffers of a resized window are reallocated as they become free.
 *
 * Driven by the thread that owns the EGL surface, like the rest of a window.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <drm.h>

#include <wayland-client.h>
#include <wayland-egl-backend.h>

#include "linux-dmabuf-v1-client.h"
#include "linux-drm-syncobj-v1-client.h"
#include "nvwsi.h"

struct nvwl_window {
	struct wl_display *display;
	struct wl_event_queue *queue;
	struct wl_display *display_wrapper;
	struct wl_surface *surface;		/* wrapper, on queue */
	struct zwp_linux_dmabuf_v1 *dmabuf;	/* on queue */
	struct wl_egl_window *egl_window;	/* NULL once the app destroyed it */
	struct wl_callback *frame;		/* the last commit's, until done */

	/* explicit sync, if the compositor and nvhook have it */
	struct wp_linux_drm_syncobj_manager_v1 *syncobj;	/* on queue */
	struct wp_linux_drm_syncobj_surface_v1 *sync_surface;
	struct wp_linux_drm_syncobj_timeline_v1 *timeline;
	int drm_fd;				/* nvhook's */
	uint32_t handle;			/* the timeline syncobj */
	uint64_t point;				/* its last point */
};

static struct nvwl_window *to_wl(struct nvwsi_window *win)
{
	return win->wl;
}

/* A wl_display starts with its proxy's interface, wl_display_interface. */
int nvwl_is_display(void *native)
{
	return (uintptr_t)native >= 0x10000 &&
	       *(const struct wl_interface **)native == &wl_display_interface;
}

static void registry_global(void *data, struct wl_registry *registry,
			    uint32_t name, const char *interface,
			    uint32_t version)
{
	struct nvwl_window *wl = data;

	if (!strcmp(interface, zwp_linux_dmabuf_v1_interface.name) &&
	    version >= 3)
		wl->dmabuf = wl_registry_bind(registry, name,
					      &zwp_linux_dmabuf_v1_interface, 3);
	else if (!strcmp(interface,
			 wp_linux_drm_syncobj_manager_v1_interface.name))
		wl->syncobj = wl_registry_bind(registry, name,
				&wp_linux_drm_syncobj_manager_v1_interface, 1);
}

static void registry_global_remove(void *data, struct wl_registry *registry,
				   uint32_t name)
{
	(void)data, (void)registry, (void)name;
}

static const struct wl_registry_listener registry_listener = {
	registry_global, registry_global_remove,
};

static int drm_ioctl(int fd, unsigned long request, void *arg)
{
	int ret;

	do
		ret = ioctl(fd, request, arg);
	while (ret < 0 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

/*
 * A timeline syncobj of the window on nvhook's DRM file, for the
 * compositor's acquire and release points. Without, frames are synced by
 * waiting for them.
 */
static void sync_init(struct nvwl_window *wl)
{
	struct drm_syncobj_create create = { 0 };
	struct drm_syncobj_handle export = { 0 };

	if (!wl->syncobj || nvhook_explicit_sync() <= 0)
		goto none;
	wl->drm_fd = nvhook_drm_fd();
	if (wl->drm_fd < 0 ||
	    drm_ioctl(wl->drm_fd, DRM_IOCTL_SYNCOBJ_CREATE, &create))
		goto none;
	wl->handle = create.handle;
	export.handle = wl->handle;
	if (drm_ioctl(wl->drm_fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &export)) {
		struct drm_syncobj_destroy destroy = { .handle = wl->handle };

		drm_ioctl(wl->drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
		goto none;
	}
	wl->timeline = wp_linux_drm_syncobj_manager_v1_import_timeline(
		wl->syncobj, export.fd);
	close(export.fd);
	wl->sync_surface = wp_linux_drm_syncobj_manager_v1_get_surface(
		wl->syncobj, wl->surface);
	TRACE("(%p) syncobj %u", (void *)wl, wl->handle);
	return;

none:
	fprintf(stderr, "nvwsi: no explicit sync, presenting waits for rendering\n");
}

static void sync_fini(struct nvwl_window *wl)
{
	if (wl->sync_surface) {
		struct drm_syncobj_destroy destroy = { .handle = wl->handle };

		wp_linux_drm_syncobj_surface_v1_destroy(wl->sync_surface);
		wp_linux_drm_syncobj_timeline_v1_destroy(wl->timeline);
		drm_ioctl(wl->drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
	}
	if (wl->syncobj)
		wp_linux_drm_syncobj_manager_v1_destroy(wl->syncobj);
}

/*
 * The thread's next jobs, which render into the buffer, wait for the
 * compositor's release of it. Waits here only until it's queued.
 */
static void sync_wait_release(struct nvwl_window *wl, struct nvwsi_buffer *buf)
{
	struct drm_syncobj_timeline_wait wait = {
		.handles = (uintptr_t)&wl->handle,
		.points = (uintptr_t)&buf->release,
		.timeout_nsec = INT64_MAX,
		.count_handles = 1,
	};
	struct drm_syncobj_handle export = {
		.handle = wl->handle,
		.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE |
			 DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE,
		.point = buf->release,
	};
	int ret = -1;

	if (!buf->release)
		return;
	wait.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
	if (!drm_ioctl(wl->drm_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait) &&
	    !drm_ioctl(wl->drm_fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &export)) {
		ret = nvhook_thread_wait(export.fd);
		close(export.fd);
	}
	if (ret < 0) {
		/* shortcut: wait for it here */
		wait.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
		if (drm_ioctl(wl->drm_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait))
			fprintf(stderr, "nvwsi: waiting for a buffer release failed: %d\n",
				errno);
	}
	buf->release = 0;
}

/*
 * The acquire and release points of the buffer's frame: the fence of its
 * rendering, and what it may be rendered into again after. Waits for the
 * rendering without explicit sync.
 */
static void sync_frame(struct nvwsi_window *win, struct nvwsi_buffer *buf)
{
	struct nvwl_window *wl = to_wl(win);
	struct drm_syncobj_handle import = {
		.handle = wl->handle,
		.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE |
			 DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE,
		.fd = -1,
	};
	struct drm_syncobj_timeline_array signal = {
		.handles = (uintptr_t)&wl->handle,
		.points = (uintptr_t)&import.point,
		.count_handles = 1,
	};
	uint64_t acquire, release;

	if (!wl->sync_surface) {
		if (buf->has_fence &&
		    NvRmFenceWait(win->ctx->rm, &buf->fence, 0xffffffff))
			fprintf(stderr, "nvwsi: waiting for frame %u failed\n",
				win->frame);
		return;
	}

	acquire = ++wl->point;
	release = ++wl->point;
	import.point = acquire;
	if (buf->has_fence)
		import.fd = nvhook_fence_sync_file(buf->fence.syncpt_id,
						   buf->fence.value);
	if (import.fd >= 0) {
		if (drm_ioctl(wl->drm_fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE,
			      &import))
			import.fd = -1;
		else
			close(import.fd);
	}
	if (import.fd < 0) {
		/* shortcut: a fence of no job of ours, or none */
		if (buf->has_fence)
			NvRmFenceWait(win->ctx->rm, &buf->fence, 0xffffffff);
		drm_ioctl(wl->drm_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &signal);
	}

	wp_linux_drm_syncobj_surface_v1_set_acquire_point(wl->sync_surface,
		wl->timeline, acquire >> 32, (uint32_t)acquire);
	wp_linux_drm_syncobj_surface_v1_set_release_point(wl->sync_surface,
		wl->timeline, release >> 32, (uint32_t)release);
	buf->release = release;
}

/* The app destroyed the wl_egl_window before the EGL surface. */
static void egl_window_destroyed(void *data)
{
	struct nvwl_window *wl = data;

	wl->egl_window = NULL;
}

NvError nvwl_window_create(struct nvwsi_window *win, void *native,
			   uint32_t *width, uint32_t *height)
{
	struct wl_egl_window *egl_window = native;
	struct wl_display *display = win->ctx->wl_display;
	struct wl_registry *registry;
	struct nvwl_window *wl;

	if (egl_window->version < 3 || !egl_window->surface)
		return NV_NOT_SUPPORTED;

	wl = calloc(1, sizeof(*wl));
	if (!wl)
		return NV_INSUFFICIENT_MEMORY;
	win->wl = wl;
	wl->display = display;
	wl->egl_window = egl_window;
	wl->queue = wl_display_create_queue(display);
	wl->display_wrapper = wl_proxy_create_wrapper(display);
	wl_proxy_set_queue((struct wl_proxy *)wl->display_wrapper, wl->queue);
	wl->surface = wl_proxy_create_wrapper(egl_window->surface);
	wl_proxy_set_queue((struct wl_proxy *)wl->surface, wl->queue);

	registry = wl_display_get_registry(wl->display_wrapper);
	wl_registry_add_listener(registry, &registry_listener, wl);
	wl_display_roundtrip_queue(display, wl->queue);
	wl_registry_destroy(registry);
	if (!wl->dmabuf) {
		fprintf(stderr, "nvwsi: the compositor has no zwp_linux_dmabuf_v1 v3\n");
		return NV_NOT_SUPPORTED;
	}
	sync_init(wl);

	egl_window->driver_private = wl;
	egl_window->destroy_window_callback = egl_window_destroyed;
	*width = egl_window->width;
	*height = egl_window->height;
	TRACE("(%p, %p) %ux%u", (void *)win, native, *width, *height);
	return NV_SUCCESS;
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
	struct nvwsi_buffer *buf = data;

	(void)buffer;
	buf->state = BUFFER_FREE;
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void buffer_drop(struct nvwsi_buffer *buf)
{
	if (buf->wl)
		wl_buffer_destroy(buf->wl);
	buf->wl = NULL;
	if (buf->surf.mem)
		NvRmMemHandleFree(buf->surf.mem);
	buf->surf.mem = NULL;
}

/* A wl_buffer of the buffer, through a dma-buf of it. */
static int buffer_export(struct nvwl_window *wl, struct nvwsi_buffer *buf)
{
	struct zwp_linux_buffer_params_v1 *params;
	uint32_t format = nvwsi_drm_format(buf->surf.color_format);
	int fd = nvwsi_share_buffer(buf->surf.mem);

	if (fd < 0 || !format) {
		fprintf(stderr, "nvwsi: exporting a window buffer failed\n");
		if (fd >= 0)
			close(fd);
		return -1;
	}
	params = zwp_linux_dmabuf_v1_create_params(wl->dmabuf);
	/* linear, the modifier's high and low halves */
	zwp_linux_buffer_params_v1_add(params, fd, 0, buf->surf.offset,
				       buf->surf.pitch, 0, 0);
	buf->wl = zwp_linux_buffer_params_v1_create_immed(params,
							  buf->surf.width,
							  buf->surf.height,
							  format, 0);
	zwp_linux_buffer_params_v1_destroy(params);
	close(fd);
	wl_buffer_add_listener(buf->wl, &buffer_listener, buf);
	return 0;
}

/*
 * The buffer to render into: the one handed out already, or a free one once
 * the compositor released one, reallocated if the window was resized.
 */
int nvwl_get_back(struct nvwsi_window *win)
{
	struct nvwl_window *wl = to_wl(win);
	struct nvwsi_buffer *buf = NULL;
	uint32_t width, height;
	int i;

	if (!wl->egl_window)
		return -1;
	width = wl->egl_window->width;
	height = wl->egl_window->height;

	for (i = 0; i < NUM_BUFFERS && !buf; i++)
		if (win->buffers[i].state == BUFFER_RENDERING)
			buf = &win->buffers[i];
	while (!buf) {
		for (i = 0; i < NUM_BUFFERS && !buf; i++)
			if (win->buffers[i].state == BUFFER_FREE)
				buf = &win->buffers[i];
		if (!buf && wl_display_dispatch_queue(wl->display, wl->queue) < 0) {
			fprintf(stderr, "nvwsi: Wayland connection lost\n");
			return -1;
		}
	}

	if (buf->surf.width != width || buf->surf.height != height) {
		uint32_t color_format = buf->surf.color_format;

		buffer_drop(buf);
		if (nvwsi_alloc_buffer(win, &buf->surf, width, height,
				       color_format))
			return -1;
	}
	if (!buf->wl && buffer_export(wl, buf))
		return -1;
	sync_wait_release(wl, buf);

	buf->state = BUFFER_RENDERING;
	TRACE("(%p) buffer %u, %ux%u", (void *)win,
	      (unsigned int)(buf - win->buffers), width, height);
	return buf - win->buffers;
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
	struct nvwl_window *wl = data;

	(void)time;
	wl_callback_destroy(cb);
	wl->frame = NULL;
}

static const struct wl_callback_listener frame_listener = { frame_done };

/*
 * The swap interval of the surface being swapped, which the EGL proxy keeps
 * (egl-proxy/egl.c), 1 without it.
 */
static int swap_interval(void)
{
	static int (*fn)(void);
	static int resolved;

	if (!resolved) {
		fn = (int (*)(void))dlsym(RTLD_DEFAULT, "nvegl_swap_interval");
		resolved = 1;
	}
	return fn ? fn() : 1;
}

NvError nvwl_present(struct nvwsi_window *win, struct nvwsi_buffer *buf)
{
	struct nvwl_window *wl = to_wl(win);

	if (!wl->egl_window)
		return NV_NOT_SUPPORTED;

	if (swap_interval()) {
		/* one frame in flight */
		while (wl->frame)
			if (wl_display_dispatch_queue(wl->display, wl->queue) < 0)
				return NV_NOT_SUPPORTED;
	} else if (wl->frame) {
		wl_callback_destroy(wl->frame);
		wl->frame = NULL;
	}

	sync_frame(win, buf);
	wl_surface_attach(wl->surface, buf->wl, 0, 0);
	wl_surface_damage(wl->surface, 0, 0, INT32_MAX, INT32_MAX);
	if (swap_interval()) {
		wl->frame = wl_surface_frame(wl->surface);
		wl_callback_add_listener(wl->frame, &frame_listener, wl);
	}
	wl_surface_commit(wl->surface);
	wl_display_flush(wl->display);

	buf->state = BUFFER_LOCKED;
	wl->egl_window->attached_width = buf->surf.width;
	wl->egl_window->attached_height = buf->surf.height;
	TRACE("(%p) buffer %u", (void *)win, (unsigned int)(buf - win->buffers));
	return NV_SUCCESS;
}

/* The buffers' memory is freed by the caller. */
void nvwl_window_destroy(struct nvwsi_window *win)
{
	struct nvwl_window *wl = to_wl(win);
	int i;

	for (i = 0; i < NUM_BUFFERS; i++) {
		if (win->buffers[i].wl)
			wl_buffer_destroy(win->buffers[i].wl);
		win->buffers[i].wl = NULL;
	}
	if (wl->frame)
		wl_callback_destroy(wl->frame);
	sync_fini(wl);
	if (wl->dmabuf)
		zwp_linux_dmabuf_v1_destroy(wl->dmabuf);
	if (wl->egl_window) {
		wl->egl_window->driver_private = NULL;
		wl->egl_window->destroy_window_callback = NULL;
	}
	wl_proxy_wrapper_destroy(wl->surface);
	wl_proxy_wrapper_destroy(wl->display_wrapper);
	wl_event_queue_destroy(wl->queue);
	free(wl);
	win->wl = NULL;
}
