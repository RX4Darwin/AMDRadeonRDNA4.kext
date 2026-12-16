// RDNA4VkVideo: the codec-independent part of decoding on the card's VCN (RDNA4VkVideo.h). RADV is the driver bundle's own copy,
// opened in this process: in VideoToolbox's decoder service its sandbox lets it reach the card through our accelerator only, which
// RADV tries first (Mesa patch 0012).
#import <IOSurface/IOSurface.h>

#include "RDNA4VkVideo.h"

#include <algorithm>
#include <dlfcn.h>
#include <limits.h>
#include <string.h>

namespace vkv {

os_log_t log() {
	static os_log_t l = os_log_create("org.rdna4.va", "video");
	return l;
}

namespace {

#define INSTANCE_FUNCS(X)                                                                                                          \
	X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceQueueFamilyProperties2) X(vkGetPhysicalDeviceMemoryProperties)               \
	X(vkGetPhysicalDeviceVideoCapabilitiesKHR) X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties)       \
	X(vkDestroyInstance)
#define DEVICE_FUNCS(X)                                                                                                            \
	X(vkGetDeviceQueue) X(vkCreateVideoSessionKHR) X(vkDestroyVideoSessionKHR) X(vkGetVideoSessionMemoryRequirementsKHR)             \
	X(vkBindVideoSessionMemoryKHR) X(vkCreateVideoSessionParametersKHR) X(vkDestroyVideoSessionParametersKHR) X(vkCreateImage)        \
	X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView)              \
	X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkAllocateMemory) X(vkFreeMemory) \
	X(vkMapMemory) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer)                \
	X(vkEndCommandBuffer) X(vkCmdBeginVideoCodingKHR) X(vkCmdEndVideoCodingKHR) X(vkCmdControlVideoCodingKHR) X(vkCmdDecodeVideoKHR)  \
	X(vkCmdPipelineBarrier2) X(vkCmdCopyImageToBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkCmdEncodeVideoKHR)                 \
	X(vkGetEncodedVideoSessionParametersKHR) X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkGetQueryPoolResults)                  \
	X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdResetQueryPool) X(vkCmdCopyBufferToImage) X(vkGetMemoryHostPointerPropertiesEXT) \
	X(vkDestroyDevice) X(vkDeviceWaitIdle)

struct Vk {
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice gpu = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	uint32_t decodeFamily = UINT32_MAX, copyFamily = UINT32_MAX, encodeFamily = UINT32_MAX;
	VkQueue decodeQueue = VK_NULL_HANDLE, copyQueue = VK_NULL_HANDLE, encodeQueue = VK_NULL_HANDLE;
	VkPhysicalDeviceMemoryProperties memory {};
	bool hostImport = false;   // VK_EXT_external_memory_host: copies straight into the output surfaces
#define DECLARE(f) PFN_##f f = nullptr;
	INSTANCE_FUNCS(DECLARE) DEVICE_FUNCS(DECLARE)
#undef DECLARE
};
Vk vk;

// RADV: beside this binary when it is the driver bundle's (Contents/MacOS -> Contents/Frameworks), else the installed bundle's (the
// VideoToolbox plug-in inside it, or a test copy anywhere).
void *openRadv() {
	Dl_info self {};
	char path[PATH_MAX] = "";
	if (dladdr(reinterpret_cast<void *>(&openRadv), &self) && self.dli_fname) {
		snprintf(path, sizeof(path), "%s", self.dli_fname);
		if (char *slash = strrchr(path, '/'))
			snprintf(slash, sizeof(path) - static_cast<size_t>(slash - path), "/../Frameworks/libvulkan_radeon.dylib");
	}
	// Lazily, as Vulkan loaders open drivers: RADV refers to libelf functions that only LLVM-compiled shaders use.
	void *lib = path[0] ? dlopen(path, RTLD_LAZY | RTLD_LOCAL) : nullptr;
	if (!lib)
		lib = dlopen("/Library/GPUBundles/AMDRadeonRDNA4MTLDriver.bundle/Contents/Frameworks/libvulkan_radeon.dylib", RTLD_LAZY | RTLD_LOCAL);
	if (!lib)
		VKV_LOG("RADV not found: %{public}s", dlerror());
	return lib;
}

// RADV stays loaded for the process once opened (only the device and instance are destroyed when idle).
void *radvLibrary() {
	static void *lib = openRadv();
	return lib;
}

std::mutex deviceLock;
uint32_t vkUsers = 0;

// Destroy the device and instance (and with them the kext's N48N connection). deviceLock held.
void teardownLocked() {
	if (vk.device) {
		if (vk.vkDeviceWaitIdle)
			vk.vkDeviceWaitIdle(vk.device);
		if (vk.vkDestroyDevice)
			vk.vkDestroyDevice(vk.device, nullptr);
	}
	if (vk.instance && vk.vkDestroyInstance)
		vk.vkDestroyInstance(vk.instance, nullptr);
	vk = Vk {};
}

bool initLocked() {
	void *lib = radvLibrary();
	auto gip = lib ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr")) : nullptr;
	auto create = gip ? reinterpret_cast<PFN_vkCreateInstance>(gip(nullptr, "vkCreateInstance")) : nullptr;
	if (!create)
		return false;
	VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "rdna4video", 1, "rdna4video", 1, VK_API_VERSION_1_3 };
	VkInstanceCreateInfo ici { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr };
	if (VkResult r = create(&ici, nullptr, &vk.instance); r != VK_SUCCESS) {
		VKV_LOG("vkCreateInstance: %d", r);
		return false;
	}
#define LOAD_INSTANCE(f) vk.f = reinterpret_cast<PFN_##f>(gip(vk.instance, #f));
	INSTANCE_FUNCS(LOAD_INSTANCE)
