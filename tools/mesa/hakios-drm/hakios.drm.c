/*
 * The libdrm of xf86drm.h (see there): Linux's DRM requests to the kernel's GPU driver as calls
 * of its IOKit user client. A request's number (the low byte of the ioctl code) is the call's
 * selector, its structure goes in and comes back as it is; a buffer's memory is the client
 * memory of the type that is the buffer's handle.
 *
 * freedreno knows its device by a file descriptor. It gets one that means nothing (/dev/null):
 * there is one GPU and one connection to it in a process.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "xf86drm.h"

#define HAKIOS_GPU_SERVICE     "HakiosGPU"
#define HAKIOS_GPU_SURFACE     0x7e            /* the request that is not Linux's */
#define HAKIOS_GPU_DESCRIBE    0xffffffffu     /* ... asked only what the buffer would be like */

static io_connect_t connection;
static int connection_fd = -1;

int
drmOpenWithType(const char *name, const char *busid, int type)
{
	io_service_t service;

	(void)busid;
	(void)type;
	if (strcmp(name, "msm") != 0) {
		return -1;
	}
	if (connection_fd >= 0) {
		return dup(connection_fd);
	}
	service = IOServiceGetMatchingService(0, IOServiceMatching(HAKIOS_GPU_SERVICE));
	if (service == 0) {
		return -1;
	}
	if (IOServiceOpen(service, mach_task_self(), 0, &connection) != 0) {
		IOObjectRelease(service);
		return -1;
	}
	IOObjectRelease(service);
	connection_fd = open("/dev/null", O_RDWR);
	return dup(connection_fd);
}

static int
call(unsigned number, void *data, size_t size)
{
	size_t returned = size;
	kern_return_t result = IOConnectCallStructMethod(connection, number, data, size, data, &returned);

	switch (result) {
	case 0:
		return 0;
	case kIOReturnNoMemory:
		return ENOMEM;
	case kIOReturnBadArgument:
		return EINVAL;
	case kIOReturnTimeout:
		return ETIMEDOUT;
	case kIOReturnBusy:
		return EBUSY;
	case kIOReturnNotFound:
		return ENOENT;
	case kIOReturnUnsupported:
		return ENOSYS;
	default:
		return EIO;
	}
}

/*
 * (2026-11-14, Flutter Check's intermittent black launch: the render server's texture of the app's surfaces is black
 * for the whole launch) Every surface made a buffer (its handle) and every buffer closed, this process's, appended to
 * /var/tmp/hkdrm.log with boot-arg hkdrm=1 (test rounds): a handle given again for a new surface
 * while freedreno still holds the old one under it would make the new texture the old buffer.
 */
static void
trace(const char *format, unsigned a, unsigned b)
{
	static int on = -1;
	char line[160];
	int fd, n;

	if (on < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "hkdrm=1") != NULL;
	}
	if (!on) {
		return;
	}
	n = snprintf(line, sizeof(line), "%s[%d] ", getprogname(), (int)getpid());
	n += snprintf(line + n, sizeof(line) - (size_t)n, format, a, b);
	if ((fd = open("/var/tmp/hkdrm.log", O_WRONLY | O_CREAT | O_APPEND, 0666)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	int error;

	if ((request & 0xff) == 0x09 && arg != NULL) {       /* DRM_IOCTL_GEM_CLOSE: { u32 handle; u32 pad; } */
		trace("close handle %u%.0u\n", *(uint32_t *)arg, 0);
	}
	error = call((unsigned)(request & 0xff), arg, IOCPARM_LEN(request));

	(void)fd;
	if (error != 0) {
		errno = error;
		return -1;
	}
	return 0;
}

int
drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size)
{
	(void)fd;
	return -call((unsigned)(DRM_COMMAND_BASE + index), (void *)(uintptr_t)data, size);
}

