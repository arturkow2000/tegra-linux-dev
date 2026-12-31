// SPDX-License-Identifier: MIT
/*
 * Plays a raw H.264 (Annex B) file without the CPU touching a pixel:
 * FFmpeg's v4l2request hwaccel decodes into tegra-vde dma-bufs, GR2D
 * converts and scales them to XRGB8888, and the Wayland compositor gets
 * the result as linux-dmabuf buffers. Prints frame rate and timings.
 *
 * vdeplay [-l] [-n frames] file.h264      show it in a fullscreen window
 * vdeplay -c [-n frames] file.h264        no window: check the conversion
 *                                         against FreeRDP's CPU formula
 */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/pixdesc.h>
#include <wayland-client.h>

#include "linux-dmabuf-v1-client.h"
#include "xdg-shell-client.h"

#include "tegra2d.h"

#define DRM_FORMAT_XRGB8888	0x34325258
#define NBUF			3

struct buf {
	struct t2d_rgb rgb;
	struct wl_buffer *wl;
	int busy;
};

static struct {
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct xdg_wm_base *wm_base;
	struct zwp_linux_dmabuf_v1 *dmabuf;
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;
	int configured, closed;
	uint32_t width, height;
	struct buf bufs[NBUF];
} wl = { .width = 1280, .height = 800 };

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* Wayland */

static void registry_global(void *data, struct wl_registry *r, uint32_t name,
			    const char *iface, uint32_t version)
{
	(void)data;
	if (!strcmp(iface, wl_compositor_interface.name))
		wl.compositor = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	else if (!strcmp(iface, xdg_wm_base_interface.name))
		wl.wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
	else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name) && version >= 3)
		wl.dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, 3);
}

static void registry_remove(void *data, struct wl_registry *r, uint32_t name)
{
	(void)data, (void)r, (void)name;
}

static const struct wl_registry_listener registry_listener = {
	registry_global, registry_remove,
};

static void wm_ping(void *data, struct xdg_wm_base *b, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void xs_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
	(void)data;
	xdg_surface_ack_configure(s, serial);
	wl.configured = 1;
}

static const struct xdg_surface_listener xs_listener = { xs_configure };

static void tl_configure(void *data, struct xdg_toplevel *t, int32_t w,
			 int32_t h, struct wl_array *states)
{
	(void)data, (void)t, (void)states;
	if (w > 0 && h > 0 && !wl.bufs[0].wl) {
		wl.width = w;
		wl.height = h;
	}
}

static void tl_close(void *data, struct xdg_toplevel *t)
{
	(void)data, (void)t;
	wl.closed = 1;
}

static const struct xdg_toplevel_listener tl_listener = {
	.configure = tl_configure, .close = tl_close,
};

static void buf_release(void *data, struct wl_buffer *b)
{
	(void)b;
	((struct buf *)data)->busy = 0;
}

static const struct wl_buffer_listener buf_listener = { buf_release };

static int wl_setup(struct t2d *t)
{
	struct wl_registry *reg;

	wl.display = wl_display_connect(NULL);
	if (!wl.display) {
		fprintf(stderr, "no Wayland display\n");
		return -1;
	}
	reg = wl_display_get_registry(wl.display);
	wl_registry_add_listener(reg, &registry_listener, NULL);
	wl_display_roundtrip(wl.display);
	if (!wl.compositor || !wl.wm_base || !wl.dmabuf) {
		fprintf(stderr, "compositor lacks wl_compositor, xdg_wm_base or linux-dmabuf v3\n");
		return -1;
	}
	xdg_wm_base_add_listener(wl.wm_base, &wm_listener, NULL);
	wl.surface = wl_compositor_create_surface(wl.compositor);
	wl.xdg_surface = xdg_wm_base_get_xdg_surface(wl.wm_base, wl.surface);
	xdg_surface_add_listener(wl.xdg_surface, &xs_listener, NULL);
	wl.toplevel = xdg_surface_get_toplevel(wl.xdg_surface);
	xdg_toplevel_add_listener(wl.toplevel, &tl_listener, NULL);
	xdg_toplevel_set_title(wl.toplevel, "vdeplay");
	xdg_toplevel_set_fullscreen(wl.toplevel, NULL);
	wl_surface_commit(wl.surface);
	while (!wl.configured)
		if (wl_display_dispatch(wl.display) < 0)
			return -1;

	for (int i = 0; i < NBUF; i++) {
		struct buf *b = &wl.bufs[i];
		struct zwp_linux_buffer_params_v1 *p;

		if (t2d_rgb_create(t, wl.width, wl.height, &b->rgb)) {
			perror("t2d_rgb_create");
			return -1;
		}
		p = zwp_linux_dmabuf_v1_create_params(wl.dmabuf);
		zwp_linux_buffer_params_v1_add(p, b->rgb.fd, 0, 0, b->rgb.pitch, 0, 0);
		b->wl = zwp_linux_buffer_params_v1_create_immed(p, wl.width, wl.height,
								DRM_FORMAT_XRGB8888, 0);
		zwp_linux_buffer_params_v1_destroy(p);
		wl_buffer_add_listener(b->wl, &buf_listener, b);
	}
	wl_display_roundtrip(wl.display);
	printf("window %ux%u, %d dma-buf buffers, pitch %u\n", wl.width,
	       wl.height, NBUF, wl.bufs[0].rgb.pitch);
	return 0;
}

