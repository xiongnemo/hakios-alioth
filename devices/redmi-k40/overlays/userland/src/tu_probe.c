/*
 * tu_probe: Turnip, Mesa's Vulkan driver for the Adreno (lib/libvulkan_freedreno.dylib), tried one step at a time,
 * without a window. An experiment, off by default: an image has the library and this program only when it is built
 * with METAL=1 TURNIP=1 (build.sh; tools/mk-mesa-metal.sh builds Turnip, tools/mesa/turnip/turnip-darwin.patch says
 * what it changes). Nothing else on the phone uses Turnip.
 *
 * There is no Vulkan loader on this system: the library is opened here and asked for everything through its
 * vk_icdGetInstanceProcAddr. Each step ends in a line "tu_probe: step N PASS" or "FAIL", what it found on the lines
 * before; a device lost or a submission that does not finish in 5 s ends the run (HakiosGPU's report of the hang is in
 * the kernel's log then).
 *
 *   0  the instance, the GPU, and what Turnip says of it: memory types, queues, subgroup sizes, timestamp period
 *   1  a device and its queue; a submission of nothing with a fence, the fence reset and given again; a fence never
 *      given, waited for 10 ms (VK_TIMEOUT); two submissions chained by a semaphore; vkQueueWaitIdle
 *   2  64 MB filled (half one pattern, half another) and copied, read back
 *   3  a 256 x 256 RGBA8 image cleared twice -- vkCmdClearColorImage, then a render pass's clear -- and read back
 *   4  one triangle, 64 x 64 RGBA8 (dynamic rendering), read back: inside, outside, how many pixels, no edge between
 *   5  the triangle at 4x MSAA, resolved: (a) RGBA8; (b) B10G11R11_UFLOAT with a D32_SFLOAT_S8_UINT depth buffer and a
 *      larger triangle behind the first. The edges come out in between. Every readback's FNV-1a hash is printed: it
 *      must be the same with --debug noubwc (no UBWC compression) as without
 *
 *   tu_probe [--steps N|N-M] [--debug TU_DEBUG_FLAGS] [--env NAME=VALUE]... [--library PATH]
 *
 * Steps 0 and 1 always run (they make what the others use); --steps chooses among 2 to 5. Options, not environment
 * variables, because a job list (rc.jobs) cannot set one: --debug sets TU_DEBUG (startup says why no GPU is found;
 * noubwc, sysmem, gmem, nolrz, flushall, syncdraw ...), --env anything else (IR3_SHADER_DEBUG=disasm ...). Mesa's
 * shader cache is off unless --env MESA_SHADER_CACHE_DISABLE=false. The exit status is the number of failed steps.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "tu_probe_vert.h"                      /* glslangValidator -V --vn tu_probe_vert src/tu_probe.vert (build.sh) */
#include "tu_probe_frag.h"

#define GLOBAL_FUNCS(X) X(vkCreateInstance) X(vkEnumerateInstanceVersion)
#define INSTANCE_FUNCS(X) \
	X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties2) \
	X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceFeatures2) \
	X(vkGetPhysicalDeviceFormatProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define DEVICE_FUNCS(X) \
	X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) \
	X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkGetFenceStatus) \
	X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCreateCommandPool) X(vkDestroyCommandPool) \
	X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
	X(vkResetCommandBuffer) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) \
	X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory) \
	X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
	X(vkCreateImageView) X(vkDestroyImageView) X(vkCmdFillBuffer) X(vkCmdCopyBuffer) X(vkCmdPipelineBarrier) \
	X(vkCmdClearColorImage) X(vkCmdCopyImageToBuffer) X(vkCreateRenderPass) X(vkDestroyRenderPass) \
	X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) \
	X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
	X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCmdBindPipeline) X(vkCmdSetViewport) \
	X(vkCmdSetScissor) X(vkCmdPushConstants) X(vkCmdDraw)
#define DECLARE(name) static PFN_##name name;
GLOBAL_FUNCS(DECLARE)
INSTANCE_FUNCS(DECLARE)
DEVICE_FUNCS(DECLARE)
static PFN_vkCmdBeginRendering vkCmdBeginRendering;    /* (Vulkan 1.3's: steps 4 and 5) */
static PFN_vkCmdEndRendering vkCmdEndRendering;

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance instance;
static VkPhysicalDevice gpu;
static VkPhysicalDeviceMemoryProperties memory;
static uint32_t queue_family = UINT32_MAX;
static bool dynamic_rendering;
static VkDevice device;
static VkQueue queue;
static VkCommandPool pool;
static VkCommandBuffer cmd;
static VkFence done;
static VkShaderModule vs, fs;
static VkPipelineLayout layout;
static bool lost;                               /* the device is lost, or did not finish: nothing more is tried */

static double
now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static const char *
result_name(VkResult r)
{
	switch (r) {
#define NAME(x) case x: return #x;
	NAME(VK_SUCCESS) NAME(VK_NOT_READY) NAME(VK_TIMEOUT) NAME(VK_INCOMPLETE) NAME(VK_ERROR_OUT_OF_HOST_MEMORY)
	NAME(VK_ERROR_OUT_OF_DEVICE_MEMORY) NAME(VK_ERROR_INITIALIZATION_FAILED) NAME(VK_ERROR_DEVICE_LOST)
	NAME(VK_ERROR_MEMORY_MAP_FAILED) NAME(VK_ERROR_LAYER_NOT_PRESENT) NAME(VK_ERROR_EXTENSION_NOT_PRESENT)
	NAME(VK_ERROR_FEATURE_NOT_PRESENT) NAME(VK_ERROR_INCOMPATIBLE_DRIVER) NAME(VK_ERROR_FORMAT_NOT_SUPPORTED)
	NAME(VK_ERROR_UNKNOWN)
#undef NAME
	default:
		return "VkResult";
	}
}

static void
said(const char *call, VkResult r, int line)
{
	printf("tu_probe:   %s: %s (%d), line %d\n", call, result_name(r), (int)r, line);
	if (r == VK_ERROR_DEVICE_LOST) {
		lost = true;
	}
}