/* DRM_MSM_GEM_MADVISE: { u32 handle; u32 madv; u32 retained; } */
#define HAKIOS_MSM_GEM_MADVISE  0x08
/* DRM_MSM_GEM_SUBMIT: { u32 flags; u32 fence (out); ... } */
#define HAKIOS_MSM_GEM_SUBMIT   0x06

/*
 * (2026-12-22) The kernel fences of this process's own submissions, the last OWN_FENCES of them, in order: a Metal
 * command buffer can be several submissions (freedreno sends a large batch at once and keeps small ones back to merge),
 * and its GPU start is the start of the first of them (hakios_drm_first_fence_after), not of the one its fence names.
 */
#define OWN_FENCES              256
static uint32_t own_fence[OWN_FENCES];
static uint32_t own_count;              /* how many recorded so far (the ring's next slot is own_count % OWN_FENCES) */

static void
own_fence_note(uint32_t fence)
{
	uint32_t n = __atomic_fetch_add(&own_count, 1, __ATOMIC_ACQ_REL);

	__atomic_store_n(&own_fence[n % OWN_FENCES], fence, __ATOMIC_RELEASE);
}

uint32_t
hakios_drm_last_fence(void)
{
	uint32_t n = __atomic_load_n(&own_count, __ATOMIC_ACQUIRE);

	return n == 0 ? 0 : __atomic_load_n(&own_fence[(n - 1) % OWN_FENCES], __ATOMIC_ACQUIRE);
}

int
hakios_drm_first_fence_after(uint32_t after, uint32_t upto, uint32_t *first)
{
	uint32_t n = __atomic_load_n(&own_count, __ATOMIC_ACQUIRE), best = 0;
	int found = 0;

	for (uint32_t i = 0; i < OWN_FENCES && i < n; i++) {
		uint32_t f = __atomic_load_n(&own_fence[(n - 1 - i) % OWN_FENCES], __ATOMIC_ACQUIRE);

		if ((int32_t)(f - after) > 0 && (int32_t)(upto - f) >= 0 && (!found || (int32_t)(f - best) < 0)) {
			best = f;
			found = 1;
		}
	}
	if (found) {
		*first = best;
	}
	return found ? 0 : -1;
}

int
drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size)
{
	(void)fd;
	/*
	 * (the K40's, 11-17) A buffer's madvise answered here, without the kernel: its answer is always "retained"
	 * (HakiosGPU's kMsmGemMadvise, which never lets a buffer's memory go), and freedreno asks on every buffer its
	 * cache gives out or takes back -- fd6_build_bindless_state makes a descriptor buffer for every draw that
	 * changes them, a submission its ring buffers. backboardd's GL thread (gdrv0) spent 9.5% of its time in those
	 * round trips while Settings scrolled (round b43, libOSMesa named). If the kernel ever takes memory back from a
	 * DONTNEED buffer, this must ask it again.
	 */
	if (index == HAKIOS_MSM_GEM_MADVISE && data != NULL && size >= 3 * sizeof(uint32_t)) {
		((uint32_t *)data)[2] = 1;
		return 0;
	}
	int error = call((unsigned)(DRM_COMMAND_BASE + index), data, size);

	if (error == 0 && index == HAKIOS_MSM_GEM_SUBMIT && data != NULL && size >= 2 * sizeof(uint32_t)) {
		own_fence_note(((uint32_t *)data)[1]);
	}
	return -error;
}

/*
 * The driver calls itself what Linux's is called, and is of the version whose interface it has:
 * 1.7, buffers at addresses the kernel chooses and tells ("softpin"), nothing newer.
 */
drmVersionPtr
drmGetVersion(int fd)
{
	drmVersionPtr version = calloc(1, sizeof(*version));

	(void)fd;
	if (version != NULL) {
		version->version_major = 1;
		version->version_minor = 7;
		version->name = strdup("msm");
		version->name_len = 3;
		version->date = strdup("");
		version->desc = strdup("Adreno on Darwin");
		version->desc_len = (int)strlen(version->desc);
	}
	return version;
}

