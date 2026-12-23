/*
 * Turnip's DRM sync objects (tools/mesa/hakios-drm/hakios.drm.sync.c) on this machine: built against a kernel made up
 * here -- one ring of fences, in order, done when the test says so, refusing what HakiosGPU refuses (a submission of no
 * command buffers, one of more than 128) -- and driven the way Mesa's Vulkan runtime (vk_drm_syncobj.c) and Turnip's
 * msm backend (tu_knl_drm_msm.cc) drive it.
 *
 *   cc -O2 -Wall -I<a directory with a drm-uapi/drm.h> -Itools/mesa/hakios-drm tools/hkdrm_sync_test.c \
 *      tools/mesa/hakios-drm/hakios.drm.sync.c -lpthread -o hkdrm_sync_test && ./hkdrm_sync_test
 * (tools/hkdrm-sync-test.sh does that, with the few lines of Linux's drm.h the file needs.)
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "xf86drm.h"

#define SYNCOBJ_IN      0x08000000u
#define SYNCOBJ_OUT     0x04000000u
#define SYNCOBJ_RESET   0x00000001u

struct submit {                                 /* Linux's drm_msm_gem_submit */
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct submit_cmd {
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct submit_syncobj {
	uint32_t handle, flags;
	uint64_t point;
};

/* * * the kernel, made up: fences given in order, done up to k_done, k_lost lost in a recovery * * */

static pthread_mutex_t k_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t k_moved = PTHREAD_COND_INITIALIZER;
static uint32_t k_issued, k_done, k_lost, k_own;
static unsigned k_submits, k_waits;
static struct {
	uint32_t flags, nr_bos, nr_cmds;
	uint64_t cmds;
} k_seen[16];

int
hakios_drm_kernel_submit(void *data, unsigned long size)
{
	struct submit *s = data;

	if (size < sizeof(*s) || s->nr_cmds == 0 || s->nr_cmds > 128 || s->nr_bos == 0) {
		return EINVAL;                  /* as HakiosGPU */
	}
	pthread_mutex_lock(&k_lock);
	if (k_submits < 16) {
		k_seen[k_submits].flags = s->flags;
		k_seen[k_submits].nr_bos = s->nr_bos;
		k_seen[k_submits].nr_cmds = s->nr_cmds;
		k_seen[k_submits].cmds = s->cmds;
	}
	k_submits++;
	s->fence = ++k_issued;
	k_own = s->fence;
	pthread_mutex_unlock(&k_lock);
	return 0;
}

uint32_t
hakios_drm_last_fence(void)
{
	uint32_t f;

	pthread_mutex_lock(&k_lock);
	f = k_own;
	pthread_mutex_unlock(&k_lock);
	return f;
}

int
hakios_drm_kernel_wait(uint32_t fence, uint64_t ns)
{
	struct timespec t;
	int error = 0;

	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_sec += (time_t)(ns / 1000000000u);
	t.tv_nsec += (long)(ns % 1000000000u);
	if (t.tv_nsec >= 1000000000) {
		t.tv_sec++;
		t.tv_nsec -= 1000000000;
	}
	pthread_mutex_lock(&k_lock);
	k_waits++;
	if ((int32_t)(fence - k_issued) > 0) {
		pthread_mutex_unlock(&k_lock);
		return EINVAL;                  /* a fence not given out yet */
	}
	while ((int32_t)(fence - k_done) > 0 && error == 0) {
		if (pthread_cond_timedwait(&k_moved, &k_lock, &t) == ETIMEDOUT) {
			error = ETIMEDOUT;
		}
	}
	if (error == 0 && fence == k_lost && fence != 0) {
		error = EIO;
	}
	pthread_mutex_unlock(&k_lock);
	return error;
}

static void
complete(uint32_t upto)
{
	pthread_mutex_lock(&k_lock);
	k_done = upto;
	pthread_cond_broadcast(&k_moved);
	pthread_mutex_unlock(&k_lock);
}

/* * * the test * * */

static int failures;

#define CHECK(what) do { if (!(what)) { printf("FAIL line %d: %s\n", __LINE__, #what); failures++; } } while (0)

static int64_t
now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* Mesa's deadline: absolute CLOCK_MONOTONIC */
static int64_t
in_ms(int ms)
{
	return now_ns() + (int64_t)ms * 1000000;
}

static uint32_t
make(uint32_t flags)
{
	uint32_t h = 0;

	CHECK(drmSyncobjCreate(-1, flags, &h) == 0 && h != 0);
	return h;
}

static int
wait1(uint32_t h, int ms, unsigned flags)
{
	return drmSyncobjWait(-1, &h, 1, in_ms(ms), flags, NULL);
}

static struct submit_cmd cmds[300];
static uint32_t bos[4];

/* a submission as msm_queue_submit makes it: n command buffers (0: none, and no buffers), what it waits for and signals */
static int
submit(unsigned n, const uint32_t *in, unsigned nin, uint32_t in_flags, const uint32_t *out, unsigned nout, uint32_t *fence)
{
	struct submit_syncobj ins[8], outs[8];
	struct submit s = {
		.flags = 0x1 | (nin ? SYNCOBJ_IN : 0) | (nout ? SYNCOBJ_OUT : 0) | 0x80000000u,
		.nr_bos = n ? 4 : 0,
		.nr_cmds = n,
		.bos = (uint64_t)(uintptr_t)bos,
		.cmds = (uint64_t)(uintptr_t)cmds,
		.in_syncobjs = (uint64_t)(uintptr_t)ins,
		.out_syncobjs = (uint64_t)(uintptr_t)outs,
		.nr_in_syncobjs = nin,
		.nr_out_syncobjs = nout,
		.syncobj_stride = sizeof(struct submit_syncobj),
		.fence = 0xdeadbeef,
	};
	int r;

	for (unsigned i = 0; i < nin; i++) {
		ins[i] = (struct submit_syncobj){ .handle = in[i], .flags = in_flags };
	}
	for (unsigned i = 0; i < nout; i++) {
		outs[i] = (struct submit_syncobj){ .handle = out[i] };
	}
	/* (as Turnip calls it: drmCommandWriteRead(DRM_MSM_GEM_SUBMIT) -> hakios_drm_sync_submit) */
	r = hakios_drm_sync_submit(&s, sizeof(s));
	if (fence != NULL) {
		*fence = s.fence;
	}
	return r;
}

static uint32_t waiter_handle;
static int waiter_result = 1;

static void *
waiter(void *unused)
{
	(void)unused;
	waiter_result = drmSyncobjWait(-1, &waiter_handle, 1, in_ms(3000),
	    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL);
	return NULL;
}

int
main(void)
{
	uint32_t a, b, c, d, f, g, h, fence, first = 99, pair[2];
	unsigned submits, waits;
	int64_t began;
	int fd;

	/* a submission of nothing before anything was given: no kernel call, nothing to wait for */
	a = make(0);
	CHECK(submit(0, NULL, 0, 0, &a, 1, &fence) == 0 && fence == 0 && k_submits == 0);
	CHECK(wait1(a, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0);
	CHECK(drmSyncobjDestroy(-1, a) == 0);

	/* vk_drm_syncobj_get_type's probe */
	a = make(DRM_SYNCOBJ_CREATE_SIGNALED);
	CHECK(wait1(a, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0);
	CHECK(drmSyncobjDestroy(-1, a) == 0);
	CHECK(drmSyncobjDestroy(-1, a) == -EINVAL);

	/* nothing to wait for: EINVAL, or with WAIT_FOR_SUBMIT a wait that runs out (ETIME, as Linux's) */
	a = make(0);
	CHECK(wait1(a, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == -EINVAL && errno == EINVAL);
	began = now_ns();
	CHECK(wait1(a, 50, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) == -ETIME &&
	    errno == ETIME);
	CHECK(now_ns() - began >= 45000000);

	/* a submission that signals a: the kernel gets it without sync objects; a is done when its fence is */
	CHECK(submit(1, NULL, 0, 0, &a, 1, &fence) == 0 && fence == 1 && k_submits == 1);
	CHECK(k_seen[0].nr_cmds == 1 && k_seen[0].nr_bos == 4 && !(k_seen[0].flags & (SYNCOBJ_IN | SYNCOBJ_OUT)));
	CHECK(wait1(a, 30, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == -ETIME && errno == ETIME);
	complete(1);
	CHECK(wait1(a, 30, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0);
	waits = k_waits;
	CHECK(wait1(a, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0 && k_waits == waits);   /* (signaled now: no kernel call) */

	/* ALL waits for the last, ANY for the first, and says which */
	b = make(0);
	c = make(0);
	CHECK(submit(1, NULL, 0, 0, &b, 1, &fence) == 0 && fence == 2);
	CHECK(submit(1, NULL, 0, 0, &c, 1, &fence) == 0 && fence == 3);
	complete(2);
	pair[0] = c;
	pair[1] = b;
	CHECK(drmSyncobjWait(-1, pair, 2, in_ms(0), 0, &first) == 0 && first == 1);
	CHECK(drmSyncobjWait(-1, pair, 2, in_ms(20), DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == -ETIME);
	complete(3);
	CHECK(drmSyncobjWait(-1, pair, 2, in_ms(20), DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0);

	/* a submission of nothing: no kernel call, the fence of the last one */
	d = make(0);
	submits = k_submits;
	CHECK(submit(0, &c, 1, 0, &d, 1, &fence) == 0 && fence == 3 && k_submits == submits);
	CHECK(wait1(d, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0);

	/* 300 command buffers: 128, 128 and 44, each with every buffer; the fence is the last part's */
	submits = k_submits;
	CHECK(submit(300, NULL, 0, 0, &d, 1, &fence) == 0 && k_submits == submits + 3 && fence == 6);
	CHECK(k_seen[submits].nr_cmds == 128 && k_seen[submits + 1].nr_cmds == 128 && k_seen[submits + 2].nr_cmds == 44);
	CHECK(k_seen[submits].cmds == (uint64_t)(uintptr_t)&cmds[0] &&
	    k_seen[submits + 1].cmds == (uint64_t)(uintptr_t)&cmds[128] &&
	    k_seen[submits + 2].cmds == (uint64_t)(uintptr_t)&cmds[256]);
	CHECK(k_seen[submits + 2].nr_bos == 4);
	complete(5);
	CHECK(wait1(d, 20, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == -ETIME);
	complete(6);
	CHECK(wait1(d, 20, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0);

	/* waiting (on the GPU) for an object with nothing to wait for: refused before the kernel, as Linux's msm does */
	f = make(0);
	submits = k_submits;
	CHECK(submit(1, &f, 1, 0, NULL, 0, NULL) == EINVAL && errno == EINVAL && k_submits == submits);
	/* ... an object waited for with MSM_SUBMIT_SYNCOBJ_RESET is reset after */
	CHECK(drmSyncobjSignal(-1, &f, 1) == 0);
	CHECK(submit(1, &f, 1, SYNCOBJ_RESET, NULL, 0, NULL) == 0);
	CHECK(wait1(f, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == -EINVAL);
	complete(k_issued);

	/* WAIT_FOR_SUBMIT: a wait that begins before the submission that signals it */
	{
		pthread_t t;

		waiter_handle = make(0);
		pthread_create(&t, NULL, waiter, NULL);
		usleep(50000);
		CHECK(waiter_result == 1);
		CHECK(submit(1, NULL, 0, 0, &waiter_handle, 1, &fence) == 0);
		usleep(20000);
		CHECK(waiter_result == 1);
		complete(fence);
		pthread_join(t, NULL);
		CHECK(waiter_result == 0);
	}

	/* the processor's signal and reset; no timelines */
	g = make(0);
	CHECK(drmSyncobjSignal(-1, &g, 1) == 0 && wait1(g, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0);
	CHECK(drmSyncobjReset(-1, &g, 1) == 0 && wait1(g, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == -EINVAL);
	{
		uint64_t point = 5, zero = 0;

		CHECK(drmSyncobjTimelineSignal(-1, &g, &point, 1) == -EINVAL);
		CHECK(drmSyncobjTimelineSignal(-1, &g, &zero, 1) == 0 && wait1(g, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0);
		CHECK(drmSyncobjQuery(-1, &g, &point, 1) == -EINVAL);
		/* (VK_SYNC_WAIT_PENDING's timeline wait: given a fence is enough) */
		h = make(0);
		CHECK(drmSyncobjTimelineWait(-1, &h, &zero, 1, in_ms(0), DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
		    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, NULL) == -ETIME);
		CHECK(submit(1, NULL, 0, 0, &h, 1, &fence) == 0);
		CHECK(drmSyncobjTimelineWait(-1, &h, &zero, 1, in_ms(0), DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL |
		    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, NULL) == 0);
		CHECK(wait1(h, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == -ETIME);
		complete(fence);
	}

	/* sync files: none while there is nothing to wait for; an import takes what the export had */
	a = make(0);
	CHECK(drmSyncobjExportSyncFile(-1, a, &fd) == -EINVAL);
	CHECK(submit(1, NULL, 0, 0, &a, 1, &fence) == 0);
	CHECK(drmSyncobjExportSyncFile(-1, a, &fd) == 0 && fd >= 0);
	b = make(0);
	CHECK(drmSyncobjImportSyncFile(-1, b, fd) == 0);
	close(fd);
	CHECK(wait1(b, 20, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == -ETIME);
	complete(fence);
	CHECK(wait1(b, 20, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0);
	CHECK(drmSyncobjImportSyncFile(-1, b, 12345) == -EINVAL);

	/* a fence lost when the GPU was brought back: EIO */
	c = make(0);
	CHECK(submit(1, NULL, 0, 0, &c, 1, &fence) == 0);
	k_lost = fence;
	complete(fence);
	CHECK(wait1(c, 20, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == -EIO && errno == EIO);

	/* an object that is not there */
	CHECK(wait1(7777, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == -ENOENT);
	CHECK(submit(1, NULL, 0, 0, (uint32_t[]){ 7777 }, 1, NULL) == ENOENT);

	printf("hkdrm_sync_test: %s (%u kernel submissions, %u kernel waits)\n", failures ? "FAILED" : "all passed",
	    k_submits, k_waits);
	return failures != 0;
}
