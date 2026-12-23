/*
 * DRM sync objects for Turnip, Mesa's Vulkan driver (an experiment, off by default: tools/mk-mesa-metal.sh TURNIP=1),
 * made in this process. HakiosGPU (iokit/Kernel/hakios.gpu.cpp) has none -- a submission's in_syncobjs and
 * out_syncobjs are not even read -- and Turnip's msm backend cannot do without them: every VkFence and binary
 * VkSemaphore is one (Mesa's vk_drm_syncobj.c), and so is every point of the timelines Turnip emulates
 * (tu_timeline_sync, tu_knl_drm.cc). Built into Turnip alone, with hakios.drm.c and HAKIOS_DRM_TURNIP
 * (src/freedreno/vulkan/meson.build, tools/mesa/turnip/turnip-darwin.patch); freedreno's Gallium driver keeps
 * hakios.drm.c's ENOSYS answers and never reaches anything here.
 *
 * What makes it small: the kernel has ONE ring for every process, run in order, and its fences are that ring's numbers.
 * A submission is done only after every submission before it. So
 *   - a sync object is RESET (nothing to wait for yet), SIGNALED, or FENCE n: done when the kernel's fence n is;
 *   - a GPU wait (a submission's in_syncobjs) is kept by the order alone: what it waits for has a fence, which is ahead
 *     of the new submission in the ring, or is signaled already. Nothing to do -- except refusing a RESET one, as
 *     Linux's msm does (EINVAL);
 *   - a submission's out_syncobjs become FENCE (its fence) once the kernel has taken it;
 *   - waiting for ALL of several is waiting for the largest of their fences, for ANY of them the smallest.
 * Linux's behaviour is kept where Mesa looks at it: a wait that runs out of time fails with ETIME (not ETIMEDOUT);
 * WAIT_FOR_SUBMIT waits for a RESET object to be given a fence or a signal rather than failing; exporting a sync file
 * fails while there is nothing to wait for (vk_drm_syncobj.c's WAIT_PENDING spins on that). No timelines: drmGetCap()
 * says 0, and Turnip then emulates its timeline semaphores itself.
 *
 * And two limits of the kernel's met here. A submission with no command buffers (Turnip's fence- or semaphore-only
 * vkQueueSubmit) is refused by the kernel: it is answered here, with the fence of this process's last submission
 * (everything before it is done when that is). One with more than SUBMIT_CMDS command buffers is given to the kernel in
 * parts, each with the whole list of buffers; its fence is the last part's.
 *
 * The approach -- sync objects kept in user space over the kernel's in-order fences, an empty submission answered with
 * the last fence, long submissions in parts -- is the one UniXNU's turnip-darwin-kmd.patch (BSD-2-Clause-Patent) takes
 * in its own darwin backend; the code here is this repository's, over the msm interface Turnip already speaks.
 *
 * Deadlines are Mesa's: absolute nanoseconds of CLOCK_MONOTONIC (os_time_get_nano). The kernel's own clock is
 * another (hakios_drm_kernel_wait() in hakios.drm.c converts), so only the time left is ever handed on.
 *
 * The parts that are not the kernel's call are tried on the PC: tools/hkdrm-sync-test.sh (tools/hkdrm_sync_test.c,
 * a ring of fences of its own in place of the kernel).
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "xf86drm.h"

#define SYNC_OBJECTS            8192            /* alive at once; one more is ENOMEM */
#define SYNC_FILES              64              /* exported sync files remembered for an import */
#define SUBMIT_CMDS             128             /* command buffers the kernel takes at once (hakios.gpu.cpp GPU_SUBMIT_CMDS) */
#define WAIT_SLICE_NS           1000000000ull   /* the longest single wait: the kernel's patience is its own */

/* Linux's include/uapi/drm/msm_drm.h, what a submission says about sync objects */
#define MSM_SUBMIT_SYNCOBJ_IN   0x08000000u
#define MSM_SUBMIT_SYNCOBJ_OUT  0x04000000u
#define MSM_SUBMIT_SYNCOBJ_RESET 0x00000001u    /* (an in_syncobjs entry's flag: reset once waited for) */

