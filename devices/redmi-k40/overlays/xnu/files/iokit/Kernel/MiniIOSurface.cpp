/*
 * MiniIOSurface: a stand-in for Apple's closed IOSurface.kext (see MiniIOSurface.h).
 *
 * A surface is a piece of wired kernel memory: one page of state that clients read directly,
 * followed by the pixels. Every client that knows a surface has the whole of it mapped once.
 * Surfaces travel between processes as Mach send rights (IOSurfaceSendRight) or by number.
 *
 * What is not here: child surfaces, wrapping of client memory, purgeability, compression,
 * notifications. Calls that are not implemented are logged once and refused.
 */

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread_call.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include "MiniIOSurface.h"

static_assert(sizeof(struct minisurf_plane) == 0x80, "plane layout");
static_assert(sizeof(struct minisurf_result) == 0x68, "result layout");
static_assert(offsetof(struct minisurf_shared, attachments) == 0x30, "shared layout");
static_assert(sizeof(struct minisurf_result) + 20 * sizeof(struct minisurf_plane) == MINISURF_RESULT_MAX, "result size");

/* IOConnectCallMethod selectors of IOSurfaceRootUserClient (iOS 16.5) */
enum {
	kSurfaceMethodCreate            = 0,
	kSurfaceMethodLookup            = 4,
	kSurfaceMethodSetYCbCrMatrix    = 5,
	kSurfaceMethodWrapClientImage   = 6,
	kSurfaceMethodWrapClientMemory  = 7,
	kSurfaceMethodSetValue          = 9,
	kSurfaceMethodCopyValue         = 10,
	kSurfaceMethodRemoveValue       = 11,
	kSurfaceMethodBindAccel         = 12,
	kSurfaceMethodInit              = 13,
	kSurfaceMethodLog               = 19,
	kSurfaceMethodSetPurgeable      = 20,
	kSurfaceMethodSetOwnership      = 21,
	kSurfaceMethodSetTiled          = 22,
	kSurfaceMethodSetTimestamp      = 24,
	kSurfaceMethodSetBulkAttachments = 27,
	kSurfaceMethodCommPageAddress   = 32,
	kSurfaceMethodSetIndexedTimestamp = 33,
	kSurfaceMethodLookupFromPort    = 34,
	kSurfaceMethodCreatePort        = 35,
	/* (12-04, surf_events=1) IOSurfaceSharedEvent: MTLSharedEvent's kernel half (see "Shared events" below) */
	kSurfaceMethodEventCreate       = 36,
	kSurfaceMethodEventSetValue     = 37,
	kSurfaceMethodEventLookup       = 38,
	kSurfaceMethodEventNotify       = 39,
	kSurfaceMethodEventAddListener  = 40,
	kSurfaceMethodEventRemoveListener = 41,
	kSurfaceMethodEventSignalSurface = 42,
	kSurfaceMethodEventWait         = 45,
	kSurfaceMethodDetachModeCode    = 43,
	kSurfaceMethodSetOwnershipIdentity = 44,
};

/* IOConnectTrap indices */
enum {
	kSurfaceTrapIncrementUseCount   = 0,
	kSurfaceTrapDecrementUseCount   = 1,
	kSurfaceTrapLock                = 2,
	kSurfaceTrapUnlock              = 3,
	kSurfaceTrapDetach              = 4,    /* the client is about to release: forget it has the surface */
	kSurfaceTrapRelease             = 5,
	kSurfaceTrapCount
};

#define kSurfaceLockReadOnly    1u

#define MINISURF_TABLE_SIZE     16384
#define MINISURF_MAX_DIMENSION  16384
#define MINISURF_MAX_ALLOC      (512u << 20)
#define MINISURF_ROW_ALIGN      64

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static IOLock *         gSurfaceLock;
static MiniIOSurface *  gSurfaceTable[MINISURF_TABLE_SIZE];     /* index = surface number; [0] unused */
static uint32_t         gSurfaceNext = 1;
static uint32_t         gSurfaceCount;
static uint64_t         gSurfaceBytes;
static uint32_t         gSurfaceUnheld;         /* surfaces around client memory that could not be made (said a few times) */
/* what making surfaces and taking them away has cost since it was last asked (MiniIOSurfaceCost()) */
static uint64_t         gSurfaceMaking, gSurfaceFreeing;
static uint32_t         gSurfacesMade, gSurfacesFreed;
static uint64_t         gSurfaceLogged[2];                      /* selectors already complained about */
/*
 * (2026-12-14, ca_metal_async=1) The promises of GPU work and their submissions (MiniIOSurface.h promised/submitted):
 * a waiter -- the display's presenter -- sleeps on gAsyncLock until a submission is said. Taken after gSurfaceLock is
 * let go of, never under it (the framebuffer takes gSurfaceLock under its own lock: MiniIOSurfaceCopy at SwapEnd).
 */
static IOLock *         gAsyncLock;
static uint32_t         gAsyncPromises, gAsyncSubmits, gAsyncExtra;
static uint32_t         gAsyncWake;                             /* (only its address: the waiters' event) */

/*
 * (the K40's, 11-16) Refused selectors, COUNTED: "logged once" hid that selector 6 (IOSurfaceWrapClientImage) was
 * asked for every image CoreAnimation drew -- 12% of a core in Settings scrolls (round b5). Every 30 s in which some
 * were refused, one line says which and how many times.
 */
static uint32_t         gSurfaceRefused[128];
static uint64_t         gSurfaceRefusedSince;

static void
surfaceRefusedCount(uint32_t selector)
{
	uint64_t now = mach_absolute_time(), since = gSurfaceRefusedSince, ns;
	char line[192];
	size_t at = 0;

	if (selector < 128) {
		__atomic_fetch_add(&gSurfaceRefused[selector], 1, __ATOMIC_RELAXED);
	}
	if (since == 0) {
		gSurfaceRefusedSince = now;
		return;
	}
	absolutetime_to_nanoseconds(now - since, &ns);
	if (ns < 30ull * NSEC_PER_SEC || !__atomic_compare_exchange_n(&gSurfaceRefusedSince, &since, now, false,
	    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		return;
	}
	line[0] = 0;
	for (unsigned i = 0; i < 128 && at + 24 < sizeof(line); i++) {
		uint32_t n = __atomic_exchange_n(&gSurfaceRefused[i], 0, __ATOMIC_RELAXED);

		if (n != 0) {
			at += (size_t) snprintf(line + at, sizeof(line) - at, " %u x%u", i, n);
		}
	}
	IOLog("MiniIOSurface: refused in the last %llu s (selector x times):%s\n", ns / NSEC_PER_SEC, line);
}
/* Boot-arg surftrace=N: log the first N surfaces created (default 24). */
static TUNABLE(uint32_t, gSurfaceTrace, "surftrace", 24);
static uint32_t         gSurfaceTraced;                         /* (a tunable is read-only after boot) */
/*
 * Boot-arg surftrace_of=NAME: only the surfaces made by programs whose name begins with NAME count for
 * surftrace (then up to N of theirs), and what becomes of them is said as well: the ports made for them
 * and who looks them up from a port (another program, which shows it: the window server for a layer).
 */
static char             gSurfaceTraceOf[32];

extern "C" void loader_log_line(const char *line);
extern "C" void hakios_data_range(uint32_t *size_mb, uint32_t *used_mb, uint32_t *hole_mb);
extern "C" uint64_t get_task_uniqueid(task_t task);

/* A line about a traced surface: to the loader's log too, where it outlives the kernel's own, short log. */
static void
traceLine(const char * format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (gSurfaceTraceOf[0] != 0) {
		loader_log_line(line);
	}
	IOLog("%s", line);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

OSDefineMetaClassAndStructors(MiniIOSurface, OSObject);

/*
 * The memory of the big surfaces is kept when they go, a few pieces of it, and given to the
 * next surface of the same size. CoreAnimation makes a surface of the whole display for every
 * frame and frees one: 14 MB got, cleared, entered into the kernel's map and taken out of it
 * again, sixty times a second -- 2.8 ms to make and 2 ms to free each, a quarter of the time
 * there is for a frame, on the thread that draws it. A piece that is kept is cleared again
 * before it is given out: a new surface is all zeroes, whoever makes it. The clearing is done
 * by the display's driver between two frames (MiniIOSurfaceClearKept(): while it copies a
 * frame to the panel the memory is busy enough, and the copy took half as long again when
 * this ran beside it), or a moment later by a thread of this file's if no frames are going
 * out, or by whoever asks for the memory if that comes first.
 */
#define SURFACE_KEEP_FROM       (4u << 20)      /* bytes: smaller ones are not worth it */
#define SURFACE_KEPT            4
#define SURFACE_CLEAR_MS        40              /* kept memory is cleared this long after, if the display's driver has not done it */

static struct {
	IOBufferMemoryDescriptor *      memory;
	bool                            clear;          /* cleared since it was last a surface's */
	bool                            busy;           /* being cleared right now */
	uint64_t                        since;          /* when it was kept */
} gSurfaceKept[SURFACE_KEPT];
static uint32_t         gSurfacesNotKept[2];    /* memory not kept: somebody else had it too; it put out a piece kept longer */
static IOLock *         gSurfaceKeptLock;
static thread_call_t    gSurfaceClearing;
static uint32_t         gSurfacesGivenAgain;    /* for MiniIOSurfaceCost() */
/* boot-arg surf_clear=0: kept memory is given out as it is (to see what the clearing costs; a surface is then not all zeroes) */
static TUNABLE(uint32_t, gSurfaceClear, "surf_clear", 1);
/* (the K40's, 11-16) boot-arg surf_wrap=0: surfaces around a client's pictures refused, as before methodWrapClientImage */
static TUNABLE(uint32_t, gSurfaceWrap, "surf_wrap", 1);
/* (12-04) boot-arg surf_events=1: IOSurface shared events (selectors 36..42, 45); 0, the default: refused, as before */
static TUNABLE(uint32_t, gSurfaceEvents, "surf_events", 0);

void
MiniIOSurfaceClearKept(void)
{
	if (gSurfaceKeptLock == NULL || !gSurfaceClear) {
		return;
	}
	IOLockLock(gSurfaceKeptLock);
	for (unsigned i = 0; i < SURFACE_KEPT; i++) {
		IOBufferMemoryDescriptor * memory = gSurfaceKept[i].memory;

		if (memory == NULL || gSurfaceKept[i].clear || gSurfaceKept[i].busy) {
			continue;
		}
		gSurfaceKept[i].busy = true;
		IOLockUnlock(gSurfaceKeptLock);
		bzero(memory->getBytesNoCopy(), memory->getCapacity());
		IOLockLock(gSurfaceKeptLock);
		gSurfaceKept[i].busy = false;
		gSurfaceKept[i].clear = true;
	}
	IOLockUnlock(gSurfaceKeptLock);
}

static void
surfaceMemoryClear(thread_call_param_t unused0 __unused, thread_call_param_t unused1 __unused)
{
	MiniIOSurfaceClearKept();
}

/*
 * The display's size and where its scan-out memory is (MiniIOSurfaceSetScanout()): surfaces of that size
 * are what CoreAnimation draws frames into, and with their pixels in memory the display engine can read --
 * below 4 GB, its source address being 32 bits; XNU's own memory starts at 0xf4000000 and has no piece of
 * that size there -- the framebuffer has the engine scan them out where they are instead of copying each
 * frame. That memory is pieces ("slots") of what the bootloader keeps for the display, outside XNU's; a
 * surface's pixels are one of them, made a surface around like memory a program brings (client below),
 * its state page is ordinary memory as always.
 */
#define SCANOUT_SLOTS   4
static uint32_t gScanoutWidth, gScanoutHeight, gScanoutRefused;
static uint64_t gScanoutSlotBytes, gScanoutSlotPhys[SCANOUT_SLOTS];
static unsigned gScanoutSlots;
static bool gScanoutUsed[SCANOUT_SLOTS];

void
MiniIOSurfaceSetScanout(uint32_t width, uint32_t height, uint64_t phys, uint64_t slotBytes, unsigned slots)
{
	gScanoutSlotBytes = slotBytes;
	gScanoutSlots = slots < SCANOUT_SLOTS ? slots : SCANOUT_SLOTS;
	for (unsigned i = 0; i < gScanoutSlots; i++) {
		gScanoutSlotPhys[i] = phys + i * slotBytes;
	}
	gScanoutWidth = width;
	gScanoutHeight = height;
}

/* One slot more, somewhere else (as big as the others; below 4 GB, one piece), before any surface is made. */
void
MiniIOSurfaceAddScanoutSlot(uint64_t phys)
{
	if (gScanoutSlots < SCANOUT_SLOTS) {
		gScanoutSlotPhys[gScanoutSlots++] = phys;
	}
}

/* A slot for `bytes` of pixels: its physical address, 0 if none is free. */
static uint64_t
scanoutTake(uint64_t bytes)
{
	if (bytes > gScanoutSlotBytes) {
		return 0;
	}
	for (unsigned i = 0; i < gScanoutSlots; i++) {
		if (!__atomic_exchange_n(&gScanoutUsed[i], true, __ATOMIC_ACQUIRE)) {
			return gScanoutSlotPhys[i];
		}
	}
	if (gScanoutRefused++ < 4) {
		IOLog("MiniIOSurface: all %u scan-out slots taken: a surface of the display's size in ordinary memory\n", gScanoutSlots);
	}
	return 0;
}

static void
scanoutGive(uint64_t phys)
{
	for (unsigned i = 0; i < gScanoutSlots; i++) {
		if (gScanoutSlotPhys[i] == phys) {
			__atomic_store_n(&gScanoutUsed[i], false, __ATOMIC_RELEASE);
		}
	}
}

/* Memory for a surface: the state page and `bytes` after it, all zeroes. */
static IOBufferMemoryDescriptor *
surfaceMemory(vm_size_t bytes)
{
	IOBufferMemoryDescriptor * memory = NULL;
	bool clear = false;

	if (bytes >= SURFACE_KEEP_FROM && gSurfaceKeptLock != NULL) {
		IOLockLock(gSurfaceKeptLock);
		for (int pass = 0; pass < 2 && memory == NULL; pass++) {
			/* one that is clear already, if there is one */
			for (unsigned i = 0; i < SURFACE_KEPT && memory == NULL; i++) {
				if (gSurfaceKept[i].memory != NULL && !gSurfaceKept[i].busy && (pass == 1 || gSurfaceKept[i].clear) &&
				    gSurfaceKept[i].memory->getCapacity() == bytes) {
					memory = gSurfaceKept[i].memory;
					clear = gSurfaceKept[i].clear;
					gSurfaceKept[i].memory = NULL;
				}
			}
		}
		gSurfacesGivenAgain += memory != NULL;
		IOLockUnlock(gSurfaceKeptLock);
		if (memory != NULL && !clear) {
			bzero(memory->getBytesNoCopy(), gSurfaceClear ? bytes : PAGE_SIZE);
		}
	}
	if (memory == NULL) {
		memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, bytes,
		    PAGE_SIZE);
	}
	if (memory == NULL && bytes >= SURFACE_KEEP_FROM && gSurfaceKeptLock != NULL) {
		/*
		 * No room in the kernel's range for big data buffers (2026-11-03: 11 MB refused with 3 GB of memory free). The
		 * pieces kept are in that range too: they are let go, and it is tried once more.
		 */
		IOBufferMemoryDescriptor * gone[SURFACE_KEPT];
		unsigned n = 0;
		static uint32_t refused;
		uint32_t range = 0, taken = 0, hole = 0;

		IOLockLock(gSurfaceKeptLock);
		for (unsigned i = 0; i < SURFACE_KEPT; i++) {
			if (gSurfaceKept[i].memory != NULL && !gSurfaceKept[i].busy) {
				gone[n++] = gSurfaceKept[i].memory;
				gSurfaceKept[i].memory = NULL;
			}
		}
		IOLockUnlock(gSurfaceKeptLock);
		for (unsigned i = 0; i < n; i++) {
			gone[i]->release();
		}
		if (n != 0) {
			memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
			    bytes, PAGE_SIZE);
		}
		if (refused < 8 || refused % 100 == 0) {
			hakios_data_range(&range, &taken, &hole);
			IOLog("MiniIOSurface: no room for a surface of %lu KB: %s %u kept pieces were let go; the kernel's range for big "
			    "data buffers %u MB, %u taken, the biggest hole %u MB\n", (unsigned long)(bytes >> 10),
			    memory != NULL ? "made once" : "refused although", n, range, taken, hole);
		}
		refused++;
	}
	return memory;
}