#undef LOAD_INSTANCE
	uint32_t n = 1;
	if (vk.vkEnumeratePhysicalDevices(vk.instance, &n, &vk.gpu) < 0 || !n) {
		VKV_LOG("no device");
		teardownLocked();
		return false;
	}
	vk.vkGetPhysicalDeviceMemoryProperties(vk.gpu, &vk.memory);
	VkQueueFamilyProperties2 families[8] {};
	uint32_t count = 8;
	for (uint32_t i = 0; i < count; i++)
		families[i] = { VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2, nullptr, {} };
	vk.vkGetPhysicalDeviceQueueFamilyProperties2(vk.gpu, &count, families);
	for (uint32_t i = 0; i < count; i++) {
		const VkQueueFlags flags = families[i].queueFamilyProperties.queueFlags;
		if (vk.decodeFamily == UINT32_MAX && flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR)
			vk.decodeFamily = i;
		if (vk.copyFamily == UINT32_MAX && flags & VK_QUEUE_TRANSFER_BIT)
			vk.copyFamily = i;
		if (vk.encodeFamily == UINT32_MAX && flags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR)
			vk.encodeFamily = i;
	}
	if (vk.decodeFamily == UINT32_MAX || vk.copyFamily == UINT32_MAX) {
		VKV_LOG("no decode queue (%u) or transfer queue (%u)", vk.decodeFamily, vk.copyFamily);
		teardownLocked();
		return false;
	}
	// Every decode and encode extension the device has (the codecs' front ends ask for their profiles later).
	VkExtensionProperties have[256];
	uint32_t haveCount = 256;
	vk.vkEnumerateDeviceExtensionProperties(vk.gpu, nullptr, &haveCount, have);
	const char *wanted[] = { VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
		                     VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
		                     VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, "VK_KHR_video_decode_vp9", VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
		                     VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
		                     VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME };
	const char *extensions[10];
	uint32_t extensionCount = 0;
	for (const char *e : wanted)
		for (uint32_t i = 0; i < haveCount; i++)
			if (!strcmp(have[i].extensionName, e)) {
				extensions[extensionCount++] = e;
				vk.hostImport |= !strcmp(e, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
			}
	const float priority = 1;
	VkDeviceQueueCreateInfo queues[3] {
		{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, vk.decodeFamily, 1, &priority },
		{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, vk.copyFamily, 1, &priority },
		{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, vk.encodeFamily, 1, &priority },
	};
	const uint32_t queueCount = vk.encodeFamily != UINT32_MAX && vk.encodeFamily != vk.decodeFamily && vk.encodeFamily != vk.copyFamily ? 3 : 2;
	VkPhysicalDeviceVulkan13Features v13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
	v13.synchronization2 = VK_TRUE;
	VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v13, 0, queueCount, queues, 0, nullptr, extensionCount, extensions,
		                     nullptr };
	if (VkResult r = vk.vkCreateDevice(vk.gpu, &dci, nullptr, &vk.device); r != VK_SUCCESS) {
		VKV_LOG("vkCreateDevice: %d", r);
		teardownLocked();
		return false;
	}
#define LOAD_DEVICE(f) vk.f = reinterpret_cast<PFN_##f>(vk.vkGetDeviceProcAddr(vk.device, #f));
	DEVICE_FUNCS(LOAD_DEVICE)
#undef LOAD_DEVICE
	vk.vkGetDeviceQueue(vk.device, vk.decodeFamily, 0, &vk.decodeQueue);
	vk.vkGetDeviceQueue(vk.device, vk.copyFamily, 0, &vk.copyQueue);
	if (vk.encodeFamily != UINT32_MAX)
		vk.vkGetDeviceQueue(vk.device, vk.encodeFamily, 0, &vk.encodeQueue);
	VKV_LOG("video: device ready, decode family %u, copy family %u, encode family %d, %u video extensions", vk.decodeFamily,
	        vk.copyFamily, int(vk.encodeFamily), extensionCount);
	return true;
}

bool acquireDevice() {
	std::lock_guard<std::mutex> hold(deviceLock);
	if (!vkUsers && !initLocked())
		return false;
	vkUsers++;
	return true;
}

void releaseDevice() {
	std::lock_guard<std::mutex> hold(deviceLock);
	if (!vkUsers || --vkUsers)
		return;
	teardownLocked();
	VKV_LOG("video: device closed");
}

VkDeviceMemory allocate(const VkMemoryRequirements &req, VkMemoryPropertyFlags want) {
	for (uint32_t i = 0; i < vk.memory.memoryTypeCount; i++) {
		if (!(req.memoryTypeBits >> i & 1) || (vk.memory.memoryTypes[i].propertyFlags & want) != want)
			continue;
		VkMemoryAllocateInfo info { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, i };
		VkDeviceMemory m = VK_NULL_HANDLE;
		if (vk.vkAllocateMemory(vk.device, &info, nullptr, &m) == VK_SUCCESS)
			return m;
	}
	return VK_NULL_HANDLE;
}

bool makeBuffer(Buffer &b, VkDeviceSize size, VkBufferUsageFlags usage, const void *next) {
	VkBufferCreateInfo info { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, next, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE };
	if (vk.vkCreateBuffer(vk.device, &info, nullptr, &b.buffer) != VK_SUCCESS)
		return false;
	VkMemoryRequirements req;
	vk.vkGetBufferMemoryRequirements(vk.device, b.buffer, &req);
	b.memory = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	b.size = size;
	return b.memory && vk.vkBindBufferMemory(vk.device, b.buffer, b.memory, 0) == VK_SUCCESS &&
	       vk.vkMapMemory(vk.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.map) == VK_SUCCESS;
}

void freeBuffer(Buffer &b) {
	if (b.buffer)
		vk.vkDestroyBuffer(vk.device, b.buffer, nullptr);
	if (b.memory)
		vk.vkFreeMemory(vk.device, b.memory, nullptr);
	b = {};
}