void
drmFreeVersion(drmVersionPtr version)
{
	if (version != NULL) {
		free(version->name);
		free(version->date);
		free(version->desc);
		free(version);
	}
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
	(void)fd;
	(void)capability;
	*value = 0;
	return 0;
}

void *
hakios_drm_map(int fd, uint32_t handle, uint64_t size)
{
	mach_vm_address_t address = 0;
	mach_vm_size_t mapped = 0;

	(void)fd;
	(void)size;
	/*
	 * Linux gives freedreno its buffers write-combined, with no cache of this processor's between
	 * the program and the memory the GPU sees. So does the kernel's driver here: the memory is
	 * made that way, and this mapping is as the memory is.
	 */
	if (IOConnectMapMemory64(connection, handle, mach_task_self(), &address, &mapped, kIOMapAnywhere) != 0) {
		return (void *)-1;              /* mmap()'s MAP_FAILED */
	}
	return (void *)(uintptr_t)address;
}

void
hakios_drm_unmap(int fd, uint32_t handle, void *address)
{
	(void)fd;
	IOConnectUnmapMemory64(connection, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)address);
}

int
hakios_drm_surface(int fd, struct hakios_drm_surface *surface)
{
	int error;

	(void)fd;
	surface->handle = HAKIOS_GPU_DESCRIBE;
	error = call(HAKIOS_GPU_SURFACE, surface, sizeof(*surface));
	if (error != 0) {
		errno = error;
		return -1;
	}
	return 0;
}

#define HAKIOS_GPU_FENCE_TIMES 0x7d            /* (2026-12-22) a finished submission's GPU start and end */

int
hakios_drm_fence_times(int fd, uint32_t fence, uint64_t *start, uint64_t *end)
{
	struct {
		uint32_t fence, ok;
		uint64_t start, end;
	} request = { .fence = fence };

	(void)fd;
	if (connection == 0 || call(HAKIOS_GPU_FENCE_TIMES, &request, sizeof(request)) != 0 || !request.ok) {
		return -1;
	}
	*start = request.start;
	*end = request.end;
	return 0;
}

int
drmPrimeFDToHandle(int fd, int surface, uint32_t *handle)
{
	struct hakios_drm_surface request = { .surface = (uint32_t)surface };
	int error = call(HAKIOS_GPU_SURFACE, &request, sizeof(request));

	(void)fd;
	if (error != 0) {
		errno = error;
		return -1;
	}
	*handle = request.handle;
	trace("surface %u -> handle %u\n", (unsigned)surface, request.handle);
	return 0;
}

static int
none(void)
{
	errno = ENOSYS;
	return -1;
}

/* Buffers and fences as file descriptors, for handing them to other programs and drivers: none of that here. */
#define NONE(name, ...) int name(__VA_ARGS__) { return none(); }
NONE(drmPrimeHandleToFD, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) uint32_t flags, __attribute__((unused)) int *prime_fd)
NONE(drmSyncobjCreate, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t flags,
    __attribute__((unused)) uint32_t *handle)
NONE(drmSyncobjDestroy, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle)
NONE(drmSyncobjReset, __attribute__((unused)) int fd, __attribute__((unused)) const uint32_t *handles,
    __attribute__((unused)) uint32_t count)
NONE(drmSyncobjFDToHandle, __attribute__((unused)) int fd, __attribute__((unused)) int obj_fd,
    __attribute__((unused)) uint32_t *handle)
NONE(drmSyncobjHandleToFD, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) int *obj_fd)
NONE(drmSyncobjImportSyncFile, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) int sync_file_fd)
NONE(drmSyncobjExportSyncFile, __attribute__((unused)) int fd, __attribute__((unused)) uint32_t handle,
    __attribute__((unused)) int *sync_file_fd)