/*
 * A surface is gone: its memory is kept for the next, if it is big and nobody else has it. When
 * all the places are taken, it takes the place of the piece kept longest: pieces of a size nobody
 * asks for again (a big picture made once) once stayed there for good, and then no frame's memory
 * was kept any more -- each made afresh and freed (2 to 4 ms, and 1 to 2) instead of 0.3 and 0.05.
 */
static void
surfaceMemoryBack(IOBufferMemoryDescriptor * memory)
{
	IOBufferMemoryDescriptor * evicted = NULL;

	if (memory->getCapacity() >= SURFACE_KEEP_FROM && memory->getRetainCount() != 1) {
		OSIncrementAtomic(&gSurfacesNotKept[0]);
	}
	if (memory->getCapacity() >= SURFACE_KEEP_FROM && memory->getRetainCount() == 1 && gSurfaceKeptLock != NULL) {
		int oldest = -1;

		IOLockLock(gSurfaceKeptLock);
		for (unsigned i = 0; i < SURFACE_KEPT && memory != NULL; i++) {
			if (gSurfaceKept[i].memory == NULL) {
				gSurfaceKept[i].memory = memory;
				gSurfaceKept[i].clear = gSurfaceKept[i].busy = false;
				gSurfaceKept[i].since = mach_absolute_time();
				memory = NULL;
			} else if (!gSurfaceKept[i].busy && (oldest < 0 || gSurfaceKept[i].since < gSurfaceKept[oldest].since)) {
				oldest = (int) i;
			}
		}
		if (memory != NULL && oldest >= 0) {
			evicted = gSurfaceKept[oldest].memory;
			gSurfaceKept[oldest].memory = memory;
			gSurfaceKept[oldest].clear = gSurfaceKept[oldest].busy = false;
			gSurfaceKept[oldest].since = mach_absolute_time();
			memory = NULL;
			gSurfacesNotKept[1]++;
		}
		IOLockUnlock(gSurfaceKeptLock);
		if (evicted != NULL) {
			evicted->release();
		}
		if (memory == NULL) {
			if (gSurfaceClear) {
				AbsoluteTime deadline;

				clock_interval_to_deadline(SURFACE_CLEAR_MS, kMillisecondScale, &deadline);
				thread_call_enter_delayed(gSurfaceClearing, deadline);
			}
			return;
		}
	}
	memory->release();
}

void
MiniIOSurface::free(void)
{
	uint64_t began = mach_absolute_time();

	if (traced && kpixels != NULL) {
		uint32_t nonzero = 0, middle = 0;

		for (uint32_t at = 0; at + 4 <= info.allocSize; at += 64) {
			nonzero += kpixels[at] != 0 || kpixels[at + 1] != 0 || kpixels[at + 2] != 0 || kpixels[at + 3] != 0;
		}
		memcpy(&middle, kpixels + (info.allocSize / 2 & ~3u), 4);
		traceLine("MiniIOSurface: surface %u (%ux%u) goes: of every 64 bytes %u of %u begin with a pixel that is not 0, one in "
		    "the middle %#010x\n", sid, info.width, info.height, nonzero, info.allocSize / 64, middle);
	}

	OSSafeReleaseNULL(values);
	kreadPixels = NULL;
	OSSafeReleaseNULL(readMap);
	OSSafeReleaseNULL(clientMap);
	if (client != NULL) {
		client->complete();
		client->release();
		client = NULL;
	}
	if (scanPhys != 0) {
		scanoutGive(scanPhys);
		scanPhys = 0;
	}
	if (memory != NULL) {
		surfaceMemoryBack(memory);
		memory = NULL;
	}
	OSObject::free();
	OSAddAtomic64((SInt64) (mach_absolute_time() - began), (SInt64 *) &gSurfaceFreeing);
	OSIncrementAtomic(&gSurfacesFreed);
}

/* How many surfaces were made and freed since this was last asked, and the microseconds each took on average. */
void
MiniIOSurfaceCost(uint32_t * made, uint64_t * making, uint32_t * freed, uint64_t * freeing, uint32_t * again)
{
	uint64_t nanos;

	*again = OSBitAndAtomic(0, &gSurfacesGivenAgain);

	*made = OSBitAndAtomic(0, &gSurfacesMade);
	*freed = OSBitAndAtomic(0, &gSurfacesFreed);
	absolutetime_to_nanoseconds(gSurfaceMaking, &nanos);
	*making = *made ? nanos / NSEC_PER_USEC / *made : 0;
	absolutetime_to_nanoseconds(gSurfaceFreeing, &nanos);
	*freeing = *freed ? nanos / NSEC_PER_USEC / *freed : 0;
	gSurfaceMaking = gSurfaceFreeing = 0;
}

/* The values changed: a new seed, and how much room a client needs to fetch them. */
void
MiniIOSurface::updateValuesState(void)
{
	struct minisurf_shared * sh = shared();
	uint32_t size = 0;

	if (values != NULL && values->getCount() != 0) {
		OSSerialize * s = OSSerialize::binaryWithCapacity(4096);
		if (s != NULL) {
			if (values->serialize(s)) {
				size = s->getLength() + 8;
			}
			s->release();
		}
	}
	sh->valuesSeed = (sh->valuesSeed + 2) | 1;
	sh->valuesSize = size;
}

static uint32_t
dictNumber(OSDictionary * dict, const char * key, uint32_t missing)
{
	OSObject * obj = dict ? dict->getObject(key) : NULL;
	OSNumber * num = OSDynamicCast(OSNumber, obj);

	if (num != NULL) {
		return num->unsigned32BitValue();
	}
	if (obj == kOSBooleanTrue) {
		return 1;
	}
	if (obj == kOSBooleanFalse) {
		return 0;
	}
	return missing;
}

static uint32_t
alignUp(uint64_t value, uint32_t to)
{
	return (uint32_t) ((value + to - 1) / to * to);
}

/* Bytes per element when the client did not say. */
static uint32_t
defaultBytesPerElement(uint32_t format)
{
	switch (format) {
	case FOURCC('L', '0', '0', '8'):
	case FOURCC('A', '0', '0', '8'):
	case 0x00000008:
		return 1;
	case FOURCC('L', '5', '6', '5'):
	case FOURCC('B', '5', '6', '5'):
	case FOURCC('L', '5', '5', '5'):
	case FOURCC('2', 'v', 'u', 'y'):
	case FOURCC('y', 'u', 'v', 's'):
	case FOURCC('y', 'u', 'v', 'f'):
	case FOURCC('L', '0', '1', '6'):
	case FOURCC('L', '0', '0', 'h'):
		return 2;
	case FOURCC('R', 'G', 'h', 'A'):
		return 8;
	case FOURCC('R', 'G', 'f', 'A'):
		return 16;
	default:
		return 4;
	}
}

/*
 * Two-plane YCbCr formats: luma, then interleaved chroma.
 * Returns false for anything else. *wide: 10-bit samples in 16 bits.
 */
static bool
biplanarLayout(uint32_t format, uint32_t * hsub, uint32_t * vsub, bool * wide)
{
	switch (format) {
	case FOURCC('4', '2', '0', 'v'): case FOURCC('4', '2', '0', 'f'):
		*hsub = 2; *vsub = 2; *wide = false; return true;
	case FOURCC('4', '2', '2', 'v'): case FOURCC('4', '2', '2', 'f'):
		*hsub = 2; *vsub = 1; *wide = false; return true;
	case FOURCC('4', '4', '4', 'v'): case FOURCC('4', '4', '4', 'f'):
		*hsub = 1; *vsub = 1; *wide = false; return true;
	case FOURCC('x', '4', '2', '0'): case FOURCC('x', 'f', '2', '0'):
		*hsub = 2; *vsub = 2; *wide = true; return true;
	case FOURCC('x', '4', '2', '2'): case FOURCC('x', 'f', '2', '2'):
		*hsub = 2; *vsub = 1; *wide = true; return true;
	case FOURCC('x', '4', '4', '4'): case FOURCC('x', 'f', '4', '4'):
		*hsub = 1; *vsub = 1; *wide = true; return true;
	default:
		return false;
	}
}

static void
describeComponents(struct minisurf_plane * plane, uint32_t format)
{
	/* in memory order; names: 1 alpha, 2 red, 3 green, 4 blue */
	static const uint8_t bgra[4] = { 4, 3, 2, 1 };
	static const uint8_t rgba[4] = { 2, 3, 4, 1 };
	const uint8_t * names;

	if (format == FOURCC('B', 'G', 'R', 'A')) {
		names = bgra;
	} else if (format == FOURCC('R', 'G', 'B', 'A')) {
		names = rgba;
	} else {
		return;
	}
	plane->componentCount = 4;
	for (unsigned i = 0; i < 4; i++) {
		plane->componentBitDepth[i] = 8;
		plane->componentBitOffset[i] = (uint8_t) (8 * i);
		plane->componentName[i] = names[i];
		plane->componentType[i] = 1;            /* unsigned integer */
		plane->componentRange[i] = 1;           /* full range */
	}
}

/*
 * Make a surface from the properties a client gave to IOSurfaceCreate().
 * Returned with one holder, and entered in the table.
 */