// An image of the profile's format; one the copy queue also reads or writes is shared with the video queue (`family`).
VkImage makeImage(const Profile &p, uint32_t width, uint32_t height, uint32_t layers, VkImageUsageFlags usage, VkDeviceMemory &memory,
                  VkImageView &view, uint32_t family = vk.decodeFamily) {
	const uint32_t families[2] = { family, vk.copyFamily };
	const bool shared = usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) && family != vk.copyFamily;
	VkImageCreateInfo info { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &p.list, 0, VK_IMAGE_TYPE_2D, p.format, { width, height, 1 }, 1,
		                     layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, usage,
		                     shared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE, shared ? 2u : 0u, families,
		                     VK_IMAGE_LAYOUT_UNDEFINED };
	VkImage image = VK_NULL_HANDLE;
	if (vk.vkCreateImage(vk.device, &info, nullptr, &image) != VK_SUCCESS)
		return VK_NULL_HANDLE;
	VkMemoryRequirements req;
	vk.vkGetImageMemoryRequirements(vk.device, image, &req);
	memory = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	VkImageViewCreateInfo vi { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, image, VK_IMAGE_VIEW_TYPE_2D_ARRAY, p.format, {},
		                       { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers } };
	if (!memory || vk.vkBindImageMemory(vk.device, image, memory, 0) != VK_SUCCESS ||
	    vk.vkCreateImageView(vk.device, &vi, nullptr, &view) != VK_SUCCESS)
		return VK_NULL_HANDLE;
	return image;
}

bool makeCommands(uint32_t family, VkCommandPool &pool, VkCommandBuffer &cmd) {
	VkCommandPoolCreateInfo pi { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		                         family };
	if (vk.vkCreateCommandPool(vk.device, &pi, nullptr, &pool) != VK_SUCCESS)
		return false;
	VkCommandBufferAllocateInfo ai { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
	return vk.vkAllocateCommandBuffers(vk.device, &ai, &cmd) == VK_SUCCESS;
}

void barrier(VkCommandBuffer cmd, VkImage image, uint32_t layers, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 stage,
             VkAccessFlags2 access, uint32_t firstLayer = 0) {
	VkImageMemoryBarrier2 ib { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
		                       VK_ACCESS_2_MEMORY_WRITE_BIT, stage, access, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
		                       image, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, firstLayer, layers } };
	VkDependencyInfo di { VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &ib };
	vk.vkCmdPipelineBarrier2(cmd, &di);
}

// Submitted and waited for under one lock: a queue is shared by every session in the process (Vulkan wants its submissions
// serialised; CMPhoto's HEIC tiles decode in parallel sessions, and RADV aborted in the race, 2026-11-29).
bool run(VkCommandBuffer cmd, VkQueue queue) {
	static std::mutex queues;
	std::lock_guard<std::mutex> hold(queues);
	VkSubmitInfo si { VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd };
	return vk.vkEndCommandBuffer(cmd) == VK_SUCCESS && vk.vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
	       vk.vkQueueWaitIdle(queue) == VK_SUCCESS;
}

void begin(VkCommandBuffer cmd) {
	VkCommandBufferBeginInfo bi { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	vk.vkBeginCommandBuffer(cmd, &bi);
}

// The session's memory allocated and bound (`memory` keeps the allocations, at most 8): how many, 0 when it failed.
uint32_t bindMemory(VkVideoSessionKHR session, VkDeviceMemory (&memory)[8]) {
	VkVideoSessionMemoryRequirementsKHR reqs[8];
	uint32_t n = 8;
	for (auto &r : reqs)
		r = { VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR };
	vk.vkGetVideoSessionMemoryRequirementsKHR(vk.device, session, &n, reqs);
	VkBindVideoSessionMemoryInfoKHR binds[8];
	uint32_t made = 0;
	for (; made < n; made++) {
		memory[made] = allocate(reqs[made].memoryRequirements, 0);
		if (!memory[made])
			break;
		binds[made] = { VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR, nullptr, reqs[made].memoryBindIndex, memory[made], 0,
			            reqs[made].memoryRequirements.size };
	}
	if (made == n && vk.vkBindVideoSessionMemoryKHR(vk.device, session, n, binds) == VK_SUCCESS)
		return n;
	for (uint32_t i = 0; i < made; i++) {   // (none kept on failure)
		vk.vkFreeMemory(vk.device, memory[i], nullptr);
		memory[i] = VK_NULL_HANDLE;
	}
	return 0;
}

} // namespace

Lease Lease::acquire() { return Lease(acquireDevice()); }

void Lease::reset() {
	if (!held_)
		return;
	held_ = false;
	releaseDevice();
}

bool available() {
	return bool(Lease::acquire());
}

bool queryProfile(Profile &p, const void *codec, VkVideoCodecOperationFlagBitsKHR op, bool tenBits, void *codecCaps) {
	Lease lease = Lease::acquire();
	if (!lease)
		return false;
	const VkVideoComponentBitDepthFlagBitsKHR depth = tenBits ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
	p.info = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, codec, op, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, depth, depth };
	p.list = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &p.info };
	p.format = tenBits ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
	p.bytes = tenBits ? 2 : 1;
	VkVideoDecodeCapabilitiesKHR decodeCaps { VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, codecCaps };
	p.caps = { VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &decodeCaps };
	const VkResult r = vk.vkGetPhysicalDeviceVideoCapabilitiesKHR(vk.gpu, &p.info, &p.caps);
	p.caps.pNext = nullptr;
	p.ok = r == VK_SUCCESS;
	VKV_LOG("video: codec 0x%x, %u bits: %d: max %ux%u, %u DPB slots, bitstream alignment %llu/%llu", op, tenBits ? 10 : 8, r,
	        p.caps.maxCodedExtent.width, p.caps.maxCodedExtent.height, p.caps.maxDpbSlots, p.caps.minBitstreamBufferOffsetAlignment,
	        p.caps.minBitstreamBufferSizeAlignment);
	return p.ok;
}

