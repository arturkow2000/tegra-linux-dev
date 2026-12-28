// SPDX-License-Identifier: GPL-2.0-only
/*
 * spoll SECS ID...: polls host1x syncpoints for SECS seconds and prints every
 * change, "CLOCK_MONOTONIC seconds id value", to time the increments within a
 * job (with Tegra DRM's legacy UAPI, CONFIG_DRM_TEGRA_STAGING). Reads the
 * hardware through a wait that doesn't: SYNCPT_READ gives the value the
 * kernel last saw, which only its own waits and jobs update.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>

#include <drm/tegra_drm.h>

#define MAX_CHANGES (1 << 20)

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	struct drm_tegra_syncpt_wait args = { 0 };
	static double t[MAX_CHANGES];
	static uint32_t v[MAX_CHANGES], id[MAX_CHANGES];
	uint32_t last[8];
	int fd, n = 0, ids, i;
	double end;

	if (argc < 3 || argc > 10) {
		fprintf(stderr, "usage: spoll SECS ID...\n");
		return 1;
	}
	ids = argc - 2;
	fd = open("/dev/dri/renderD128", O_RDWR);
	for (i = 0; i < ids; i++) {
		args.id = atoi(argv[2 + i]);
		if (fd < 0 || (ioctl(fd, DRM_IOCTL_TEGRA_SYNCPT_WAIT, &args) &&
				errno != EAGAIN)) {
			perror("syncpt wait");
			return 1;
		}
		last[i] = args.value;
	}
	end = now() + atof(argv[1]);
	while (n < MAX_CHANGES) {
		double ts = now();

		if (ts > end)
			break;
		for (i = 0; i < ids && n < MAX_CHANGES; i++) {
			args.id = atoi(argv[2 + i]);
			ioctl(fd, DRM_IOCTL_TEGRA_SYNCPT_WAIT, &args);
			if (args.value != last[i]) {
				t[n] = ts;
				id[n] = args.id;
				v[n++] = args.value;
				last[i] = args.value;
			}
		}
	}
	for (i = 0; i < n; i++)
		printf("%.6f %u %u\n", t[i], id[i], v[i]);
	return 0;
}
