// SPDX-License-Identifier: MIT
/*
 * GR2D stretch blit (class 0x52) YUV 4:2:0 -> XRGB8888, after the Tegra 2
 * TRM (DP-04508-001, chapter 29) and grate's libvdpau-tegra
 * host1x_gr2d_surface_blit().
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "uapi/drm.h"
#include "uapi/tegra_drm.h"

#include "tegra2d.h"

#define HOST1X_CLASS_GR2D	0x51
#define HOST1X_CLASS_GR2D_SB	0x52

#define OP_SETCL(off, cls, mask) \
	((0u << 28) | ((off) << 16) | ((cls) << 6) | (mask))
#define OP_NONINCR(off, n)	((2u << 28) | ((off) << 16) | (n))
#define OP_MASK(off, mask)	((3u << 28) | ((off) << 16) | (mask))

#define SYNC_COND_OP_DONE	1

/* G2 formats (SBFORMAT SIFMT/DIFMT) */
#define G2_FMT_YUV_OB		0	/* planar 4:2:0 with IMODE, U/V offset binary */
#define G2_FMT_B8G8R8A8		15	/* DRM ARGB8888/XRGB8888 */

#define IMPORT_SLOTS		32
#define MAX_WORDS		64
#define MAX_RELOCS		8

struct import {
	struct t2d_bo bo;
	unsigned long used;	/* LRU tick, 0 when free */
};

struct t2d {
	int fd;
	uint32_t context;
	uint32_t syncpt;
	int read_only;		/* kernel takes DRM_TEGRA_SUBMIT_BUF_READ_ONLY */
	unsigned long tick;
	struct import imports[IMPORT_SLOTS];
};

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
	return r < 0 ? -errno : 0;
}

static int is_tegra(int fd)
{
	char name[16] = "";
	struct drm_version v = { .name = name, .name_len = sizeof(name) - 1 };

	return !xioctl(fd, DRM_IOCTL_VERSION, &v) && !strcmp(name, "tegra");
}

static int open_node(const char *node)
{
	struct dirent *e;
	char path[64];
	DIR *d;
	int fd;

	if (node)
		return open(node, O_RDWR | O_CLOEXEC);

	d = opendir("/dev/dri");
	if (!d)
		return -1;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, "renderD", 7))
			continue;
		snprintf(path, sizeof(path), "/dev/dri/%s", e->d_name);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd >= 0 && is_tegra(fd)) {
			closedir(d);
			return fd;
		}
		if (fd >= 0)
			close(fd);
	}
	closedir(d);
	errno = ENODEV;
	return -1;
}

struct t2d *t2d_open(const char *node)
{
	struct drm_tegra_channel_open ch = { .host1x_class = HOST1X_CLASS_GR2D };
	struct drm_tegra_syncpoint_allocate sp = { 0 };
	struct t2d *t = calloc(1, sizeof(*t));
	int r;

	if (!t)
		return NULL;
	t->read_only = 1;
	t->fd = open_node(node);
	if (t->fd < 0)
		goto fail;
	r = xioctl(t->fd, DRM_IOCTL_TEGRA_CHANNEL_OPEN, &ch);
	if (r)
		goto fail_errno;
	t->context = ch.context;
	r = xioctl(t->fd, DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE, &sp);
	if (r)
		goto fail_errno;
	t->syncpt = sp.id;
	return t;

fail_errno:
	errno = -r;
fail:
	r = errno;
	if (t->fd >= 0)
		close(t->fd);
	free(t);
	errno = r;
	return NULL;
}

static void bo_release(struct t2d *t, struct t2d_bo *bo)
{
	struct drm_tegra_channel_unmap um = {
		.context = t->context, .mapping = bo->mapping,
	};
	struct drm_gem_close gc = { .handle = bo->handle };

	if (bo->mapping)
		xioctl(t->fd, DRM_IOCTL_TEGRA_CHANNEL_UNMAP, &um);
	if (bo->handle)
		xioctl(t->fd, DRM_IOCTL_GEM_CLOSE, &gc);
	memset(bo, 0, sizeof(*bo));
}

void t2d_import_flush(struct t2d *t)
{
	for (int i = 0; i < IMPORT_SLOTS; i++)
		if (t->imports[i].used) {
			bo_release(t, &t->imports[i].bo);
			t->imports[i].used = 0;
		}
}