struct sync_submit {                            /* drm_msm_gem_submit */
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct sync_submit_cmd {                        /* drm_msm_gem_submit_cmd */
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct sync_submit_syncobj {                    /* drm_msm_gem_submit_syncobj */
	uint32_t handle, flags;
	uint64_t point;
};

enum { SYNC_FREE, SYNC_RESET, SYNC_SIGNALED, SYNC_FENCE };

struct sync_object {
	uint8_t state;
	uint32_t fence;                         /* SYNC_FENCE: done when the kernel's fence is */
};
struct sync_file {
	int fd;
	uint8_t state;
	uint32_t fence;
};

static struct sync_object sync_objects[SYNC_OBJECTS];  /* handle h is sync_objects[h - 1]; 0 is no handle */
static uint32_t sync_next;                              /* where to look for a free one first */
static struct sync_file sync_files[SYNC_FILES];
static uint32_t sync_files_made;
static pthread_mutex_t sync_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sync_moved = PTHREAD_COND_INITIALIZER;    /* an object was given a fence, a signal or a state */
static pthread_mutex_t sync_submit_lock = PTHREAD_MUTEX_INITIALIZER;    /* this process's submissions, one at a time */

static int
fail(int error)
{
	errno = error;
	return -error;
}

/* fence a comes after fence b (the kernel's numbers wrap) */
static bool
later(uint32_t a, uint32_t b)
{
	return (int32_t)(a - b) > 0;
}

/* (sync_lock held) */
static struct sync_object *
object(uint32_t handle)
{
	if (handle == 0 || handle > SYNC_OBJECTS || sync_objects[handle - 1].state == SYNC_FREE) {
		return NULL;
	}
	return &sync_objects[handle - 1];
}

/* Mesa's clock: CLOCK_MONOTONIC, in nanoseconds */
static int64_t
now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* (sync_lock held) until an object moves, or ns nanoseconds at most */
static void
sleep_moved(uint64_t ns)
{
	struct timespec t;

	if (ns > WAIT_SLICE_NS) {
		ns = WAIT_SLICE_NS;
	}
#ifdef __APPLE__
	/* (a condition variable goes by the date here, and there is no pthread_condattr_setclock: the time left) */
	t.tv_sec = (time_t)(ns / 1000000000u);
	t.tv_nsec = (long)(ns % 1000000000u);
	pthread_cond_timedwait_relative_np(&sync_moved, &sync_lock, &t);
#else
	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_sec += (time_t)(ns / 1000000000u);
	t.tv_nsec += (long)(ns % 1000000000u);
	if (t.tv_nsec >= 1000000000) {
		t.tv_sec++;
		t.tv_nsec -= 1000000000;
	}
	pthread_cond_timedwait(&sync_moved, &sync_lock, &t);
#endif
}

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	(void)fd;
	pthread_mutex_lock(&sync_lock);
	for (uint32_t n = 0; n < SYNC_OBJECTS; n++) {
		uint32_t i = (sync_next + n) % SYNC_OBJECTS;

		if (sync_objects[i].state == SYNC_FREE) {
			sync_objects[i].state = (flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? SYNC_SIGNALED : SYNC_RESET;
			sync_objects[i].fence = 0;
			sync_next = (i + 1) % SYNC_OBJECTS;     /* (a handle just given back is not given out again at once) */
			*handle = i + 1;
			pthread_mutex_unlock(&sync_lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&sync_lock);
	return fail(ENOMEM);
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
	struct sync_object *s;

	(void)fd;
	pthread_mutex_lock(&sync_lock);
	if ((s = object(handle)) == NULL) {
		pthread_mutex_unlock(&sync_lock);
		return fail(EINVAL);
	}
	s->state = SYNC_FREE;
	pthread_mutex_unlock(&sync_lock);
	return 0;
}

/* (sync_lock held) every handle there, or ENOENT as Linux answers an unknown one */
static int
all_there(const uint32_t *handles, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		if (object(handles[i]) == NULL) {
			return ENOENT;
		}
	}
	return 0;
}

static int
set_state(const uint32_t *handles, uint32_t count, uint8_t state)
{
	int error;

	pthread_mutex_lock(&sync_lock);
	if ((error = all_there(handles, count)) != 0) {
		pthread_mutex_unlock(&sync_lock);
		return fail(error);
	}
	for (uint32_t i = 0; i < count; i++) {
		struct sync_object *s = object(handles[i]);

		s->state = state;
		s->fence = 0;
	}
	pthread_cond_broadcast(&sync_moved);
	pthread_mutex_unlock(&sync_lock);
	return 0;
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count)
{
	(void)fd;
	return set_state(handles, count, SYNC_RESET);
}

int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
	(void)fd;
	return set_state(handles, handle_count, SYNC_SIGNALED);
}

/* (binary objects only: a point other than 0 is a timeline's, which there are none of) */
int
drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
	for (uint32_t i = 0; i < handle_count; i++) {
		if (points != NULL && points[i] != 0) {
			return fail(EINVAL);
		}
	}
	return drmSyncobjSignal(fd, handles, handle_count);
}

/* (a timeline's value: there are no timelines -- Mesa asks only where drmGetCap says there are) */
int
drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
	(void)fd;
	(void)handles;
	(void)points;
	(void)handle_count;
	return fail(EINVAL);
}