/* a call that must succeed, or the step fails (its cleanup at fail:) */
#define VK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { said(#call, r_, __LINE__); goto fail; } } while (0)

static uint32_t
memory_type(uint32_t bits, VkMemoryPropertyFlags want)
{
	for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
		if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & want) == want) {
			return i;
		}
	}
	return UINT32_MAX;
}

struct buffer {
	VkBuffer buffer;
	VkDeviceMemory memory;
	void *map;
	VkDeviceSize size;
};

/* a buffer the processor sees too (host-visible, coherent), mapped */
static VkResult
buffer_make(struct buffer *b, VkDeviceSize size, VkBufferUsageFlags usage)
{
	VkBufferCreateInfo info = {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = size,
		.usage = usage,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	VkMemoryAllocateInfo allocation = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	VkMemoryRequirements needs;
	VkResult r;

	memset(b, 0, sizeof(*b));
	b->size = size;
	if ((r = vkCreateBuffer(device, &info, NULL, &b->buffer)) != VK_SUCCESS) {
		return r;
	}
	vkGetBufferMemoryRequirements(device, b->buffer, &needs);
	allocation.allocationSize = needs.size;
	allocation.memoryTypeIndex = memory_type(needs.memoryTypeBits,
	    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (allocation.memoryTypeIndex == UINT32_MAX) {
		return VK_ERROR_FEATURE_NOT_PRESENT;
	}
	if ((r = vkAllocateMemory(device, &allocation, NULL, &b->memory)) != VK_SUCCESS ||
	    (r = vkBindBufferMemory(device, b->buffer, b->memory, 0)) != VK_SUCCESS) {
		return r;
	}
	return vkMapMemory(device, b->memory, 0, VK_WHOLE_SIZE, 0, &b->map);
}

static void
buffer_free(struct buffer *b)
{
	if (b->map != NULL) {
		vkUnmapMemory(device, b->memory);
	}
	if (b->buffer != VK_NULL_HANDLE) {
		vkDestroyBuffer(device, b->buffer, NULL);
	}
	if (b->memory != VK_NULL_HANDLE) {
		vkFreeMemory(device, b->memory, NULL);
	}
	memset(b, 0, sizeof(*b));
}

struct image {
	VkImage image;
	VkDeviceMemory memory;
	VkImageView view;
};

static VkResult
image_make(struct image *im, VkFormat format, uint32_t width, uint32_t height, VkSampleCountFlagBits samples,
    VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
	VkImageCreateInfo info = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.imageType = VK_IMAGE_TYPE_2D,
		.format = format,
		.extent = { width, height, 1 },
		.mipLevels = 1,
		.arrayLayers = 1,
		.samples = samples,
		.tiling = VK_IMAGE_TILING_OPTIMAL,
		.usage = usage,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	VkImageViewCreateInfo view = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		.viewType = VK_IMAGE_VIEW_TYPE_2D,
		.format = format,
		.subresourceRange = { aspect, 0, 1, 0, 1 },
	};
	VkMemoryAllocateInfo allocation = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	VkMemoryRequirements needs;
	VkResult r;

	memset(im, 0, sizeof(*im));
	if ((r = vkCreateImage(device, &info, NULL, &im->image)) != VK_SUCCESS) {
		return r;
	}
	vkGetImageMemoryRequirements(device, im->image, &needs);
	allocation.allocationSize = needs.size;
	allocation.memoryTypeIndex = memory_type(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (allocation.memoryTypeIndex == UINT32_MAX) {
		allocation.memoryTypeIndex = memory_type(needs.memoryTypeBits, 0);
	}
	if ((r = vkAllocateMemory(device, &allocation, NULL, &im->memory)) != VK_SUCCESS ||
	    (r = vkBindImageMemory(device, im->image, im->memory, 0)) != VK_SUCCESS) {
		return r;
	}
	view.image = im->image;
	return vkCreateImageView(device, &view, NULL, &im->view);
}

static void
image_free(struct image *im)
{
	if (im->view != VK_NULL_HANDLE) {
		vkDestroyImageView(device, im->view, NULL);
	}
	if (im->image != VK_NULL_HANDLE) {
		vkDestroyImage(device, im->image, NULL);
	}
	if (im->memory != VK_NULL_HANDLE) {
		vkFreeMemory(device, im->memory, NULL);
	}
	memset(im, 0, sizeof(*im));
}

static VkResult
begin(void)
{
	VkCommandBufferBeginInfo info = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	VkResult r = vkResetCommandBuffer(cmd, 0);

	return r != VK_SUCCESS ? r : vkBeginCommandBuffer(cmd, &info);
}

/* what was recorded since begin(), submitted, and waited for (5 s at most: longer is a hang); how long it took */
static VkResult
run(double *ms)
{
	VkSubmitInfo submit = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &cmd,
	};
	double began;
	VkResult r;

	if ((r = vkEndCommandBuffer(cmd)) != VK_SUCCESS || (r = vkResetFences(device, 1, &done)) != VK_SUCCESS) {
		return r;
	}
	began = now_ms();
	if ((r = vkQueueSubmit(queue, 1, &submit, done)) != VK_SUCCESS) {
		return r;
	}
	r = vkWaitForFences(device, 1, &done, VK_TRUE, 5000000000ull);
	if (ms != NULL) {
		*ms = now_ms() - began;
	}
	if (r == VK_TIMEOUT) {
		printf("tu_probe:   not finished in 5 s: a hang? (the kernel's log)\n");
		lost = true;
	}
	return r;
}

static void
barrier_image(VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
    VkAccessFlags dst_access, VkPipelineStageFlags src, VkPipelineStageFlags dst)
{
	VkImageMemoryBarrier b = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		.srcAccessMask = src_access,
		.dstAccessMask = dst_access,
		.oldLayout = from,
		.newLayout = to,
		.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		.image = image,
		.subresourceRange = { aspect, 0, 1, 0, 1 },
	};

	vkCmdPipelineBarrier(cmd, src, dst, 0, 0, NULL, 0, NULL, 1, &b);
}