bool create(Session &s, const Profile &p, uint32_t width, uint32_t height, uint32_t slots, bool keepPictures) {
	if (!s.leased) {
		if (!acquireDevice())
			return false;
		s.leased = true;
	}
	s.profile = &p;
	s.width = width;
	s.height = height;
	s.slots = std::min(slots, p.caps.maxDpbSlots);
	VkVideoSessionCreateInfoKHR si { VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR, nullptr, vk.decodeFamily, 0, &p.info, p.format,
		                             { width, height }, p.format, s.slots, std::min(p.caps.maxActiveReferencePictures, s.slots - 1),
		                             &p.caps.stdHeaderVersion };
	if (VkResult r = vk.vkCreateVideoSessionKHR(vk.device, &si, nullptr, &s.session); r != VK_SUCCESS) {
		VKV_LOG("video: session %ux%u: %d", width, height, r);
		destroy(s);
		return false;
	}
	const uint32_t n = bindMemory(s.session, s.sessionMemory);
	s.sessionMemoryCount = n;
	if (!n) {
		destroy(s);
		return false;
	}
	const uint32_t gw = p.caps.pictureAccessGranularity.width ?: 1, gh = p.caps.pictureAccessGranularity.height ?: 1;
	const uint32_t iw = (width + gw - 1) / gw * gw, ih = (height + gh - 1) / gh * gh;
	s.dpb = makeImage(p, iw, ih, s.slots, VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR, s.dpbMemory, s.dpbView);
	s.outLayers = keepPictures ? s.slots : 1;
	s.out = makeImage(p, iw, ih, s.outLayers, VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, s.outMemory,
	                  s.outView);
	if (!s.dpb || !s.out || !makeBuffer(s.staging, VkDeviceSize(width) * height * 3 / 2 * p.bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr) ||
	    !makeCommands(vk.decodeFamily, s.decodePool, s.decodeCmd) || !makeCommands(vk.copyFamily, s.copyPool, s.copyCmd)) {
		VKV_LOG("video: images, buffers or command buffers for %ux%u failed", width, height);
		destroy(s);
		return false;
	}
	VKV_LOG("video: session %ux%u, %u bits, %u slots (images %ux%u), %u memory bindings", width, height, p.bytes == 2 ? 10 : 8, s.slots,
	        iw, ih, n);
	return true;
}

namespace {

void releaseTarget(Target &t) {
	freeBuffer(t.buffer);
	if (t.surface)
		CFRelease(t.surface);
	t = Target {};
}

// `surface`'s memory as a buffer the copy queue writes, imported once and kept while the surface comes round again. A 3840x2160
// picture read back through a staging buffer and copied by the CPU took over half of each frame's time: 4K HEVC at 72 frames/s,
// where the wallpapers' videos have 240.
Target *importTarget(Session &s, IOSurfaceRef surface) {
	if (!vk.hostImport || !vk.vkGetMemoryHostPointerPropertiesEXT)
		return nullptr;
	for (Target &t : s.targets)
		if (t.surface == surface)
			return &t;
	auto *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surface));
	const uintptr_t start = reinterpret_cast<uintptr_t>(base) & ~uintptr_t(4095);
	const uintptr_t end = (reinterpret_cast<uintptr_t>(base) + IOSurfaceGetAllocSize(surface) + 4095) & ~uintptr_t(4095);
	VkMemoryHostPointerPropertiesEXT props { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
	if (!base || vk.vkGetMemoryHostPointerPropertiesEXT(vk.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
	                                                    reinterpret_cast<void *>(start), &props) != VK_SUCCESS)
		return nullptr;
	Target &t = s.targets[s.nextTarget++ % (sizeof(s.targets) / sizeof(s.targets[0]))];
	releaseTarget(t);
	VkExternalMemoryBufferCreateInfo external { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr,
		                                        VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
	VkBufferCreateInfo info { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external, 0, end - start, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		                      VK_SHARING_MODE_EXCLUSIVE };
	if (vk.vkCreateBuffer(vk.device, &info, nullptr, &t.buffer.buffer) != VK_SUCCESS)
		return nullptr;
	VkMemoryRequirements req;
	vk.vkGetBufferMemoryRequirements(vk.device, t.buffer.buffer, &req);
	const uint32_t types = req.memoryTypeBits & props.memoryTypeBits;
	VkImportMemoryHostPointerInfoEXT import { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, nullptr,
		                                     VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, reinterpret_cast<void *>(start) };
	VkMemoryAllocateInfo allocation { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, end - start, types ? uint32_t(__builtin_ctz(types)) : 0 };
	if (!types || vk.vkAllocateMemory(vk.device, &allocation, nullptr, &t.buffer.memory) != VK_SUCCESS ||
	    vk.vkBindBufferMemory(vk.device, t.buffer.buffer, t.buffer.memory, 0) != VK_SUCCESS) {
		VKV_LOG("video: output surface %u not imported (memory types 0x%x)", IOSurfaceGetID(surface), types);
		releaseTarget(t);
		return nullptr;
	}
	t.buffer.size = end - start;
	t.surface = static_cast<IOSurfaceRef>(const_cast<void *>(CFRetain(surface)));
	for (size_t plane = 0; plane < 2; plane++)
		t.planeOffset[plane] = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surface, plane)) - reinterpret_cast<uint8_t *>(start);
	return &t;
}

} // namespace

