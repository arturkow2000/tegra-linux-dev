// SPDX-License-Identifier: GPL-2.0-only
/*
 * wcbench [SIZE_MB]: CPU bandwidth of a Tegra DRM GEM mapping, which is
 * write-combined, against malloc()ed (cached) memory: sequential reads,
 * memcpy in and out, and 4 byte writes at a 64 byte stride (scattered, like
 * texture tiling).
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm/tegra_drm.h>

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint32_t sink;

static void bench(const char *what, uint8_t *mem, uint8_t *other, size_t size)
{
	const uint32_t *w = (const uint32_t *)mem;
	double t;
	uint32_t sum = 0;
	size_t i;
	int r;

	t = now();
	for (r = 0; r < 4; r++)
		for (i = 0; i < size / 4; i++)
			sum += w[i];
	sink += sum;
	printf("%-6s read   %7.1f MB/s\n", what, 4 * size / (now() - t) / 1e6);

	t = now();
	for (r = 0; r < 4; r++)
		memcpy(other, mem, size);
	printf("%-6s copy-out %5.1f MB/s\n", what, 4 * size / (now() - t) / 1e6);

	t = now();
	for (r = 0; r < 4; r++)
		memcpy(mem, other, size);
	printf("%-6s copy-in %6.1f MB/s\n", what, 4 * size / (now() - t) / 1e6);

	t = now();
	for (r = 0; r < 4; r++)
		for (i = 0; i < size; i += 64)
			*(volatile uint32_t *)(mem + ((i * 17) % size & ~3u)) = i;
	printf("%-6s scatter %6.1f Mwrites/s\n", what,
	       4.0 * size / 64 / (now() - t) / 1e6);
}

int main(int argc, char **argv)
{
	size_t size = (argc > 1 ? atoi(argv[1]) : 4) << 20;
	struct drm_tegra_gem_create create = { .size = size };
	struct drm_tegra_gem_mmap map = { 0 };
	uint8_t *gem, *heap, *other;
	int fd;

	fd = open("/dev/dri/renderD128", O_RDWR);
	if (fd < 0 || ioctl(fd, DRM_IOCTL_TEGRA_GEM_CREATE, &create)) {
		perror("tegra gem create");
		return 1;
	}
	map.handle = create.handle;
	if (ioctl(fd, DRM_IOCTL_TEGRA_GEM_MMAP, &map)) {
		perror("tegra gem mmap");
		return 1;
	}
	gem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		   map.offset);
	heap = malloc(size);
	other = malloc(size);
	if (gem == MAP_FAILED || !heap || !other) {
		perror("mmap/malloc");
		return 1;
	}
	memset(gem, 1, size);
	memset(heap, 1, size);
	memset(other, 1, size);
	bench("gem", gem, other, size);
	bench("cached", heap, other, size);
	return 0;
}