void t2d_close(struct t2d *t)
{
	struct drm_tegra_channel_close cc;
	struct drm_tegra_syncpoint_free sf;

	if (!t)
		return;
	t2d_import_flush(t);
	sf = (struct drm_tegra_syncpoint_free){ .id = t->syncpt };
	xioctl(t->fd, DRM_IOCTL_TEGRA_SYNCPOINT_FREE, &sf);
	cc = (struct drm_tegra_channel_close){ .context = t->context };
	xioctl(t->fd, DRM_IOCTL_TEGRA_CHANNEL_CLOSE, &cc);
	close(t->fd);
	free(t);
}

static int bo_map(struct t2d *t, struct t2d_bo *bo, uint32_t flags)
{
	struct drm_tegra_channel_map m = {
		.context = t->context, .handle = bo->handle, .flags = flags,
	};
	int r = xioctl(t->fd, DRM_IOCTL_TEGRA_CHANNEL_MAP, &m);

	if (!r)
		bo->mapping = m.mapping;
	return r;
}

int t2d_rgb_create(struct t2d *t, uint32_t width, uint32_t height,
		   struct t2d_rgb *out)
{
	struct drm_tegra_gem_create gc = { 0 };
	struct drm_prime_handle ph = { 0 };
	int r;

	memset(out, 0, sizeof(*out));
	out->fd = -1;
	out->width = width;
	out->height = height;
	/* the blob's sampler derives the row pitch from the width like this */
	out->pitch = (width * 4 + 63) & ~63u;
	gc.size = (uint64_t)out->pitch * height;
	r = xioctl(t->fd, DRM_IOCTL_TEGRA_GEM_CREATE, &gc);
	if (r)
		return r;
	out->bo.handle = gc.handle;
	out->bo.size = gc.size;
	r = bo_map(t, &out->bo, DRM_TEGRA_CHANNEL_MAP_READ_WRITE);
	if (r)
		goto fail;
	ph.handle = gc.handle;
	ph.flags = DRM_CLOEXEC | DRM_RDWR;
	r = xioctl(t->fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph);
	if (r)
		goto fail;
	out->fd = ph.fd;
	return 0;

fail:
	bo_release(t, &out->bo);
	return r;
}

void t2d_rgb_destroy(struct t2d *t, struct t2d_rgb *rgb)
{
	if (rgb->fd >= 0)
		close(rgb->fd);
	rgb->fd = -1;
	bo_release(t, &rgb->bo);
}

const struct t2d_bo *t2d_import(struct t2d *t, int dmabuf_fd)
{
	struct drm_prime_handle ph = { .fd = dmabuf_fd };
	struct import *slot = NULL;
	int r;

	if (xioctl(t->fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph))
		return NULL;

	t->tick++;
	/* the same dma-buf always gives the same handle while it's open */
	for (int i = 0; i < IMPORT_SLOTS; i++)
		if (t->imports[i].used && t->imports[i].bo.handle == ph.handle) {
			t->imports[i].used = t->tick;
			return &t->imports[i].bo;
		}

	for (int i = 0; i < IMPORT_SLOTS; i++)
		if (!slot || t->imports[i].used < slot->used)
			slot = &t->imports[i];
	if (slot->used)
		bo_release(t, &slot->bo);	/* least recently used */

	slot->bo = (struct t2d_bo){ .handle = ph.handle };
	r = bo_map(t, &slot->bo, DRM_TEGRA_CHANNEL_MAP_READ);
	if (r) {
		struct drm_gem_close gc = { .handle = ph.handle };

		xioctl(t->fd, DRM_IOCTL_GEM_CLOSE, &gc);
		slot->used = 0;
		errno = -r;
		return NULL;
	}
	slot->used = t->tick;
	return &slot->bo;
}

/* Fixed point helpers, as the TRM describes the fields */
static uint32_t s_fix(double v, int frac, int mag_bits)
{
	uint32_t m = (uint32_t)((v < 0 ? -v : v) * (1 << frac) + 0.5);

	if (m >= 1u << mag_bits)
		m = (1u << mag_bits) - 1;
	return (v < 0 ? 1u << mag_bits : 0) | m;
}

