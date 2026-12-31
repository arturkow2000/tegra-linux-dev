/* SPDX-License-Identifier: MIT */
/*
 * YUV 4:2:0 to RGB conversion and scaling on the Tegra 20 GR2D stretch blit
 * engine, between dma-bufs, through the Tegra DRM channel UAPI. No CPU access
 * to pixels: sources are imported dma-bufs (e.g. tegra-vde frames), targets
 * are Tegra GEM buffers exported as dma-bufs (e.g. for linux-dmabuf).
 */
#ifndef TEGRA2D_H
#define TEGRA2D_H

#include <stdint.h>

struct t2d;

/* A buffer GR2D can address: a GEM handle mapped on the 2D channel. */
struct t2d_bo {
	uint32_t handle;
	uint32_t mapping;
	uint64_t size;
};

/* An XRGB8888 target, pitch round_up(width * 4, 64), exported as dma-buf. */
struct t2d_rgb {
	struct t2d_bo bo;
	int fd;
	uint32_t width, height, pitch;
};

/* A planar YUV 4:2:0 source: Y, U and V, each in its own or a shared bo. */
struct t2d_yuv {
	const struct t2d_bo *bo[3];
	uint32_t offset[3];
	uint32_t pitch[3];
	uint32_t width, height;
};

/* Color matrix of the source. */
enum t2d_csc {
	T2D_CSC_BT709_FULL,	/* RDP AVC420, as FreeRDP's own client */
	T2D_CSC_BT601_LIMITED,
	T2D_CSC_BT709_LIMITED,
};

/* Opens the first Tegra render node, or `node`. NULL on failure (errno). */
struct t2d *t2d_open(const char *node);
void t2d_close(struct t2d *t);

int t2d_rgb_create(struct t2d *t, uint32_t width, uint32_t height,
		   struct t2d_rgb *out);
void t2d_rgb_destroy(struct t2d *t, struct t2d_rgb *rgb);

/*
 * The bo of a dma-buf, imported and mapped once and cached by GEM handle,
 * so frames of a decoder's buffer pool cost no ioctls after the first time.
 * NULL on failure. Stays valid until t2d_close() or t2d_import_flush().
 */
const struct t2d_bo *t2d_import(struct t2d *t, int dmabuf_fd);
void t2d_import_flush(struct t2d *t);

/*
 * Queues src (the whole picture, cropped to src->width x height) converted
 * and scaled into the dst rectangle. Returns 0 and the fence to wait for,
 * or a negative errno.
 */
int t2d_yuv420_to_rgb(struct t2d *t, const struct t2d_yuv *src,
		      enum t2d_csc csc, const struct t2d_rgb *dst,
		      uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
		      uint32_t *fence);

/* Queues a copy of src into dst, both the same size. */
int t2d_rgb_copy(struct t2d *t, const struct t2d_rgb *src,
		 const struct t2d_rgb *dst, uint32_t *fence);

/* Queues a copy of a w x h rectangle, any position, no alignment needed. */
int t2d_rgb_blit(struct t2d *t, const struct t2d_rgb *src, uint32_t sx,
		 uint32_t sy, const struct t2d_rgb *dst, uint32_t dx, uint32_t dy,
		 uint32_t w, uint32_t h, uint32_t *fence);

/* Waits for a fence; 0, -ETIMEDOUT or another negative errno. */
int t2d_wait(struct t2d *t, uint32_t fence, int timeout_ms);

#endif