static void
barrier_memory(VkAccessFlags src_access, VkAccessFlags dst_access, VkPipelineStageFlags src, VkPipelineStageFlags dst)
{
	VkMemoryBarrier b = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
		.srcAccessMask = src_access,
		.dstAccessMask = dst_access,
	};

	vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &b, 0, NULL, 0, NULL);
}

static void
copy_to_buffer(VkImage image, uint32_t width, uint32_t height, VkBuffer buffer)
{
	VkBufferImageCopy region = {
		.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
		.imageExtent = { width, height, 1 },
	};

	vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
	barrier_memory(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
	    VK_PIPELINE_STAGE_HOST_BIT);
}

static uint64_t
fnv1a(const void *data, size_t size)
{
	const uint8_t *p = data;
	uint64_t h = 0xcbf29ce484222325ull;

	for (size_t i = 0; i < size; i++) {
		h = (h ^ p[i]) * 0x100000001b3ull;
	}
	return h;
}

/* * * step 0: the instance and the GPU * * */

#define LOAD_INSTANCE(name) \
	if ((name = (PFN_##name)gipa(instance, #name)) == NULL) { printf("tu_probe:   no %s\n", #name); goto fail; }

static bool
step0(void)
{
	VkApplicationInfo application = {
		.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		.pApplicationName = "tu_probe",
		.apiVersion = VK_API_VERSION_1_3,
	};
	VkInstanceCreateInfo info = {
		.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &application,
	};
	VkPhysicalDeviceVulkan13Properties p13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES };
	VkPhysicalDeviceVulkan12Properties p12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, .pNext = &p13 };
	VkPhysicalDeviceVulkan11Properties p11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, .pNext = &p12 };
	VkPhysicalDeviceProperties2 properties = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p11 };
	VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
	VkPhysicalDeviceFeatures2 features = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13 };
	VkQueueFamilyProperties families[8];
	uint32_t version = 0, count = 0;
	const VkPhysicalDeviceProperties *p = &properties.properties;
	VkResult r;

	if (vkEnumerateInstanceVersion != NULL && vkEnumerateInstanceVersion(&version) == VK_SUCCESS) {
		printf("tu_probe:   instance version %u.%u.%u\n", VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version),
		    VK_API_VERSION_PATCH(version));
	}
	VK(vkCreateInstance(&info, NULL, &instance));
	INSTANCE_FUNCS(LOAD_INSTANCE)
	VK(vkEnumeratePhysicalDevices(instance, &count, NULL));
	if (count == 0) {
		printf("tu_probe:   no GPU (--debug startup says why)\n");
		goto fail;
	}
	printf("tu_probe:   %u GPU(s)\n", count);
	count = 1;
	r = vkEnumeratePhysicalDevices(instance, &count, &gpu);
	if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
		said("vkEnumeratePhysicalDevices", r, __LINE__);
		goto fail;
	}
	vkGetPhysicalDeviceProperties2(gpu, &properties);
	printf("tu_probe:   %s, Vulkan %u.%u.%u, vendor 0x%x device 0x%x, driver %s (%s)\n", p->deviceName,
	    VK_API_VERSION_MAJOR(p->apiVersion), VK_API_VERSION_MINOR(p->apiVersion), VK_API_VERSION_PATCH(p->apiVersion),
	    p->vendorID, p->deviceID, p12.driverName, p12.driverInfo);
	printf("tu_probe:   timestamp period %.2f ns, max 2D image %u, subgroup %u (%u to %u, required-size stages 0x%x)\n",
	    p->limits.timestampPeriod, p->limits.maxImageDimension2D, p11.subgroupSize, p13.minSubgroupSize,
	    p13.maxSubgroupSize, p13.requiredSubgroupSizeStages);
	vkGetPhysicalDeviceMemoryProperties(gpu, &memory);
	for (uint32_t i = 0; i < memory.memoryHeapCount; i++) {
		printf("tu_probe:   memory heap %u: %llu MB, flags 0x%x\n", i,
		    (unsigned long long)(memory.memoryHeaps[i].size >> 20), memory.memoryHeaps[i].flags);
	}
	for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
		VkMemoryPropertyFlags f = memory.memoryTypes[i].propertyFlags;

		printf("tu_probe:   memory type %u: heap %u,%s%s%s%s\n", i, memory.memoryTypes[i].heapIndex,
		    f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? " device-local" : "",
		    f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? " host-visible" : "",
		    f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? " coherent" : "",
		    f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? " cached" : "");
	}
	count = 8;
	vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, families);
	for (uint32_t i = 0; i < count; i++) {
		printf("tu_probe:   queue family %u: flags 0x%x, %u queue(s), %u timestamp bits\n", i, families[i].queueFlags,
		    families[i].queueCount, families[i].timestampValidBits);
		if (queue_family == UINT32_MAX && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
			queue_family = i;
		}
	}
	vkGetPhysicalDeviceFeatures2(gpu, &features);
	dynamic_rendering = p->apiVersion >= VK_API_VERSION_1_3 && f13.dynamicRendering;
	printf("tu_probe:   dynamic rendering: %s\n", dynamic_rendering ? "yes" : "no (steps 4 and 5 cannot run)");
	if (queue_family == UINT32_MAX) {
		printf("tu_probe:   no graphics queue\n");
		goto fail;
	}
	return true;
fail:
	return false;
}

/* * * step 1: the device; fences and semaphores * * */