void destroy(Session &s) {
	if (vk.device) {
		if (s.parameters)
			vk.vkDestroyVideoSessionParametersKHR(vk.device, s.parameters, nullptr);
		if (s.session)
			vk.vkDestroyVideoSessionKHR(vk.device, s.session, nullptr);
		for (uint32_t i = 0; i < s.sessionMemoryCount; i++)
			vk.vkFreeMemory(vk.device, s.sessionMemory[i], nullptr);
		for (VkImageView v : { s.dpbView, s.outView })
			if (v)
				vk.vkDestroyImageView(vk.device, v, nullptr);
		for (VkImage i : { s.dpb, s.out })
			if (i)
				vk.vkDestroyImage(vk.device, i, nullptr);
		for (VkDeviceMemory m : { s.dpbMemory, s.outMemory })
			if (m)
				vk.vkFreeMemory(vk.device, m, nullptr);
		freeBuffer(s.bits);
		freeBuffer(s.staging);
		for (Target &t : s.targets)
			releaseTarget(t);
		for (VkCommandPool pool : { s.decodePool, s.copyPool })   // (their command buffers with them)
			if (pool)
				vk.vkDestroyCommandPool(vk.device, pool, nullptr);
	}
	s.parameters = VK_NULL_HANDLE;
	s.session = VK_NULL_HANDLE;
	s.sessionMemoryCount = 0;
	s.dpb = s.out = VK_NULL_HANDLE;
	s.dpbMemory = s.outMemory = VK_NULL_HANDLE;
	s.dpbView = s.outView = VK_NULL_HANDLE;
	s.decodePool = s.copyPool = VK_NULL_HANDLE;
	s.decodeCmd = s.copyCmd = VK_NULL_HANDLE;
	s.started = false;
	if (s.leased) {
		s.leased = false;
		releaseDevice();
	}
}

bool setParameters(Session &s, const void *codecCreateInfo) {
	VkVideoSessionParametersCreateInfoKHR ci { VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, codecCreateInfo, 0,
		                                       VK_NULL_HANDLE, s.session };
	if (s.parameters)
		vk.vkDestroyVideoSessionParametersKHR(vk.device, s.parameters, nullptr);
	s.parameters = VK_NULL_HANDLE;
	if (VkResult r = vk.vkCreateVideoSessionParametersKHR(vk.device, &ci, nullptr, &s.parameters); r != VK_SUCCESS) {
		VKV_LOG("video: session parameters: %d", r);
		return false;
	}
	return true;
}