static MiniIOSurface *
surfaceCreate(OSDictionary * props, IOReturn * error)
{
	MiniIOSurface * s;
	struct minisurf_result * info;
	uint32_t width, height, format, bpe, ew, eh, bpr, alloc, offset, planeCount = 0;
	uint32_t hsub, vsub;
	bool wide, onePlane = false;
	OSArray * planeInfo;
	OSNumber * wrapped;
	uint64_t needed;

	*error = kIOReturnBadArgument;
	width = dictNumber(props, "IOSurfaceWidth", 0);
	height = dictNumber(props, "IOSurfaceHeight", 0);
	format = dictNumber(props, "IOSurfacePixelFormat", 0);
	/*
	 * Ten bits a colour, packed into 32-bit pixels: what a device with a wide-gamut display
	 * (the iPhone X is one) asks for when it wants a picture of the screen, a snapshot for a
	 * transition for instance. CoreAnimation's software renderer does not draw into those
	 * ("SW renderer invalid destination format w30r": the transition comes out black), and
	 * there is no wide gamut on this panel anyway. The surface is made as ordinary BGRA of
	 * the same geometry, and says so: whoever uses it reads the format back from the surface.
	 */
	if (format == 'w30r' || format == 'l10r' || format == 'w30R') {
		format = 'BGRA';
	}
	/*
	 * The same with alpha in a plane of its own: what CoreAnimation makes the screen's own
	 * surfaces of once it draws with a GPU's renderer (OpenGL ES, userland/src/eagl.c) instead
	 * of its software one. One plane of BGRA here too; the framebuffer shows nothing else.
	 */
	if (format == 'b3a8') {
		format = 'BGRA';
		onePlane = true;
	}
	ew = dictNumber(props, "IOSurfaceElementWidth", 1);
	eh = dictNumber(props, "IOSurfaceElementHeight", 1);
	bpe = dictNumber(props, "IOSurfaceBytesPerElement", 0);
	offset = dictNumber(props, "IOSurfaceOffset", 0);
	if (width > MINISURF_MAX_DIMENSION || height > MINISURF_MAX_DIMENSION || ew == 0 || eh == 0 || ew > 255 || eh > 255) {
		return NULL;
	}
	if (props->getObject("IOSurfaceAddressRanges") != NULL) {
		IOLog("MiniIOSurface: wrapping client memory in pieces is not supported\n");
		*error = kIOReturnUnsupported;
		return NULL;
	}
	/*
	 * A surface around memory the client has already: CoreAnimation's OpenGL ES renderer makes
	 * them around pictures it has in memory (an application's icon, a layer's contents as the
	 * application has drawn them), to hand them to the GPU as they are. The surface's pixels
	 * are that memory itself, not a copy: the picture goes on being drawn into after the
	 * surface is made, and whoever looks at the surface is to see what is there now.
	 */
	wrapped = OSDynamicCast(OSNumber, props->getObject("IOSurfaceAddress"));

	s = OSTypeAlloc(MiniIOSurface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		*error = kIOReturnNoMemory;
		return NULL;
	}
	info = &s->info;

	planeInfo = onePlane ? NULL : OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	needed = 0;
	if (planeInfo != NULL && planeInfo->getCount() != 0) {
		planeCount = planeInfo->getCount();
		if (planeCount > MINISURF_MAX_PLANES) {
			IOLog("MiniIOSurface: %u planes asked for, %u supported\n", planeCount, MINISURF_MAX_PLANES);
			s->release();
			return NULL;
		}
		for (uint32_t i = 0; i < planeCount; i++) {
			OSDictionary * pd = OSDynamicCast(OSDictionary, planeInfo->getObject(i));
			struct minisurf_plane * p = &s->planes[i];
			uint32_t pew = dictNumber(pd, "IOSurfacePlaneElementWidth", 1);
			uint32_t peh = dictNumber(pd, "IOSurfacePlaneElementHeight", 1);

			if (pew == 0 || peh == 0 || pew > 255 || peh > 255) {
				s->release();
				return NULL;
			}
			p->width = dictNumber(pd, "IOSurfacePlaneWidth", width);
			p->height = dictNumber(pd, "IOSurfacePlaneHeight", height);
			/* (11-16, oosexgang 7822f30) a plane is no bigger than a surface may be: the sizes below must not wrap */
			if (p->width > MINISURF_MAX_DIMENSION || p->height > MINISURF_MAX_DIMENSION) {
				s->release();
				return NULL;
			}
			p->bytesPerElement = (uint16_t) dictNumber(pd, "IOSurfacePlaneBytesPerElement", bpe ? bpe : 1);
			p->elementWidth = (uint8_t) pew;
			p->elementHeight = (uint8_t) peh;
			p->bytesPerRow = dictNumber(pd, "IOSurfacePlaneBytesPerRow", 0);
			if (p->bytesPerRow == 0) {
				p->bytesPerRow = alignUp((uint64_t) ((p->width + pew - 1) / pew) * p->bytesPerElement, MINISURF_ROW_ALIGN);
			}
			p->size = dictNumber(pd, "IOSurfacePlaneSize", 0);
			if (p->size == 0) {
				/* (in 64 bits: a stride of the caller's times the rows can pass 32) */
				uint64_t planeBytes = (uint64_t) p->bytesPerRow * ((p->height + peh - 1) / peh);

				if (planeBytes > MINISURF_MAX_ALLOC) {
					s->release();
					return NULL;
				}
				p->size = (uint32_t) planeBytes;
			}
			p->offset = dictNumber(pd, "IOSurfacePlaneOffset", dictNumber(pd, "IOSurfacePlaneBase", (uint32_t) needed));
			p->extendedPixels[0] = dictNumber(pd, "IOSurfacePlaneExtendedPixelsOnLeft", 0);
			p->extendedPixels[1] = dictNumber(pd, "IOSurfacePlaneExtendedPixelsOnRight", 0);
			p->extendedPixels[2] = dictNumber(pd, "IOSurfacePlaneExtendedPixelsOnTop", 0);
			p->extendedPixels[3] = dictNumber(pd, "IOSurfacePlaneExtendedPixelsOnBottom", 0);
			if ((uint64_t) p->offset + p->size > needed) {
				needed = (uint64_t) p->offset + p->size;
			}
		}
	} else if (biplanarLayout(format, &hsub, &vsub, &wide) && width != 0 && height != 0) {
		struct minisurf_plane * y = &s->planes[0], * c = &s->planes[1];

		planeCount = 2;
		y->width = width;
		y->height = height;
		y->bytesPerElement = wide ? 2 : 1;
		y->elementWidth = y->elementHeight = 1;
		y->bytesPerRow = alignUp((uint64_t) width * y->bytesPerElement, MINISURF_ROW_ALIGN);
		y->size = y->bytesPerRow * height;
		y->offset = 0;
		c->width = (width + hsub - 1) / hsub;
		c->height = (height + vsub - 1) / vsub;
		c->bytesPerElement = wide ? 4 : 2;
		c->elementWidth = c->elementHeight = 1;
		c->bytesPerRow = alignUp((uint64_t) c->width * c->bytesPerElement, MINISURF_ROW_ALIGN);
		c->size = c->bytesPerRow * c->height;
		c->offset = y->size;
		needed = (uint64_t) c->offset + c->size;
	}

	if (bpe == 0) {
		bpe = planeCount ? s->planes[0].bytesPerElement : defaultBytesPerElement(format);
	}
	bpr = dictNumber(props, "IOSurfaceBytesPerRow", 0);
	if (bpr == 0) {
		bpr = planeCount ? s->planes[0].bytesPerRow
		    : alignUp((uint64_t) ((width + ew - 1) / ew) * bpe, MINISURF_ROW_ALIGN);
	}
	if (planeCount == 0) {
		needed = (uint64_t) bpr * ((height + eh - 1) / eh);
		/* the one implicit plane, for the per-plane getters */
		s->planes[0].width = width;
		s->planes[0].height = height;
		s->planes[0].bytesPerRow = bpr;
		s->planes[0].bytesPerElement = (uint16_t) bpe;
		s->planes[0].elementWidth = (uint8_t) ew;
		s->planes[0].elementHeight = (uint8_t) eh;
		s->planes[0].size = (uint32_t) needed;
		describeComponents(&s->planes[0], format);
	}
	needed += offset;
	alloc = dictNumber(props, "IOSurfaceAllocSize", 0);
	if (alloc < needed) {
		/*
		 * (11-20) the first 8, then one every 30 s with how many since: CoreAnimation asks for the last row without its
		 * padding (rows x (height - 1) + the pixels), ~20 a second while text and icons are drawn -- it pushed every
		 * other line out of the kernel's log within ~100 s (the owner's walk, its frame numbers lost).
		 */
		static uint32_t short_n, short_since;
		static uint64_t short_at;
		uint64_t short_now = mach_absolute_time(), short_gap;

		nanoseconds_to_absolutetime(30 * NSEC_PER_SEC, &short_gap);
		if (alloc != 0 && (OSIncrementAtomic((SInt32 *) &short_n) < 8 || short_now - short_at >= short_gap)) {
			IOLog("MiniIOSurface: alloc size %u too small for %ux%u '%.4s', using %llu (%u more since the last such line)\n",
			    alloc, width, height, (const char *) &format, needed, short_since);
			short_at = short_now;
			short_since = 0;
		} else if (alloc != 0) {
			short_since++;
		}
		if (needed > MINISURF_MAX_ALLOC) {
			s->release();
			return NULL;
		}
		alloc = (uint32_t) needed;
	}
	if (alloc == 0 || alloc > MINISURF_MAX_ALLOC) {
		s->release();
		return NULL;
	}
	if (wrapped == NULL) {
		alloc = alignUp(alloc, (uint32_t) PAGE_SIZE);
	} else {
		/* (the memory is as big as its owner says, and not a byte of ours is added to it) */
		alloc = dictNumber(props, "IOSurfaceAllocSize", (uint32_t) needed);
		/* (11-16, oosexgang 7822f30) the owner's number replaced the checked one: it gets the same limits */
		if (alloc == 0 || alloc > MINISURF_MAX_ALLOC) {
			s->release();
			return NULL;
		}
	}

	uint64_t scanPhys = 0;

	if (wrapped == NULL && planeCount == 0 && bpe == 4 && gScanoutWidth != 0 && width == gScanoutWidth &&
	    height == gScanoutHeight && offset == 0) {
		scanPhys = scanoutTake(alloc);
	}
	s->memory = surfaceMemory((vm_size_t) PAGE_SIZE + (wrapped != NULL || scanPhys != 0 ? 0 : alloc));
	if (s->memory == NULL) {
		IOLog("MiniIOSurface: no memory for %u bytes (%u surfaces, %llu MB in use)\n", alloc, gSurfaceCount,
		    gSurfaceBytes >> 20);
		s->release();
		*error = kIOReturnNoMemory;
		return NULL;
	}
	s->kbase = (uint8_t *) s->memory->getBytesNoCopy();
	s->values = OSDictionary::withCapacity(4);
	s->kpixels = s->kbase + PAGE_SIZE;
	if (scanPhys != 0) {
		/* the pixels in a scan-out slot: made a surface around, as a program's memory is, but mapped by every program */
		s->scanPhys = scanPhys;                 /* (from here the slot goes back with the surface) */
		s->client = IOMemoryDescriptor::withPhysicalAddress(scanPhys, alloc, kIODirectionInOut);
		if (s->client != NULL && s->client->prepare() != kIOReturnSuccess) {
			OSSafeReleaseNULL(s->client);
		}
		if (s->client != NULL) {
			s->clientMap = s->client->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
		}
		if (s->clientMap == NULL) {
			IOLog("MiniIOSurface: the scan-out slot %#llx cannot be mapped\n", scanPhys);
			s->release();
			*error = kIOReturnNoMemory;
			return NULL;
		}
		s->kpixels = (uint8_t *) s->clientMap->getVirtualAddress();
		bzero(s->kpixels, alloc);
		__asm__ volatile ("dsb sy" ::: "memory");
		/* (and cached, for the framebuffer's reads alone: MiniIOSurface.h readMap. Without it, those read uncached.
		 * Writable, though nothing writes through it: dc ivac is checked as a write) */
		s->readMap = s->client->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackCache);
		s->kreadPixels = s->readMap != NULL ? (uint8_t *) s->readMap->getVirtualAddress() : NULL;
	}
	if (wrapped != NULL) {
		s->clientTask = current_task();
		s->clientTaskID = get_task_uniqueid(s->clientTask);
		s->clientAddress = wrapped->unsigned64BitValue();
		IOReturn held = kIOReturnNoMemory;

		/* (held for writing if it can be written, which a picture that is only shown need not be) */
		for (unsigned attempt = 0; attempt < 2 && held != kIOReturnSuccess; attempt++) {
			OSSafeReleaseNULL(s->client);
			s->client = IOMemoryDescriptor::withAddressRange(s->clientAddress, alloc,
			    attempt == 0 ? kIODirectionInOut : kIODirectionOut, s->clientTask);
			held = s->client != NULL ? s->client->prepare() : kIOReturnNoMemory;
		}
		if (held == kIOReturnSuccess) {
			s->clientMap = s->client->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
		} else {
			OSSafeReleaseNULL(s->client);
		}
		if (s->clientMap == NULL) {
			if (gSurfaceUnheld++ < 8) {
				IOLog("MiniIOSurface: the memory to make a surface around (%u bytes at %#llx) cannot be %s (%#x)\n", alloc,
				    s->clientAddress, held == kIOReturnSuccess ? "seen from here" : "held", held);
			}
			s->release();
			*error = kIOReturnVMError;
			return NULL;
		}
		s->kpixels = (uint8_t *) s->clientMap->getVirtualAddress();
	}

	info->allocSize = alloc;
	info->width = width;
	info->height = height;
	info->bytesPerRow = bpr;
	info->offset = offset;
	info->pixelFormat = format;
	info->planeCount = planeCount;
	info->bytesPerElement = (uint16_t) bpe;
	info->elementWidth = (uint8_t) ew;
	info->elementHeight = (uint8_t) eh;
	info->cacheMode = dictNumber(props, "IOSurfaceCacheMode", 0);
	info->subsampling = (uint8_t) dictNumber(props, "IOSurfaceSubsampling", 0);
	info->prohibitUseCount = (uint8_t) dictNumber(props, "IOSurfaceProhibitUseCount", 0);
	info->sliceCount = dictNumber(props, "IOSurfaceSliceCount", 0);
	info->protectionOptions = dictNumber(props, "IOSurfaceProtectionOptions", 0);

	IOLockLock(gSurfaceLock);
	uint32_t sid = 0;
	for (uint32_t tries = 0; tries < MINISURF_TABLE_SIZE - 1; tries++) {
		uint32_t candidate = gSurfaceNext;

		gSurfaceNext = (gSurfaceNext + 1 < MINISURF_TABLE_SIZE) ? gSurfaceNext + 1 : 1;
		if (gSurfaceTable[candidate] == NULL) {
			sid = candidate;
			break;
		}
	}
	if (sid == 0) {
		IOLockUnlock(gSurfaceLock);
		IOLog("MiniIOSurface: the surface table is full\n");
		s->release();
		*error = kIOReturnNoResources;
		return NULL;
	}
	s->sid = sid;
	s->holders = 1;
	info->sid = sid;
	info->traceID = sid;
	gSurfaceTable[sid] = s;                 /* the table owns the object until the last holder goes */
	gSurfaceCount++;
	gSurfaceBytes += alloc;

	struct minisurf_shared * sh = s->shared();
	sh->registryID = 0x100000000ULL + sid;
	sh->seed = 1;
	sh->valuesSeed = 1;
	sh->pixelSizeCasting = (uint8_t) dictNumber(props, "IOSurfacePixelSizeCastingAllowed", 1);
	sh->displayable = 1;
	sh->sysMemOnly = (uint8_t) dictNumber(props, "IOSurfaceSysMemOnly", 0);
	IOLockUnlock(gSurfaceLock);

	*error = kIOReturnSuccess;
	return s;
}