struct csc {
	int yos;			/* added to Y before the matrix */
	double cyx, cur, cvr, cug, cvg, cub, cvb;
};

static const struct csc cscs[] = {
	/* FreeRDP's YUV2R/G/B: 403, -48/-120, 475 over 256 */
	[T2D_CSC_BT709_FULL] = { 0, 1.0, 0, 403 / 256.0, -48 / 256.0,
				 -120 / 256.0, 475 / 256.0, 0 },
	[T2D_CSC_BT601_LIMITED] = { -16, 1.1644, 0, 1.5960, -0.3918, -0.8130,
				    2.0172, 0 },
	[T2D_CSC_BT709_LIMITED] = { -16, 1.1644, 0, 1.7927, -0.2132, -0.5329,
				    2.1124, 0 },
};

static void csc_words(enum t2d_csc which, uint32_t w[3])
{
	const struct csc *c = &cscs[which];
	uint32_t cyx = (uint32_t)(c->cyx * 128 + 0.5) & 0xff;	/* 1.7 */

	/* CSCFIRST: YOS 31:24, CVR 21:12 (s2.7), CUB 9:0 (s2.7) */
	w[0] = ((uint32_t)c->yos & 0xff) << 24 | s_fix(c->cvr, 7, 9) << 12 |
	       s_fix(c->cub, 7, 9);
	/* CSCSECOND: CYX 31:24, CUR 21:12 (s2.7), CUG 8:0 (s1.7) */
	w[1] = cyx << 24 | s_fix(c->cur, 7, 9) << 12 | s_fix(c->cug, 7, 8);
	/* CSCTHIRD: CVB 25:16 (s2.7), CVG 8:0 (s1.7) */
	w[2] = s_fix(c->cvb, 7, 9) << 16 | s_fix(c->cvg, 7, 8);
}

/* DDA step, 6.12, as the TRM: (src - 1) / (dst - 1) */
static uint32_t dda_step(uint32_t src, uint32_t dst, int *filter)
{
	double s = dst > 1 ? (double)(src > 1 ? src - 1 : 1) / (dst - 1) : 1.0;

	*filter = s != 1.0;
	if (s < 1.0 / 4096) {
		s = 1.0 / 4096;
		*filter = 0;
	}
	if (s > 64.0 - 1.0 / 4096) {
		s = 64.0 - 1.0 / 4096;
		*filter = 0;
	}
	return (uint32_t)(s * 4096 + 0.5) & ((1 << 18) - 1);
}

struct job {
	uint32_t w[MAX_WORDS];
	struct drm_tegra_submit_buf b[MAX_RELOCS];
	unsigned int nw, nb;
};

static void push(struct job *j, uint32_t v)
{
	j->w[j->nw++] = v;
}

static void push_reloc(struct job *j, const struct t2d_bo *bo, uint32_t off,
		       int read_only)
{
	j->b[j->nb++] = (struct drm_tegra_submit_buf){
		.mapping = bo->mapping,
		.flags = read_only ? DRM_TEGRA_SUBMIT_BUF_READ_ONLY : 0,
		.reloc = { .target_offset = off, .gather_offset_words = j->nw },
	};
	push(j, 0xdeadbeef);	/* patched by the kernel */
}

static int submit(struct t2d *t, struct job *j, uint32_t *fence)
{
	struct drm_tegra_submit_cmd cmd = {
		.type = DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR,
		.gather_uptr = { .words = j->nw },
	};
	struct drm_tegra_channel_submit s = {
		.context = t->context,
		.num_bufs = j->nb,
		.num_cmds = 1,
		.gather_data_words = j->nw,
		.bufs_ptr = (uintptr_t)j->b,
		.cmds_ptr = (uintptr_t)&cmd,
		.gather_data_ptr = (uintptr_t)j->w,
		.syncpt = { .id = t->syncpt, .increments = 1 },
	};
	int r;

	if (!t->read_only)
		for (unsigned int i = 0; i < j->nb; i++)
			j->b[i].flags &= ~DRM_TEGRA_SUBMIT_BUF_READ_ONLY;
	r = xioctl(t->fd, DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &s);
	if (r == -EINVAL && t->read_only) {
		/* kernels before READ_ONLY refuse the flag */
		t->read_only = 0;
		return submit(t, j, fence);
	}
	if (!r)
		*fence = s.syncpt.value;
	return r;
}