static struct buf *wl_free_buf(void)
{
	for (;;) {
		for (int i = 0; i < NBUF; i++)
			if (!wl.bufs[i].busy)
				return &wl.bufs[i];
		if (wl_display_dispatch(wl.display) < 0 || wl.closed)
			return NULL;
	}
}

/* Decoding */

static enum AVPixelFormat get_format(AVCodecContext *c, const enum AVPixelFormat *f)
{
	(void)c;
	for (; *f != AV_PIX_FMT_NONE; f++)
		if (*f == AV_PIX_FMT_DRM_PRIME)
			return *f;
	fprintf(stderr, "decoder offers no DRM_PRIME frames\n");
	return AV_PIX_FMT_NONE;
}

static int frame_to_yuv(struct t2d *t, const AVFrame *f, struct t2d_yuv *y)
{
	const AVDRMFrameDescriptor *d = (const AVDRMFrameDescriptor *)f->data[0];
	const AVDRMLayerDescriptor *l = &d->layers[0];

	if (d->nb_layers != 1 || l->nb_planes != 3) {
		fprintf(stderr, "unexpected frame layout: %d layers, %d planes\n",
			d->nb_layers, l->nb_planes);
		return -1;
	}
	for (int p = 0; p < 3; p++) {
		y->bo[p] = t2d_import(t, d->objects[l->planes[p].object_index].fd);
		if (!y->bo[p]) {
			perror("t2d_import");
			return -1;
		}
		y->offset[p] = l->planes[p].offset;
		y->pitch[p] = l->planes[p].pitch;
	}
	y->width = f->width;
	y->height = f->height;
	return 0;
}