bool decode(Session &s, const uint8_t *bits, size_t size, const void *codecPicture, Slot setup, const Slot *refs, uint32_t refCount) {
	const VkDeviceSize align = s.profile->caps.minBitstreamBufferSizeAlignment ?: 1;
	const VkDeviceSize padded = (size + align - 1) / align * align;
	if (padded > s.bits.size) {
		freeBuffer(s.bits);
		if (!makeBuffer(s.bits, padded > (1 << 20) ? padded * 2 : 1 << 20, VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR, &s.profile->list))
			return false;
	}
	memcpy(s.bits.map, bits, size);
	memset(static_cast<uint8_t *>(s.bits.map) + size, 0, padded - size);

	constexpr uint32_t kMax = 32;
	if (refCount + 1 > kMax || setup.index >= int32_t(s.slots))
		return false;
	VkVideoPictureResourceInfoKHR resources[kMax] {};
	VkVideoReferenceSlotInfoKHR slots[kMax] {};
	for (uint32_t i = 0; i < refCount; i++) {
		resources[i] = { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, { s.width, s.height }, uint32_t(refs[i].index),
			             s.dpbView };
		slots[i] = { VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, refs[i].codecInfo, refs[i].index, &resources[i] };
	}
	VkVideoReferenceSlotInfoKHR setupSlot {};
	const bool keep = setup.index >= 0;
	if (keep) {
		resources[refCount] = { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, { s.width, s.height }, uint32_t(setup.index),
			                    s.dpbView };
		setupSlot = { VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, setup.codecInfo, setup.index, &resources[refCount] };
		slots[refCount] = setupSlot;
		slots[refCount].slotIndex = -1;   // (bound for the session, being set up by this decode)
	}

	begin(s.decodeCmd);
	if (!s.started)
		barrier(s.decodeCmd, s.dpb, s.slots, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR,
		        VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
	const uint32_t layer = s.outLayers > 1 && keep ? uint32_t(setup.index) : 0;   // (kept pictures: the slot's own layer)
	barrier(s.decodeCmd, s.out, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
	        VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR, layer);
	VkVideoBeginCodingInfoKHR bci { VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR, nullptr, 0, s.session, s.parameters,
		                            refCount + (keep ? 1 : 0), slots };
	vk.vkCmdBeginVideoCodingKHR(s.decodeCmd, &bci);
	if (!s.started) {
		VkVideoCodingControlInfoKHR reset { VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, nullptr, VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
		vk.vkCmdControlVideoCodingKHR(s.decodeCmd, &reset);
	}
	VkVideoPictureResourceInfoKHR dst { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, { s.width, s.height }, layer,
		                                s.outView };
	VkVideoDecodeInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, codecPicture, 0, s.bits.buffer, 0, padded, dst,
		                        keep ? &setupSlot : nullptr, refCount, slots };
	vk.vkCmdDecodeVideoKHR(s.decodeCmd, &info);
	VkVideoEndCodingInfoKHR eci { VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR };
	vk.vkCmdEndVideoCodingKHR(s.decodeCmd, &eci);
	if (!run(s.decodeCmd, vk.decodeQueue)) {
		VKV_LOG("video: decode submission failed");
		return false;
	}
	s.started = true;
	s.lastLayer = layer;
	return true;
}

bool copyOut(Session &s, IOSurfaceRef surface, uint32_t x, uint32_t y, uint32_t width, uint32_t height, int32_t slot) {
	// The last picture decoded, or the one a slot holds (its own layer of the output image: left in the decode layout afterwards, to
	// be copied again). Not from the DPB: RADV's distinct-DPB decodes (its tier 2) keep each layer's planes together, not as Vulkan
	// lays them out, so a copy from a DPB layer reads the wrong bytes (AV1 show_existing_frame on the card, 2026-11-29).
	if (slot >= 0 && (s.outLayers == 1 || uint32_t(slot) >= s.outLayers))
		return false;
	const uint32_t layer = slot >= 0 ? uint32_t(slot) : s.lastLayer;
	const uint32_t bytes = s.profile->bytes;
	if (IOSurfaceGetPlaneCount(surface) != 2 || IOSurfaceGetBytesPerElementOfPlane(surface, 0) != bytes) {
		VKV_LOG("video: output surface: %zu planes, %zu bytes a sample, not the session's %u", IOSurfaceGetPlaneCount(surface),
		        IOSurfaceGetBytesPerElementOfPlane(surface, 0), bytes);
		return false;
	}
	const uint32_t w = width ? std::min(width, s.width) : s.width, h = height ? std::min(height, s.height) : s.height;
	// The whole picture into the surface itself when its memory could be imported; else through the staging buffer and the CPU.
	const Target *t = !x && !y ? importTarget(s, surface) : nullptr;
	const uint32_t dw = std::min<uint32_t>(w, uint32_t(IOSurfaceGetWidthOfPlane(surface, 0))) & ~1u;
	const uint32_t dh = std::min<uint32_t>(h, uint32_t(IOSurfaceGetHeightOfPlane(surface, 0))) & ~1u;
	begin(s.copyCmd);
	barrier(s.copyCmd, s.out, 1, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
	        VK_ACCESS_2_TRANSFER_READ_BIT, layer);
	if (t) {
		const uint32_t row0 = uint32_t(IOSurfaceGetBytesPerRowOfPlane(surface, 0) / bytes);
		const uint32_t row1 = uint32_t(IOSurfaceGetBytesPerRowOfPlane(surface, 1) / (2 * bytes));   // (texels of a chroma pair)
		const VkBufferImageCopy regions[2] {
			{ t->planeOffset[0], row0, 0, { VK_IMAGE_ASPECT_PLANE_0_BIT, 0, layer, 1 }, {}, { dw, dh, 1 } },
			{ t->planeOffset[1], row1, 0, { VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer, 1 }, {}, { dw / 2, dh / 2, 1 } },
		};
		vk.vkCmdCopyImageToBuffer(s.copyCmd, s.out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->buffer.buffer, 2, regions);
	} else {
		const VkBufferImageCopy regions[2] {
			{ 0, 0, 0, { VK_IMAGE_ASPECT_PLANE_0_BIT, 0, layer, 1 }, {}, { s.width, s.height, 1 } },
			{ VkDeviceSize(s.width) * s.height * bytes, 0, 0, { VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer, 1 }, {},
			  { s.width / 2, s.height / 2, 1 } },
		};
		vk.vkCmdCopyImageToBuffer(s.copyCmd, s.out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.staging.buffer, 2, regions);
	}
	barrier(s.copyCmd, s.out, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
	        VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR, layer);
	if (t) {   // (locked as a CPU write would be: the unlock marks the surface changed for those that cache it)
		IOSurfaceLock(surface, 0, nullptr);
		const bool ok = run(s.copyCmd, vk.copyQueue);
		IOSurfaceUnlock(surface, 0, nullptr);
		return ok;
	}
	if (!run(s.copyCmd, vk.copyQueue))
		return false;
	const size_t row = size_t(s.width) * bytes;   // (chroma: width / 2 pairs, as many bytes)
	IOSurfaceLock(surface, 0, nullptr);
	const auto *src = static_cast<const uint8_t *>(s.staging.map);
	for (size_t plane = 0; plane < 2; plane++) {
		const size_t stride = IOSurfaceGetBytesPerRowOfPlane(surface, plane), top = plane ? y / 2 : y;
		const size_t left = size_t(x) * bytes;   // (chroma pairs: the same byte offset)
		const size_t surfaceRows = IOSurfaceGetHeightOfPlane(surface, plane);
		if (left < stride && top < surfaceRows) {
			auto *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surface, plane)) + top * stride + left;
			const size_t rows = std::min<size_t>(surfaceRows - top, plane ? (h + 1) / 2 : h);
			const size_t count = std::min(stride - left, size_t(w) * bytes);
			for (size_t r = 0; r < rows; r++)
				memcpy(dst + r * stride, src + r * row, count);
		}
		src += row * s.height;
	}
	IOSurfaceUnlock(surface, 0, nullptr);
	return true;
}

bool encodeAvailable() {
	Lease lease = Lease::acquire();
	return lease && vk.encodeQueue != VK_NULL_HANDLE;
}

bool queryEncodeProfile(Profile &p, const void *codec, VkVideoCodecOperationFlagBitsKHR op, void *codecCaps) {
	Lease lease = Lease::acquire();
	if (!lease || !vk.encodeQueue)
		return false;
	const VkVideoComponentBitDepthFlagBitsKHR depth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
	p.info = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, codec, op, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, depth, depth };
	p.list = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &p.info };
	p.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
	p.bytes = 1;
	p.encodeCaps = { VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR, codecCaps };
	p.caps = { VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &p.encodeCaps };
	const VkResult r = vk.vkGetPhysicalDeviceVideoCapabilitiesKHR(vk.gpu, &p.info, &p.caps);
	p.caps.pNext = nullptr;
	p.encodeCaps.pNext = nullptr;
	p.ok = r == VK_SUCCESS;
	VKV_LOG("video: encode codec 0x%x: %d: max %ux%u, %u DPB slots, %u references, granularity %ux%u, rate control modes 0x%x, "
	        "%u quality levels, feedback 0x%x", op, r, p.caps.maxCodedExtent.width, p.caps.maxCodedExtent.height, p.caps.maxDpbSlots,
	        p.caps.maxActiveReferencePictures, p.encodeCaps.encodeInputPictureGranularity.width,
	        p.encodeCaps.encodeInputPictureGranularity.height, p.encodeCaps.rateControlModes, p.encodeCaps.maxQualityLevels,
	        p.encodeCaps.supportedEncodeFeedbackFlags);
	return p.ok;
}