int t2d_yuv420_to_rgb(struct t2d *t, const struct t2d_yuv *src,
		      enum t2d_csc csc, const struct t2d_rgb *dst,
		      uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
		      uint32_t *fence)
{
	uint32_t c[3], hstep, vstep, controlsb, dst_off;
	struct job j = { .nw = 0 };
	int hfen, vfen;

	if (!dw || !dh || dx + dw > dst->width || dy + dh > dst->height ||
	    src->width < 2 || src->height < 2 || (src->offset[1] & 15) ||
	    (src->offset[2] & 15))
		return -EINVAL;

	csc_words(csc, c);
	hstep = dda_step(src->width, dw, &hfen);
	vstep = dda_step(src->height, dh, &vfen);
	/* HFTYPE 7 disables the horizontal filter, 0 is pure interpolation */
	controlsb = (hfen ? 0u : 7u) << 20 | (vfen ? 1u : 0u) << 18 |
		    3u << 8 /* UVST: G2UVSTRIDE */ | 1u << 5 /* IMODE planar */;
	dst_off = dy * dst->pitch + dx * 4;

	push(&j, OP_SETCL(0, HOST1X_CLASS_GR2D_SB, 0));
	/* TRIGGER, CMDSEL, VDDA, VDDAINI, HDDA, HDDAINILS */
	push(&j, OP_MASK(0x009, 0xf09));
	push(&j, 0x38);		/* start on the write to DSTSIZE */
	push(&j, 1);		/* CMDSEL: StretchBLT */
	push(&j, vstep);
	push(&j, 0);
	push(&j, hstep);
	push(&j, 0);
	/* VBA/UBA SB surface bases */
	push(&j, OP_MASK(0x04b, 0x3));
	push_reloc(&j, src->bo[2], src->offset[2], 1);
	push_reloc(&j, src->bo[1], src->offset[1], 1);
	/* CSCFIRST..THIRD, UBA, VBA, SBFORMAT, CONTROLSB, -SECOND, -MAIN */
	push(&j, OP_MASK(0x015, 0x7e7));
	push(&j, c[0]);
	push(&j, c[1]);
	push(&j, c[2]);
	push_reloc(&j, src->bo[1], src->offset[1], 1);
	push_reloc(&j, src->bo[2], src->offset[2], 1);
	push(&j, G2_FMT_B8G8R8A8 << 8 | G2_FMT_YUV_OB);
	push(&j, controlsb);
	push(&j, 0);
	/* DSTDIR, SRCDIR, DSTCD 32 bpp */
	push(&j, 1u << 28 | 1u << 27 | 2u << 16);
	/* UVSTRIDE, TILEMODE, SRCBA_SB_SURFBASE, DSTBA_SB_SURFBASE */
	push(&j, OP_MASK(0x044, 0x35));
	push(&j, src->pitch[1]);
	push(&j, 0);		/* all linear */
	push_reloc(&j, src->bo[0], src->offset[0], 1);
	push_reloc(&j, &dst->bo, dst_off, 0);
	/* DSTBA, DSTST, SRCBA, SRCST, SRCSIZE, DSTSIZE (the trigger) */
	push(&j, OP_MASK(0x02b, 0x3149));
	push_reloc(&j, &dst->bo, dst_off, 0);
	push(&j, dst->pitch);
	push_reloc(&j, src->bo[0], src->offset[0], 1);
	push(&j, src->pitch[0]);
	push(&j, (src->height - 1) << 16 | src->width);
	push(&j, (dh - 1) << 16 | dw);
	/* the job's end */
	push(&j, OP_NONINCR(0x000, 1));
	push(&j, SYNC_COND_OP_DONE << 8 | t->syncpt);

	return submit(t, &j, fence);
}

