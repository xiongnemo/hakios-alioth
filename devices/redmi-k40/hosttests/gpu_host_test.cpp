/* The handle, mapping and deferred-fence code comes from hakios.gpu.cpp.
 * Only the VM, GPU, clocks, locks and the final worker dispatch are local. */
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cassert>
#include <string>
#include <vector>

using IOReturn = int;
using task_t = int;
using IOByteCount = uint64_t;
using addr64_t = uint64_t;
constexpr int kIOReturnSuccess = 0, kIOReturnNoMemory = 1, kIOReturnVMError = 2;
constexpr int kIOReturnBadArgument = 3, kIOReturnNotPermitted = 4;
constexpr unsigned kIODirectionInOut = 3, kIOMapAnywhere = 1, kIOMemoryMapperNone = 0;
constexpr unsigned GPU_BUFFERS = 2, GPU_BUFFER_MAX = 256u << 20, PAGE_SIZE = 16384;
constexpr unsigned GPU_FIX_BUSY_KEEP = 1, MSM_BO_GPU_READONLY = 2;
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define IODelete(p,type,n) delete (p)
#define IONewZero(type,n) new type()
#define IOLog(...) ((void)0)
#define hakios_tl(...) ((void)0)

static std::string fault, events;
static bool ready = true, done = true, syncOK = true, locked;
static unsigned pages, pooled;
static int gGPULock, gReleaseLock = 1, gReleaseCall = 1;
static char gGPUHostNames[256] = "Client";
static struct { unsigned freed, freeing; } gGPUStat;
static bool gpuFix(int) { return true; }
static void IOLockLock(int) { assert(!locked); locked = true; }
static void IOLockUnlock(int) { assert(locked); locked = false; }
static void proc_selfname(char *s, size_t) { strcpy(s, "Client"); }
static task_t current_task() { return 11; }
static uint64_t mach_absolute_time() { return 99; }
static bool gpuRefusalSaid() { return false; }
static bool gpuWait(uint32_t, int) { return done; }
static bool hakios_gpu_ready() { return ready; }
static bool hakios_gpu_done(uint32_t) { return done; }
static uint64_t hakios_gpu_address(uint64_t n) { return fault == "no_va" ? 0 : 0x40000; }
static bool hakios_gpu_map_in(void*, uint64_t at, uint64_t phys, bool ro) {
	assert(locked && !ro && !(at & 4095) && phys == 0x100000 + at - 0x40000);
	return ++pages != 3 || fault != "map3";
}
static void hakios_gpu_mapped_in(void*) {}
static unsigned polls;
static constexpr unsigned GPU_FIX_TLB_KEEP = 16, SMMU_CB_TLBSTATUS = 4;
static struct { unsigned base; } smmu;
static unsigned hakios_gpu_fixes() { return 0; }
static unsigned rd(unsigned) { ++polls; return syncOK ? 0 : 1; }
static void sleep_us(unsigned us) { assert(us == 10); }
#define printf(...) ((void)0)
#include "gpu_host_tlb.inc"
#undef printf
static bool hakios_gpu_unmap_in(void*, uint64_t a, uint64_t n) { events += "u"; return tlb_synced(0,a,n,false); }
static bool hakios_gpu_unmap_host_in(void*, uint64_t a, uint64_t n) { events += "u"; return tlb_synced(0,a,n,true); }
static void hakios_gpu_address_free(uint64_t, uint64_t) { assert(syncOK); events += "f"; }
struct IOMemoryMap {
	uintptr_t getVirtualAddress() { return 0x200000; }
	uint64_t getLength() { return fault == "short" ? 8192 : PAGE_SIZE; }
	void release() { assert(!locked); events += "v"; delete this; }
};
struct IOMemoryDescriptor {
	static IOMemoryDescriptor *withAddressRange(uint64_t a, uint64_t size, unsigned dir, task_t task) {
		assert(!locked && dir == kIODirectionInOut && task == 11 && size == PAGE_SIZE && a == 0x100000);
		events += "d";
		return fault == "no_mem" ? nullptr : new IOMemoryDescriptor;
	}
	int prepare() { assert(!locked); events += "p"; return fault == "prepare" ? 4 : 0; }
	IOMemoryMap *map(unsigned) {
		assert(!locked);
		events += "m";
		return fault == "no_kva" ? nullptr : new IOMemoryMap;
	}
	addr64_t getPhysicalSegment(uint64_t o, uint64_t *n, unsigned) {
		*n = fault == "fragment" ? 1024 : 4096;
		return 0x100000 + o;
	}
	void complete() { assert(!locked); events += "c"; }
	void release() { assert(!locked); events += "r"; delete this; }
	void retain() { abort(); }
};
struct MiniIOSurface {
	void *client;
	uint64_t scanPhys;
	IOMemoryDescriptor *memory;
	void retain() { abort(); }
};
static void MiniIOSurfaceDrop(MiniIOSurface*) { abort(); }
static void releaseLater(IOMemoryDescriptor*) { abort(); }
#include "iokit/Kernel/hakios.gpu_host.h"
static std::vector<gpu_host_pin*> queue;
static void releaseHostLater(gpu_host_pin *pin) { assert(locked); queue.push_back(pin); events += "q"; }
#include "gpu_host_layout.inc"