bool create(Encoder &e, const Profile &p, uint32_t width, uint32_t height, uint32_t slots, const void *rateControl) {
	if (!e.leased) {
		if (!acquireDevice())
			return false;
		e.leased = true;
	}
	e.profile = &p;
	e.rateControl = rateControl;
	const VkExtent2D g = p.encodeCaps.encodeInputPictureGranularity, a = p.caps.pictureAccessGranularity;
	const uint32_t gw = std::max({ g.width, a.width, 1u }), gh = std::max({ g.height, a.height, 1u });
	e.width = (width + gw - 1) / gw * gw;
	e.height = (height + gh - 1) / gh * gh;
	e.slots = std::min(slots, p.caps.maxDpbSlots);
	VkVideoSessionCreateInfoKHR si { VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR, nullptr, vk.encodeFamily, 0, &p.info, p.format,
		                             { e.width, e.height }, p.format, e.slots, std::min(p.caps.maxActiveReferencePictures, e.slots - 1),
		                             &p.caps.stdHeaderVersion };
	if (VkResult r = vk.vkCreateVideoSessionKHR(vk.device, &si, nullptr, &e.session); r != VK_SUCCESS) {
		VKV_LOG("video: encode session %ux%u: %d", e.width, e.height, r);
		destroy(e);
		return false;
	}
	const uint32_t n = bindMemory(e.session, e.sessionMemory);
	e.sessionMemoryCount = n;
	if (!n) {
		destroy(e);
		return false;
	}
	VkQueryPoolVideoEncodeFeedbackCreateInfoKHR fb { VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR, &p.info,
		VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR | VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR };
	VkQueryPoolCreateInfo qi { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, &fb, 0, VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR, 1, 0 };
	const VkDeviceSize frame = VkDeviceSize(e.width) * e.height * 3 / 2;
	e.dpb = makeImage(p, e.width, e.height, e.slots, VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR, e.dpbMemory, e.dpbView, vk.encodeFamily);
	e.src = makeImage(p, e.width, e.height, 1, VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT, e.srcMemory,
	                  e.srcView, vk.encodeFamily);
	if (!e.dpb || !e.src || vk.vkCreateQueryPool(vk.device, &qi, nullptr, &e.feedback) != VK_SUCCESS ||
	    !makeBuffer(e.bits, std::max<VkDeviceSize>(frame * 2, 4 << 20), VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR, &p.list) ||
	    !makeBuffer(e.upload, frame, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, nullptr) ||
	    !makeCommands(vk.encodeFamily, e.encodePool, e.encodeCmd) || !makeCommands(vk.copyFamily, e.copyPool, e.copyCmd)) {
		VKV_LOG("video: encode images, buffers, query or command buffers for %ux%u failed", e.width, e.height);
		destroy(e);
		return false;
	}
	VKV_LOG("video: encode session %ux%u (coded %ux%u), %u slots, %u memory bindings", width, height, e.width, e.height, e.slots, n);
	return true;
}

void destroy(Encoder &e) {
	const bool hadLease = e.leased;
	if (vk.device) {
		if (e.parameters)
			vk.vkDestroyVideoSessionParametersKHR(vk.device, e.parameters, nullptr);
		if (e.session)
			vk.vkDestroyVideoSessionKHR(vk.device, e.session, nullptr);
		for (uint32_t i = 0; i < e.sessionMemoryCount; i++)
			vk.vkFreeMemory(vk.device, e.sessionMemory[i], nullptr);
		for (VkImageView v : { e.dpbView, e.srcView })
			if (v)
				vk.vkDestroyImageView(vk.device, v, nullptr);
		for (VkImage i : { e.dpb, e.src })
			if (i)
				vk.vkDestroyImage(vk.device, i, nullptr);
		for (VkDeviceMemory m : { e.dpbMemory, e.srcMemory })
			if (m)
				vk.vkFreeMemory(vk.device, m, nullptr);
		if (e.feedback)
			vk.vkDestroyQueryPool(vk.device, e.feedback, nullptr);
		freeBuffer(e.bits);
		freeBuffer(e.upload);
		for (VkCommandPool pool : { e.encodePool, e.copyPool })
			if (pool)
				vk.vkDestroyCommandPool(vk.device, pool, nullptr);
	}
	e = Encoder {};
	if (hadLease)
		releaseDevice();
}

bool setParameters(Encoder &e, const void *codecCreateInfo) {
	VkVideoSessionParametersCreateInfoKHR ci { VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, codecCreateInfo, 0,
		                                       VK_NULL_HANDLE, e.session };
	if (e.parameters)
		vk.vkDestroyVideoSessionParametersKHR(vk.device, e.parameters, nullptr);
	e.parameters = VK_NULL_HANDLE;
	if (VkResult r = vk.vkCreateVideoSessionParametersKHR(vk.device, &ci, nullptr, &e.parameters); r != VK_SUCCESS) {
		VKV_LOG("video: encode session parameters: %d", r);
		return false;
	}
	return true;
}

bool parameterBytes(Encoder &e, const void *codecGetInfo, std::vector<uint8_t> &out) {
	VkVideoEncodeSessionParametersGetInfoKHR gi { VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR, codecGetInfo, e.parameters };
	size_t size = 0;
	if (vk.vkGetEncodedVideoSessionParametersKHR(vk.device, &gi, nullptr, &size, nullptr) != VK_SUCCESS || !size)
		return false;
	out.resize(size);
	if (VkResult r = vk.vkGetEncodedVideoSessionParametersKHR(vk.device, &gi, nullptr, &size, out.data()); r != VK_SUCCESS) {
		VKV_LOG("video: encoded parameters: %d", r);
		return false;
	}
	out.resize(size);
	return true;
}