/*
 * The wait. ALL: every object signaled, or given a fence that is done; ANY: one of them. A RESET object fails the wait
 * (EINVAL), unless WAIT_FOR_SUBMIT: then it is waited for until it is given a fence or a signal. WAIT_AVAILABLE (only
 * Linux's timeline wait has it): an object given a fence counts as done already.
 */
static int
wait_objects(const uint32_t *handles, unsigned count, int64_t deadline, unsigned flags, uint32_t *first)
{
	bool all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
	bool available = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0;
	bool for_submit = available || (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) != 0;

	if (count == 0) {
		return fail(EINVAL);
	}
	for (;;) {
		unsigned unsubmitted = 0, fenced = 0, signaled = 0, found = 0;
		uint32_t need = 0;
		uint64_t slice;
		int64_t left;
		int error;

		pthread_mutex_lock(&sync_lock);
		for (unsigned i = 0; i < count; i++) {
			struct sync_object *s = object(handles[i]);

			if (s == NULL) {
				pthread_mutex_unlock(&sync_lock);
				return fail(ENOENT);
			}
			if (s->state == SYNC_RESET) {
				if (!for_submit) {
					pthread_mutex_unlock(&sync_lock);
					return fail(EINVAL);
				}
				unsubmitted++;
			} else if (s->state == SYNC_SIGNALED || available) {
				if (signaled++ == 0) {
					found = i;
				}
			} else if (fenced++ == 0 || (all ? later(s->fence, need) : later(need, s->fence))) {
				need = s->fence;        /* ALL: the last of them; ANY: the first */
			}
		}
		if (all ? unsubmitted == 0 && fenced == 0 : signaled != 0) {
			pthread_mutex_unlock(&sync_lock);
			if (first != NULL) {
				*first = all ? 0 : found;
			}
			return 0;
		}
		left = deadline - now_ns();
		if (left < 0) {
			left = 0;
		}
		if (fenced == 0 || (all && unsubmitted != 0)) {
			/* nothing to hand the kernel yet: until somebody submits or signals one */
			if (left == 0) {
				pthread_mutex_unlock(&sync_lock);
				return fail(ETIME);
			}
			sleep_moved((uint64_t)left);
			pthread_mutex_unlock(&sync_lock);
			continue;
		}
		pthread_mutex_unlock(&sync_lock);
		/* (ANY with one still to be given a fence, or a signal from the processor: looked at again soon) */
		slice = unsubmitted != 0 ? WAIT_SLICE_NS / 100 : WAIT_SLICE_NS;
		error = hakios_drm_kernel_wait(need, (uint64_t)left < slice ? (uint64_t)left : slice);
		if (error == ETIMEDOUT) {
			if (deadline - now_ns() <= 0) {
				return fail(ETIME);
			}
			continue;
		}
		if (error != 0) {
			return fail(error);     /* (EIO: lost when the hung GPU was brought back) */
		}
		/* that fence is done, and with it every one before it: the objects that had those are signaled now */
		pthread_mutex_lock(&sync_lock);
		for (unsigned i = 0; i < count; i++) {
			struct sync_object *s = object(handles[i]);

			if (s != NULL && s->state == SYNC_FENCE && !later(s->fence, need)) {
				s->state = SYNC_SIGNALED;
			}
		}
		pthread_mutex_unlock(&sync_lock);
	}
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
    uint32_t *first_signaled)
{
	(void)fd;
	return wait_objects(handles, num_handles, timeout_nsec, flags, first_signaled);
}

