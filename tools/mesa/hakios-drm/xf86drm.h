/*
 * What Mesa's freedreno takes from libdrm's xf86drm.h, for a system without Linux's DRM: the
 * declarations here, the functions in hakios.drm.c, which carry the requests to the kernel's
 * GPU driver (the service HakiosGPU; iokit/Kernel/hakios.gpu.cpp) as calls of its user client.
 * tools/mk-mesa.sh puts both into Mesa's tree, where they are the "libdrm" freedreno is built
 * against. The request numbers and their structures are Linux's (Mesa's include/drm-uapi).
 */
#ifndef HAKIOS_XF86DRM_H
#define HAKIOS_XF86DRM_H

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "drm-uapi/drm.h"

/* (2026-12-23: Turnip, Mesa's Vulkan driver, is C++ and includes this too -- C names, as libdrm's own header gives) */
#ifdef __cplusplus
extern "C" {
#endif

#define DRM_NODE_PRIMARY        0
#define DRM_NODE_RENDER         2
#define DRM_CLOEXEC             O_CLOEXEC
#define DRM_RDWR                O_RDWR

typedef struct _drmVersion {
	int version_major, version_minor, version_patchlevel;
	int name_len;
	char *name;
	int date_len;
	char *date;
	int desc_len;
	char *desc;
} drmVersion, *drmVersionPtr;

int drmOpenWithType(const char *name, const char *busid, int type);
int drmIoctl(int fd, unsigned long request, void *arg);
int drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size);
int drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size);
drmVersionPtr drmGetVersion(int fd);
void drmFreeVersion(drmVersionPtr version);
int drmGetCap(int fd, uint64_t capability, uint64_t *value);

/*
 * Buffers and fences as file descriptors: there are none here. But memory that somebody else
 * has made does come in, as Linux's comes in by file descriptor: an IOSurface, by its ID, where
 * freedreno expects the descriptor (see hakios_drm_surface() below).
 */
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
int drmPrimeFDToHandle(int fd, int surface, uint32_t *handle);
int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle);
int drmSyncobjDestroy(int fd, uint32_t handle);
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count);
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle);
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd);
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd);
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd);

/*
 * (2026-12-23) The rest of libdrm's sync objects, which Mesa's Vulkan runtime (vk_drm_syncobj.c) and Turnip
 * (tu_knl_drm.cc) call. The kernel has no sync objects: built with HAKIOS_DRM_TURNIP (Turnip, an experiment:
 * tools/mk-mesa-metal.sh TURNIP=1) they are made in the process over the kernel's fences, hakios.drm.sync.c, the ones
 * above as well; without it (freedreno's Gallium driver, which uses none of them) the ones above fail with ENOSYS and
 * these are not there. Prototypes as libdrm's. drmGetCap() says no timelines: Turnip makes its own then.
 */
int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count);
int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count);
int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
    uint32_t *first_signaled);
int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles, int64_t timeout_nsec,
    unsigned flags, uint32_t *first_signaled);
int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count);

/* Not libdrm's: a buffer's memory in this process, in place of mmap() on the device (freedreno_bo.c is patched to call these). */
void *hakios_drm_map(int fd, uint32_t handle, uint64_t size);
void hakios_drm_unmap(int fd, uint32_t handle, void *address);

/*
 * Not libdrm's either: what the memory of an IOSurface would be like as a buffer (the kernel's
 * request and its answer: struct hakios_surface in iokit/Kernel/hakios.gpu.cpp); 0, or -1 with
 * errno. The buffer itself is made by drmPrimeFDToHandle(), which freedreno calls with its
 * table of buffers locked, so that a buffer on its way out and the same surface on its way in
 * cannot pass each other.
 */
struct hakios_drm_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* (the kernel's: which of the two is asked) */
	uint64_t size;                          /* back: how big the buffer is, */
	uint32_t offset, row_bytes;             /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixel_format, planes;   /* and what they are */
};
int hakios_drm_surface(int fd, struct hakios_drm_surface *surface);

/*
 * (2026-12-22) When the GPU began and ended kernel submission `fence`, in ticks of its 19.2 MHz always-on counter
 * (struct hakios_fence_times in iokit/Kernel/hakios.gpu.cpp): 0 and the two, or -1 when the kernel does not have them
 * (not done yet, written over, or a kernel without the request).
 */
int hakios_drm_fence_times(int fd, uint32_t fence, uint64_t *start, uint64_t *end);
/* (2026-12-22) this process's own submissions: the kernel fence of the last one (0: none yet), and the first one after
 * `after` up to `upto` (0 and *first, or -1 when none of the last 256 is in that range) */
uint32_t hakios_drm_last_fence(void);
int hakios_drm_first_fence_after(uint32_t after, uint32_t upto, uint32_t *first);

/*
 * (2026-12-23, HAKIOS_DRM_TURNIP only) Between hakios.drm.c and hakios.drm.sync.c. A submission of Turnip's, Linux's
 * struct drm_msm_gem_submit, goes through hakios_drm_sync_submit() (its sync objects, a submission of no command
 * buffers, one of more than the kernel takes at once), which hands what goes to the kernel to
 * hakios_drm_kernel_submit(): the kernel's call, the process's own fence noted, the .rd dump (hkdrm_rd=), as
 * drmCommandWriteRead() does for freedreno. hakios_drm_kernel_wait(): wait at most ns nanoseconds for the kernel's
 * fence (DRM_MSM_WAIT_FENCE). All three: 0, or an errno (ETIMEDOUT: not done in the time; EINVAL: a fence not given
 * out yet; EIO: lost when the hung GPU was brought back).
 */
int hakios_drm_sync_submit(void *submit, unsigned long size);
int hakios_drm_kernel_submit(void *submit, unsigned long size);
int hakios_drm_kernel_wait(uint32_t fence, uint64_t ns);

#ifdef __cplusplus
}
#endif

#endif