bool encode(Encoder &e, IOSurfaceRef surface, const void *codecPicture, Slot setup, const Slot *refs, uint32_t refCount,
            std::vector<uint8_t> &out) {
	// The source into the upload buffer, tightly (luma rows, then the interleaved chroma rows), the coded size's padding repeated from
	// the picture's last row and column; then into the source image on the copy queue.
	if (IOSurfaceGetPlaneCount(surface) != 2 || IOSurfaceGetBytesPerElementOfPlane(surface, 0) != 1) {
		VKV_LOG("video: encode source: %zu planes, %zu bytes a sample", IOSurfaceGetPlaneCount(surface),
		        IOSurfaceGetBytesPerElementOfPlane(surface, 0));
		return false;
	}
	IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
	auto *dst = static_cast<uint8_t *>(e.upload.map);
	for (size_t plane = 0; plane < 2; plane++) {
		const auto *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surface, plane));
		const size_t stride = IOSurfaceGetBytesPerRowOfPlane(surface, plane), rows = IOSurfaceGetHeightOfPlane(surface, plane);
		const size_t rowBytes = std::min(IOSurfaceGetWidthOfPlane(surface, plane) * (plane ? 2 : 1), size_t(e.width));
		const size_t codedRows = plane ? e.height / 2 : e.height;
		for (size_t r = 0; r < codedRows; r++) {
			uint8_t *row = dst + r * e.width;
			if (r < rows) {
				memcpy(row, base + r * stride, rowBytes);
				for (size_t x = rowBytes; x < e.width; x++)
					row[x] = row[x - (plane ? 2 : 1)];
			} else {
				memcpy(row, row - e.width, e.width);
			}
		}
		dst += size_t(e.width) * codedRows;
	}
	IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
	begin(e.copyCmd);
	barrier(e.copyCmd, e.src, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
	        VK_ACCESS_2_TRANSFER_WRITE_BIT);
	const VkBufferImageCopy regions[2] {
		{ 0, 0, 0, { VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1 }, {}, { e.width, e.height, 1 } },
		{ VkDeviceSize(e.width) * e.height, 0, 0, { VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1 }, {}, { e.width / 2, e.height / 2, 1 } },
	};
	vk.vkCmdCopyBufferToImage(e.copyCmd, e.upload.buffer, e.src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, regions);
	barrier(e.copyCmd, e.src, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR,
	        VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR, VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR);
	if (!run(e.copyCmd, vk.copyQueue)) {
		VKV_LOG("video: encode upload failed");
		return false;
	}

	constexpr uint32_t kMax = 32;
	if (refCount + 1 > kMax || setup.index >= int32_t(e.slots))
		return false;
	VkVideoPictureResourceInfoKHR resources[kMax] {};
	VkVideoReferenceSlotInfoKHR slots[kMax] {};
	for (uint32_t i = 0; i < refCount; i++) {
		resources[i] = { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, { e.width, e.height }, uint32_t(refs[i].index),
			             e.dpbView };
		slots[i] = { VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, refs[i].codecInfo, refs[i].index, &resources[i] };
	}
	VkVideoReferenceSlotInfoKHR setupSlot {};
	const bool keep = setup.index >= 0;
	if (keep) {
		resources[refCount] = { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, { e.width, e.height }, uint32_t(setup.index),
			                    e.dpbView };
		setupSlot = { VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, setup.codecInfo, setup.index, &resources[refCount] };
		slots[refCount] = setupSlot;
		slots[refCount].slotIndex = -1;
	}
	begin(e.encodeCmd);
	if (!e.started)
		barrier(e.encodeCmd, e.dpb, e.slots, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR,
		        VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR, VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR);
	vk.vkCmdResetQueryPool(e.encodeCmd, e.feedback, 0, 1);
	// The rate control state: set with the first picture (after the reset that starts the session), named in every later one.
	VkVideoBeginCodingInfoKHR bci { VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR, e.started ? e.rateControl : nullptr, 0, e.session,
		                            e.parameters, refCount + (keep ? 1 : 0), slots };
	vk.vkCmdBeginVideoCodingKHR(e.encodeCmd, &bci);
	if (!e.started) {
		VkVideoEncodeQualityLevelInfoKHR quality { VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR, e.rateControl, e.qualityLevel };
		VkVideoCodingControlInfoKHR control { VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, &quality,
			VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR |
			(e.rateControl ? VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR : 0u) };
		vk.vkCmdControlVideoCodingKHR(e.encodeCmd, &control);
	}
	vk.vkCmdBeginQuery(e.encodeCmd, e.feedback, 0, 0);
	VkVideoEncodeInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR, codecPicture, 0, e.bits.buffer, 0, e.bits.size,
		                        { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, { e.width, e.height }, 0, e.srcView },
		                        keep ? &setupSlot : nullptr, refCount, slots, 0 };
	vk.vkCmdEncodeVideoKHR(e.encodeCmd, &info);
	vk.vkCmdEndQuery(e.encodeCmd, e.feedback, 0);
	VkVideoEndCodingInfoKHR eci { VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR };
	vk.vkCmdEndVideoCodingKHR(e.encodeCmd, &eci);
	if (!run(e.encodeCmd, vk.encodeQueue)) {
		VKV_LOG("video: encode submission failed");
		return false;
	}
	e.started = true;
	struct { uint32_t offset, bytes; int32_t status; } result {};
	if (VkResult r = vk.vkGetQueryPoolResults(vk.device, e.feedback, 0, 1, sizeof(result), &result, sizeof(result),
	                                          VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
	    r != VK_SUCCESS || result.status <= 0 || uint64_t(result.offset) + result.bytes > e.bits.size) {
		VKV_LOG("video: encode feedback %d: offset %u, %u bytes, status %d", r, result.offset, result.bytes, result.status);
		return false;
	}
	const auto *bits = static_cast<const uint8_t *>(e.bits.map) + result.offset;
	out.assign(bits, bits + result.bytes);
	return true;
}

} // namespace vkv
