/*
 * MiniIOSurface: a stand-in for Apple's closed IOSurface.kext, enough of it for the iOS
 * window server and its clients to share pixel buffers on a machine without Apple hardware.
 *
 * The protocol (user client selectors, traps and the layout of the structures the kernel
 * hands to IOSurface.framework) was worked out from the user-space side of iOS 16.5.
 */
#ifndef _IOKIT_MINIIOSURFACE_H
#define _IOKIT_MINIIOSURFACE_H

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniDrivers.h"

/* bsd/dev/hakios.adreno.c: a range's lines out of this processor's cache (readPixels()) */
extern "C" void hakios_gpu_from_memory(void * start, uint64_t size);

#define MINISURF_MAX_PLANES     4
#define MINISURF_RESULT_MAX     0xa68           /* what IOSurface.framework reserves for a result */

/* One plane, as IOSurface.framework reads it (0x80 bytes). */
struct minisurf_plane {
	uint32_t width;                         /* 0x00 */
	uint32_t height;                        /* 0x04 */
	uint32_t reserved08;
	uint32_t offset;                        /* 0x0c from the base address */
	uint32_t bytesPerRow;                   /* 0x10 */
	uint32_t size;                          /* 0x14 */
	uint16_t bytesPerElement;               /* 0x18 */
	uint8_t  elementWidth;                  /* 0x1a */
	uint8_t  elementHeight;                 /* 0x1b */
	uint8_t  componentCount;                /* 0x1c */
	uint8_t  addressFormat;                 /* 0x1d */
	uint8_t  reserved1e[2];
	uint8_t  componentBitDepth[4];          /* 0x20 */
	uint8_t  componentBitOffset[4];         /* 0x24 */
	uint8_t  componentName[4];              /* 0x28 */
	uint8_t  componentType[4];              /* 0x2c */
	uint8_t  componentRange[4];             /* 0x30 */
	uint8_t  reserved34[0x20];
	uint8_t  compression;                   /* 0x54: 1 = compressed, then there is no base address */
	uint8_t  reserved55[0x1b];
	uint32_t extendedPixels[4];             /* 0x70 */
};

/* What "create" and the lookups return: this header, then the planes (at least one). */
struct minisurf_result {
	uint64_t base;                          /* 0x00 where the memory is mapped in the client */
	uint64_t shared;                        /* 0x08 struct minisurf_shared, mapped in the client */
	uint64_t aux;                           /* 0x10 struct minisurf_aux, mapped in the client */
	uint32_t sid;                           /* 0x18 */
	uint32_t allocSize;                     /* 0x1c */
	uint32_t width;                         /* 0x20 */
	uint32_t height;                        /* 0x24 */
	uint32_t bytesPerRow;                   /* 0x28 */
	uint32_t offset;                        /* 0x2c */
	uint32_t pixelFormat;                   /* 0x30 */
	uint32_t reserved34;
	uint32_t planeCount;                    /* 0x38 */
	uint32_t reserved3c;
	uint16_t bytesPerElement;               /* 0x40 */
	uint8_t  elementWidth;                  /* 0x42 */
	uint8_t  elementHeight;                 /* 0x43 */
	uint32_t cacheMode;                     /* 0x44 */
	uint32_t lockSeed;                      /* 0x48 the client keeps the seed of its last lock here */
	uint8_t  subsampling;                   /* 0x4c */
	uint8_t  prohibitUseCount;              /* 0x4d */
	uint16_t reserved4e;
	uint32_t parentID;                      /* 0x50 */
	uint32_t sliceCount;                    /* 0x54 */
	uint64_t traceID;                       /* 0x58 */
	uint64_t protectionOptions;             /* 0x60 */
};

/* State that every client reads straight from memory shared with the kernel. */
struct minisurf_shared {
	uint64_t registryID;                    /* 0x00 */
	uint16_t accelID;                       /* 0x08 */
	uint16_t accelSubID;                    /* 0x0a */
	uint32_t seed;                          /* 0x0c changes when somebody has written the pixels */
	uint32_t reserved10;
	uint8_t  tiled;                         /* 0x14 */
	uint8_t  reserved15[3];
	uint64_t useCount;                      /* 0x18 two 32-bit counters, one per category */
	uint32_t valuesSeed;                    /* 0x20 */
	uint32_t ycbcrMatrix;                   /* 0x24 */
	uint32_t valuesSize;                    /* 0x28 room needed to fetch the values; 0 = none */
	uint8_t  pixelSizeCasting;              /* 0x2c */
	uint8_t  displayable;                   /* 0x2d */
	uint8_t  sysMemOnly;                    /* 0x2e */
	uint8_t  reserved2f;
	uint8_t  attachments[0x70];             /* 0x30 the "bulk attachments" */
};