/* (binary objects: the points are 0 and not looked at) */
int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles, int64_t timeout_nsec,
    unsigned flags, uint32_t *first_signaled)
{
	(void)fd;
	(void)points;
	return wait_objects(handles, num_handles, timeout_nsec, flags, first_signaled);
}

/*
 * A sync file: a descriptor that means nothing (/dev/null), remembered with what the object had, for an import into
 * another object of this process (vk_drm_syncobj.c moves a shared semaphore's payload that way). Not across processes.
 * The last SYNC_FILES are remembered; a descriptor closed and its number given out again by a later export is that
 * export's -- the newest record of a number is the one looked at.
 */
int
drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
	struct sync_object *s;
	struct sync_file *f;
	int file;

	(void)fd;
	pthread_mutex_lock(&sync_lock);
	if ((s = object(handle)) == NULL) {
		pthread_mutex_unlock(&sync_lock);
		return fail(ENOENT);
	}
	if (s->state == SYNC_RESET) {
		pthread_mutex_unlock(&sync_lock);
		return fail(EINVAL);            /* nothing to wait for yet: Linux's answer too */
	}
	if ((file = open("/dev/null", O_RDONLY | O_CLOEXEC)) < 0) {
		int error = errno;

		pthread_mutex_unlock(&sync_lock);
		return fail(error);
	}
	f = &sync_files[sync_files_made++ % SYNC_FILES];
	f->fd = file;
	f->state = s->state;
	f->fence = s->fence;
	pthread_mutex_unlock(&sync_lock);
	*sync_file_fd = file;
	return 0;
}