/* With the lock held. */
static void
surfaceHold(MiniIOSurface * s)
{
	s->holders++;
}

/* With the lock held. The caller must not touch the surface afterwards. */
static void
surfaceUnhold(MiniIOSurface * s)
{
	if (--s->holders != 0) {
		return;
	}
	gSurfaceTable[s->sid] = NULL;
	gSurfaceCount--;
	gSurfaceBytes -= s->info.allocSize;
	s->release();
}

MiniIOSurface *
MiniIOSurfaceCopy(uint32_t sid)
{
	MiniIOSurface * s = NULL;

	if (gSurfaceLock == NULL || sid == 0 || sid >= MINISURF_TABLE_SIZE) {
		return NULL;
	}
	IOLockLock(gSurfaceLock);
	s = gSurfaceTable[sid];
	if (s != NULL) {
		surfaceHold(s);
	}
	IOLockUnlock(gSurfaceLock);
	return s;
}

/* How many surfaces there are and how much (wired) memory they hold: for the kernel's memory report. */
extern "C" void
MiniIOSurfaceUsage(uint32_t * count, uint64_t * bytes)
{
	*count = gSurfaceCount;
	*bytes = gSurfaceBytes;
}

void
MiniIOSurfaceDrop(MiniIOSurface * s)
{
	if (s == NULL) {
		return;
	}
	IOLockLock(gSurfaceLock);
	surfaceUnhold(s);
	IOLockUnlock(gSurfaceLock);
}

/*
 * The display's use of a surface, in the first category with its users' (useCountCommon below): a surface the engine
 * scans out reads as in use for as long as it does, as an iPhone's display says of its own -- so that whoever draws
 * into surfaces in turn and asks IOSurfaceIsInUse() first takes another (MiniIOMobileFramebuffer.cpp, fb_swap_early).
 */
void
MiniIOSurfaceUse(MiniIOSurface * s, int delta)
{
	if (s == NULL || gSurfaceLock == NULL) {
		return;
	}
	IOLockLock(gSurfaceLock);
	if (delta > 0 || s->useCount[0] >= (uint32_t) -delta) {
		s->useCount[0] += delta;
		s->shared()->useCount = (uint64_t) s->useCount[1] << 32 | s->useCount[0];
	}
	IOLockUnlock(gSurfaceLock);
}