int t2d_rgb_copy(struct t2d *t, const struct t2d_rgb *src,
		 const struct t2d_rgb *dst, uint32_t *fence)
{
	struct job j = { .nw = 0 };

	if (src->width != dst->width || src->height != dst->height)
		return -EINVAL;

	/* the same stretch blit, RGB in: no CSC, no filters, 1:1 */
	push(&j, OP_SETCL(0, HOST1X_CLASS_GR2D_SB, 0));
	push(&j, OP_MASK(0x009, 0xf09));
	push(&j, 0x38);
	push(&j, 1);
	push(&j, 1u << 12);
	push(&j, 0);
	push(&j, 1u << 12);
	push(&j, 0);
	/* SBFORMAT, CONTROLSB, CONTROLSECOND, CONTROLMAIN */
	push(&j, OP_MASK(0x01c, 0xf));
	push(&j, G2_FMT_B8G8R8A8 << 8 | G2_FMT_B8G8R8A8);
	push(&j, 7u << 20 | 1u << 19);	/* HFTYPE off, DISCSC */
	push(&j, 0);
	push(&j, 1u << 28 | 1u << 27 | 2u << 16);
	/* TILEMODE, SRCBA_SB_SURFBASE, DSTBA_SB_SURFBASE */
	push(&j, OP_MASK(0x046, 0xd));
	push(&j, 0);
	push_reloc(&j, &src->bo, 0, 1);
	push_reloc(&j, &dst->bo, 0, 0);
	push(&j, OP_MASK(0x02b, 0x3149));
	push_reloc(&j, &dst->bo, 0, 0);
	push(&j, dst->pitch);
	push_reloc(&j, &src->bo, 0, 1);
	push(&j, src->pitch);
	push(&j, (src->height - 1) << 16 | src->width);
	push(&j, (dst->height - 1) << 16 | dst->width);
	push(&j, OP_NONINCR(0x000, 1));
	push(&j, SYNC_COND_OP_DONE << 8 | t->syncpt);

	return submit(t, &j, fence);
}

int t2d_rgb_blit(struct t2d *t, const struct t2d_rgb *src, uint32_t sx,
		 uint32_t sy, const struct t2d_rgb *dst, uint32_t dx, uint32_t dy,
		 uint32_t w, uint32_t h, uint32_t *fence)
{
	struct job j = { .nw = 0 };

	if (!w || !h || sx + w > src->width || sy + h > src->height ||
	    dx + w > dst->width || dy + h > dst->height)
		return -EINVAL;

	/*
	 * The plain BitBLT, as libvdpau-tegra's host1x_gr2d_blit(): unlike the
	 * stretch blit it takes start points, so rectangles need no alignment.
	 */
	push(&j, OP_SETCL(0, HOST1X_CLASS_GR2D, 0));
	push(&j, OP_MASK(0x009, 0x9));
	push(&j, 0x3a);		/* start on the write to DSTPS */
	push(&j, 0);		/* CMDSEL: 2D */
	/* CONTROLSECOND, CONTROLMAIN (same depth source, 32 bpp), ROPFADE */
	push(&j, OP_MASK(0x01e, 0x7));
	push(&j, 0);
	push(&j, 1u << 20 | 2u << 16);
	push(&j, 0xcc);		/* SRCCOPY */
	push(&j, OP_NONINCR(0x046, 1));
	push(&j, 0);		/* TILEMODE: linear */
	/* DSTBA, DSTST, SRCBA, SRCST, SRCSIZE, DSTSIZE, SRCPS, DSTPS */
	push(&j, OP_MASK(0x02b, 0xf149));
	push_reloc(&j, &dst->bo, 0, 0);
	push(&j, dst->pitch);
	push_reloc(&j, &src->bo, 0, 1);
	push(&j, src->pitch);
	push(&j, h << 16 | w);
	push(&j, h << 16 | w);
	push(&j, sy << 16 | sx);
	push(&j, dy << 16 | dx);
	push(&j, OP_NONINCR(0x000, 1));
	push(&j, SYNC_COND_OP_DONE << 8 | t->syncpt);

	return submit(t, &j, fence);
}

int t2d_wait(struct t2d *t, uint32_t fence, int timeout_ms)
{
	struct drm_tegra_syncpoint_wait w = { .id = t->syncpt, .threshold = fence };
	struct timespec now;
	int r;

	clock_gettime(CLOCK_MONOTONIC, &now);
	w.timeout_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec +
		       (int64_t)timeout_ms * 1000000;
	r = xioctl(t->fd, DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, &w);
	/* host1x reports a timeout as EAGAIN */
	return r == -EAGAIN ? -ETIMEDOUT : r;
}
