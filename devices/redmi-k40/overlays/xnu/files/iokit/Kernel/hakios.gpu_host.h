/* One successful prepare belongs to one live handle, deferred fence or release worker.
 * A failed TLB sync never authorises the last complete or reuse of that GPU address. */
#pragma once

#define GPU_BUFFER_HOST 0x40000000u

struct hakios_host {
	uint64_t address, bytes;
	uint32_t handle, flags;
};
static_assert(sizeof(struct hakios_host) == 24, "host buffer request size");

struct gpu_host_pin {
	IOMemoryDescriptor * memory;
	IOMemoryMap * map;
	struct gpu_host_pin * next;
};

static inline bool
gpuHostSelected(const char * list, const char * name)
{
	if (!list || !name || !*name || !*list || !strcmp(list, "0")) return false;
	if (!strcmp(list, "1")) return true;
	size_t n = strlen(name);
	while (*list) {
		const char * end = strchr(list, ',');
		size_t len = end ? (size_t)(end - list) : strlen(list);
		if (len == n && !strncmp(list, name, n)) return true;
		if (!end) break;
		list = end + 1;
	}
	return false;
}

static inline bool
gpuHostRange(const struct hakios_host& r, uint64_t page)
{
	return !r.flags && !r.handle && r.address && r.bytes && r.bytes <= GPU_BUFFER_MAX &&
	       r.address + r.bytes > r.address && !((r.address | r.bytes) & (page - 1));
}

static inline bool
gpuHostPush(const struct gpu_host_pin * pin, bool seen, bool cached)
{
	return pin != NULL || (seen && cached);
}

/* Never called under gGPULock. Even the error path owns exactly one prepare here. */
static inline void
gpuHostFinish(struct gpu_host_pin * pin)
{
	if (pin->map) pin->map->release();
	pin->memory->complete();
	pin->memory->release();
	IODelete(pin, struct gpu_host_pin, 1);
}

static inline IOReturn
gpuHostWire(const struct hakios_host& r, task_t task, struct gpu_host_pin ** wired)
{
	*wired = NULL;
	struct gpu_host_pin * pin = IONewZero(struct gpu_host_pin, 1);
	if (!pin) return kIOReturnNoMemory;
	pin->memory = IOMemoryDescriptor::withAddressRange(r.address, r.bytes, kIODirectionInOut, task);
	IOReturn ret = pin->memory ? pin->memory->prepare() : kIOReturnNoMemory;
	if (ret != kIOReturnSuccess) {
		if (pin->memory) pin->memory->release();
		IODelete(pin, struct gpu_host_pin, 1);
		return ret;
	}
	pin->map = pin->memory->map(kIOMapAnywhere);
	if (!pin->map || !pin->map->getVirtualAddress() || pin->map->getLength() < r.bytes) {
		gpuHostFinish(pin);
		return kIOReturnVMError;
	}
	*wired = pin;
	return kIOReturnSuccess;
}

/* An unconfirmed fence, stopped engine or stale TLB leaves the pages wired.
 * The callback queues the sleeping part after the GPU lock has been dropped. */
static inline bool
gpuHostRetire(void * space, struct gpu_host_pin * pin, uint64_t address, uint64_t size,
    bool busy, void (*later)(struct gpu_host_pin *))
{
	if (busy || !hakios_gpu_ready() || !hakios_gpu_unmap_host_in(space, address, size)) return false;
	hakios_gpu_address_free(address, size);
	later(pin);
	return true;
}