MiniIOSurface *
MiniIOSurfaceCreateSimple(uint32_t width, uint32_t height, uint32_t pixelFormat)
{
	OSDictionary * props = OSDictionary::withCapacity(4);
	MiniIOSurface * s = NULL;
	IOReturn error;

	if (props == NULL || gSurfaceLock == NULL) {
		OSSafeReleaseNULL(props);
		return NULL;
	}
	OSNumber * n;
	n = OSNumber::withNumber(width, 32); props->setObject("IOSurfaceWidth", n); n->release();
	n = OSNumber::withNumber(height, 32); props->setObject("IOSurfaceHeight", n); n->release();
	n = OSNumber::withNumber(pixelFormat, 32); props->setObject("IOSurfacePixelFormat", n); n->release();
	s = surfaceCreate(props, &error);
	props->release();
	return s;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* What a Mach send right for a surface points at. Holds the surface while any right exists. */
class IOSurfaceSendRight : public OSObject
{
	OSDeclareDefaultStructors(IOSurfaceSendRight);

public:
	MiniIOSurface * surface;

	virtual bool
	init(void) APPLE_KEXT_OVERRIDE
	{
		return OSObject::init();
	}
	virtual void free(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOSurfaceSendRight, OSObject);

void
IOSurfaceSendRight::free(void)
{
	MiniIOSurfaceDrop(surface);
	surface = NULL;
	OSObject::free();
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * Shared events (12-04, boot-arg surf_events=1; issue: "IOSurfaceSharedEventAddEventListener failed: e00002c7" in
 * every Metal app that listens on an MTLSharedEvent -- SystemCheck, SpringBoard, Maps, Telegram, Flutter). What
 * IOSurface.framework (20F66) asks of IOSurfaceRootUserClient, read from its code:
 *   36 create: out { the event's port (a send right in the caller), the user address of its 64-bit value }
 *   38 look up from its port: in { port }; out { 0, the value's address in this task, a trace id }
 *   37 set value: in { port, value }                  45 wait: in { port, value, timeout ms } (reached: success)
 *   40 add listener (asynchronous: reference [1] the framework's callback, [2] the listener): kept
 *   41 remove listener: in { listener }                39 notify: in { port, listener, event, block, value }
 *   42 signal from a surface: in { surface, b, port, a } (a taken for the value: a guess)
 * The value is read by the framework itself from the page (signaledValue makes no call): one page, mapped read only
 * into each task that has the event. A notification is one async result per registration, kIOReturnSuccess (the
 * framework asserts it) with { block, event, value }, sent once the value has reached the one asked for.
 */
class IOSurfaceSharedEventObj : public OSObject
{
	OSDeclareDefaultStructors(IOSurfaceSharedEventObj);

public:
	IOBufferMemoryDescriptor *      page;
	volatile uint64_t *             value;          /* (in the page) */
	uint64_t                        traceID;

	virtual bool
	init(void) APPLE_KEXT_OVERRIDE
	{
		return OSObject::init();
	}
	virtual void free(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOSurfaceSharedEventObj, OSObject);

void
IOSurfaceSharedEventObj::free(void)
{
	OSSafeReleaseNULL(page);
	value = NULL;
	OSObject::free();
}

static IOLock * gEventLock;
static uint64_t gEventTraceIDs;

static IOSurfaceSharedEventObj *
eventCreate(void)
{
	IOSurfaceSharedEventObj * ev = OSTypeAlloc(IOSurfaceSharedEventObj);

	if (ev == NULL || !ev->init()) {
		OSSafeReleaseNULL(ev);
		return NULL;
	}
	ev->page = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
	    page_size, page_size);
	if (ev->page == NULL) {
		ev->release();
		return NULL;
	}
	ev->value = (volatile uint64_t *) ev->page->getBytesNoCopy();
	bzero(ev->page->getBytesNoCopy(), page_size);
	ev->traceID = OSIncrementAtomic64((volatile SInt64 *) &gEventTraceIDs) + 1;
	return ev;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOCoreSurfaceRoot : public IOService
{
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

bool
IOCoreSurfaceRoot::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	setName("IOCoreSurfaceRoot");
	registerService();
	return true;
}

void
MiniIOSurfaceStart(IOService * provider)
{
	IOCoreSurfaceRoot * root;

	gSurfaceLock = IOLockAlloc();
	gSurfaceKeptLock = IOLockAlloc();
	gEventLock = IOLockAlloc();
	gAsyncLock = IOLockAlloc();
	if (!PE_parse_boot_arg_str("surftrace_of", gSurfaceTraceOf, sizeof(gSurfaceTraceOf))) {
		gSurfaceTraceOf[0] = 0;
	}
	gSurfaceClearing = thread_call_allocate(surfaceMemoryClear, NULL);
	root = OSTypeAlloc(IOCoreSurfaceRoot);
	if (root == NULL || !root->init() || !root->attach(provider)) {
		OSSafeReleaseNULL(root);
		IOLog("MiniIOSurface: cannot create the root service\n");
		return;
	}
	if (!root->start(provider)) {
		root->detach(provider);
		IOLog("MiniIOSurface: the root service did not start\n");
	}
	root->release();
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* One surface as one client has it. */
struct minisurf_client_ref {
	MiniIOSurface * surface;                /* held */
	IOMemoryMap *   map;                    /* the whole of it in the client's address space */
	IOMemoryMap *   pixelMap;               /* ... the pixels, where those are another client's memory */
	uint32_t        use[2];                 /* what this client added to the use counts */
	bool            detached;               /* the client let go of it and will release shortly */
};

class IOSurfaceRootUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t                          fTask;
	struct minisurf_client_ref *    fRefs;
	uint32_t                        fRefCount;
	uint32_t                        fRefCapacity;
	IOExternalTrap                  fTraps[kSurfaceTrapCount];

	struct minisurf_client_ref * findRef(uint32_t sid, bool detached);
	struct minisurf_client_ref * addRef(MiniIOSurface * surface);
	void dropRef(struct minisurf_client_ref * ref);
	IOReturn returnSurface(struct minisurf_client_ref * ref, bool known, IOExternalMethodArguments * args);

	IOReturn methodInit(IOExternalMethodArguments * args);
	IOReturn methodCreate(IOExternalMethodArguments * args);
	IOReturn methodWrapClientImage(IOExternalMethodArguments * args);
	IOReturn methodLookup(IOExternalMethodArguments * args);
	IOReturn methodLookupFromPort(IOExternalMethodArguments * args);
	IOReturn methodCreatePort(IOExternalMethodArguments * args);
	IOReturn methodSetValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize);
	IOReturn methodCopyValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize);
	IOReturn methodRemoveValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize);
	IOReturn methodSetBulkAttachments(const uint8_t * in, size_t inSize);

	IOReturn trapIncrementUseCount(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapDecrementUseCount(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapLock(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapUnlock(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapDetach(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn trapRelease(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6);
	IOReturn lockCommon(uint32_t sid, uint32_t options, user_addr_t seedOut);
	IOReturn useCountCommon(uint32_t sid, uint32_t category, int delta);

	/* (surf_events=1) the shared events this task has mapped, and its listeners (both under gEventLock) */
	struct minisurf_event_map {
		IOSurfaceSharedEventObj *       event;          /* held */
		IOMemoryMap *                   map;            /* its page in this task, read only */
	}                               fEventMaps[64];
	uint32_t                        fEventMapCount;
	struct minisurf_listener {
		uint64_t                        listener;       /* the framework's IOSurfaceSharedEventListener */
		OSAsyncReference64              ref;            /* its wake port and callback (released at removal) */
	}                               fListeners[32];
	uint32_t                        fListenerCount;

	IOReturn eventMethod(uint32_t selector, IOExternalMethodArguments * args);
	IOSurfaceSharedEventObj * eventFromPort(uint64_t port);
	mach_vm_address_t eventAddress(IOSurfaceSharedEventObj * ev);
	void eventsClose(void);

public:
	io_user_reference_t * eventListenerRef(uint64_t listener);     /* (gEventLock held; NULL: none) */
	/* (IOUserClient's sendAsyncResult64 is protected: its subclass passes it on) */
	static void
	eventSendResult(io_user_reference_t * ref, io_user_reference_t * result, UInt32 count)
	{
		sendAsyncResult64(ref, kIOReturnSuccess, result, count);
	}
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
	virtual IOExternalTrap * getTargetAndTrapForIndex(IOService ** targetP, UInt32 index) APPLE_KEXT_OVERRIDE;
	static mach_port_name_t makeSendRight(task_t task, MiniIOSurface * surface);
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOSurfaceRootUserClient::start(IOService * provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	fTraps[kSurfaceTrapIncrementUseCount].func = (IOTrap) & IOSurfaceRootUserClient::trapIncrementUseCount;
	fTraps[kSurfaceTrapDecrementUseCount].func = (IOTrap) & IOSurfaceRootUserClient::trapDecrementUseCount;
	fTraps[kSurfaceTrapLock].func = (IOTrap) & IOSurfaceRootUserClient::trapLock;
	fTraps[kSurfaceTrapUnlock].func = (IOTrap) & IOSurfaceRootUserClient::trapUnlock;
	fTraps[kSurfaceTrapDetach].func = (IOTrap) & IOSurfaceRootUserClient::trapDetach;
	fTraps[kSurfaceTrapRelease].func = (IOTrap) & IOSurfaceRootUserClient::trapRelease;
	for (unsigned i = 0; i < kSurfaceTrapCount; i++) {
		fTraps[i].object = this;
	}
	return true;
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	eventsClose();                          /* (surf_events=1: its listeners, registrations, event pages) */
	IOLockLock(gSurfaceLock);
	while (fRefCount != 0) {
		dropRef(&fRefs[fRefCount - 1]);
	}
	IOLockUnlock(gSurfaceLock);
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOSurfaceRootUserClient::free(void)
{
	if (fRefs != NULL) {
		if (gSurfaceLock != NULL) {
			IOLockLock(gSurfaceLock);
			while (fRefCount != 0) {
				dropRef(&fRefs[fRefCount - 1]);
			}
			IOLockUnlock(gSurfaceLock);
		}
		IODelete(fRefs, struct minisurf_client_ref, fRefCapacity);
		fRefs = NULL;
	}
	IOUserClient::free();
}

/* All three with the lock held. */
struct minisurf_client_ref *
IOSurfaceRootUserClient::findRef(uint32_t sid, bool detached)
{
	for (uint32_t i = 0; i < fRefCount; i++) {
		if (fRefs[i].surface->sid == sid && fRefs[i].detached == detached) {
			return &fRefs[i];
		}
	}
	return NULL;
}

struct minisurf_client_ref *
IOSurfaceRootUserClient::addRef(MiniIOSurface * surface)
{
	struct minisurf_client_ref * ref;
	IOMemoryMap * map;

	if (fRefCount == fRefCapacity) {
		uint32_t capacity = fRefCapacity ? fRefCapacity * 2 : 16;
		struct minisurf_client_ref * refs = IONew(struct minisurf_client_ref, capacity);

		if (refs == NULL) {
			return NULL;
		}
		if (fRefs != NULL) {
			memcpy(refs, fRefs, fRefCount * sizeof(*refs));
			IODelete(fRefs, struct minisurf_client_ref, fRefCapacity);
		}
		fRefs = refs;
		fRefCapacity = capacity;
	}
	map = surface->memory->createMappingInTask(fTask, 0, kIOMapAnywhere);
	if (map == NULL) {
		IOLog("MiniIOSurface: cannot map surface %u (%u bytes) into the client\n", surface->sid, surface->info.allocSize);
		return NULL;
	}
	ref = &fRefs[fRefCount++];
	bzero(ref, sizeof(*ref));
	ref->surface = surface;
	ref->map = map;
	if (surface->client != NULL && (surface->clientTask != fTask || surface->clientTaskID != get_task_uniqueid(fTask))) {
		/* (a scan-out slot is memory outside XNU's: write-combined, which takes any access a program makes) */
		ref->pixelMap = surface->client->createMappingInTask(fTask, 0,
		    kIOMapAnywhere | (surface->scanPhys != 0 ? kIOMapWriteCombineCache : 0));
	}
	surfaceHold(surface);
	return ref;
}

void
IOSurfaceRootUserClient::dropRef(struct minisurf_client_ref * ref)
{
	MiniIOSurface * s = ref->surface;

	for (unsigned c = 0; c < 2; c++) {
		s->useCount[c] -= ref->use[c];
	}
	s->shared()->useCount = (uint64_t) s->useCount[1] << 32 | s->useCount[0];
	OSSafeReleaseNULL(ref->map);
	OSSafeReleaseNULL(ref->pixelMap);
	*ref = fRefs[--fRefCount];
	surfaceUnhold(s);
}

static uint32_t
resultSize(const MiniIOSurface * s)
{
	uint32_t planes = s->info.planeCount ? s->info.planeCount : 1;

	return (uint32_t) (sizeof(struct minisurf_result) + planes * sizeof(struct minisurf_plane));
}

/* Describe the surface to the client. known: it has the surface already, do not build a second view. */
IOReturn
IOSurfaceRootUserClient::returnSurface(struct minisurf_client_ref * ref, bool known, IOExternalMethodArguments * args)
{
	MiniIOSurface * s = ref->surface;
	uint32_t size = resultSize(s);
	struct minisurf_result * r = (struct minisurf_result *) args->structureOutput;
	mach_vm_address_t address = ref->map->getAddress();

	if (r == NULL || args->structureOutputSize < size) {
		return kIOReturnBadArgument;
	}
	*r = s->info;
	memcpy(r + 1, s->planes, size - sizeof(*r));
	r->shared = address;
	r->aux = address + MINISURF_AUX_OFFSET;
	r->base = known ? ~0ULL : s->client == NULL ? address + PAGE_SIZE :
	    ref->pixelMap != NULL ? ref->pixelMap->getAddress() : s->clientAddress;
	args->structureOutputSize = size;
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::methodInit(IOExternalMethodArguments * args)
{
	struct {
		uint32_t allocAlignMask;
		uint32_t rowAlignMask;
		uint32_t maxBytesPerRow;
		uint32_t maxWidth;
		uint32_t maxHeight;
		uint16_t reserved;
		uint16_t version;
	} reply;

	static_assert(sizeof(reply) == 0x18, "init reply");
	if (args->structureOutput == NULL || args->structureOutputSize < sizeof(reply)) {
		return kIOReturnBadArgument;
	}
	reply.allocAlignMask = (uint32_t) PAGE_MASK;
	reply.rowAlignMask = MINISURF_ROW_ALIGN - 1;
	reply.maxBytesPerRow = MINISURF_MAX_DIMENSION * 16;
	reply.maxWidth = MINISURF_MAX_DIMENSION;
	reply.maxHeight = MINISURF_MAX_DIMENSION;
	reply.reserved = 0;
	reply.version = 1;
	memcpy(args->structureOutput, &reply, sizeof(reply));
	args->structureOutputSize = sizeof(reply);
	return kIOReturnSuccess;
}

/* The serialized object in a request, or NULL. */
static OSObject *
unserialize(const uint8_t * data, size_t size)
{
	if (data == NULL || size < 4) {
		return NULL;
	}
	return OSUnserializeXML((const char *) data, size, NULL);
}

IOReturn
IOSurfaceRootUserClient::methodCreate(IOExternalMethodArguments * args)
{
	IOReturn ret;
	IOMemoryMap * inMap = NULL;
	const uint8_t * in = (const uint8_t *) args->structureInput;
	size_t inSize = args->structureInputSize;
	OSObject * obj;
	OSDictionary * props;
	MiniIOSurface * s;
	struct minisurf_client_ref * ref;
	uint64_t began = mach_absolute_time();

	if (args->scalarInputCount >= 1 && args->scalarInput[0] != 0) {
		IOLog("MiniIOSurface: child surfaces are not supported (parent %llu)\n", args->scalarInput[0]);
		return kIOReturnUnsupported;
	}
	if (args->structureInputDescriptor != NULL) {
		inMap = args->structureInputDescriptor->map(kIOMapReadOnly);
		if (inMap == NULL) {
			return kIOReturnNoMemory;
		}
		in = (const uint8_t *) inMap->getVirtualAddress();
		inSize = inMap->getLength();
	}
	obj = unserialize(in, inSize);
	OSSafeReleaseNULL(inMap);
	props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		return kIOReturnBadArgument;
	}
	uint64_t made_at = mach_absolute_time();
	s = surfaceCreate(props, &ret);
	made_at = mach_absolute_time() - made_at;
	if (s == NULL) {
		IOLog("MiniIOSurface: create failed 0x%x: %ux%u format 0x%x alloc %u\n", ret,
		    dictNumber(props, "IOSurfaceWidth", 0), dictNumber(props, "IOSurfaceHeight", 0),
		    dictNumber(props, "IOSurfacePixelFormat", 0), dictNumber(props, "IOSurfaceAllocSize", 0));
		props->release();
		return ret;
	}
	{
		char procname[32] = "?";
		static unsigned keysSaid;

		proc_selfname(procname, sizeof(procname));
		/* what a traced program asks for, key by key (the first few surfaces) */
		if (gSurfaceTraceOf[0] != 0 && strncmp(procname, gSurfaceTraceOf, strlen(gSurfaceTraceOf)) == 0 && keysSaid++ < 6) {
			OSCollectionIterator * keys = OSCollectionIterator::withCollection(props);
			char line[256];
			size_t used = 0;
			OSSymbol * key;

			line[0] = 0;
			while (keys != NULL && (key = OSDynamicCast(OSSymbol, keys->getNextObject())) != NULL && used < sizeof(line)) {
				OSNumber * n = OSDynamicCast(OSNumber, props->getObject(key));

				used += (size_t) snprintf(line + used, sizeof(line) - used, " %s=%lld", key->getCStringNoCopy(),
				    n ? (long long) n->unsigned64BitValue() : -1LL);
			}
			OSSafeReleaseNULL(keys);
			traceLine("MiniIOSurface: %s asks for a surface with%s\n", procname, line);
		}
	}
	props->release();
	{
		char procname[32] = "?";

		proc_selfname(procname, sizeof(procname));
		if (gSurfaceTraceOf[0] != 0 && strncmp(procname, gSurfaceTraceOf, strlen(gSurfaceTraceOf)) != 0) {
			procname[0] = 0;        /* (not one of those asked about: not counted) */
		}
		if (procname[0] != 0 && gSurfaceTraced < gSurfaceTrace) {
			s->traced = gSurfaceTraceOf[0] != 0;
		}
	}
	if (s->traced || (gSurfaceTraceOf[0] == 0 && gSurfaceTraced < gSurfaceTrace)) {
		char procname[32] = "?";

		gSurfaceTraced++;
		proc_selfname(procname, sizeof(procname));
		traceLine("MiniIOSurface: %s[%d] created surface %u: %ux%u '%c%c%c%c', %u bytes per row, %u planes, %u bytes\n",
		    procname, proc_selfpid(), s->sid, s->info.width, s->info.height, (int) (s->info.pixelFormat >> 24 & 0xff),
		    (int) (s->info.pixelFormat >> 16 & 0xff), (int) (s->info.pixelFormat >> 8 & 0xff),
		    (int) (s->info.pixelFormat & 0xff), s->info.bytesPerRow, s->info.planeCount, s->info.allocSize);
	}

	uint64_t mapped_at = mach_absolute_time();
	/* (11-16, oosexgang 7822f30) the surface can be gone once the creator's hold is dropped (when the reply did not go
	 * out): its size is read now, not after */
	uint32_t createdBytes = s->info.allocSize;

	IOLockLock(gSurfaceLock);
	ref = addRef(s);
	ret = ref ? returnSurface(ref, false, args) : kIOReturnNoMemory;
	if (ref != NULL && ret != kIOReturnSuccess) {
		dropRef(ref);
	}
	surfaceUnhold(s);                       /* the creator's hold; the client's own is in the ref */
	IOLockUnlock(gSurfaceLock);
	mapped_at = mach_absolute_time() - mapped_at;
	OSAddAtomic64((SInt64) (mach_absolute_time() - began), (SInt64 *) &gSurfaceMaking);
	OSIncrementAtomic(&gSurfacesMade);
	if (createdBytes >= SURFACE_KEEP_FROM) {
		/* the big ones (the window server's of the whole display): where the time to make one goes, every 5 s */
		static uint64_t since, all, making, mapping;
		static uint32_t count;
		uint64_t now = mach_absolute_time(), ns;

		count++;
		all += now - began;
		making += made_at;
		mapping += mapped_at;
		absolutetime_to_nanoseconds(now - since, &ns);
		if (since == 0) {
			since = now;
		} else if (ns >= 5 * NSEC_PER_SEC) {
			uint64_t a, m, p;

			absolutetime_to_nanoseconds(all, &a);
			absolutetime_to_nanoseconds(making, &m);
			absolutetime_to_nanoseconds(mapping, &p);
			IOLog("MiniIOSurface: %u big surfaces made, %llu us each: %llu getting the memory and the surface, %llu mapping it "
			    "for its maker; memory not kept as somebody else had it %u times, a piece kept longer put out for it %u times\n",
			    count, a / 1000 / count, m / 1000 / count, p / 1000 / count, OSBitAndAtomic(0, &gSurfacesNotKept[0]),
			    OSBitAndAtomic(0, &gSurfacesNotKept[1]));
			since = now;
			count = 0;
			all = making = mapping = 0;
		}
	}
	return ret;
}

/*
 * (the K40's, 11-16; oosexgang 759b620, APSL) A surface around a picture of the client's own (IOSurfaceWrapClientImage):
 * what CoreAnimation's OpenGL ES renderer asks for each image it is to draw from -- a picture, a glyph mask, a
 * gradient (CA::OGL::ImagingNode::render). While it was refused, the call and its refusal were 17% of backboardd's
 * display thread in Settings scrolls (psample, round b2, 11-16) and upstream's window server asked ~4000 times a
 * second. The request is 32 bytes (upstream's reading on the phone):
 *
 *     address (8), width, height, pixel format, bytes per element, bytes per row, size (4 each)
 *
 * with the size the owner's. Made as a create with IOSurfaceAddress is: the pixels are that memory itself (the GPU
 * cannot take such a surface: the render server copies it when it changes, eagl.c surface_changed), the reply a
 * create's.
 */
IOReturn
IOSurfaceRootUserClient::methodWrapClientImage(IOExternalMethodArguments * args)
{
	struct {
		uint64_t address;
		uint32_t width, height, format, bytesPerElement, bytesPerRow, size;
	} request;
	static const char * const keys[] = { "IOSurfaceWidth", "IOSurfaceHeight", "IOSurfacePixelFormat",
		                             "IOSurfaceBytesPerElement", "IOSurfaceBytesPerRow", "IOSurfaceAllocSize" };
	struct minisurf_client_ref * ref;
	OSDictionary * props;
	MiniIOSurface * s;
	IOReturn ret = kIOReturnSuccess;
	uint64_t began = mach_absolute_time();

	if (args->structureInput == NULL || args->structureInputSize < sizeof(request)) {
		return kIOReturnBadArgument;
	}
	memcpy(&request, args->structureInput, sizeof(request));
	if (request.address == 0 || request.size == 0) {
		return kIOReturnBadArgument;
	}
	props = OSDictionary::withCapacity(8);
	OSNumber * address = OSNumber::withNumber(request.address, 64);
	if (props == NULL || address == NULL) {
		OSSafeReleaseNULL(address);
		OSSafeReleaseNULL(props);
		return kIOReturnNoMemory;
	}
	props->setObject("IOSurfaceAddress", address);
	address->release();
	const uint32_t values[] = { request.width, request.height, request.format, request.bytesPerElement,
		                    request.bytesPerRow, request.size };
	for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]) && ret == kIOReturnSuccess; i++) {
		OSNumber * n = OSNumber::withNumber(values[i], 32);

		ret = n != NULL && props->setObject(keys[i], n) ? kIOReturnSuccess : kIOReturnNoMemory;
		OSSafeReleaseNULL(n);
	}
	s = ret == kIOReturnSuccess ? surfaceCreate(props, &ret) : NULL;
	props->release();
	if (s == NULL) {
		return ret != kIOReturnSuccess ? ret : kIOReturnNoMemory;
	}
	IOLockLock(gSurfaceLock);
	/*
	 * (11-22, WEEK-1121 E6) marked as a client's picture: the pixels are a CGImage's, which does not change once made,
	 * so the render server (eagl.c, gl_wrap_once=1) may copy it once and stop adding it up every frame
	 * (surface_changed: ~7 % of CoreAnimation's display thread in home flicks, census c6). Read with
	 * IOSurfaceCopyValue(surface, "HakiosWrapped").
	 */
	if (s->values != NULL) {
		s->values->setObject("HakiosWrapped", kOSBooleanTrue);
		s->updateValuesState();
	}
	ref = addRef(s);
	ret = ref ? returnSurface(ref, false, args) : kIOReturnNoMemory;
	if (ref != NULL && ret != kIOReturnSuccess) {
		dropRef(ref);
	}
	surfaceUnhold(s);                       /* the maker's hold; the client's own is in the ref */
	IOLockUnlock(gSurfaceLock);
	OSAddAtomic64((SInt64) (mach_absolute_time() - began), (SInt64 *) &gSurfaceMaking);
	OSIncrementAtomic(&gSurfacesMade);
	return ret;
}

IOReturn
IOSurfaceRootUserClient::methodLookup(IOExternalMethodArguments * args)
{
	IOReturn ret = kIOReturnNotFound;
	uint32_t sid;
	struct minisurf_client_ref * ref;

	if (args->scalarInputCount < 1) {
		return kIOReturnBadArgument;
	}
	sid = (uint32_t) args->scalarInput[0];
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref == NULL && sid != 0 && sid < MINISURF_TABLE_SIZE && gSurfaceTable[sid] != NULL) {
		ref = addRef(gSurfaceTable[sid]);
		if (ref == NULL) {
			ret = kIOReturnNoMemory;
		}
	}
	if (ref != NULL) {
		ret = returnSurface(ref, false, args);
	}
	IOLockUnlock(gSurfaceLock);
	return ret;
}

IOReturn
IOSurfaceRootUserClient::methodLookupFromPort(IOExternalMethodArguments * args)
{
	IOReturn ret;
	OSObject * obj = NULL;
	IOSurfaceSendRight * right;
	struct minisurf_client_ref * ref;
	bool known;

	if (args->scalarInputCount < 1) {
		return kIOReturnBadArgument;
	}
	ret = copyObjectForPortNameInTask(fTask, (mach_port_name_t) args->scalarInput[0], &obj);
	right = OSDynamicCast(IOSurfaceSendRight, obj);
	if (ret != kIOReturnSuccess || right == NULL || right->surface == NULL) {
		static unsigned said;

		if (said++ < 16) {
			char procname[32] = "?";

			proc_selfname(procname, sizeof(procname));
			traceLine("MiniIOSurface: %s[%d] looked up a surface from port %#llx: %s\n", procname, proc_selfpid(),
			    args->scalarInput[0], ret != kIOReturnSuccess ? "no object behind the port" : obj ? "not a surface's port" :
			    "no surface");
		}
		OSSafeReleaseNULL(obj);
		return kIOReturnBadArgument;
	}
	IOLockLock(gSurfaceLock);
	ref = findRef(right->surface->sid, false);
	known = ref != NULL;
	if (ref == NULL) {
		ref = addRef(right->surface);
	}
	ret = ref ? returnSurface(ref, known, args) : kIOReturnNoMemory;
	IOLockUnlock(gSurfaceLock);
	if (right->surface->traced) {
		char procname[32] = "?";
		uint32_t format = right->surface->info.pixelFormat, nonzero = 0, first = 0, middle = 0;
		const uint8_t * pixels = right->surface->kpixels;
		uint32_t size = right->surface->info.allocSize;

		/* what is in it by now: how many of its bytes are not zero, its first pixel and one in the middle */
		for (uint32_t at = 0; pixels != NULL && at < size; at += 64) {
			nonzero += pixels[at] != 0 || pixels[at + 1] != 0 || pixels[at + 2] != 0 || pixels[at + 3] != 0;
		}
		if (pixels != NULL && size >= 8) {
			memcpy(&first, pixels, 4);
			memcpy(&middle, pixels + (size / 2 & ~3u), 4);
		}
		proc_selfname(procname, sizeof(procname));
		traceLine("MiniIOSurface: %s[%d] looked up surface %u (%ux%u '%c%c%c%c') from a port: %#x; of every 64 bytes %u of %u "
		    "begin with a pixel that is not 0, the first %#010x, one in the middle %#010x\n", procname, proc_selfpid(),
		    right->surface->sid, right->surface->info.width, right->surface->info.height, (int) (format >> 24 & 0xff),
		    (int) (format >> 16 & 0xff), (int) (format >> 8 & 0xff), (int) (format & 0xff), ret, nonzero, size / 64, first, middle);
	}
	obj->release();
	return ret;
}

mach_port_name_t
IOSurfaceRootUserClient::makeSendRight(task_t task, MiniIOSurface * s)
{
	IOSurfaceSendRight * right;
	mach_port_name_t name = 0;

	right = OSTypeAlloc(IOSurfaceSendRight);
	if (right == NULL || !right->init()) {
		OSSafeReleaseNULL(right);
		return 0;
	}
	IOLockLock(gSurfaceLock);
	surfaceHold(s);                         /* for as long as the send right exists */
	IOLockUnlock(gSurfaceLock);
	right->surface = s;
	copyPortNameForObjectInTask(task, right, &name);
	right->release();
	return name;
}

mach_port_name_t
MiniIOSurfaceMakeSendRight(task_t task, MiniIOSurface * surface)
{
	return IOSurfaceRootUserClient::makeSendRight(task, surface);
}

IOReturn
IOSurfaceRootUserClient::methodCreatePort(IOExternalMethodArguments * args)
{
	MiniIOSurface * s;
	mach_port_name_t name;

	if (args->scalarInputCount < 1 || args->scalarOutputCount < 1) {
		return kIOReturnBadArgument;
	}
	s = MiniIOSurfaceCopy((uint32_t) args->scalarInput[0]);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	name = makeSendRight(fTask, s);
	if (s->traced) {
		char procname[32] = "?";

		proc_selfname(procname, sizeof(procname));
		traceLine("MiniIOSurface: %s[%d] made a port for surface %u: %#x\n", procname, proc_selfpid(), s->sid, name);
	}
	MiniIOSurfaceDrop(s);
	args->scalarOutput[0] = name;
	args->scalarOutputCount = 1;
	return name != 0 ? kIOReturnSuccess : kIOReturnNoMemory;
}

/* Requests about values start with the surface number in 8 bytes; the reply to a change is the new seed. */
static IOReturn
returnSeed(IOExternalMethodArguments * args, uint32_t seed)
{
	if (args->structureOutput != NULL && args->structureOutputSize >= sizeof(seed)) {
		memcpy(args->structureOutput, &seed, sizeof(seed));
		args->structureOutputSize = sizeof(seed);
	}
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::methodSetValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize)
{
	uint32_t sid, seed = 0;
	OSObject * obj;
	OSArray * array;
	struct minisurf_client_ref * ref;
	IOReturn ret = kIOReturnBadArgument;
	bool submittedSaid = false;     /* (ca_metal_async=1) a waiter to wake, once gSurfaceLock is let go of */

	if (inSize < 12) {
		return kIOReturnBadArgument;
	}
	memcpy(&sid, in, sizeof(sid));
	obj = unserialize(in + 8, inSize - 8);
	array = OSDynamicCast(OSArray, obj);
	if (array == NULL) {
		OSSafeReleaseNULL(obj);
		return kIOReturnBadArgument;
	}
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	OSString * named = array->getCount() == 2 ? OSDynamicCast(OSString, array->getObject(1)) : NULL;

	if (ref == NULL) {
		ret = kIOReturnNotFound;
	} else if (named != NULL && named->isEqualTo("HakiosGPUDrawn")) {
		/*
		 * (11-19, eagl.c gl_drawn_seed=1) "a GPU has drawn the pixels": the seed moves, as a lock would move it, and
		 * the move is counted as a GPU's (drawn_moves), which hakios.gpu.cpp's cache pass leaves out -- no processor
		 * wrote them. Not kept as a value (a new number every time; nobody reads it back).
		 */
		ref->surface->shared()->seed++;
		ref->surface->drawn_moves++;
		seed = ref->surface->shared()->valuesSeed;
		ret = kIOReturnSuccess;
	} else if (named != NULL && named->isEqualTo("HakiosGPUPromise")) {
		/*
		 * (2026-12-14, ca_metal_async=1) "GPU work that draws into these pixels is on its way": said by libhakios.metal
		 * at the commit of a command buffer of CoreAnimation's, before that frame's swap. Not kept as a value either.
		 */
		__atomic_add_fetch(&ref->surface->promised, 1, __ATOMIC_ACQ_REL);
		__atomic_add_fetch(&gAsyncPromises, 1, __ATOMIC_RELAXED);
		seed = ref->surface->shared()->valuesSeed;
		ret = kIOReturnSuccess;
	} else if (named != NULL && named->isEqualTo("HakiosGPUSubmitted")) {
		/*
		 * (ca_metal_async=1) "... and it is in HakiosGPU now" (the submission made, the surface's `drawn` its fence):
		 * the run thread of that command buffer, after its work was handed to the kernel. Never counted past the
		 * promises: a late one, after a wait gave the promise up (MiniIOSurfaceAwaitSubmitted), is dropped.
		 */
		MiniIOSurface * s = ref->surface;
		uint32_t now = __atomic_load_n(&s->submitted, __ATOMIC_ACQUIRE);

		for (;;) {
			if ((int32_t) (__atomic_load_n(&s->promised, __ATOMIC_ACQUIRE) - now) <= 0) {
				__atomic_add_fetch(&gAsyncExtra, 1, __ATOMIC_RELAXED);
				break;
			}
			if (__atomic_compare_exchange_n(&s->submitted, &now, now + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_add_fetch(&gAsyncSubmits, 1, __ATOMIC_RELAXED);
				submittedSaid = true;
				break;
			}
		}
		seed = s->shared()->valuesSeed;
		ret = kIOReturnSuccess;
	} else if (ref->surface->values != NULL) {
		MiniIOSurface * s = ref->surface;
		OSString * key = OSDynamicCast(OSString, array->getObject(1));
		OSDictionary * all = OSDynamicCast(OSDictionary, array->getObject(0));

		if (array->getCount() == 2 && key != NULL) {
			s->values->setObject(key, array->getObject(0));         /* [value, key] */
			ret = kIOReturnSuccess;
			/* (11-19) said by a CAMetalLayer drawable's GPU user: only GPUs touch the pixels (MiniIOSurface.h gpu_only) */
			if (key->isEqualTo("HakiosGPUOnly")) {
				s->gpu_only = array->getObject(0) == kOSBooleanTrue;
			}
		} else if (array->getCount() == 1 && all != NULL) {
			s->values->merge(all);                                   /* [all the values] */
			ret = kIOReturnSuccess;
		}
		if (ret == kIOReturnSuccess) {
			s->updateValuesState();
			seed = s->shared()->valuesSeed;
		}
	}
	IOLockUnlock(gSurfaceLock);
	if (submittedSaid && gAsyncLock != NULL) {
		IOLockLock(gAsyncLock);
		IOLockWakeup(gAsyncLock, &gAsyncWake, false);
		IOLockUnlock(gAsyncLock);
	}
	obj->release();
	return ret == kIOReturnSuccess ? returnSeed(args, seed) : ret;
}

/* (2026-12-14, ca_metal_async=1) MiniIOSurface.h */
uint32_t
MiniIOSurfacePromised(MiniIOSurface * surface)
{
	return surface != NULL ? __atomic_load_n(&surface->promised, __ATOMIC_ACQUIRE) : 0;
}

int
MiniIOSurfaceAwaitSubmitted(MiniIOSurface * surface, uint32_t promised, uint64_t milliseconds)
{
	AbsoluteTime deadline;
	int result = 1;

	if (surface == NULL || gAsyncLock == NULL ||
	    (int32_t) (promised - __atomic_load_n(&surface->submitted, __ATOMIC_ACQUIRE)) <= 0) {
		return 0;
	}
	clock_interval_to_deadline((uint32_t) milliseconds, kMillisecondScale, &deadline);
	IOLockLock(gAsyncLock);
	/* (the condition read under gAsyncLock, which the waker takes before its wakeup: no wakeup falls in between) */
	while ((int32_t) (promised - __atomic_load_n(&surface->submitted, __ATOMIC_ACQUIRE)) > 0) {
		if (IOLockSleepDeadline(gAsyncLock, &gAsyncWake, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    (int32_t) (promised - __atomic_load_n(&surface->submitted, __ATOMIC_ACQUIRE)) > 0) {
			result = -1;
			break;
		}
	}
	IOLockUnlock(gAsyncLock);
	if (result < 0) {
		/* given up on: taken as come (a buffer that never ran must not hold every later frame of the surface too) */
		uint32_t now = __atomic_load_n(&surface->submitted, __ATOMIC_ACQUIRE);

		while ((int32_t) (promised - now) > 0 &&
		    !__atomic_compare_exchange_n(&surface->submitted, &now, promised, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		}
	}
	return result;
}

void
MiniIOSurfaceAsyncCounts(uint32_t * promises, uint32_t * submits, uint32_t * extra)
{
	*promises = __atomic_exchange_n(&gAsyncPromises, 0, __ATOMIC_RELAXED);
	*submits = __atomic_exchange_n(&gAsyncSubmits, 0, __ATOMIC_RELAXED);
	*extra = __atomic_exchange_n(&gAsyncExtra, 0, __ATOMIC_RELAXED);
}

IOReturn
IOSurfaceRootUserClient::methodRemoveValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize)
{
	uint32_t sid, seed = 0;
	struct minisurf_client_ref * ref;
	IOReturn ret = kIOReturnNotFound;

	if (inSize < 9 || in[inSize - 1] != 0) {
		return kIOReturnBadArgument;
	}
	memcpy(&sid, in, sizeof(sid));
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL && ref->surface->values != NULL) {
		MiniIOSurface * s = ref->surface;
		const char * key = (const char *) in + 8;

		if (key[0] == 0) {
			s->values->flushCollection();
		} else {
			s->values->removeObject(key);
		}
		s->updateValuesState();
		seed = s->shared()->valuesSeed;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gSurfaceLock);
	return ret == kIOReturnSuccess ? returnSeed(args, seed) : ret;
}

/* The reply: 4 bytes unused, the seed, then the serialized value (a dictionary when all were asked for). */
IOReturn
IOSurfaceRootUserClient::methodCopyValue(IOExternalMethodArguments * args, const uint8_t * in, size_t inSize)
{
	uint32_t sid, header[2] = { 0, 0 };
	struct minisurf_client_ref * ref;
	OSSerialize * s = NULL;
	IOReturn ret = kIOReturnNotFound;
	uint32_t length = 0, total;

	if (inSize < 9 || in[inSize - 1] != 0) {
		return kIOReturnBadArgument;
	}
	memcpy(&sid, in, sizeof(sid));
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL && ref->surface->values != NULL) {
		const char * key = (const char *) in + 8;
		OSObject * value = key[0] ? ref->surface->values->getObject(key) : ref->surface->values;

		header[1] = ref->surface->shared()->valuesSeed;
		ret = kIOReturnSuccess;
		if (value != NULL && (key[0] != 0 || ref->surface->values->getCount() != 0)) {
			s = OSSerialize::binaryWithCapacity(4096);
			if (s == NULL || !value->serialize(s)) {
				ret = kIOReturnNoMemory;
			} else {
				length = s->getLength();
			}
		}
	}
	IOLockUnlock(gSurfaceLock);

	total = (uint32_t) sizeof(header) + length;
	if (ret == kIOReturnSuccess) {
		if (args->structureOutputDescriptor != NULL) {
			IOMemoryDescriptor * out = args->structureOutputDescriptor;

			if (out->getLength() < total) {
				ret = kIOReturnNoSpace;
			} else if ((ret = out->prepare()) == kIOReturnSuccess) {
				out->writeBytes(0, header, sizeof(header));
				if (length != 0) {
					out->writeBytes(sizeof(header), s->text(), length);
				}
				out->complete();
				args->structureOutputDescriptorSize = total;
			}
		} else if (args->structureOutput == NULL || args->structureOutputSize < total) {
			ret = kIOReturnNoSpace;
		} else {
			memcpy(args->structureOutput, header, sizeof(header));
			if (length != 0) {
				memcpy((uint8_t *) args->structureOutput + sizeof(header), s->text(), length);
			}
			args->structureOutputSize = total;
		}
	}
	OSSafeReleaseNULL(s);
	return ret;
}

/*
 * Colour space, transfer function and the like: a fixed structure kept in the shared page.
 * The request: the structure, its size, a mask of the fields that changed, the surface number.
 */
IOReturn
IOSurfaceRootUserClient::methodSetBulkAttachments(const uint8_t * in, size_t inSize)
{
	static const struct {
		uint8_t from, to;
	} fields[15] = {
		{ 0x00, 0x20 }, { 0x20, 0x30 }, { 0x30, 0x38 }, { 0x38, 0x39 }, { 0x39, 0x3a }, { 0x3a, 0x3b }, { 0x3b, 0x3c },
		{ 0x3c, 0x3d }, { 0x3d, 0x3e }, { 0x3e, 0x3f }, { 0x3f, 0x40 }, { 0x40, 0x58 }, { 0x58, 0x5c }, { 0x5c, 0x64 },
		{ 0x64, 0x65 },
	};
	uint64_t size, mask;
	uint32_t sid;
	struct minisurf_client_ref * ref;
	IOReturn ret = kIOReturnNotFound;

	if (inSize < 0x88) {
		return kIOReturnBadArgument;
	}
	memcpy(&size, in + 0x70, sizeof(size));
	memcpy(&mask, in + 0x78, sizeof(mask));
	memcpy(&sid, in + 0x80, sizeof(sid));
	if (size > 0x70) {
		return kIOReturnBadArgument;
	}
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL) {
		uint8_t * attachments = ref->surface->shared()->attachments;

		for (unsigned i = 0; i < 15; i++) {
			if ((mask & (1ULL << i)) && fields[i].to <= size) {
				memcpy(attachments + fields[i].from, in + fields[i].from, fields[i].to - fields[i].from);
			}
		}
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gSurfaceLock);
	return ret;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* Shared events (surf_events=1): what waits for a value, from every client (under gEventLock) */
struct minisurf_event_reg {
	IOSurfaceRootUserClient *       client;         /* (its own registrations go at its close) */
	IOSurfaceSharedEventObj *       event;          /* held */
	uint64_t                        listener, eventPtr, block, value;
};
#define MINISURF_EVENT_REGS 256
static struct minisurf_event_reg gEventRegs[MINISURF_EVENT_REGS];
static uint32_t gEventRegCount;
static uint64_t gEventSent, gEventLost;

io_user_reference_t *
IOSurfaceRootUserClient::eventListenerRef(uint64_t listener)
{
	for (uint32_t i = 0; i < fListenerCount; i++) {
		if (fListeners[i].listener == listener) {
			return fListeners[i].ref;
		}
	}
	return NULL;
}

/* (gEventLock held) one registration answered: { block, event, the value now }, kIOReturnSuccess as the framework wants */
static void
eventSend(struct minisurf_event_reg * reg, uint64_t now)
{
	io_user_reference_t * ref = reg->client->eventListenerRef(reg->listener);
	io_user_reference_t result[3] = { (io_user_reference_t) reg->block, (io_user_reference_t) reg->eventPtr,
		                          (io_user_reference_t) now };

	if (ref == NULL) {
		gEventLost++;   /* (its listener went first: the framework frees the block at the listener's end itself) */
		return;
	}
	IOSurfaceRootUserClient::eventSendResult(ref, result, 3);
	gEventSent++;
}

/* (gEventLock held) the event's value changed: what has been reached sent, waiters woken */
static void
eventFire(IOSurfaceSharedEventObj * ev)
{
	uint64_t now = *ev->value;

	for (uint32_t i = 0; i < gEventRegCount;) {
		struct minisurf_event_reg * reg = &gEventRegs[i];

		if (reg->event == ev && now >= reg->value) {
			eventSend(reg, now);
			reg->event->release();
			gEventRegs[i] = gEventRegs[--gEventRegCount];
			continue;
		}
		i++;
	}
	IOLockWakeup(gEventLock, (event_t) ev, false);
}

/* the event behind a port name of this task, held (NULL: none) */
IOSurfaceSharedEventObj *
IOSurfaceRootUserClient::eventFromPort(uint64_t port)
{
	OSObject * obj = NULL;
	IOSurfaceSharedEventObj * ev;

	if (copyObjectForPortNameInTask(fTask, (mach_port_name_t) port, &obj) != kIOReturnSuccess) {
		return NULL;
	}
	ev = OSDynamicCast(IOSurfaceSharedEventObj, obj);
	if (ev == NULL) {
		OSSafeReleaseNULL(obj);
	}
	return ev;
}

/* (gEventLock held) where the event's value is in this task: its page mapped once, read only */
mach_vm_address_t
IOSurfaceRootUserClient::eventAddress(IOSurfaceSharedEventObj * ev)
{
	IOMemoryMap * map;

	for (uint32_t i = 0; i < fEventMapCount; i++) {
		if (fEventMaps[i].event == ev) {
			return fEventMaps[i].map->getAddress();
		}
	}
	if (fEventMapCount >= sizeof(fEventMaps) / sizeof(fEventMaps[0])) {
		return 0;
	}
	map = ev->page->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (map == NULL) {
		return 0;
	}
	ev->retain();
	fEventMaps[fEventMapCount].event = ev;
	fEventMaps[fEventMapCount].map = map;
	fEventMapCount++;
	return map->getAddress();
}

/* (at the client's close) its listeners, registrations and mappings let go */
void
IOSurfaceRootUserClient::eventsClose(void)
{
	if (gEventLock == NULL) {
		return;
	}
	IOLockLock(gEventLock);
	for (uint32_t i = 0; i < gEventRegCount;) {
		if (gEventRegs[i].client == this) {
			gEventRegs[i].event->release();
			gEventRegs[i] = gEventRegs[--gEventRegCount];
			continue;
		}
		i++;
	}
	for (uint32_t i = 0; i < fListenerCount; i++) {
		releaseAsyncReference64(fListeners[i].ref);
	}
	fListenerCount = 0;
	for (uint32_t i = 0; i < fEventMapCount; i++) {
		fEventMaps[i].map->release();
		fEventMaps[i].event->release();
	}
	fEventMapCount = 0;
	IOLockUnlock(gEventLock);
}

IOReturn
IOSurfaceRootUserClient::eventMethod(uint32_t selector, IOExternalMethodArguments * args)
{
	IOSurfaceSharedEventObj * ev = NULL;
	IOReturn ret = kIOReturnSuccess;
	static unsigned said;

	if (said < 8) {
		char procname[32] = "?";

		said++;
		proc_selfname(procname, sizeof(procname));
		traceLine("MiniIOSurface: %s[%d] shared event request %u (surf_events=1)\n", procname, proc_selfpid(), selector);
	}
	switch (selector) {
	case kSurfaceMethodEventCreate: {               /* out: port, value's address */
		mach_port_name_t name = 0;

		if (args->scalarOutputCount < 2 || (ev = eventCreate()) == NULL) {
			return args->scalarOutputCount < 2 ? kIOReturnBadArgument : kIOReturnNoMemory;
		}
		IOLockLock(gEventLock);
		mach_vm_address_t address = eventAddress(ev);
		IOLockUnlock(gEventLock);
		if (address != 0) {
			copyPortNameForObjectInTask(fTask, ev, &name);
		}
		ev->release();
		if (address == 0 || name == 0) {
			return kIOReturnNoResources;
		}
		args->scalarOutput[0] = name;
		args->scalarOutput[1] = address;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;
	}
	case kSurfaceMethodEventLookup:                 /* in: port; out: 0, value's address, trace id */
		if (args->scalarInputCount < 1 || args->scalarOutputCount < 3 || (ev = eventFromPort(args->scalarInput[0])) == NULL) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gEventLock);
		args->scalarOutput[0] = 0;
		args->scalarOutput[1] = eventAddress(ev);
		args->scalarOutput[2] = ev->traceID;
		IOLockUnlock(gEventLock);
		args->scalarOutputCount = 3;
		ret = args->scalarOutput[1] != 0 ? kIOReturnSuccess : kIOReturnNoResources;
		break;
	case kSurfaceMethodEventSetValue:               /* in: port, value */
	case kSurfaceMethodEventSignalSurface:          /* in: surface, b, port, value (a guess) */
		if (selector == kSurfaceMethodEventSetValue ? args->scalarInputCount < 2 : args->scalarInputCount < 4) {
			return kIOReturnBadArgument;
		}
		ev = eventFromPort(selector == kSurfaceMethodEventSetValue ? args->scalarInput[0] : args->scalarInput[2]);
		if (ev == NULL) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gEventLock);
		*ev->value = selector == kSurfaceMethodEventSetValue ? args->scalarInput[1] : args->scalarInput[3];
		eventFire(ev);
		IOLockUnlock(gEventLock);
		break;
	case kSurfaceMethodEventWait: {                 /* in: port, value, timeout ms */
		uint64_t deadline;

		if (args->scalarInputCount < 3 || (ev = eventFromPort(args->scalarInput[0])) == NULL) {
			return kIOReturnBadArgument;
		}
		clock_interval_to_deadline((uint32_t) MIN(args->scalarInput[2], 3600000ULL), kMillisecondScale, &deadline);
		IOLockLock(gEventLock);
		ret = kIOReturnSuccess;
		while (*ev->value < args->scalarInput[1]) {
			if (IOLockSleepDeadline(gEventLock, (event_t) ev, deadline, THREAD_ABORTSAFE) != THREAD_AWAKENED &&
			    *ev->value < args->scalarInput[1]) {
				ret = kIOReturnTimeout;
				break;
			}
		}
		IOLockUnlock(gEventLock);
		break;
	}
	case kSurfaceMethodEventAddListener:            /* asynchronous: the reference's [2] is the listener */
		if (args->asyncWakePort == MACH_PORT_NULL || args->asyncReference == NULL || args->asyncReferenceCount < 3) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gEventLock);
		if (fListenerCount >= sizeof(fListeners) / sizeof(fListeners[0])) {
			ret = kIOReturnNoSpace;
		} else {
			bzero(fListeners[fListenerCount].ref, sizeof(OSAsyncReference64));
			bcopy(args->asyncReference, fListeners[fListenerCount].ref,
			    MIN(args->asyncReferenceCount, (uint32_t) kOSAsyncRef64Count) * sizeof(io_user_reference_t));
			fListeners[fListenerCount].listener = (uint64_t) args->asyncReference[kIOAsyncCalloutRefconIndex];
			fListenerCount++;
		}
		IOLockUnlock(gEventLock);
		return ret;     /* (success: the wake port's right is ours until the listener's removal) */
	case kSurfaceMethodEventRemoveListener:         /* in: listener */
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gEventLock);
		for (uint32_t i = 0; i < gEventRegCount;) {
			if (gEventRegs[i].client == this && gEventRegs[i].listener == args->scalarInput[0]) {
				gEventRegs[i].event->release();
				gEventRegs[i] = gEventRegs[--gEventRegCount];
				continue;
			}
			i++;
		}
		for (uint32_t i = 0; i < fListenerCount; i++) {
			if (fListeners[i].listener == args->scalarInput[0]) {
				releaseAsyncReference64(fListeners[i].ref);
				fListeners[i] = fListeners[--fListenerCount];
				break;
			}
		}
		IOLockUnlock(gEventLock);
		return kIOReturnSuccess;
	case kSurfaceMethodEventNotify:                 /* in: port, listener, event, block, value */
		if (args->scalarInputCount < 5 || (ev = eventFromPort(args->scalarInput[0])) == NULL) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gEventLock);
		if (eventListenerRef(args->scalarInput[1]) == NULL) {
			ret = kIOReturnNotFound;
		} else if (gEventRegCount >= MINISURF_EVENT_REGS) {
			ret = kIOReturnNoSpace;
		} else {
			struct minisurf_event_reg * reg = &gEventRegs[gEventRegCount++];

			reg->client = this;
			reg->event = ev;
			ev->retain();
			reg->listener = args->scalarInput[1];
			reg->eventPtr = args->scalarInput[2];
			reg->block = args->scalarInput[3];
			reg->value = args->scalarInput[4];
			eventFire(ev);          /* (reached already: answered at once) */
		}
		IOLockUnlock(gEventLock);
		break;
	default:
		return kIOReturnUnsupported;
	}
	OSSafeReleaseNULL(ev);
	return ret;
}

IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint8_t * in = (const uint8_t *) args->structureInput;
	size_t inSize = args->structureInputSize;
	IOMemoryMap * inMap = NULL;
	struct minisurf_client_ref * ref;
	IOReturn ret;

	switch (selector) {
	case kSurfaceMethodEventCreate:
	case kSurfaceMethodEventSetValue:
	case kSurfaceMethodEventLookup:
	case kSurfaceMethodEventNotify:
	case kSurfaceMethodEventAddListener:
	case kSurfaceMethodEventRemoveListener:
	case kSurfaceMethodEventSignalSurface:
	case kSurfaceMethodEventWait:
		if (gSurfaceEvents && gEventLock != NULL) {
			return eventMethod(selector, args);
		}
		break;
	case kSurfaceMethodInit:
		return methodInit(args);
	case kSurfaceMethodCreate:
		return methodCreate(args);
	case kSurfaceMethodWrapClientImage:
		if (gSurfaceWrap) {
			return methodWrapClientImage(args);
		}
		break;
	case kSurfaceMethodLookup:
		return methodLookup(args);
	case kSurfaceMethodLookupFromPort:
		return methodLookupFromPort(args);
	case kSurfaceMethodCreatePort:
		return methodCreatePort(args);

	case kSurfaceMethodSetValue:
	case kSurfaceMethodCopyValue:
	case kSurfaceMethodRemoveValue:
	case kSurfaceMethodSetBulkAttachments:
		if (args->structureInputDescriptor != NULL) {
			inMap = args->structureInputDescriptor->map(kIOMapReadOnly);
			if (inMap == NULL) {
				return kIOReturnNoMemory;
			}
			in = (const uint8_t *) inMap->getVirtualAddress();
			inSize = inMap->getLength();
		}
		if (in == NULL) {
			ret = kIOReturnBadArgument;
		} else if (selector == kSurfaceMethodSetValue) {
			ret = methodSetValue(args, in, inSize);
		} else if (selector == kSurfaceMethodCopyValue) {
			ret = methodCopyValue(args, in, inSize);
		} else if (selector == kSurfaceMethodRemoveValue) {
			ret = methodRemoveValue(args, in, inSize);
		} else {
			ret = methodSetBulkAttachments(in, inSize);
		}
		OSSafeReleaseNULL(inMap);
		return ret;

	case kSurfaceMethodSetPurgeable:                /* in: surface, new state; out: old state */
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		ret = kIOReturnNotFound;
		IOLockLock(gSurfaceLock);
		ref = findRef((uint32_t) args->scalarInput[0], false);
		if (ref != NULL) {
			if (args->scalarOutputCount >= 1) {
				args->scalarOutput[0] = ref->surface->purgeable;
				args->scalarOutputCount = 1;
			}
			if (args->scalarInput[1] != 3) {        /* 3 = keep current */
				ref->surface->purgeable = (uint32_t) args->scalarInput[1];
			}
			ret = kIOReturnSuccess;
		}
		IOLockUnlock(gSurfaceLock);
		return ret;

	case kSurfaceMethodBindAccel:                   /* in: surface, accelerator, sub-id */
		if (args->scalarInputCount < 3) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gSurfaceLock);
		ref = findRef((uint32_t) args->scalarInput[0], false);
		if (ref != NULL) {
			ref->surface->shared()->accelID = (uint16_t) args->scalarInput[1];
			ref->surface->shared()->accelSubID = (uint16_t) args->scalarInput[2];
		}
		IOLockUnlock(gSurfaceLock);
		return ref ? kIOReturnSuccess : kIOReturnNotFound;

	case kSurfaceMethodSetYCbCrMatrix:              /* in: surface, matrix */
		if (args->scalarInputCount < 2) {
			break;
		}
		IOLockLock(gSurfaceLock);
		ref = findRef((uint32_t) args->scalarInput[0], false);
		if (ref != NULL) {
			ref->surface->shared()->ycbcrMatrix = (uint32_t) args->scalarInput[1];
		}
		IOLockUnlock(gSurfaceLock);
		return ref ? kIOReturnSuccess : kIOReturnNotFound;

	case kSurfaceMethodSetOwnership:
	case kSurfaceMethodSetOwnershipIdentity:
	case kSurfaceMethodSetTimestamp:
	case kSurfaceMethodSetIndexedTimestamp:
	case kSurfaceMethodDetachModeCode:
	case kSurfaceMethodLog:
		/* accounting and diagnostics: nothing depends on them here */
		if (args->scalarOutputCount != 0) {
			bzero(args->scalarOutput, args->scalarOutputCount * sizeof(args->scalarOutput[0]));
		}
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gSurfaceLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gSurfaceLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOSurface: selector %u not implemented (scalars %u in, %u out; structure %u in, %u out)\n", selector,
		    args->scalarInputCount, args->scalarOutputCount, args->structureInputSize, args->structureOutputSize);
	}
	surfaceRefusedCount(selector);
	return kIOReturnUnsupported;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService ** targetP, UInt32 index)
{
	if (index >= kSurfaceTrapCount) {
		return NULL;
	}
	*targetP = this;
	return &fTraps[index];
}

