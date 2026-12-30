/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Virtual syncpoints of Tegra DRM: more of them than hardware syncpoints,
 * incremented by gr2d jobs, from the CPU while unbound, and waited for by a
 * job in its stream until the CPU increments them.
 *
 * Static, nolibc: see the nvhost-test recipe. Run as a user with the render
 * node, with the device given, e.g. vsyncpt_test /dev/dri/renderD128.
 */
#include <drm/drm.h>
#include <drm/tegra_drm.h>

#define NUM 48
#define ROUNDS 4

static int fails;

#define CHECK(cond, ...)                                                  \
	do {                                                              \
		if (!(cond)) {                                            \
			printf("FAIL %s:%d: ", __func__, __LINE__);       \
			printf(__VA_ARGS__);                              \
			printf("\n");                                     \
			fails++;                                          \
		}                                                         \
	} while (0)

static int drm;
static __u32 context;

/* INCR_SYNCPT of id, IMMEDIATE, in the job's class */
static __u32 imm_incr(__u32 id)
{
	return 4u << 28 | id;
}

static int submit(__u32 syncpt, __u32 *words, __u32 n, __u32 incrs,
		  __u32 *value)
{
	struct drm_tegra_submit_cmd cmd = {
		.type = DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR,
		.gather_uptr = { .words = n },
	};
	struct drm_tegra_channel_submit args = {
		.context = context,
		.num_cmds = 1,
		.gather_data_words = n,
		.cmds_ptr = (__u64)(unsigned long)&cmd,
		.gather_data_ptr = (__u64)(unsigned long)words,
		.syncpt = { .id = syncpt, .increments = incrs },
	};
	int r;

	r = ioctl(drm, DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &args);
	if (r)
		return -errno;
	*value = args.syncpt.value;
	return 0;
}

static int wait_for(__u32 id, __u32 thresh, __s64 timeout_ms, __u32 *value)
{
	struct drm_tegra_syncpt_wait w = {
		.id = id,
		.thresh = thresh,
		.timeout = timeout_ms < 0 ? 0xffffffff : timeout_ms,
	};
	int r;

	r = ioctl(drm, DRM_IOCTL_TEGRA_SYNCPT_WAIT, &w);
	if (value)
		*value = w.value;
	return r ? -errno : 0;
}

static __u32 read_value(__u32 id)
{
	struct drm_tegra_syncpt_read r = { .id = id };

	if (ioctl(drm, DRM_IOCTL_TEGRA_SYNCPT_READ, &r))
		CHECK(0, "read %u errno %d", id, errno);
	return r.value;
}

static int incr(__u32 id)
{
	struct drm_tegra_syncpt_incr i = { .id = id };

	return ioctl(drm, DRM_IOCTL_TEGRA_SYNCPT_INCR, &i) ? -errno : 0;
}

int main(int argc, char **argv)
{
	struct drm_tegra_channel_open co = { .host1x_class = 0x51 };
	struct drm_tegra_syncpoint_allocate bad = { .flags = 2 };
	__u32 ids[NUM], start[NUM], fence[NUM];
	__u32 words[8], value, a, b;
	int i, round, r, busy = 0;

	drm = open(argc > 1 ? argv[1] : "/dev/dri/renderD128", O_RDWR);
	if (drm < 0 || ioctl(drm, DRM_IOCTL_TEGRA_CHANNEL_OPEN, &co)) {
		printf("setup failed: drm %d errno %d\n", drm, errno);
		return 2;
	}
	context = co.context;

	CHECK(ioctl(drm, DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE, &bad) && errno == EINVAL,
	      "unknown flag accepted");

	for (i = 0; i < NUM; i++) {
		struct drm_tegra_syncpoint_allocate sa = {
			.flags = DRM_TEGRA_SYNCPOINT_VIRTUAL,
		};

		if (ioctl(drm, DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE, &sa)) {
			printf("allocate %d failed errno %d\n", i, errno);
			return 2;
		}
		ids[i] = sa.id;
		start[i] = read_value(sa.id);
		CHECK(sa.id >= 32, "virtual id %u", sa.id);
	}
	printf("allocated %d virtual syncpoints, %u..%u\n", NUM, ids[0], ids[NUM - 1]);

	/* each job increments its own, more than there are hardware ones */
	for (round = 1; round <= ROUNDS; round++) {
		for (i = 0; i < NUM; i++) {
			words[0] = imm_incr(ids[i]);
			r = submit(ids[i], words, 1, 1, &fence[i]);
			if (r == -EBUSY) {
				/* all bound ones pinned: let the earlier jobs finish */
				busy++;
				CHECK(!wait_for(ids[i ? i - 1 : 0], i ? fence[i - 1] : 0, 1000, NULL),
				      "wait before retry");
				r = submit(ids[i], words, 1, 1, &fence[i]);
			}
			CHECK(!r, "round %d submit %d (id %u): %d", round, i, ids[i], r);
		}
		for (i = 0; i < NUM; i++) {
			r = wait_for(ids[i], fence[i], 1000, &value);
			CHECK(!r && value == start[i] + round,
			      "round %d wait %u for %u: %d value %u, want %u", round,
			      ids[i], fence[i], r, value, start[i] + round);
		}
	}
	printf("%d rounds of %d jobs done, %d retries after EBUSY\n", ROUNDS, NUM, busy);

	/* the CPU's increments of ones without a hardware syncpoint now */
	for (i = 0; i < NUM; i++) {
		CHECK(!incr(ids[i]), "incr %u", ids[i]);
		value = read_value(ids[i]);
		CHECK(value == start[i] + ROUNDS + 1, "after incr %u: %u, want %u",
		      ids[i], value, start[i] + ROUNDS + 1);
	}

	/* a wait that isn't done times out, one that is returns at once */
	a = ids[0];
	value = read_value(a);
	r = wait_for(a, value + 1, 100, NULL);
	CHECK(r == -EAGAIN, "wait for the future: %d, want -EAGAIN", r);
	r = wait_for(a, value, 0, NULL);
	CHECK(!r, "wait for the present: %d", r);

	/*
	 * A job on a that waits in its stream for b to be incremented by the
	 * CPU, then increments a: the job holds b's hardware syncpoint.
	 */
	b = ids[NUM - 1];
	value = read_value(b);
	words[0] = 0x8u << 16 | 0x1 << 6 | 1;	/* SETCLASS host1x, WAIT_SYNCPT */
	words[1] = b << 24 | ((value + 1) & 0xffffff);
	words[2] = 0x51 << 6;			/* SETCLASS gr2d */
	words[3] = imm_incr(a);
	r = submit(a, words, 4, 1, &fence[0]);
	CHECK(!r, "submit of the waiting job: %d", r);
	r = wait_for(a, fence[0], 200, NULL);
	CHECK(r == -EAGAIN, "job ran before b was incremented: %d", r);
	CHECK(!incr(b), "incr b");
	r = wait_for(a, fence[0], 1000, NULL);
	CHECK(!r, "job didn't finish after b was incremented: %d", r);

	for (i = 0; i < NUM; i++) {
		struct drm_tegra_syncpoint_free sf = { .id = ids[i] };

		CHECK(!ioctl(drm, DRM_IOCTL_TEGRA_SYNCPOINT_FREE, &sf), "free %u", ids[i]);
	}

	printf("%s, %d failures\n", fails ? "FAIL" : "PASS", fails);
	return !!fails;
}
