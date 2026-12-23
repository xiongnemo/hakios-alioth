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
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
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

static bool rd_wanted(void);                    /* (2026-12-23, hkdrm_rd=NAME: below, before drmCommandWriteRead) */
static void rd_buffer_closed(uint32_t handle);

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	int error;

	if ((request & 0xff) == 0x09 && arg != NULL) {       /* DRM_IOCTL_GEM_CLOSE: { u32 handle; u32 pad; } */
		trace("close handle %u%.0u\n", *(uint32_t *)arg, 0);
		if (rd_wanted()) {
			rd_buffer_closed(*(uint32_t *)arg);     /* (hkdrm_rd=NAME: its mapping of the buffer first) */
		}
	}
	error = call((unsigned)(request & 0xff), arg, IOCPARM_LEN(request));

	(void)fd;
	if (error != 0) {
		errno = error;
		return -1;
	}
	return 0;
}

#define HAKIOS_MSM_WAIT_FENCE   0x07            /* DRM_MSM_WAIT_FENCE: { u32 fence; u32 pad; timespec; u32 queue; } */
static void rd_late(uint32_t fence);            /* (2026-12-23, hkdrm_rd=NAME: below, after rd_dump) */

int
drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size)
{
	(void)fd;
	if (index == HAKIOS_MSM_WAIT_FENCE && data != NULL && size >= 4 && rd_wanted()) {
		/* (a wait that ran out after a second or more: the GPU is stuck behind it) */
		uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
		int error = call((unsigned)(DRM_COMMAND_BASE + index), (void *)(uintptr_t)data, size);

		if (error == ETIMEDOUT && clock_gettime_nsec_np(CLOCK_MONOTONIC) - start >= 1000000000ull) {
			rd_late(*(const uint32_t *)data);
		}
		return -error;
	}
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

/*
 * (2026-12-23, a GPU hang named by its packet) boot-arg hkdrm_rd=NAME[,NAME...]: every submission of a process whose
 * name (getprogname) contains one of the NAMEs written to its tmp directory (TMPDIR, else /var/tmp) as
 * hkrd-FENCE.rd, FENCE being the kernel's fence of it, the last RD_KEEP of them kept. The format is freedreno's .rd
 * (Mesa src/freedreno/common/redump.h; cffdump and crashdec read it). Mesa 25.0's gallium freedreno writes none
 * itself (fd_rd_output is set up, only turnip writes to it), and a whole marked buffer (MSM_SUBMIT_BO_DUMP) is too much
 * to copy at every submission: ring buffers come out of 4 MB heap blocks. So only what the command processor reads is
 * written: each submitted command buffer, and what it points to through CP_INDIRECT_BUFFER (and its _PFD and _CHAIN
 * forms) and CP_SET_DRAW_STATE's groups, followed RD_DEPTH levels deep, each range once, and (12-23) what the
 * CP_LOAD_STATE6 packets met there load from memory (rd_data: shaders, descriptors, constants). Vertex, index and
 * other buffers are not in it. The kernel's report of a hang (hakios.adreno.c hakios_gpu_report: "submission N", the
 * first command buffer's address and the words it had to go) then names the file and the packet. Diagnostic: off
 * without the boot-arg, and each submission of a named process costs a file.
 */
#define HAKIOS_MSM_GET_PARAM    0x00
#define HAKIOS_MSM_GEM_NEW      0x02
#define HAKIOS_MSM_GEM_INFO     0x03
#define RD_KEEP                 64
#define RD_DEPTH                4
#define RD_RANGES               4096
#define RD_GPUADDR              3
#define RD_CMD                  2
#define RD_CMDSTREAM_ADDR       6
#define RD_BUFFER_CONTENTS      12
#define RD_GPU_ID               13
#define RD_CHIP_ID              14

struct rd_submit_bo {                   /* Linux's drm_msm_gem_submit_bo */
	uint32_t flags, handle;
	uint64_t presumed;
};
struct rd_submit_cmd {                  /* drm_msm_gem_submit_cmd */
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct rd_submit {                      /* the start of drm_msm_gem_submit */
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
};
struct rd_buffer {                      /* a buffer of this process, by handle */
	uint64_t size;                  /* from DRM_MSM_GEM_NEW; 0: not made here (a surface) */
	uint64_t iova;                  /* the kernel's answer to MSM_INFO_GET_IOVA; 0: not asked yet */
	void *cpu;                      /* this dump's own mapping of it, made when first read */
};
struct rd_range {
	uint64_t iova;
	uint32_t dwords;
	const uint32_t *cpu;
};

static int rd_on = -1;
static pthread_mutex_t rd_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rd_buffer *rd_buffers;
static uint32_t rd_buffer_count;
static uint32_t rd_kept[RD_KEEP], rd_kept_count;
static uint32_t rd_gpu_id;
static uint64_t rd_chip_id;
static struct rd_range rd_ranges[RD_RANGES];
static uint32_t rd_range_count;
static const struct rd_submit_bo *rd_bos;
static uint32_t rd_nr_bos;

static bool
rd_wanted(void)
{
	char args[1100] = "", *at, *end;
	size_t len = sizeof(args) - 1;
	const char *me = getprogname();

	if (rd_on >= 0) {
		return rd_on;
	}
	rd_on = 0;
	if (me == NULL || sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0 ||
	    (at = strstr(args, "hkdrm_rd=")) == NULL || (at != args && at[-1] != ' ')) {
		return false;
	}
	at += strlen("hkdrm_rd=");
	end = at + strcspn(at, " ");
	*end = '\0';
	for (char *rest = NULL, *name = strtok_r(at, ",", &rest); name != NULL; name = strtok_r(NULL, ",", &rest)) {
		if (*name != '\0' && strstr(me, name) != NULL) {
			rd_on = 1;
		}
	}
	return rd_on;
}

static void
rd_buffer_made(uint32_t handle, uint64_t size)
{
	if (handle >= rd_buffer_count) {
		uint32_t count = handle + 256;
		struct rd_buffer *more;

		if (handle >= (1u << 20) || (more = realloc(rd_buffers, count * sizeof(*more))) == NULL) {
			return;
		}
		memset(more + rd_buffer_count, 0, (count - rd_buffer_count) * sizeof(*more));
		rd_buffers = more;
		rd_buffer_count = count;
	}
	rd_buffers[handle].size = size;
	rd_buffers[handle].iova = 0;
	rd_buffers[handle].cpu = NULL;
}

/*
 * Where a buffer of the submission is for the GPU. (2026-12-23) The first files were wrong: Mesa's msm submission
 * leaves every buffer's `presumed` 0 (softpin: the addresses are in the packets already), so a command buffer was
 * looked for at its offset alone, found in the first buffer at least that large -- vertex data written as the
 * command stream -- and the kernel's hang address matched no stream. The address the kernel gave (GEM_INFO) instead.
 */
static uint64_t
rd_bo_base(uint32_t i)
{
	uint32_t handle = rd_bos[i].handle;

	if (handle < rd_buffer_count && rd_buffers[handle].iova != 0) {
		return rd_buffers[handle].iova;
	}
	return rd_bos[i].presumed;
}

/* (before the kernel closes it: this dump's mapping goes first) */
static void
rd_buffer_closed(uint32_t handle)
{
	pthread_mutex_lock(&rd_lock);
	if (handle < rd_buffer_count) {
		if (rd_buffers[handle].cpu != NULL) {
			hakios_drm_unmap(-1, handle, rd_buffers[handle].cpu);
		}
		rd_buffers[handle].size = 0;
		rd_buffers[handle].cpu = NULL;
	}
	pthread_mutex_unlock(&rd_lock);
}

/* The CPU address of dwords words at iova, inside one buffer of the submission; NULL if none holds them all. */
static const uint32_t *
rd_at(uint64_t iova, uint32_t dwords)
{
	for (uint32_t i = 0; i < rd_nr_bos; i++) {
		uint32_t handle = rd_bos[i].handle;
		uint64_t base;
		struct rd_buffer *b;

		if (handle >= rd_buffer_count || (b = &rd_buffers[handle])->size == 0 || b->iova == 0) {
			continue;       /* (not made here, or its address never asked: nothing of it can be placed) */
		}
		base = b->iova;
		if (iova < base || iova + (uint64_t)dwords * 4 > base + b->size) {
			continue;
		}
		if (b->cpu == NULL) {
			void *cpu = hakios_drm_map(-1, handle, b->size);

			if (cpu == (void *)-1) {
				return NULL;
			}
			b->cpu = cpu;
		}
		return (const uint32_t *)((const char *)b->cpu + (iova - base));
	}
	return NULL;
}

/*
 * (2026-12-23) What a CP_LOAD_STATE6 packet loads from memory (SS6_INDIRECT): data, written but never read as packets
 * -- a shader's instructions (the GPU's own copy, to set beside a compile on the PC), texture descriptors, sampler
 * states, constants, UBO and IBO descriptors. Yamanote Rush's hang (YR/CabGlass's first draw) needed the one texture
 * descriptor and the fragment shader the GPU was given, which the first files did not hold.
 */
static void
rd_data(uint64_t iova, uint32_t dwords)
{
	const uint32_t *w;

	if (iova == 0 || dwords == 0 || rd_range_count == RD_RANGES) {
		return;
	}
	for (uint32_t i = 0; i < rd_range_count; i++) {
		if (rd_ranges[i].iova == iova && rd_ranges[i].dwords >= dwords) {
			return;
		}
	}
	if ((w = rd_at(iova, dwords)) != NULL) {
		rd_ranges[rd_range_count++] = (struct rd_range){ iova, dwords, w };
	}
}

/* A CP_LOAD_STATE6 (_GEOM 0x32, _FRAG 0x34, 0x36) packet's source words: its words per unit, by type and block */
static void
rd_load_state(const uint32_t *payload, uint32_t count)
{
	uint32_t d0 = payload[0], type = d0 >> 14 & 3, src = d0 >> 16 & 3, block = d0 >> 18 & 0xf, units = d0 >> 22;
	uint32_t per;

	/*
	 * (2026-12-23) UBO descriptors given in the packet itself (SS6_DIRECT, ST6_UBO: freedreno's fd6_emit_ubos): the
	 * buffers they name, up to 1024 vec4s each -- what a shader reads with ldc at an index of its own, which no other
	 * packet loads. Yamanote Rush's hang turns in URP's Forward+ light loop, whose end is decided by urp_ZBins (UBO 2
	 * of YR/Toon, 1024 vec4s) and urp_Tiles. The larger ones (Unity's constant ring, bound with all that is left of it,
	 * 25000 vec4s) are skipped: the parts a shader reads at fixed offsets come in as SS6_INDIRECT constants above.
	 */
	if (src == 0 && type == 2 && block >= 8 && block <= 13 && count >= 3 + 2 * units) {
		for (uint32_t i = 0; i < units; i++) {
			uint32_t lo = payload[3 + 2 * i], hi = payload[4 + 2 * i], vec4s = hi >> 17;

			if (vec4s != 0 && vec4s <= 1024) {
				rd_data(lo | (uint64_t)(hi & 0x1ffff) << 32, vec4s * 4);
			}
		}
		return;
	}
	if (src != 2 || count < 3 || units == 0) {      /* (only SS6_INDIRECT reads memory of its own) */
		return;
	}
	if (block >= 8 && block <= 13) {                /* SB6_xS_SHADER: instructions, constants, UBO descriptors */
		per = type == 0 ? 32 : type == 1 ? 4 : type == 2 ? 2 : 16;
	} else if (block <= 5) {                        /* SB6_xS_TEX: sampler states (ST6_SHADER), texture descriptors */
		per = type == 0 ? 4 : 16;
	} else {                                        /* SB6_IBO, SB6_CS_IBO */
		per = 16;
	}
	rd_data(payload[1] | (uint64_t)payload[2] << 32, units * per);
}

static void
rd_follow(uint64_t iova, uint32_t dwords, unsigned depth)
{
	const uint32_t *w;

	if (dwords == 0 || rd_range_count == RD_RANGES) {
		return;
	}
	for (uint32_t i = 0; i < rd_range_count; i++) {
		if (rd_ranges[i].iova == iova && rd_ranges[i].dwords >= dwords) {
			return;
		}
	}
	if ((w = rd_at(iova, dwords)) == NULL) {
		return;
	}
	rd_ranges[rd_range_count++] = (struct rd_range){ iova, dwords, w };
	if (depth >= RD_DEPTH) {
		return;
	}
	for (uint32_t i = 0; i < dwords;) {
		uint32_t header = w[i], count, op;

		if (header >> 28 == 4) {                /* a type 4 packet: registers, count in bits 0-6 */
			i += 1 + (header & 0x7f);
			continue;
		}
		if (header >> 28 != 7) {                /* nothing else is a6xx's: past the stream's end */
			break;
		}
		count = header & 0x7fff;
		op = header >> 16 & 0x7f;
		if (i + count >= dwords) {
			break;
		}
		if ((op == 0x3f || op == 0x37 || op == 0x57) && count >= 3) {  /* CP_INDIRECT_BUFFER, _PFD, _CHAIN */
			rd_follow(w[i + 1] | (uint64_t)w[i + 2] << 32, w[i + 3] & 0xfffff, depth + 1);
		} else if (op == 0x43) {                /* CP_SET_DRAW_STATE: groups of 3, the count in bits 0-15 */
			for (uint32_t g = i + 1; g + 2 <= i + count; g += 3) {
				uint64_t at = w[g + 1] | (uint64_t)w[g + 2] << 32;

				if (at != 0 && !(w[g] & 1u << 17)) {    /* (bit 17: the group disabled) */
					rd_follow(at, w[g] & 0xffff, depth + 1);
				}
			}
		} else if (op == 0x32 || op == 0x34 || op == 0x36) {    /* CP_LOAD_STATE6_GEOM, _FRAG, CP_LOAD_STATE6 */
			rd_load_state(&w[i + 1], count);
		} else if (op == 0x46 && count == 4 && (w[i + 1] & 0x80000000u)) {
			/*
			 * (2026-12-23) CP_EVENT_WRITE with a value (TIMESTAMP): the word it writes when the event is reached --
			 * freedreno's fences, and metal_draw_mark=1's marks (tools/mesa/metal/fd6-draw-mark.patch): the late copy
			 * (rd_late) reads them again while the GPU is stuck, and the last one written tells how far it got.
			 */
			rd_data(w[i + 2] | (uint64_t)w[i + 3] << 32, 1);
		}
		i += 1 + count;
	}
}

static void
rd_section(int file, uint32_t type, const void *data, uint32_t size)
{
	uint32_t head[2] = { type, size };

	(void)write(file, head, sizeof(head));
	(void)write(file, data, size);
}

static void
rd_dump(const struct rd_submit *submit)
{
	const struct rd_submit_cmd *cmds = (const struct rd_submit_cmd *)(uintptr_t)submit->cmds;
	const char *tmp = getenv("TMPDIR");
	char path[1024];
	int file;

	pthread_mutex_lock(&rd_lock);
	rd_bos = (const struct rd_submit_bo *)(uintptr_t)submit->bos;
	rd_nr_bos = submit->nr_bos;
	rd_range_count = 0;
	for (uint32_t i = 0; i < submit->nr_cmds; i++) {
		if (cmds[i].submit_idx < rd_nr_bos) {
			rd_follow(rd_bo_base(cmds[i].submit_idx) + cmds[i].submit_offset, cmds[i].size / 4, 0);
		}
	}
	snprintf(path, sizeof(path), "%s/hkrd-%u.rd", tmp != NULL && *tmp != '\0' ? tmp : "/var/tmp", submit->fence);
	if ((file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) >= 0) {
		const char *me = getprogname();

		if (rd_gpu_id != 0) {
			rd_section(file, RD_GPU_ID, &rd_gpu_id, 4);
		}
		if (rd_chip_id != 0) {
			rd_section(file, RD_CHIP_ID, &rd_chip_id, 8);
		}
		rd_section(file, RD_CMD, me, (uint32_t)strlen(me) + 1);
		for (uint32_t i = 0; i < rd_range_count; i++) {
			uint32_t where[3] = { (uint32_t)rd_ranges[i].iova, rd_ranges[i].dwords * 4,
			    (uint32_t)(rd_ranges[i].iova >> 32) };

			rd_section(file, RD_GPUADDR, where, sizeof(where));
			rd_section(file, RD_BUFFER_CONTENTS, rd_ranges[i].cpu, rd_ranges[i].dwords * 4);
		}
		for (uint32_t i = 0; i < submit->nr_cmds; i++) {
			uint64_t at;

			if (cmds[i].submit_idx >= rd_nr_bos) {
				continue;
			}
			at = rd_bo_base(cmds[i].submit_idx) + cmds[i].submit_offset;
			uint32_t where[3] = { (uint32_t)at, cmds[i].size / 4, (uint32_t)(at >> 32) };
			rd_section(file, RD_CMDSTREAM_ADDR, where, sizeof(where));
		}
		close(file);
		if (rd_kept_count >= RD_KEEP) {
			snprintf(path, sizeof(path), "%s/hkrd-%u.rd", tmp != NULL && *tmp != '\0' ? tmp : "/var/tmp",
			    rd_kept[rd_kept_count % RD_KEEP]);
			(void)unlink(path);
		}
		rd_kept[rd_kept_count++ % RD_KEEP] = submit->fence;
	}
	rd_bos = NULL;
	rd_nr_bos = 0;
	pthread_mutex_unlock(&rd_lock);
}

/*
 * (2026-12-23) THE SAME FILES AGAIN WHEN A WAIT RUNS OUT: hkrd-FENCE-late.rd beside hkrd-FENCE.rd for this process's
 * kept submissions up to RD_LATE_SPAN fences before the one waited for, each range read again from memory as it is
 * now, while the GPU is stuck (a wait of 2 s that ran out; the kernel resets the core about 2 s later). Yamanote
 * Rush's hang: the urp_ZBins headers in hkrd-32344.rd (taken just after the submission) were all sane, which leaves
 * the loop no way to run on -- unless what the GPU reads changed after: the buffers, the shaders' instructions, the
 * descriptors. tools/rd-diff.py compares the two files range by range. A range in no buffer any more (closed since)
 * is written as it was, and counted.
 */
#define RD_LATE_SPAN            32
static uint32_t rd_late_last;

/* any buffer of this process, by address (the submission's list is gone by now) */
static const uint32_t *
rd_at_any(uint64_t iova, uint32_t dwords)
{
	for (uint32_t h = 0; h < rd_buffer_count; h++) {
		struct rd_buffer *b = &rd_buffers[h];

		if (b->size == 0 || b->iova == 0 || iova < b->iova || iova + (uint64_t)dwords * 4 > b->iova + b->size) {
			continue;
		}
		if (b->cpu == NULL) {
			void *cpu = hakios_drm_map(-1, h, b->size);

			if (cpu == (void *)-1) {
				return NULL;
			}
			b->cpu = cpu;
		}
		return (const uint32_t *)((const char *)b->cpu + (iova - b->iova));
	}
	return NULL;
}

static void
rd_late_one(const char *dir, uint32_t f)
{
	char path[1024];
	int in, out;
	off_t size;
	uint8_t *file;
	uint64_t iova = 0;
	unsigned gone = 0, ranges = 0;

	snprintf(path, sizeof(path), "%s/hkrd-%u.rd", dir, f);
	if ((in = open(path, O_RDONLY)) < 0) {
		return;
	}
	size = lseek(in, 0, SEEK_END);
	if (size <= 0 || size > (64 << 20) || (file = malloc((size_t)size)) == NULL) {
		close(in);
		return;
	}
	if (pread(in, file, (size_t)size, 0) != size) {
		free(file);
		close(in);
		return;
	}
	close(in);
	snprintf(path, sizeof(path), "%s/hkrd-%u-late.rd", dir, f);
	if ((out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
		free(file);
		return;
	}
	for (off_t at = 0; at + 8 <= size;) {
		uint32_t type, len;

		memcpy(&type, file + at, 4);
		memcpy(&len, file + at + 4, 4);
		if (at + 8 + (off_t)len > size) {
			break;
		}
		const uint8_t *data = file + at + 8;
		if (type == RD_GPUADDR && len >= 12) {
			uint32_t w[3];

			memcpy(w, data, 12);
			iova = w[0] | (uint64_t)w[2] << 32;
		}
		if (type == RD_BUFFER_CONTENTS && len >= 4) {
			const uint32_t *now = rd_at_any(iova, len / 4);

			ranges++;
			if (now != NULL) {
				data = (const uint8_t *)now;
			} else {
				gone++;
			}
		}
		rd_section(out, type, data, len);
		at += 8 + len;
	}
	close(out);
	free(file);
	fprintf(stderr, "hkdrm_rd: %s: %u ranges read again, %u in no buffer now (written as they were)\n", path,
	    ranges, gone);
}

static void
rd_late(uint32_t fence)
{
	const char *tmp = getenv("TMPDIR");
	const char *dir = tmp != NULL && *tmp != '\0' ? tmp : "/var/tmp";

	pthread_mutex_lock(&rd_lock);
	for (uint32_t k = 0; k < RD_KEEP && k < rd_kept_count; k++) {
		uint32_t f = rd_kept[(rd_kept_count - 1 - k) % RD_KEEP];

		if ((int32_t)(f - fence) > 0 || (int32_t)(fence - f) >= RD_LATE_SPAN ||
		    (rd_late_last != 0 && (int32_t)(f - rd_late_last) <= 0)) {
			continue;
		}
		rd_late_one(dir, f);
	}
	if (rd_late_last == 0 || (int32_t)(fence - rd_late_last) > 0) {
		rd_late_last = fence;
	}
	pthread_mutex_unlock(&rd_lock);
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
	/* (2026-12-23, hkdrm_rd=NAME: rd_dump above) */
	if (error == 0 && data != NULL && rd_wanted()) {
		if (index == HAKIOS_MSM_GEM_SUBMIT && size >= sizeof(struct rd_submit)) {
			rd_dump(data);
		} else if (index == HAKIOS_MSM_GEM_NEW && size >= 16) {         /* { u64 size; u32 flags, handle; } */
			pthread_mutex_lock(&rd_lock);
			rd_buffer_made(((uint32_t *)data)[3], *(uint64_t *)data);
			pthread_mutex_unlock(&rd_lock);
		} else if (index == HAKIOS_MSM_GEM_INFO && size >= 16 &&       /* { u32 handle, info; u64 value; ... } */
		    ((uint32_t *)data)[1] == 0x01) {                            /* MSM_INFO_GET_IOVA */
			uint32_t handle = ((uint32_t *)data)[0];

			pthread_mutex_lock(&rd_lock);
			if (handle < rd_buffer_count && rd_buffers[handle].size != 0) {
				rd_buffers[handle].iova = *(uint64_t *)((char *)data + 8);
			}
			pthread_mutex_unlock(&rd_lock);
		} else if (index == HAKIOS_MSM_GET_PARAM && size >= 16) {       /* { u32 pipe, param; u64 value; } */
			if (((uint32_t *)data)[1] == 0x01) {                    /* MSM_PARAM_GPU_ID */
				rd_gpu_id = (uint32_t)*(uint64_t *)((char *)data + 8);
			} else if (((uint32_t *)data)[1] == 0x03) {             /* MSM_PARAM_CHIP_ID */
				rd_chip_id = *(uint64_t *)((char *)data + 8);
			}
		}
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