#define LOAD_DEVICE(name) \
	if ((name = (PFN_##name)vkGetDeviceProcAddr(device, #name)) == NULL) { printf("tu_probe:   no %s\n", #name); goto fail; }

static bool
step1(void)
{
	float priority = 1;
	VkDeviceQueueCreateInfo queue_info = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		.queueFamilyIndex = queue_family,
		.queueCount = 1,
		.pQueuePriorities = &priority,
	};
	VkPhysicalDeviceVulkan13Features f13 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
		.dynamicRendering = VK_TRUE,
	};
	VkDeviceCreateInfo info = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.pNext = dynamic_rendering ? &f13 : NULL,
		.queueCreateInfoCount = 1,
		.pQueueCreateInfos = &queue_info,
	};
	VkCommandPoolCreateInfo pool_info = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		.queueFamilyIndex = queue_family,
	};
	VkCommandBufferAllocateInfo allocation = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = VK_NULL_HANDLE,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	};
	VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	VkSemaphoreCreateInfo semaphore_info = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
	VkSubmitInfo nothing = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
	VkCommandBufferBeginInfo begin_info = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	VkPipelineStageFlags transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkSubmitInfo first = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .signalSemaphoreCount = 1 };
	VkSubmitInfo second = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.waitSemaphoreCount = 1,
		.pWaitDstStageMask = &transfer,
		.commandBufferCount = 1,
	};
	VkFence fence = VK_NULL_HANDLE;
	VkSemaphore semaphore = VK_NULL_HANDLE;
	VkCommandBuffer other = VK_NULL_HANDLE;
	struct buffer small = { 0 };
	const uint32_t *words;
	double began, empty_ms, again_ms, timeout_ms;
	unsigned wrong = 0;
	bool ok = false;
	VkResult r;

	VK(vkCreateDevice(gpu, &info, NULL, &device));
	DEVICE_FUNCS(LOAD_DEVICE)
	if (dynamic_rendering) {
		vkCmdBeginRendering = (PFN_vkCmdBeginRendering)vkGetDeviceProcAddr(device, "vkCmdBeginRendering");
		vkCmdEndRendering = (PFN_vkCmdEndRendering)vkGetDeviceProcAddr(device, "vkCmdEndRendering");
		dynamic_rendering = vkCmdBeginRendering != NULL && vkCmdEndRendering != NULL;
	}
	vkGetDeviceQueue(device, queue_family, 0, &queue);
	VK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
	allocation.commandPool = pool;
	VK(vkAllocateCommandBuffers(device, &allocation, &cmd));
	VK(vkAllocateCommandBuffers(device, &allocation, &other));
	VK(vkCreateFence(device, &fence_info, NULL, &done));
	printf("tu_probe:   device made\n");

	/* a submission of nothing (no command buffers: the kernel is not asked) with a fence, twice */
	VK(vkCreateFence(device, &fence_info, NULL, &fence));
	began = now_ms();
	VK(vkQueueSubmit(queue, 0, NULL, fence));
	VK(vkWaitForFences(device, 1, &fence, VK_TRUE, 1000000000ull));
	empty_ms = now_ms() - began;
	VK(vkGetFenceStatus(device, fence));
	VK(vkResetFences(device, 1, &fence));
	if ((r = vkGetFenceStatus(device, fence)) != VK_NOT_READY) {
		said("vkGetFenceStatus after the reset (VK_NOT_READY wanted)", r, __LINE__);
		goto fail;
	}
	began = now_ms();
	VK(vkQueueSubmit(queue, 1, &nothing, fence));
	VK(vkWaitForFences(device, 1, &fence, VK_TRUE, 1000000000ull));
	again_ms = now_ms() - began;
	/* a fence nobody gives: 10 ms, then VK_TIMEOUT */
	VK(vkResetFences(device, 1, &fence));
	began = now_ms();
	r = vkWaitForFences(device, 1, &fence, VK_TRUE, 10000000ull);
	timeout_ms = now_ms() - began;
	if (r != VK_TIMEOUT || timeout_ms < 9 || timeout_ms > 1000) {
		printf("tu_probe:   a fence never submitted, waited for 10 ms: %s after %.1f ms (VK_TIMEOUT after 10 wanted)\n",
		    result_name(r), timeout_ms);
		goto fail;
	}
	printf("tu_probe:   empty submissions: %.2f ms, %.2f ms; a fence never given: VK_TIMEOUT after %.1f ms\n", empty_ms,
	    again_ms, timeout_ms);

	/* two submissions, the second waiting for the first's semaphore: all of it filled, then half of it again */
	VK(vkCreateSemaphore(device, &semaphore_info, NULL, &semaphore));
	VK(buffer_make(&small, 4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT));
	VK(vkResetCommandBuffer(cmd, 0));
	VK(vkBeginCommandBuffer(cmd, &begin_info));
	vkCmdFillBuffer(cmd, small.buffer, 0, 4096, 0x01010101);
	VK(vkEndCommandBuffer(cmd));
	VK(vkBeginCommandBuffer(other, &begin_info));
	vkCmdFillBuffer(other, small.buffer, 0, 2048, 0x02020202);
	VK(vkEndCommandBuffer(other));
	first.pCommandBuffers = &cmd;
	first.pSignalSemaphores = &semaphore;
	second.pWaitSemaphores = &semaphore;
	second.pCommandBuffers = &other;
	VK(vkResetFences(device, 1, &fence));
	VK(vkQueueSubmit(queue, 1, &first, VK_NULL_HANDLE));
	VK(vkQueueSubmit(queue, 1, &second, fence));
	VK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull));
	VK(vkQueueWaitIdle(queue));
	words = small.map;
	for (unsigned i = 0; i < 1024; i++) {
		wrong += words[i] != (i < 512 ? 0x02020202u : 0x01010101u);
	}
	if (wrong != 0) {
		printf("tu_probe:   the semaphore chain: %u of 1024 words wrong (word 0 0x%08x, word 1023 0x%08x)\n", wrong,
		    words[0], words[1023]);
		goto fail;
	}
	printf("tu_probe:   two submissions chained by a semaphore: right; vkQueueWaitIdle: right\n");
	ok = true;
fail:
	buffer_free(&small);
	if (semaphore != VK_NULL_HANDLE) {
		vkDestroySemaphore(device, semaphore, NULL);
	}
	if (fence != VK_NULL_HANDLE) {
		vkDestroyFence(device, fence, NULL);
	}
	if (other != VK_NULL_HANDLE) {
		vkFreeCommandBuffers(device, pool, 1, &other);
	}
	return ok && cmd != VK_NULL_HANDLE;
}

/* * * step 2: fill and copy * * */