struct minisurf_aux {
	uint64_t timestamps[4];
	uint64_t detachModeCode;
};

#define MINISURF_AUX_OFFSET     0x400           /* of the aux structure inside the shared page */

class MiniIOSurface : public OSObject
{
	OSDeclareDefaultStructors(MiniIOSurface);

public:
	uint32_t                        sid;
	uint32_t                        holders;        /* clients, send rights, kernel users */
	IOBufferMemoryDescriptor *      memory;         /* one page of shared state, then the pixels */
	uint8_t *                       kbase;          /* the same, in the kernel */
	/*
	 * ... unless the surface was made around memory its maker has already (IOSurfaceAddress):
	 * then the pixels are that memory, held in place and seen from the kernel as well, and
	 * `memory` is the page of shared state alone.
	 */
	IOMemoryDescriptor *            client;
	IOMemoryMap *                   clientMap;
	task_t                          clientTask;     /* whose memory it is (not held: only compared, with the id) */
	uint64_t                        clientTaskID;   /* its process's unique id: a task made later at its memory is not it */
	mach_vm_address_t               clientAddress;  /* ... and where it is there */
	uint8_t *                       kpixels;        /* where the pixel memory starts in the kernel, either way */
	uint32_t                        drawn;          /* the GPU's last submission that names the pixels (0: none; HakiosGPU.cpp) */
	bool                            gpu_written;    /* CPU cache lines may be stale after that submission */
	/* (11-19) its maker's GPU user said only GPUs touch the pixels (the value "HakiosGPUOnly": a CAMetalLayer drawable,
	 * libhakios.metal): hakios.gpu.cpp's cache pass need not push it on the gpu_push_ms interval (gpu_push_gpuonly=1) */
	bool                            gpu_only;
	/* (11-19) the seed's moves that said "HakiosGPUDrawn" (a GPU drew the pixels, no processor wrote them: eagl.c
	 * gl_drawn_seed): hakios.gpu.cpp's cache pass takes the seed less these, so that only the other moves push it */
	uint32_t                        drawn_moves;
	/*
	 * (2026-12-14, ca_metal_async=1) GPU work for the pixels PROMISED -- said by libhakios.metal at the commit of a
	 * command buffer of CoreAnimation's that draws into them, before the swap of that frame ("HakiosGPUPromise") -- and
	 * SUBMITTED, said once that work is in HakiosGPU ("HakiosGPUSubmitted"; never counted past `promised`). The display's
	 * driver waits, bounded, for `submitted` to reach what was promised at SwapEnd (MiniIOSurfaceAwaitSubmitted()).
	 */
	uint32_t                        promised, submitted;
	struct minisurf_result          info;           /* addresses not filled in */
	struct minisurf_plane           planes[MINISURF_MAX_PLANES];
	OSDictionary *                  values;
	uint32_t                        useCount[2];
	uint32_t                        purgeable;
	bool                            traced;         /* made by a program of boot-arg surftrace_of: its ports are said too */
	uint64_t                        scanPhys;       /* the pixels' physical address if the display can scan them out (one piece below 4 GB), else 0 */
	/*
	 * (the K40's) A slot's pixels once more in the kernel, CACHED, for the framebuffer's reads alone (readPixels()):
	 * the slot's own mapping is write-combined, through which the processors read uncached -- scaling a display-sized
	 * frame out of a slot took 14 ms, out of ordinary memory 3 (touch_lat trace, 2026-11-10). Nothing writes through
	 * it, so it never holds a dirty line, and its lines are dropped before every read.
	 */
	IOMemoryMap *                   readMap;
	uint8_t *                       kreadPixels;