int
drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
	struct sync_object *s;

	(void)fd;
	pthread_mutex_lock(&sync_lock);
	if ((s = object(handle)) == NULL) {
		pthread_mutex_unlock(&sync_lock);
		return fail(ENOENT);
	}
	for (uint32_t n = 0; n < SYNC_FILES && n < sync_files_made; n++) {
		const struct sync_file *f = &sync_files[(sync_files_made - 1 - n) % SYNC_FILES];

		if (f->fd == sync_file_fd) {
			s->state = f->state;
			s->fence = f->fence;
			pthread_cond_broadcast(&sync_moved);
			pthread_mutex_unlock(&sync_lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&sync_lock);
	return fail(EINVAL);
}

/* the entry i of a submission's sync objects (in Turnip's memory, as the kernel would read it) */
static const struct sync_submit_syncobj *
entry(uint64_t array, uint32_t stride, uint32_t i)
{
	return (const struct sync_submit_syncobj *)(uintptr_t)(array + (uint64_t)i * stride);
}

/*
 * A submission of Turnip's (Linux's struct drm_msm_gem_submit, msm_queue_submit in tu_knl_drm_msm.cc): 0, its fence
 * written into it, or an errno (in errno too: Turnip's message about it is "%m").
 */
int
hakios_drm_sync_submit(void *submit, unsigned long size)
{
	struct sync_submit req;
	uint32_t stride, fence = 0;
	bool in, out;
	int error = 0;

	if (size < sizeof(req)) {
		return hakios_drm_kernel_submit(submit, size);  /* (no sync objects' fields: as it is) */
	}
	memcpy(&req, submit, sizeof(req));
	in = (req.flags & MSM_SUBMIT_SYNCOBJ_IN) != 0 && req.nr_in_syncobjs != 0;
	out = (req.flags & MSM_SUBMIT_SYNCOBJ_OUT) != 0 && req.nr_out_syncobjs != 0;
	stride = req.syncobj_stride;
	if ((in || out) && stride < sizeof(struct sync_submit_syncobj)) {
		errno = EINVAL;
		return EINVAL;
	}

	pthread_mutex_lock(&sync_submit_lock);
	/*
	 * Before: every object named there, and none waited for that has nothing to wait for. What is waited for is
	 * signaled or has a fence, which the ring runs before this submission: nothing else to do for it.
	 */
	pthread_mutex_lock(&sync_lock);
	for (uint32_t i = 0; in && error == 0 && i < req.nr_in_syncobjs; i++) {
		struct sync_object *s = object(entry(req.in_syncobjs, stride, i)->handle);

		if (s == NULL) {
			error = ENOENT;
		} else if (s->state == SYNC_RESET) {
			error = EINVAL;
		} else if (s->state == SYNC_FENCE && (fence == 0 || later(s->fence, fence))) {
			fence = s->fence;       /* (for a submission of nothing, below) */
		}
	}
	for (uint32_t i = 0; out && error == 0 && i < req.nr_out_syncobjs; i++) {
		if (object(entry(req.out_syncobjs, stride, i)->handle) == NULL) {
			error = ENOENT;
		}
	}
	pthread_mutex_unlock(&sync_lock);
	if (error != 0) {
		goto done;
	}

	if (req.nr_cmds == 0) {
		/* (the kernel takes no submission of nothing: it is done when everything this process gave before it is) */
		uint32_t last = hakios_drm_last_fence();

		if (last != 0 && (fence == 0 || later(last, fence))) {
			fence = last;
		}
	} else {
		for (uint32_t given = 0; given < req.nr_cmds;) {
			struct sync_submit part = req;
			uint32_t n = req.nr_cmds - given < SUBMIT_CMDS ? req.nr_cmds - given : SUBMIT_CMDS;

			part.cmds = req.cmds + (uint64_t)given * sizeof(struct sync_submit_cmd);
			part.nr_cmds = n;
			part.flags &= ~(MSM_SUBMIT_SYNCOBJ_IN | MSM_SUBMIT_SYNCOBJ_OUT);
			part.in_syncobjs = part.out_syncobjs = 0;
			part.nr_in_syncobjs = part.nr_out_syncobjs = 0;
			if ((error = hakios_drm_kernel_submit(&part, sizeof(part))) != 0) {
				goto done;      /* (parts given already stay given: the caller loses its device anyway) */
			}
			fence = part.fence;
			given += n;
		}
	}

	/* After: the objects waited for with MSM_SUBMIT_SYNCOBJ_RESET are reset, the ones to signal get the fence */
	pthread_mutex_lock(&sync_lock);
	for (uint32_t i = 0; in && i < req.nr_in_syncobjs; i++) {
		const struct sync_submit_syncobj *e = entry(req.in_syncobjs, stride, i);
		struct sync_object *s = object(e->handle);

		if (s != NULL && (e->flags & MSM_SUBMIT_SYNCOBJ_RESET)) {
			s->state = SYNC_RESET;
			s->fence = 0;
		}
	}
	for (uint32_t i = 0; out && i < req.nr_out_syncobjs; i++) {
		struct sync_object *s = object(entry(req.out_syncobjs, stride, i)->handle);

		if (s != NULL) {
			s->state = fence != 0 ? SYNC_FENCE : SYNC_SIGNALED;     /* (0: nothing was ever given: done) */
			s->fence = fence;
		}
	}
	pthread_cond_broadcast(&sync_moved);
	pthread_mutex_unlock(&sync_lock);
	memcpy((char *)submit + offsetof(struct sync_submit, fence), &fence, sizeof(fence));
done:
	pthread_mutex_unlock(&sync_submit_lock);
	if (error != 0) {
		errno = error;
	}
	return error;
}