struct HakiosGPUUserClient {
	task_t fTask = 11;
	void *fSpace = nullptr;
	bool fClosed = false, fHostEnabled = true;
	uint32_t fNextBuffer = 0, fBufferCount = 0, fLeftCount = 0;
	uint64_t fBufferBytes = 0;
	gpu_buffer fBuffers[GPU_BUFFERS]{};
	gpu_left fLeft[GPU_LEFT]{};
	bool keep(IOMemoryDescriptor*, uint8_t*, uint64_t, uint64_t, uint32_t, bool) { ++pooled; return true; }
	gpu_buffer *newBuffer(IOMemoryDescriptor*, uint64_t, uint64_t, uint32_t, uint32_t*, bool*);
	IOReturn hostBuffer(hakios_host*);
	void freeBuffer(gpu_buffer*);
	void reap();
};
#include "gpu_host_methods.inc"

static void run(std::string name)
{
	HakiosGPUUserClient c;
	hakios_host r = {0x100000, PAGE_SIZE, 0, 0};
	fault = name;
	if (name == "strict_sync") {
		syncOK = false;
		assert(tlb_synced(0, 0, 0, false));   // the original gpu_fixes=0 mode
		polls = 0;
		assert(!tlb_synced(0, 0, 0, true) && polls == 1001);
		return;
	}
	if (name == "selection") {
		assert(!gpuHostSelected("", "Client") && !gpuHostSelected("0", "Client"));
		assert(!gpuHostSelected("Client2,Other", "Client") && !gpuHostSelected("Cli", "Client"));
		assert(gpuHostSelected("1", "Client") && gpuHostSelected("Other,Client", "Client"));
		gGPUHostNames[0] = 0;
		assert(c.hostBuffer(&r) == 4 && events.empty()); return;
	}
	if (name == "range") {
		assert(gpuHostRange(r, PAGE_SIZE));
		for (auto a : {0ull, 0x1000ull, 0x100001ull, 0xffffffffffffc000ull}) {
			auto b = r; b.address = a;
			assert(c.hostBuffer(&b) == 3);
		}
		for (auto size : {0u, 1u, 4096u, 16385u, GPU_BUFFER_MAX + PAGE_SIZE}) {
			auto b = r; b.bytes = size;
			assert(c.hostBuffer(&b) == 3);
		}
		r.flags = GPU_BUFFER_HOST; assert(c.hostBuffer(&r) == 3);
		r.flags = 0; r.handle = 4; assert(c.hostBuffer(&r) == 3);
		assert(events.empty()); return;
	}
	if (name == "owner") {
		c.fTask = 21; assert(c.hostBuffer(&r) == 4 && events.empty()); return;
	}
	if (name == "closed") c.fClosed = true;
	if (name == "worker") gReleaseCall = 0;
	if (name == "partial_tlb") { fault = "map3"; syncOK = false; }
	int rc = c.hostBuffer(&r);
	if (name == "no_mem" || name == "prepare" || name == "no_kva" || name == "short" ||
	    name == "closed" || name == "no_va" || name == "worker" || name == "partial_tlb" ||
	    name == "map3" || name == "fragment") {
		assert(rc != 0 && !locked && c.fBufferCount == 0 && !c.fBuffers[0].memory);
		assert(events == (name == "worker" ? "" : name == "no_mem" ? "d" : name == "prepare" ? "dpr" :
		    name == "no_kva" ? "dpmcr" : name == "partial_tlb" ? "dpmu" :
		    name == "map3" || name == "fragment" ? "dpmufvcr" : "dpmvcr"));
		return;
	}
	assert(rc == 0 && !locked && r.handle == 1 && pages == 4 && events == "dpm");
	gpu_buffer& b = c.fBuffers[0];
	assert(b.host && b.seen && b.flags == GPU_BUFFER_HOST && b.kernel == (uint8_t*)0x200000);
	assert(gpuHostPush(b.host, true, false) && !gpuHostPush(nullptr, true, false));
	assert(!gpuHostPush(nullptr, false, true) && gpuHostPush(nullptr, true, true));
	b.fence = 5;
	done = name != "deferred" && name != "full" && name != "deferred_tlb";
	if (name == "full") c.fLeftCount = GPU_LEFT;
	if (name == "stopped") ready = false;
	if (name == "tlb" || name == "deferred_tlb") syncOK = false;
	IOLockLock(0);
	c.freeBuffer(&b);
	assert(!b.host && !b.memory && !c.fBufferCount && !c.fBufferBytes && !pooled);
	if (!done && name != "full") {
		assert(c.fLeftCount == 1 && c.fLeft[0].host);
		c.reap();
		assert(c.fLeftCount == 1 && events == "dpm");
		done = true;
		c.reap();
		c.reap();
		assert(!c.fLeftCount && !pooled);
	}
	IOLockUnlock(0);
	if (name == "stopped" || name == "full" || !syncOK) {
		assert(queue.empty() && events == (syncOK ? "dpm" : "dpmu")); return;
	}
	assert(queue.size() == 1 && events == "dpmufq");
	gpuHostFinish(queue.front());
	assert(events == "dpmufqvcr");
}

int main(int argc, char **argv)
{
	if (argc == 1) {
		for (auto s : {"strict_sync","selection","range","owner","worker","no_mem","prepare","no_kva","short","closed","no_va",
		               "map3","fragment","partial_tlb","immediate","deferred","full","tlb","deferred_tlb","stopped"}) puts(s);
	} else run(argv[1]);
}