	virtual bool
	init(void) APPLE_KEXT_OVERRIDE
	{
		drawn = 0;
		gpu_written = false;
		gpu_only = false;
		drawn_moves = 0;
		promised = submitted = 0;
		scanPhys = 0;
		readMap = NULL;
		kreadPixels = NULL;
		return OSObject::init();
	}
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	struct minisurf_shared *
	shared(void) const
	{
		return (struct minisurf_shared *) kbase;
	}
	struct minisurf_aux *
	aux(void) const
	{
		return (struct minisurf_aux *) (kbase + MINISURF_AUX_OFFSET);
	}
	/* The first byte of the pixels (the "base address" clients see). */
	uint8_t *
	pixels(void) const
	{
		return kpixels + info.offset;
	}
	/*
	 * (the K40's) The pixels for the processors to READ -- the framebuffer's copies of a frame: a slot's through its
	 * cached alias, the lines of all of it dropped first (dc ivac: what the GPU or a program wrote since is what is
	 * read); any other surface's as they are.
	 */
	const uint8_t *
	readPixels(void) const
	{
		if (kreadPixels == NULL) {
			return pixels();
		}
		hakios_gpu_from_memory(kreadPixels, info.allocSize);
		return kreadPixels + info.offset;
	}
	void updateValuesState(void);
};

/*
 * For other parts of the kernel (the framebuffer).
 * A surface found or made here is held until MiniIOSurfaceDrop().
 */
MiniIOSurface * MiniIOSurfaceCopy(uint32_t sid);
/*
 * What making and freeing surfaces has cost since this was last asked: how many, microseconds
 * each; how many got memory that was kept from one before.
 */
void            MiniIOSurfaceCost(uint32_t * made, uint64_t * making, uint32_t * freed, uint64_t * freeing, uint32_t * again);
/* Clear the memory that is kept of surfaces that are gone, for the next ones: when the caller has a moment. */
void            MiniIOSurfaceClearKept(void);
/* Wait, for so many milliseconds at most, until the GPU is done with a surface's pixels (hakios.gpu.cpp). */
bool            MiniIOSurfaceDrawn(MiniIOSurface * surface, uint64_t milliseconds);
/* (2026-12-14, ca_metal_async=1) the GPU work promised for a surface so far (SwapEnd's note of it) */
uint32_t        MiniIOSurfacePromised(MiniIOSurface * surface);
/*
 * (ca_metal_async=1) Wait, so many milliseconds at most, until the GPU work promised for the surface up to `promised` is
 * submitted. 0: there was nothing to wait for; 1: waited, and it came; -1: it did not come in time -- the count is then
 * taken as come, so that one promise never kept (a buffer that never ran) does not hold every later frame as well.
 */
int             MiniIOSurfaceAwaitSubmitted(MiniIOSurface * surface, uint32_t promised, uint64_t milliseconds);
/* (ca_metal_async=1) since the last call: promises said, submissions said, submissions said with none promised (not
 * counted: late ones, after a wait gave their promise up) */
void            MiniIOSurfaceAsyncCounts(uint32_t * promises, uint32_t * submits, uint32_t * extra);
MiniIOSurface * MiniIOSurfaceCreateSimple(uint32_t width, uint32_t height, uint32_t pixelFormat);
/*
 * Surfaces of this size with 4-byte pixels get their pixels in one of `slots` pieces of `slotBytes` from
 * `phys` on -- memory the display's engine can scan out as it is (scanPhys) -- while one is free; the
 * framebuffer says where (width 0: none).
 */
void            MiniIOSurfaceSetScanout(uint32_t width, uint32_t height, uint64_t phys, uint64_t slotBytes, unsigned slots);
/* one slot more, of the same size, elsewhere (below 4 GB, one piece), before the first surface */
void            MiniIOSurfaceAddScanoutSlot(uint64_t phys);
void            MiniIOSurfaceDrop(MiniIOSurface * surface);
/* The display's own use of a surface (+1 while it is on the panel or about to be, -1 after): what IOSurfaceIsInUse() reads. */
void            MiniIOSurfaceUse(MiniIOSurface * surface, int delta);
/* A Mach send right for the surface in the task (what IOSurfaceCreateMachPort gives); 0 on failure. */
mach_port_name_t MiniIOSurfaceMakeSendRight(task_t task, MiniIOSurface * surface);


#endif /* _IOKIT_MINIIOSURFACE_H */