IOReturn
IOSurfaceRootUserClient::useCountCommon(uint32_t sid, uint32_t category, int delta)
{
	struct minisurf_client_ref * ref;
	IOReturn ret = kIOReturnNotFound;

	if (category > 1) {
		return kIOReturnBadArgument;
	}
	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL) {
		MiniIOSurface * s = ref->surface;

		if (delta > 0 || ref->use[category] != 0) {
			ref->use[category] += delta;
			s->useCount[category] += delta;
			s->shared()->useCount = (uint64_t) s->useCount[1] << 32 | s->useCount[0];
		}
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gSurfaceLock);
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapIncrementUseCount(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	return useCountCommon((uint32_t) (uintptr_t) p1, (uint32_t) (uintptr_t) p2, 1);
}

IOReturn
IOSurfaceRootUserClient::trapDecrementUseCount(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	return useCountCommon((uint32_t) (uintptr_t) p1, (uint32_t) (uintptr_t) p2, -1);
}

/*
 * Lock and unlock do not exclude anybody: the memory is shared and always mapped.
 * What matters is the seed, which tells readers that the pixels may have changed.
 */
IOReturn
IOSurfaceRootUserClient::lockCommon(uint32_t sid, uint32_t options, user_addr_t seedOut)
{
	struct minisurf_client_ref * ref;
	uint32_t seed = 0;

	IOLockLock(gSurfaceLock);
	ref = findRef(sid, false);
	if (ref != NULL) {
		struct minisurf_shared * sh = ref->surface->shared();

		if (!(options & kSurfaceLockReadOnly)) {
			sh->seed++;
		}
		seed = sh->seed;
	}
	IOLockUnlock(gSurfaceLock);
	if (ref == NULL) {
		return kIOReturnNotFound;
	}
	if (seedOut != 0) {
		copyout(&seed, seedOut, sizeof(seed));
	}
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::trapLock(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	return lockCommon((uint32_t) (uintptr_t) p1, (uint32_t) (uintptr_t) p2, (user_addr_t) (uintptr_t) p3);
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	return lockCommon((uint32_t) (uintptr_t) p1, (uint32_t) (uintptr_t) p2, (user_addr_t) (uintptr_t) p3);
}

/*
 * A client drops a surface in two steps: "detach" while it still holds its own lock, and
 * "release" after it. A lookup of the same surface in between must make a fresh view.
 */
IOReturn
IOSurfaceRootUserClient::trapDetach(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	struct minisurf_client_ref * ref;

	IOLockLock(gSurfaceLock);
	ref = findRef((uint32_t) (uintptr_t) p1, false);
	if (ref != NULL) {
		ref->detached = true;
	}
	IOLockUnlock(gSurfaceLock);
	return kIOReturnSuccess;
}

IOReturn
IOSurfaceRootUserClient::trapRelease(void * p1, void * p2, void * p3, void * p4, void * p5, void * p6)
{
	struct minisurf_client_ref * ref;
	uint32_t sid = (uint32_t) (uintptr_t) p1;

	IOLockLock(gSurfaceLock);
	ref = findRef(sid, true);
	if (ref == NULL) {
		ref = findRef(sid, false);
	}
	if (ref != NULL) {
		dropRef(ref);
	}
	IOLockUnlock(gSurfaceLock);
	return ref ? kIOReturnSuccess : kIOReturnNotFound;
}
