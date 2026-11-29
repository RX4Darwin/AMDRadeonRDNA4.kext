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
	X(vkGetPhysicalDeviceVideoCapabilitiesKHR) X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties)
#define DEVICE_FUNCS(X)                                                                                                            \
	X(vkGetDeviceQueue) X(vkCreateVideoSessionKHR) X(vkDestroyVideoSessionKHR) X(vkGetVideoSessionMemoryRequirementsKHR)             \
	X(vkBindVideoSessionMemoryKHR) X(vkCreateVideoSessionParametersKHR) X(vkDestroyVideoSessionParametersKHR) X(vkCreateImage)        \
	X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView)              \
	X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkAllocateMemory) X(vkFreeMemory) \
	X(vkMapMemory) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer)                \
	X(vkEndCommandBuffer) X(vkCmdBeginVideoCodingKHR) X(vkCmdEndVideoCodingKHR) X(vkCmdControlVideoCodingKHR) X(vkCmdDecodeVideoKHR)  \
	X(vkCmdPipelineBarrier2) X(vkCmdCopyImageToBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle)

struct Vk {
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice gpu = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	uint32_t decodeFamily = UINT32_MAX, copyFamily = UINT32_MAX;
	VkQueue decodeQueue = VK_NULL_HANDLE, copyQueue = VK_NULL_HANDLE;
	VkPhysicalDeviceMemoryProperties memory {};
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

bool init() {
	void *lib = openRadv();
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
	}
	if (vk.decodeFamily == UINT32_MAX || vk.copyFamily == UINT32_MAX) {
		VKV_LOG("no decode queue (%u) or transfer queue (%u)", vk.decodeFamily, vk.copyFamily);
		return false;
	}
	// Every decode extension the device has (the codecs' front ends ask for their profiles later).
	VkExtensionProperties have[256];
	uint32_t haveCount = 256;
	vk.vkEnumerateDeviceExtensionProperties(vk.gpu, nullptr, &haveCount, have);
	const char *wanted[] = { VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
		                     VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
		                     VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, "VK_KHR_video_decode_vp9" };
	const char *extensions[6];
	uint32_t extensionCount = 0;
	for (const char *e : wanted)
		for (uint32_t i = 0; i < haveCount; i++)
			if (!strcmp(have[i].extensionName, e))
				extensions[extensionCount++] = e;
	const float priority = 1;
	VkDeviceQueueCreateInfo queues[2] {
		{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, vk.decodeFamily, 1, &priority },
		{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, vk.copyFamily, 1, &priority },
	};
	VkPhysicalDeviceVulkan13Features v13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
	v13.synchronization2 = VK_TRUE;
	VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v13, 0, 2, queues, 0, nullptr, extensionCount, extensions, nullptr };
	if (VkResult r = vk.vkCreateDevice(vk.gpu, &dci, nullptr, &vk.device); r != VK_SUCCESS) {
		VKV_LOG("vkCreateDevice: %d", r);
		return false;
	}
#define LOAD_DEVICE(f) vk.f = reinterpret_cast<PFN_##f>(vk.vkGetDeviceProcAddr(vk.device, #f));
	DEVICE_FUNCS(LOAD_DEVICE)
#undef LOAD_DEVICE
	vk.vkGetDeviceQueue(vk.device, vk.decodeFamily, 0, &vk.decodeQueue);
	vk.vkGetDeviceQueue(vk.device, vk.copyFamily, 0, &vk.copyQueue);
	VKV_LOG("video: device ready, decode family %u, copy family %u, %u video extensions", vk.decodeFamily, vk.copyFamily, extensionCount);
	return true;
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

VkImage makeImage(const Profile &p, uint32_t width, uint32_t height, uint32_t layers, VkImageUsageFlags usage, VkDeviceMemory &memory,
                  VkImageView &view) {
	const uint32_t families[2] = { vk.decodeFamily, vk.copyFamily };
	const bool shared = usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT && vk.decodeFamily != vk.copyFamily;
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

std::once_flag once;
bool ready;

} // namespace

bool available() {
	std::call_once(once, [] { ready = init(); });
	return ready;
}