static bool
step2(void)
{
	const VkDeviceSize size = 64u << 20;
	VkBufferCopy region = { 0, 0, size };
	struct buffer a = { 0 }, b = { 0 };
	const uint32_t *words;
	size_t n = size / 4, wrong = 0, first_wrong = 0;
	double ms, check;
	bool ok = false;

	VK(buffer_make(&a, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT));
	VK(buffer_make(&b, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT));
	VK(begin());
	vkCmdFillBuffer(cmd, a.buffer, 0, size / 2, 0x11111111);
	vkCmdFillBuffer(cmd, a.buffer, size / 2, size / 2, 0x22222222);
	barrier_memory(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT);
	vkCmdCopyBuffer(cmd, a.buffer, b.buffer, 1, &region);
	barrier_memory(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
	    VK_PIPELINE_STAGE_HOST_BIT);
	VK(run(&ms));
	check = now_ms();
	words = b.map;
	for (size_t i = 0; i < n; i++) {
		if (words[i] != (i < n / 2 ? 0x11111111u : 0x22222222u)) {
			if (wrong++ == 0) {
				first_wrong = i;
			}
		}
	}
	check = now_ms() - check;
	printf("tu_probe:   64 MB filled and copied in %.1f ms (%.0f MB/s copied); read back in %.0f ms: %zu words wrong",
	    ms, ms > 0 ? 64 / (ms / 1000) : 0, check, wrong);
	if (wrong != 0) {
		printf(", the first at byte %zu: 0x%08x", first_wrong * 4, words[first_wrong]);
	}
	printf("\n");
	ok = wrong == 0;
fail:
	buffer_free(&a);
	buffer_free(&b);
	return ok;
}

/* * * step 3: clears * * */

static unsigned
count_not(const uint32_t *pixels, unsigned n, uint32_t want, unsigned *first)
{
	unsigned wrong = 0;

	for (unsigned i = 0; i < n; i++) {
		if (pixels[i] != want && wrong++ == 0) {
			*first = i;
		}
	}
	return wrong;
}

static bool
step3(void)
{
	const uint32_t size = 256;
	VkClearColorValue green = { .float32 = { 0, 1, 0, 1 } };
	VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	VkAttachmentDescription attachment = {
		.format = VK_FORMAT_R8G8B8A8_UNORM,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
		.storeOp = VK_ATTACHMENT_STORE_OP_STORE,
		.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	};
	VkAttachmentReference reference = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkSubpassDescription subpass = {
		.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
		.colorAttachmentCount = 1,
		.pColorAttachments = &reference,
	};
	VkSubpassDependency dependencies[2] = {
		{ VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		  VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0 },
		{ 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0 },
	};
	VkRenderPassCreateInfo pass_info = {
		.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
		.attachmentCount = 1,
		.pAttachments = &attachment,
		.subpassCount = 1,
		.pSubpasses = &subpass,
		.dependencyCount = 2,
		.pDependencies = dependencies,
	};
	VkClearValue magenta = { .color = { .float32 = { 1, 0, 1, 1 } } };
	VkRenderPass pass = VK_NULL_HANDLE;
	VkFramebuffer framebuffer = VK_NULL_HANDLE;
	struct image image = { 0 };
	struct buffer readback = { 0 };
	unsigned wrong, first = 0;
	double ms_a, ms_b;
	bool ok = false;

	VK(image_make(&image, VK_FORMAT_R8G8B8A8_UNORM, size, size, VK_SAMPLE_COUNT_1_BIT,
	    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
	    VK_IMAGE_ASPECT_COLOR_BIT));
	VK(buffer_make(&readback, size * size * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT));

	/* (a) vkCmdClearColorImage: green */
	VK(begin());
	barrier_image(image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	vkCmdClearColorImage(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &green, 1, &range);
	barrier_image(image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	copy_to_buffer(image.image, size, size, readback.buffer);
	VK(run(&ms_a));
	wrong = count_not(readback.map, size * size, 0xff00ff00u, &first);
	printf("tu_probe:   (a) vkCmdClearColorImage green, %.2f ms: %u of %u pixels wrong", ms_a, wrong, size * size);
	if (wrong != 0) {
		printf(" (the first, %u: 0x%08x)", first, ((const uint32_t *)readback.map)[first]);
	}
	printf("\n");
	if (wrong != 0) {
		goto fail;
	}

	/* (b) a render pass that clears, magenta, and draws nothing */
	memset(readback.map, 0, size * size * 4);
	VK(vkCreateRenderPass(device, &pass_info, NULL, &pass));
	{
		VkFramebufferCreateInfo fb = {
			.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
			.renderPass = pass,
			.attachmentCount = 1,
			.pAttachments = &image.view,
			.width = size,
			.height = size,
			.layers = 1,
		};
		VkRenderPassBeginInfo begin_pass = {
			.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
			.renderPass = pass,
			.renderArea = { { 0, 0 }, { size, size } },
			.clearValueCount = 1,
			.pClearValues = &magenta,
		};

		VK(vkCreateFramebuffer(device, &fb, NULL, &framebuffer));
		begin_pass.framebuffer = framebuffer;
		VK(begin());
		vkCmdBeginRenderPass(cmd, &begin_pass, VK_SUBPASS_CONTENTS_INLINE);
		vkCmdEndRenderPass(cmd);
		copy_to_buffer(image.image, size, size, readback.buffer);
		VK(run(&ms_b));
	}
	wrong = count_not(readback.map, size * size, 0xffff00ffu, &first);
	printf("tu_probe:   (b) a render pass's clear magenta, %.2f ms: %u of %u pixels wrong", ms_b, wrong, size * size);
	if (wrong != 0) {
		printf(" (the first, %u: 0x%08x)", first, ((const uint32_t *)readback.map)[first]);
	}
	printf("\n");
	ok = wrong == 0;
fail:
	if (framebuffer != VK_NULL_HANDLE) {
		vkDestroyFramebuffer(device, framebuffer, NULL);
	}
	if (pass != VK_NULL_HANDLE) {
		vkDestroyRenderPass(device, pass, NULL);
	}
	image_free(&image);
	buffer_free(&readback);
	return ok;
}

/* * * steps 4 and 5: triangles * * */

#define SIDE 64

struct draw {                                   /* the shaders' push constants (src/tu_probe.vert) */
	float color[4];
	float place[4];                         /* x, y, scale, depth */
};

static VkResult
shaders_make(void)
{
	VkShaderModuleCreateInfo vs_info = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(tu_probe_vert),
		.pCode = tu_probe_vert,
	};
	VkShaderModuleCreateInfo fs_info = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(tu_probe_frag),
		.pCode = tu_probe_frag,
	};
	VkPushConstantRange range = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(struct draw) };
	VkPipelineLayoutCreateInfo layout_info = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		.pushConstantRangeCount = 1,
		.pPushConstantRanges = &range,
	};
	VkResult r;

	if (layout != VK_NULL_HANDLE) {
		return VK_SUCCESS;
	}
	if ((r = vkCreateShaderModule(device, &vs_info, NULL, &vs)) != VK_SUCCESS ||
	    (r = vkCreateShaderModule(device, &fs_info, NULL, &fs)) != VK_SUCCESS) {
		return r;
	}
	return vkCreatePipelineLayout(device, &layout_info, NULL, &layout);
}