/* FreeRDP's YUV2R/G/B, for -c */
static uint8_t clip(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void check(struct t2d *t, AVFrame *hw, const struct t2d_rgb *rgb)
{
	AVFrame *sw = av_frame_alloc();
	const uint8_t *px;
	long sum = 0, n = 0;
	int max = 0;

	if (av_hwframe_transfer_data(sw, hw, 0) < 0 || sw->format != AV_PIX_FMT_YUV420P) {
		fprintf(stderr, "can't download the frame for checking\n");
		goto out;
	}
	px = mmap(NULL, rgb->bo.size, PROT_READ, MAP_SHARED, rgb->fd, 0);
	if (px == MAP_FAILED) {
		perror("mmap");
		goto out;
	}
	for (int yy = 0; yy < sw->height && yy < (int)rgb->height; yy++)
		for (int xx = 0; xx < sw->width && xx < (int)rgb->width; xx++) {
			int Y = sw->data[0][yy * sw->linesize[0] + xx];
			int U = sw->data[1][yy / 2 * sw->linesize[1] + xx / 2] - 128;
			int V = sw->data[2][yy / 2 * sw->linesize[2] + xx / 2] - 128;
			const uint8_t *p = px + yy * rgb->pitch + xx * 4;
			int e[3] = {
				p[2] - clip((256 * Y + 403 * V) >> 8),
				p[1] - clip((256 * Y - 48 * U - 120 * V) >> 8),
				p[0] - clip((256 * Y + 475 * U) >> 8),
			};

			for (int k = 0; k < 3; k++) {
				int a = e[k] < 0 ? -e[k] : e[k];

				sum += a;
				n++;
				if (a > max)
					max = a;
			}
		}
	printf("check: mean |error| %.3f, max %d (of %ld samples)\n",
	       (double)sum / n, max, n);

	/* and the RGB copy, bit-exact */
	{
		struct t2d_rgb cp;
		const uint8_t *q;
		uint32_t fence;

		if (t2d_rgb_create(t, rgb->width, rgb->height, &cp) ||
		    t2d_rgb_copy(t, rgb, &cp, &fence) || t2d_wait(t, fence, 1000)) {
			fprintf(stderr, "copy failed\n");
		} else {
			q = mmap(NULL, cp.bo.size, PROT_READ, MAP_SHARED, cp.fd, 0);
			if (q != MAP_FAILED) {
				long diff = 0;

				for (uint32_t yy = 0; yy < rgb->height; yy++)
					diff += memcmp(px + yy * rgb->pitch, q + yy * cp.pitch,
						       rgb->width * 4) != 0;
				printf("copy: %ld of %u rows differ\n", diff, rgb->height);
				munmap((void *)q, cp.bo.size);
			}
		}
		t2d_rgb_destroy(t, &cp);
	}

	/* and a rectangle at odd places */
	{
		const uint32_t sx = 101, sy = 37, dx = 333, dy = 211, w = 257, h = 99;
		struct t2d_rgb cp;
		const uint8_t *q;
		uint32_t fence;

		if (t2d_rgb_create(t, rgb->width, rgb->height, &cp) ||
		    t2d_rgb_blit(t, rgb, sx, sy, &cp, dx, dy, w, h, &fence) ||
		    t2d_wait(t, fence, 1000)) {
			fprintf(stderr, "blit failed\n");
		} else {
			q = mmap(NULL, cp.bo.size, PROT_READ, MAP_SHARED, cp.fd, 0);
			if (q != MAP_FAILED) {
				long in = 0, out = 0;

				for (uint32_t yy = 0; yy < cp.height; yy++)
					for (uint32_t xx = 0; xx < cp.width; xx++) {
						uint32_t v = ((const uint32_t *)(q + yy * cp.pitch))[xx];
						int inside = xx >= dx && xx < dx + w && yy >= dy && yy < dy + h;

						if (inside)
							in += v != ((const uint32_t *)(px + (yy - dy + sy) * rgb->pitch))[xx - dx + sx];
						else
							out += v != 0;
					}
				printf("blit: %ld wrong inside, %ld touched outside\n", in, out);
				munmap((void *)q, cp.bo.size);
			}
		}
		t2d_rgb_destroy(t, &cp);
	}
	munmap((void *)px, rgb->bo.size);
out:
	av_frame_free(&sw);
}

int main(int argc, char **argv)
{
	int opt, loop = 0, check_mode = 0, limit = -1, frames = 0, done = 0;
	double t_start, t_report, conv_ms = 0, wait_ms = 0;
	AVCodecParserContext *parser;
	AVBufferRef *hwdev = NULL;
	AVCodecContext *c;
	struct t2d_rgb check_rgb;
	uint8_t in[65536 + AV_INPUT_BUFFER_PADDING_SIZE];
	AVPacket *pkt;
	AVFrame *f;
	struct t2d *t;
	FILE *fp;

	while ((opt = getopt(argc, argv, "cln:")) != -1)
		switch (opt) {
		case 'c': check_mode = 1; break;
		case 'l': loop = 1; break;
		case 'n': limit = atoi(optarg); break;
		default: goto usage;
		}
	if (optind + 1 != argc)
		goto usage;
	fp = fopen(argv[optind], "rb");
	if (!fp) {
		perror(argv[optind]);
		return 1;
	}

	t = t2d_open(NULL);
	if (!t) {
		perror("t2d_open");
		return 1;
	}
	if (check_mode) {
		if (limit < 0)
			limit = 3;
	} else if (wl_setup(t)) {
		return 1;
	}

	if (av_hwdevice_ctx_create(&hwdev, AV_HWDEVICE_TYPE_V4L2REQUEST, NULL, NULL, 0) < 0) {
		fprintf(stderr, "no V4L2 request device\n");
		return 1;
	}
	c = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
	c->hw_device_ctx = av_buffer_ref(hwdev);
	c->get_format = get_format;
	c->thread_count = 1;
	c->flags |= AV_CODEC_FLAG_LOW_DELAY;
	if (avcodec_open2(c, NULL, NULL) < 0) {
		fprintf(stderr, "avcodec_open2 failed\n");
		return 1;
	}
	parser = av_parser_init(AV_CODEC_ID_H264);
	pkt = av_packet_alloc();
	f = av_frame_alloc();
	memset(in + 65536, 0, AV_INPUT_BUFFER_PADDING_SIZE);

	t_start = t_report = now_ms();
	while (!done && !wl.closed) {
		size_t len = fread(in, 1, 65536, fp);
		const uint8_t *p = in;
		int eof = 0;

		if (!len) {
			if (loop) {
				rewind(fp);
				continue;
			}
			eof = 1;	/* one pass to drain the parser and decoder */
		}
		while ((len || eof) && !done) {
			int used = av_parser_parse2(parser, c, &pkt->data, &pkt->size,
						    eof ? NULL : p, len,
						    AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
			p += used;
			len -= used;
			if (pkt->size && avcodec_send_packet(c, pkt) < 0)
				fprintf(stderr, "decode error\n");
			if (eof)
				avcodec_send_packet(c, NULL);
			else if (!pkt->size)
				continue;
			while (!done && avcodec_receive_frame(c, f) == 0) {
				struct t2d_yuv yuv;
				const struct t2d_rgb *dst;
				struct buf *b = NULL;
				uint32_t fence;
				double t0, t1;
				int r;

				if (f->format != AV_PIX_FMT_DRM_PRIME) {
					fprintf(stderr, "got %s frames, not DRM_PRIME\n",
						av_get_pix_fmt_name(f->format));
					return 1;
				}
				if (frame_to_yuv(t, f, &yuv))
					return 1;
				if (check_mode) {
					if (!frames && t2d_rgb_create(t, f->width, f->height, &check_rgb)) {
						perror("t2d_rgb_create");
						return 1;
					}
					dst = &check_rgb;
				} else {
					b = wl_free_buf();
					if (!b)
						goto end;
					dst = &b->rgb;
				}
				t0 = now_ms();
				r = t2d_yuv420_to_rgb(t, &yuv, T2D_CSC_BT709_FULL, dst, 0, 0,
						      dst->width, dst->height, &fence);
				if (r) {
					fprintf(stderr, "t2d_yuv420_to_rgb: %s\n", strerror(-r));
					return 1;
				}
				t1 = now_ms();
				r = t2d_wait(t, fence, 1000);
				if (r) {
					fprintf(stderr, "gr2d wait: %s\n", strerror(-r));
					return 1;
				}
				conv_ms += t1 - t0;
				wait_ms += now_ms() - t1;
				if (check_mode) {
					check(t, f, &check_rgb);
				} else {
					wl_surface_attach(wl.surface, b->wl, 0, 0);
					wl_surface_damage_buffer(wl.surface, 0, 0, INT32_MAX, INT32_MAX);
					wl_surface_commit(wl.surface);
					b->busy = 1;
					wl_display_flush(wl.display);
				}
				av_frame_unref(f);
				frames++;
				if (limit > 0 && frames >= limit)
					done = 1;
				if (now_ms() - t_report >= 2000) {
					double el = now_ms() - t_start;

					printf("%d frames, %.1f fps, gr2d submit %.2f ms + wait %.2f ms per frame\n",
					       frames, frames * 1000 / el, conv_ms / frames,
					       wait_ms / frames);
					fflush(stdout);
					t_report = now_ms();
				}
				if (!check_mode)
					wl_display_dispatch_pending(wl.display);
			}
			if (eof)
				done = 1;
		}
	}
end:
	if (frames)
		printf("total: %d frames in %.2f s, %.1f fps, gr2d submit %.2f ms + wait %.2f ms per frame\n",
		       frames, (now_ms() - t_start) / 1000,
		       frames * 1000 / (now_ms() - t_start), conv_ms / frames,
		       wait_ms / frames);
	av_frame_free(&f);
	av_packet_free(&pkt);
	av_parser_close(parser);
	avcodec_free_context(&c);
	av_buffer_unref(&hwdev);
	t2d_close(t);
	return 0;

usage:
	fprintf(stderr, "usage: %s [-c] [-l] [-n frames] file.h264\n", argv[0]);
	return 2;
}
