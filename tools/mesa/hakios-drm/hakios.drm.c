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
#include <mach/mach_time.h>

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

/*
 * (2026-12-15, ca-fastdraw) Every call counted and timed by its number -- once a reader has asked (hakios_drm_calls:
 * libhakios.air's rwa_kernel_calls, the Metal driver's metal_stats=1 "stats: kernel:" line); until then nothing is.
 */
static int calls_counted;
static uint64_t calls_n[256], calls_t[256];

/* the counts and mach times since the last read, zeroed; the first read starts the counting. 256 numbers. */
unsigned hakios_drm_calls(uint64_t *count, uint64_t *ticks, unsigned n);
unsigned
hakios_drm_calls(uint64_t *count, uint64_t *ticks, unsigned n)
{
	n = n < 256 ? n : 256;
	__atomic_store_n(&calls_counted, 1, __ATOMIC_RELAXED);
	for (unsigned i = 0; i < n; i++) {
		count[i] = __atomic_exchange_n(&calls_n[i], 0, __ATOMIC_RELAXED);
		ticks[i] = __atomic_exchange_n(&calls_t[i], 0, __ATOMIC_RELAXED);
	}
	return n;
}

static int
call(unsigned number, void *data, size_t size)
{
	size_t returned = size;
	const int counted = __atomic_load_n(&calls_counted, __ATOMIC_RELAXED);
	const uint64_t t0 = counted ? mach_absolute_time() : 0;
	kern_return_t result = IOConnectCallStructMethod(connection, number, data, size, data, &returned);

	if (counted) {
		__atomic_fetch_add(&calls_n[number & 0xff], 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&calls_t[number & 0xff], mach_absolute_time() - t0, __ATOMIC_RELAXED);
	}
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
	return -call((unsigned)(DRM_COMMAND_BASE + index), data, size);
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