static VkResult
pipeline_make(VkFormat color, VkFormat depth, VkSampleCountFlagBits samples, VkPipeline *pipeline)
{
	VkPipelineShaderStageCreateInfo stages[2] = {
		{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
		  .module = vs, .pName = "main" },
		{ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
		  .module = fs, .pName = "main" },
	};
	VkPipelineVertexInputStateCreateInfo vertex_input = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	VkPipelineInputAssemblyStateCreateInfo assembly = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
	};
	VkPipelineViewportStateCreateInfo viewport = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		.viewportCount = 1,
		.scissorCount = 1,
	};
	VkPipelineRasterizationStateCreateInfo raster = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.polygonMode = VK_POLYGON_MODE_FILL,
		.cullMode = VK_CULL_MODE_NONE,
		.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
		.lineWidth = 1,
	};
	VkPipelineMultisampleStateCreateInfo multisample = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples = samples,
	};
	VkPipelineDepthStencilStateCreateInfo depth_state = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
		.depthTestEnable = depth != VK_FORMAT_UNDEFINED,
		.depthWriteEnable = depth != VK_FORMAT_UNDEFINED,
		.depthCompareOp = VK_COMPARE_OP_LESS,
	};
	VkPipelineColorBlendAttachmentState blend = { .colorWriteMask = 0xf };
	VkPipelineColorBlendStateCreateInfo blending = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.attachmentCount = 1,
		.pAttachments = &blend,
	};
	VkDynamicState dynamic[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynamic_state = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
		.dynamicStateCount = 2,
		.pDynamicStates = dynamic,
	};
	VkPipelineRenderingCreateInfo rendering = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
		.colorAttachmentCount = 1,
		.pColorAttachmentFormats = &color,
		.depthAttachmentFormat = depth,
		.stencilAttachmentFormat = depth == VK_FORMAT_D32_SFLOAT_S8_UINT ? depth : VK_FORMAT_UNDEFINED,
	};
	VkGraphicsPipelineCreateInfo info = {
		.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
		.pNext = &rendering,
		.stageCount = 2,
		.pStages = stages,
		.pVertexInputState = &vertex_input,
		.pInputAssemblyState = &assembly,
		.pViewportState = &viewport,
		.pRasterizationState = &raster,
		.pMultisampleState = &multisample,
		.pDepthStencilState = &depth_state,
		.pColorBlendState = &blending,
		.pDynamicState = &dynamic_state,
		.layout = layout,
	};

	return vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, NULL, pipeline);
}

/*
 * A SIDE x SIDE picture: cleared to black, then the draws; with samples > 1 drawn at that many and resolved (average) into
 * the one-sample image, which is read back into `readback'.
 */