bool queryProfile(Profile &p, const void *codec, VkVideoCodecOperationFlagBitsKHR op, bool tenBits, void *codecCaps) {
	if (!available())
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
	s.profile = &p;
	s.width = width;
	s.height = height;
	s.slots = std::min(slots, p.caps.maxDpbSlots);
	VkVideoSessionCreateInfoKHR si { VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR, nullptr, vk.decodeFamily, 0, &p.info, p.format,
		                             { width, height }, p.format, s.slots, std::min(p.caps.maxActiveReferencePictures, s.slots - 1),
		                             &p.caps.stdHeaderVersion };
	if (VkResult r = vk.vkCreateVideoSessionKHR(vk.device, &si, nullptr, &s.session); r != VK_SUCCESS) {
		VKV_LOG("video: session %ux%u: %d", width, height, r);
		return false;
	}
	VkVideoSessionMemoryRequirementsKHR reqs[8];
	uint32_t n = 8;
	for (auto &r : reqs)
		r = { VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR };
	vk.vkGetVideoSessionMemoryRequirementsKHR(vk.device, s.session, &n, reqs);
	VkBindVideoSessionMemoryInfoKHR binds[8];
	for (uint32_t i = 0; i < n; i++) {
		s.sessionMemory[i] = allocate(reqs[i].memoryRequirements, 0);
		if (!s.sessionMemory[i])
			return false;
		binds[i] = { VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR, nullptr, reqs[i].memoryBindIndex, s.sessionMemory[i], 0,
			         reqs[i].memoryRequirements.size };
	}
	s.sessionMemoryCount = n;
	if (vk.vkBindVideoSessionMemoryKHR(vk.device, s.session, n, binds) != VK_SUCCESS)
		return false;
	const uint32_t gw = p.caps.pictureAccessGranularity.width ?: 1, gh = p.caps.pictureAccessGranularity.height ?: 1;
	const uint32_t iw = (width + gw - 1) / gw * gw, ih = (height + gh - 1) / gh * gh;
	s.dpb = makeImage(p, iw, ih, s.slots, VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR, s.dpbMemory, s.dpbView);
	s.outLayers = keepPictures ? s.slots : 1;
	s.out = makeImage(p, iw, ih, s.outLayers, VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, s.outMemory,
	                  s.outView);
	if (!s.dpb || !s.out || !makeBuffer(s.staging, VkDeviceSize(width) * height * 3 / 2 * p.bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr) ||
	    !makeCommands(vk.decodeFamily, s.decodePool, s.decodeCmd) || !makeCommands(vk.copyFamily, s.copyPool, s.copyCmd)) {
		VKV_LOG("video: images, buffers or command buffers for %ux%u failed", width, height);
		return false;
	}
	VKV_LOG("video: session %ux%u, %u bits, %u slots (images %ux%u), %u memory bindings", width, height, p.bytes == 2 ? 10 : 8, s.slots,
	        iw, ih, n);
	return true;
}

void destroy(Session &s) {
	if (!vk.device)
		return;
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
	for (VkCommandPool pool : { s.decodePool, s.copyPool })   // (their command buffers with them)
		if (pool)
			vk.vkDestroyCommandPool(vk.device, pool, nullptr);
	s.parameters = VK_NULL_HANDLE;
	s.session = VK_NULL_HANDLE;
	s.sessionMemoryCount = 0;
	s.dpb = s.out = VK_NULL_HANDLE;
	s.dpbMemory = s.outMemory = VK_NULL_HANDLE;
	s.dpbView = s.outView = VK_NULL_HANDLE;
	s.decodePool = s.copyPool = VK_NULL_HANDLE;
	s.started = false;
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
	begin(s.copyCmd);
	barrier(s.copyCmd, s.out, 1, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
	        VK_ACCESS_2_TRANSFER_READ_BIT, layer);
	const uint32_t bytes = s.profile->bytes;
	const VkBufferImageCopy regions[2] {
		{ 0, 0, 0, { VK_IMAGE_ASPECT_PLANE_0_BIT, 0, layer, 1 }, {}, { s.width, s.height, 1 } },
		{ VkDeviceSize(s.width) * s.height * bytes, 0, 0, { VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer, 1 }, {}, { s.width / 2, s.height / 2, 1 } },
	};
	vk.vkCmdCopyImageToBuffer(s.copyCmd, s.out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.staging.buffer, 2, regions);
	barrier(s.copyCmd, s.out, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
	        VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR, layer);
	if (!run(s.copyCmd, vk.copyQueue))
		return false;
	if (IOSurfaceGetPlaneCount(surface) != 2 || IOSurfaceGetBytesPerElementOfPlane(surface, 0) != bytes) {
		VKV_LOG("video: output surface: %zu planes, %zu bytes a sample, not the session's %u", IOSurfaceGetPlaneCount(surface),
		        IOSurfaceGetBytesPerElementOfPlane(surface, 0), bytes);
		return false;
	}
	const uint32_t w = width ? std::min(width, s.width) : s.width, h = height ? std::min(height, s.height) : s.height;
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

} // namespace vkv