static bool
picture(VkFormat format, VkSampleCountFlagBits samples, VkFormat depth, const struct draw *draws, int count,
    struct buffer *readback, double *ms)
{
	VkImageAspectFlags depth_aspect = VK_IMAGE_ASPECT_DEPTH_BIT |
	    (depth == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
	struct image single = { 0 }, many = { 0 }, zs = { 0 };
	VkPipeline pipeline = VK_NULL_HANDLE;
	VkViewport viewport = { 0, 0, SIDE, SIDE, 0, 1 };
	VkRect2D scissor = { { 0, 0 }, { SIDE, SIDE } };
	VkRenderingAttachmentInfo color = {
		.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
		.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
		.clearValue = { .color = { .float32 = { 0, 0, 0, 1 } } },
	};
	VkRenderingAttachmentInfo depth_attachment = {
		.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
		.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
		.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
		.clearValue = { .depthStencil = { 1, 0 } },
	};
	VkRenderingInfo rendering = {
		.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
		.renderArea = { { 0, 0 }, { SIDE, SIDE } },
		.layerCount = 1,
		.colorAttachmentCount = 1,
		.pColorAttachments = &color,
	};
	bool ok = false;

	VK(shaders_make());
	VK(image_make(&single, format, SIDE, SIDE, VK_SAMPLE_COUNT_1_BIT,
	    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT));
	if (samples != VK_SAMPLE_COUNT_1_BIT) {
		VK(image_make(&many, format, SIDE, SIDE, samples, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT));
	}
	if (depth != VK_FORMAT_UNDEFINED) {
		VK(image_make(&zs, depth, SIDE, SIDE, samples, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, depth_aspect));
	}
	VK(pipeline_make(format, depth, samples, &pipeline));
	if (samples != VK_SAMPLE_COUNT_1_BIT) {
		color.imageView = many.view;
		color.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
		color.resolveImageView = single.view;
		color.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	} else {
		color.imageView = single.view;
		color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	}
	if (depth != VK_FORMAT_UNDEFINED) {
		depth_attachment.imageView = zs.view;
		rendering.pDepthAttachment = &depth_attachment;
		if (depth == VK_FORMAT_D32_SFLOAT_S8_UINT) {
			rendering.pStencilAttachment = &depth_attachment;
		}
	}

	VK(begin());
	barrier_image(single.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
	    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
	if (many.image != VK_NULL_HANDLE) {
		barrier_image(many.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
		    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
	}
	if (zs.image != VK_NULL_HANDLE) {
		barrier_image(zs.image, depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		    0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
	}
	vkCmdBeginRendering(cmd, &rendering);
	vkCmdSetViewport(cmd, 0, 1, &viewport);
	vkCmdSetScissor(cmd, 0, 1, &scissor);
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	for (int i = 0; i < count; i++) {
		vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(draws[i]),
		    &draws[i]);
		vkCmdDraw(cmd, 3, 1, 0, 0);
	}
	vkCmdEndRendering(cmd);
	barrier_image(single.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
	    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	copy_to_buffer(single.image, SIDE, SIDE, readback->buffer);
	VK(run(ms));
	ok = true;
fail:
	if (pipeline != VK_NULL_HANDLE) {
		vkDestroyPipeline(device, pipeline, NULL);
	}
	image_free(&single);
	image_free(&many);
	image_free(&zs);
	return ok;
}

/* a pixel as red, green, blue, 0 to 1 */
static void
pixel(VkFormat format, uint32_t p, float rgb[3])
{
	if (format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
		/* unsigned floats with 5 exponent bits: red and green 6 mantissa bits, blue 5 */
		uint32_t bits[3] = { p & 0x7ff, (p >> 11) & 0x7ff, p >> 22 };
		int mantissa[3] = { 6, 6, 5 };

		for (int i = 0; i < 3; i++) {
			uint32_t e = bits[i] >> mantissa[i], m = bits[i] & ((1u << mantissa[i]) - 1);

			rgb[i] = e == 0 ? ldexpf((float)m, -14 - mantissa[i]) :
			    e == 31 ? INFINITY : ldexpf(1.0f + (float)m / (float)(1u << mantissa[i]), (int)e - 15);
		}
	} else {
		for (int i = 0; i < 3; i++) {
			rgb[i] = (float)((p >> (8 * i)) & 0xff) / 255.0f;
		}
	}
}

static bool
near(const float a[3], const float b[3])
{
	for (int i = 0; i < 3; i++) {
		if (fabsf(a[i] - b[i]) > 1.5f / 255.0f) {
			return false;
		}
	}
	return true;
}

/* what a picture has: pixels of colour one, of colour two, of the black around, and in between (blended edges) */
struct look {
	unsigned one, two, black, between;
	char where[SIDE * SIDE];                /* '#' one, 'o' two, '.' black, '+' in between */
};

static void
look_at(VkFormat format, const uint32_t *pixels, const float one[3], const float two[3], struct look *l)
{
	static const float black[3] = { 0, 0, 0 };

	memset(l, 0, sizeof(*l));
	for (int i = 0; i < SIDE * SIDE; i++) {
		float rgb[3];

		pixel(format, pixels[i], rgb);
		if (near(rgb, one)) {
			l->one++;
			l->where[i] = '#';
		} else if (two != NULL && near(rgb, two)) {
			l->two++;
			l->where[i] = 'o';
		} else if (near(rgb, black)) {
			l->black++;
			l->where[i] = '.';
		} else {
			l->between++;
			l->where[i] = '+';
		}
	}
}

/* the picture in characters, every second column and fourth row */
static void
show(const struct look *l)
{
	for (int y = 0; y < SIDE; y += 4) {
		char line[SIDE / 2 + 1];

		for (int x = 0; x < SIDE; x += 2) {
			line[x / 2] = l->where[y * SIDE + x];
		}
		line[SIDE / 2] = 0;
		printf("tu_probe:     %s\n", line);
	}
}

#define AT(x, y) ((y) * SIDE + (x))

static bool
step4(void)
{
	const struct draw triangle = { { 1, 0.5f, 0.25f, 1 }, { 0, 0, 1, 0.5f } };
	const float one[3] = { 1, 0.5f, 0.25f };
	struct buffer readback = { 0 };
	struct look l;
	double ms;
	bool ok = false;

	VK(buffer_make(&readback, SIDE * SIDE * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT));
	if (!picture(VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_UNDEFINED, &triangle, 1, &readback, &ms)) {
		goto fail;
	}
	look_at(VK_FORMAT_R8G8B8A8_UNORM, readback.map, one, NULL, &l);
	show(&l);
	/* (the triangle is 0.32 of the picture: 1311 of its 4096 pixels) */
	printf("tu_probe:   one triangle in %.2f ms: %u pixels its colour, %u black, %u in between; hash %016llx\n", ms,
	    l.one, l.black, l.between, (unsigned long long)fnv1a(readback.map, SIDE * SIDE * 4));
	ok = l.where[AT(32, 32)] == '#' && l.where[AT(0, 0)] == '.' && l.between == 0 && l.one > 1180 && l.one < 1440;
fail:
	buffer_free(&readback);
	return ok;
}

static bool
step5(void)
{
	const struct draw front = { { 1, 0.5f, 0.25f, 1 }, { 0, 0, 1, 0.25f } };
	const struct draw draws[2] = { front, { { 0.25f, 1, 0.5f, 1 }, { 0, 0, 1.2f, 0.75f } } };
	const float one[3] = { 1, 0.5f, 0.25f }, two[3] = { 0.25f, 1, 0.5f };
	VkFormatProperties color_features, depth_features;
	struct buffer readback = { 0 };
	struct look l;
	double ms;
	bool ok_a, ok_b = false;

	VK(buffer_make(&readback, SIDE * SIDE * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT));

	/* (a) RGBA8, 4x, resolved */
	ok_a = picture(VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_4_BIT, VK_FORMAT_UNDEFINED, &front, 1, &readback, &ms);
	if (ok_a) {
		look_at(VK_FORMAT_R8G8B8A8_UNORM, readback.map, one, NULL, &l);
		show(&l);
		printf("tu_probe:   (a) RGBA8 4x MSAA resolved, %.2f ms: %u pixels its colour, %u black, %u in between; "
		    "hash %016llx\n", ms, l.one, l.black, l.between, (unsigned long long)fnv1a(readback.map, SIDE * SIDE * 4));
		ok_a = l.where[AT(32, 32)] == '#' && l.where[AT(0, 0)] == '.' && l.between >= 20 && l.between <= 400;
	}
	if (lost) {
		goto fail;
	}

	/* (b) B10G11R11_UFLOAT, 4x, a depth buffer: the larger triangle behind shows only around the first */
	vkGetPhysicalDeviceFormatProperties(gpu, VK_FORMAT_B10G11R11_UFLOAT_PACK32, &color_features);
	vkGetPhysicalDeviceFormatProperties(gpu, VK_FORMAT_D32_SFLOAT_S8_UINT, &depth_features);
	if (!(color_features.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
	    !(depth_features.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
		printf("tu_probe:   (b) B10G11R11_UFLOAT as colour (0x%x) or D32_SFLOAT_S8_UINT as depth (0x%x): not offered\n",
		    color_features.optimalTilingFeatures, depth_features.optimalTilingFeatures);
		goto fail;
	}
	memset(readback.map, 0, SIDE * SIDE * 4);
	if (!picture(VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_SAMPLE_COUNT_4_BIT, VK_FORMAT_D32_SFLOAT_S8_UINT, draws, 2,
	    &readback, &ms)) {
		goto fail;
	}
	look_at(VK_FORMAT_B10G11R11_UFLOAT_PACK32, readback.map, one, two, &l);
	show(&l);
	printf("tu_probe:   (b) B10G11R11_UFLOAT + D32_SFLOAT_S8_UINT 4x MSAA resolved, %.2f ms: %u front, %u behind, "
	    "%u black, %u in between; hash %016llx\n", ms, l.one, l.two, l.black, l.between,
	    (unsigned long long)fnv1a(readback.map, SIDE * SIDE * 4));
	ok_b = l.where[AT(32, 32)] == '#' && l.where[AT(32, 60)] == 'o' && l.where[AT(0, 0)] == '.' && l.between >= 20;
fail:
	buffer_free(&readback);
	return ok_a && ok_b;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

int
main(int argc, char **argv)
{
	const char *library = "/redwood/lib/libvulkan_freedreno.dylib";
	bool (*const steps[])(void) = { step0, step1, step2, step3, step4, step5 };
	int first = 2, last = 5, failed = 0, tried = 0;
	PFN_vkVoidFunction negotiate;
	void *handle;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--steps") == 0 && i + 1 < argc) {
			const char *dash = strchr(argv[++i], '-');

			first = atoi(argv[i]);
			last = dash != NULL ? atoi(dash + 1) : first;
		} else if (strcmp(argv[i], "--debug") == 0 && i + 1 < argc) {
			setenv("TU_DEBUG", argv[++i], 1);
		} else if (strcmp(argv[i], "--env") == 0 && i + 1 < argc && strchr(argv[i + 1], '=') != NULL) {
			char *name = strdup(argv[++i]), *value = strchr(name, '=');

			*value++ = 0;
			setenv(name, value, 1);
			free(name);
		} else if (strcmp(argv[i], "--library") == 0 && i + 1 < argc) {
			library = argv[++i];
		} else {
			fprintf(stderr, "usage: tu_probe [--steps N|N-M] [--debug TU_DEBUG_FLAGS] [--env NAME=VALUE]... "
			    "[--library PATH]\n");
			return 64;
		}
	}
	setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
	printf("tu_probe: %s%s%s\n", library, getenv("TU_DEBUG") != NULL ? ", TU_DEBUG=" : "",
	    getenv("TU_DEBUG") != NULL ? getenv("TU_DEBUG") : "");
	if ((handle = dlopen(library, RTLD_NOW | RTLD_LOCAL)) == NULL) {
		printf("tu_probe: %s\n", dlerror());
		return 1;
	}
	if ((gipa = (PFN_vkGetInstanceProcAddr)dlsym(handle, "vk_icdGetInstanceProcAddr")) == NULL) {
		printf("tu_probe: no vk_icdGetInstanceProcAddr in it\n");
		return 1;
	}
	if ((negotiate = (PFN_vkVoidFunction)dlsym(handle, "vk_icdNegotiateLoaderICDInterfaceVersion")) != NULL) {
		uint32_t version = 5;

		((VkResult (*)(uint32_t *))negotiate)(&version);
		printf("tu_probe: loader interface version %u\n", version);
	}
	vkCreateInstance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
	vkEnumerateInstanceVersion = (PFN_vkEnumerateInstanceVersion)gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
	if (vkCreateInstance == NULL) {
		printf("tu_probe: no vkCreateInstance\n");
		return 1;
	}
	for (int n = 0; n <= 5 && !lost; n++) {
		double began;
		bool ok;

		if (n >= 2 && (n < first || n > last)) {
			continue;
		}
		if (n >= 4 && !dynamic_rendering) {
			printf("tu_probe: step %d FAIL (no dynamic rendering)\n", n);
			failed++, tried++;
			continue;
		}
		began = now_ms();
		ok = steps[n]();
		printf("tu_probe: step %d %s (%.0f ms)\n", n, ok ? "PASS" : "FAIL", now_ms() - began);
		failed += !ok;
		tried++;
		if (!ok && n <= 1) {
			break;                  /* (no instance or no device: nothing else can run) */
		}
	}
	if (lost) {
		printf("tu_probe: the device is lost or hung: the rest not tried\n");
	}
	if (device != VK_NULL_HANDLE) {
		if (!lost) {
			vkDeviceWaitIdle(device);
		}
		if (layout != VK_NULL_HANDLE) {
			vkDestroyPipelineLayout(device, layout, NULL);
		}
		if (vs != VK_NULL_HANDLE) {
			vkDestroyShaderModule(device, vs, NULL);
		}
		if (fs != VK_NULL_HANDLE) {
			vkDestroyShaderModule(device, fs, NULL);
		}
		if (done != VK_NULL_HANDLE) {
			vkDestroyFence(device, done, NULL);
		}
		if (pool != VK_NULL_HANDLE) {
			vkDestroyCommandPool(device, pool, NULL);
		}
		vkDestroyDevice(device, NULL);
	}
	if (instance != VK_NULL_HANDLE) {
		vkDestroyInstance(instance, NULL);
	}
	printf("tu_probe: %d of %d steps passed\n", tried - failed, tried);
	return failed;
}
