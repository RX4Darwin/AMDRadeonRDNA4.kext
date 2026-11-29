// The VA driver's HEVC decoder: AppleGVA's parsed parameter sets and slices (docs/avd-interface.md) decoded through RADV's
// Vulkan Video on the card's VCN, the picture copied into AppleGVA's output IOSurface. RADV is the driver bundle's own copy, opened
// in this process (VideoToolbox's decoder service: its sandbox lets it reach the card through our accelerator only, which RADV
// tries first). One Vulkan device per process, one video session per AppleGVA context; decoding is synchronous (the command is
// done when ScheduleAVDCommands returns).
#import <IOSurface/IOSurface.h>

#include <vulkan/vulkan.h>
#include <algorithm>
#include <dlfcn.h>
#include <limits.h>
#include <mutex>
#include <os/log.h>
#include <string.h>

namespace {

os_log_t hlog() {
	static os_log_t l = os_log_create("org.rdna4.va", "hevc");
	return l;
}
#define LOG(...) os_log_error(hlog(), "rdna4va: hevc: " __VA_ARGS__)

#define INSTANCE_FUNCS(X)                                                                                                          \
	X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceQueueFamilyProperties2) X(vkGetPhysicalDeviceMemoryProperties)               \
	X(vkGetPhysicalDeviceVideoCapabilitiesKHR) X(vkCreateDevice) X(vkGetDeviceProcAddr)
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

// H.265 4:2:0 Main and Main 10, what the capabilities offer AppleGVA (RDNA4VA.mm): 'NV12'/'420v' surfaces, and 'x420' ones (10 bits
// in 16, as VCN's P010).
struct Profile {
	VkVideoDecodeH265ProfileInfoKHR h265;
	VkVideoProfileInfoKHR info;
	VkVideoProfileListInfoKHR list;
	VkFormat format;
	uint32_t bytes;   // per sample
	VkVideoCapabilitiesKHR caps;
	bool ok;
};
Profile profiles[2];   // [0] Main, [1] Main 10

void queryProfile(Profile &p, bool ten) {
	p.h265 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR, nullptr,
		       ten ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10 : STD_VIDEO_H265_PROFILE_IDC_MAIN };
	const VkVideoComponentBitDepthFlagBitsKHR depth = ten ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
	p.info = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, &p.h265, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR,
		       VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, depth, depth };
	p.list = { VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &p.info };
	p.format = ten ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
	p.bytes = ten ? 2 : 1;
	VkVideoDecodeH265CapabilitiesKHR h265Caps { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR };
	VkVideoDecodeCapabilitiesKHR decodeCaps { VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, &h265Caps };
	p.caps = { VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &decodeCaps };
	const VkResult r = vk.vkGetPhysicalDeviceVideoCapabilitiesKHR(vk.gpu, &p.info, &p.caps);
	p.caps.pNext = nullptr;
	p.ok = r == VK_SUCCESS;
	LOG("%{public}s: %d: max %ux%u, %u DPB slots, bitstream alignment %llu/%llu", ten ? "Main 10" : "Main", r,
	    p.caps.maxCodedExtent.width, p.caps.maxCodedExtent.height, p.caps.maxDpbSlots, p.caps.minBitstreamBufferOffsetAlignment,
	    p.caps.minBitstreamBufferSizeAlignment);
}
constexpr uint32_t kSlots = 17;   // H.265's 16 references and the picture being decoded

bool vkInit() {
	Dl_info self {};
	if (!dladdr(reinterpret_cast<void *>(&vkInit), &self) || !self.dli_fname)
		return false;
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s", self.dli_fname);   // .../Contents/MacOS/<binary>
	if (char *slash = strrchr(path, '/'))
		snprintf(slash, sizeof(path) - static_cast<size_t>(slash - path), "/../Frameworks/libvulkan_radeon.dylib");
	// Lazily, as Vulkan loaders open drivers: RADV refers to libelf functions that only LLVM-compiled shaders use.
	void *lib = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
	if (!lib) {
		LOG("dlopen %{public}s: %{public}s", path, dlerror());
		return false;
	}
	auto gip = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
	auto create = gip ? reinterpret_cast<PFN_vkCreateInstance>(gip(nullptr, "vkCreateInstance")) : nullptr;
	if (!create)
		return false;
	VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "rdna4va", 1, "rdna4va", 1, VK_API_VERSION_1_3 };
	VkInstanceCreateInfo ici { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr };
	if (VkResult r = create(&ici, nullptr, &vk.instance); r != VK_SUCCESS) {
		LOG("vkCreateInstance: %d", r);
		return false;
	}
#define LOAD_INSTANCE(f) vk.f = reinterpret_cast<PFN_##f>(gip(vk.instance, #f));
	INSTANCE_FUNCS(LOAD_INSTANCE)
#undef LOAD_INSTANCE
	uint32_t n = 1;
	if (vk.vkEnumeratePhysicalDevices(vk.instance, &n, &vk.gpu) < 0 || !n) {
		LOG("no device");
		return false;
	}
	vk.vkGetPhysicalDeviceMemoryProperties(vk.gpu, &vk.memory);
	VkQueueFamilyVideoPropertiesKHR video[8] {};
	VkQueueFamilyProperties2 families[8] {};
	uint32_t count = 8;
	for (uint32_t i = 0; i < count; i++) {
		video[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
		families[i] = { VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2, &video[i], {} };
	}
	vk.vkGetPhysicalDeviceQueueFamilyProperties2(vk.gpu, &count, families);
	for (uint32_t i = 0; i < count; i++) {
		const VkQueueFlags flags = families[i].queueFamilyProperties.queueFlags;
		if (vk.decodeFamily == UINT32_MAX && flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR &&
		    video[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR)
			vk.decodeFamily = i;
		if (vk.copyFamily == UINT32_MAX && flags & VK_QUEUE_TRANSFER_BIT)
			vk.copyFamily = i;
	}
	if (vk.decodeFamily == UINT32_MAX || vk.copyFamily == UINT32_MAX) {
		LOG("no H.265 decode queue (%u) or transfer queue (%u)", vk.decodeFamily, vk.copyFamily);
		return false;
	}
	queryProfile(profiles[0], false);
	queryProfile(profiles[1], true);
	if (!profiles[0].ok)
		return false;
	const float priority = 1;
	VkDeviceQueueCreateInfo queues[2] {
		{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, vk.decodeFamily, 1, &priority },
		{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, vk.copyFamily, 1, &priority },
	};
	const char *extensions[] = { VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
		                         VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME };
	VkPhysicalDeviceVulkan13Features v13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
	v13.synchronization2 = VK_TRUE;
	VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v13, 0, 2, queues, 0, nullptr, 3, extensions, nullptr };
	if (VkResult r = vk.vkCreateDevice(vk.gpu, &dci, nullptr, &vk.device); r != VK_SUCCESS) {
		LOG("vkCreateDevice: %d", r);
		return false;
	}
#define LOAD_DEVICE(f) vk.f = reinterpret_cast<PFN_##f>(vk.vkGetDeviceProcAddr(vk.device, #f));
	DEVICE_FUNCS(LOAD_DEVICE)
#undef LOAD_DEVICE
	vk.vkGetDeviceQueue(vk.device, vk.decodeFamily, 0, &vk.decodeQueue);
	vk.vkGetDeviceQueue(vk.device, vk.copyFamily, 0, &vk.copyQueue);
	LOG("device ready: decode family %u, copy family %u", vk.decodeFamily, vk.copyFamily);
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

struct Buffer {
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	void *map = nullptr;
	VkDeviceSize size = 0;
};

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

// AppleGVA's parsed structures, by offset (docs/avd-interface.md).
uint8_t b(const uint8_t *p, size_t at) { return p[at]; }
uint32_t w(const uint8_t *p, size_t at) {
	uint32_t v;
	memcpy(&v, p + at, 4);
	return v;
}
template <typename T> T *ptr(const uint8_t *p, size_t at) {
	T *v;
	memcpy(&v, p + at, sizeof(v));
	return v;
}

struct Decoder {
	const Profile *profile = nullptr;
	uint32_t width = 0, height = 0;
	VkVideoSessionKHR session = VK_NULL_HANDLE;
	VkDeviceMemory sessionMemory[8] {};
	uint32_t sessionMemoryCount = 0;
	VkVideoSessionParametersKHR parameters = VK_NULL_HANDLE;
	StdVideoH265SequenceParameterSet sps {};
	StdVideoH265PictureParameterSet pps {};
	StdVideoH265DecPicBufMgr dpbManager {};
	StdVideoH265ProfileTierLevel tierLevel {};
	StdVideoH265ScalingLists scalingLists {};
	VkImage dpb = VK_NULL_HANDLE, out = VK_NULL_HANDLE;
	VkDeviceMemory dpbMemory = VK_NULL_HANDLE, outMemory = VK_NULL_HANDLE;
	VkImageView dpbView = VK_NULL_HANDLE, outView = VK_NULL_HANDLE;
	Buffer bits, staging;
	VkCommandPool decodePool = VK_NULL_HANDLE, copyPool = VK_NULL_HANDLE;
	VkCommandBuffer decodeCmd = VK_NULL_HANDLE, copyCmd = VK_NULL_HANDLE;
	bool started = false;          // the session was reset and the DPB laid out
	bool slotUsed[kSlots] {};      // the pictures kept for reference: slot (AppleGVA's curr_idx) -> POC
	int32_t slotPoc[kSlots] {};
	uint32_t tiles = 0;            // pictures put at a place in their surface (logged once)
	bool broken = false;           // setting up failed: every picture is refused
	std::mutex lock;
};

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

bool setUp(Decoder &d, const Profile &p, uint32_t width, uint32_t height) {
	d.profile = &p;
	d.width = width;
	d.height = height;
	VkVideoSessionCreateInfoKHR si { VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR, nullptr, vk.decodeFamily, 0, &p.info, p.format,
		                             { width, height }, p.format, std::min(kSlots, p.caps.maxDpbSlots),
		                             std::min(p.caps.maxActiveReferencePictures, 16u), &p.caps.stdHeaderVersion };
	if (VkResult r = vk.vkCreateVideoSessionKHR(vk.device, &si, nullptr, &d.session); r != VK_SUCCESS) {
		LOG("video session %ux%u: %d", width, height, r);
		return false;
	}
	VkVideoSessionMemoryRequirementsKHR reqs[8];
	uint32_t n = 8;
	for (auto &r : reqs)
		r = { VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR };
	vk.vkGetVideoSessionMemoryRequirementsKHR(vk.device, d.session, &n, reqs);
	VkBindVideoSessionMemoryInfoKHR binds[8];
	for (uint32_t i = 0; i < n; i++) {
		d.sessionMemory[i] = allocate(reqs[i].memoryRequirements, 0);
		if (!d.sessionMemory[i])
			return false;
		binds[i] = { VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR, nullptr, reqs[i].memoryBindIndex, d.sessionMemory[i], 0,
			         reqs[i].memoryRequirements.size };
	}
	d.sessionMemoryCount = n;
	if (vk.vkBindVideoSessionMemoryKHR(vk.device, d.session, n, binds) != VK_SUCCESS)
		return false;
	const uint32_t gw = p.caps.pictureAccessGranularity.width ?: 1, gh = p.caps.pictureAccessGranularity.height ?: 1;
	const uint32_t iw = (width + gw - 1) / gw * gw, ih = (height + gh - 1) / gh * gh;
	d.dpb = makeImage(p, iw, ih, kSlots, VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR, d.dpbMemory, d.dpbView);
	d.out = makeImage(p, iw, ih, 1, VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, d.outMemory, d.outView);
	if (!d.dpb || !d.out || !makeBuffer(d.staging, VkDeviceSize(width) * height * 3 / 2 * p.bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nullptr) ||
	    !makeCommands(vk.decodeFamily, d.decodePool, d.decodeCmd) || !makeCommands(vk.copyFamily, d.copyPool, d.copyCmd)) {
		LOG("images, buffers or command buffers for %ux%u failed", width, height);
		return false;
	}
	LOG("session %ux%u, %u bits (images %ux%u), %u memory bindings", width, height, p.bytes == 2 ? 10 : 8, iw, ih, n);
	return true;
}

// The scaling lists AppleGVA parsed (the PPS's at +0x100 when its +0xfc says it has them, else the SPS's at +0x1158; AMD's
// setupScalingListBuffer): 32-bit values in raster order, 4x4 at +0xac, 8x8 at +0x6ac, 16x16 at +0xcac (six lists of 0x100 bytes
// each), 32x32 at +0x12ac (two), the DC values at +0x18ac (six) and +0x18c4 (two). Vulkan, as VCN, wants each list in up-right
// diagonal order (the order AMD's tables give). False when the lists are all zero (none parsed).
bool readScalingLists(const uint8_t *l, StdVideoH265ScalingLists &out) {
	static const uint8_t diag4[16] = { 0, 4, 1, 8, 5, 2, 12, 9, 6, 3, 13, 10, 7, 14, 11, 15 };
	static const uint8_t diag8[64] = { 0, 8, 1, 16, 9, 2, 24, 17, 10, 3, 32, 25, 18, 11, 4, 40, 33, 26, 19, 12, 5, 48, 41, 34, 27, 20,
		                               13, 6, 56, 49, 42, 35, 28, 21, 14, 7, 57, 50, 43, 36, 29, 22, 15, 58, 51, 44, 37, 30, 23, 59, 52,
		                               45, 38, 31, 60, 53, 46, 39, 61, 54, 47, 62, 55, 63 };
	uint32_t any = 0;
	for (int m = 0; m < 6; m++) {
		for (int k = 0; k < 16; k++)
			any |= out.ScalingList4x4[m][k] = uint8_t(w(l, 0xac + 0x100 * m + 4 * diag4[k]));
		for (int k = 0; k < 64; k++) {
			any |= out.ScalingList8x8[m][k] = uint8_t(w(l, 0x6ac + 0x100 * m + 4 * diag8[k]));
			any |= out.ScalingList16x16[m][k] = uint8_t(w(l, 0xcac + 0x100 * m + 4 * diag8[k]));
		}
		out.ScalingListDCCoef16x16[m] = uint8_t(w(l, 0x18ac + 4 * m));
	}
	for (int m = 0; m < 2; m++) {
		for (int k = 0; k < 64; k++)
			any |= out.ScalingList32x32[m][k] = uint8_t(w(l, 0x12ac + 0x100 * m + 4 * diag8[k]));
		out.ScalingListDCCoef32x32[m] = uint8_t(w(l, 0x18c4 + 4 * m));
	}
	return any != 0;
}

// AppleGVA's parsed SPS and PPS as Vulkan's (one of each, id 0); the session's parameters made again when they change.
bool updateParameters(Decoder &d, const uint8_t *s, const uint8_t *p) {
	StdVideoH265SequenceParameterSet sps {};
	StdVideoH265DecPicBufMgr dpbManager {};
	sps.flags.scaling_list_enabled_flag = b(s, 0x1154);
	sps.flags.amp_enabled_flag = b(s, 0x2a34);
	sps.flags.sample_adaptive_offset_enabled_flag = b(s, 0x2a35);
	sps.flags.pcm_enabled_flag = b(s, 0x2a36);
	sps.flags.pcm_loop_filter_disabled_flag = b(s, 0x2a48);
	sps.flags.long_term_ref_pics_present_flag = b(s, 0x8dd8);
	sps.flags.sps_temporal_mvp_enabled_flag = b(s, 0x8e80);
	sps.flags.strong_intra_smoothing_enabled_flag = b(s, 0x8e81);
	sps.flags.separate_colour_plane_flag = b(s, 0xe0c);
	sps.chroma_format_idc = static_cast<StdVideoH265ChromaFormatIdc>(b(s, 0xe08));
	sps.pic_width_in_luma_samples = d.width;
	sps.pic_height_in_luma_samples = d.height;
	sps.sps_max_sub_layers_minus1 = static_cast<uint8_t>(w(s, 0x4) < 7 ? w(s, 0x4) : 6);
	sps.bit_depth_luma_minus8 = static_cast<uint8_t>(w(s, 0xe2c));
	sps.bit_depth_chroma_minus8 = static_cast<uint8_t>(w(s, 0xe30));
	sps.log2_max_pic_order_cnt_lsb_minus4 = static_cast<uint8_t>(w(s, 0xe34));
	sps.log2_min_luma_coding_block_size_minus3 = static_cast<uint8_t>(w(s, 0x113c));
	sps.log2_diff_max_min_luma_coding_block_size = static_cast<uint8_t>(w(s, 0x1140));
	sps.log2_min_luma_transform_block_size_minus2 = static_cast<uint8_t>(w(s, 0x1144));
	sps.log2_diff_max_min_luma_transform_block_size = static_cast<uint8_t>(w(s, 0x1148));
	sps.max_transform_hierarchy_depth_inter = static_cast<uint8_t>(w(s, 0x114c));
	sps.max_transform_hierarchy_depth_intra = static_cast<uint8_t>(w(s, 0x1150));
	sps.num_short_term_ref_pic_sets = static_cast<uint8_t>(w(s, 0x2a4c));
	sps.num_long_term_ref_pics_sps = b(s, 0x8ddc);
	if (sps.flags.pcm_enabled_flag) {
		sps.pcm_sample_bit_depth_luma_minus1 = static_cast<uint8_t>(w(s, 0x2a38));
		sps.pcm_sample_bit_depth_chroma_minus1 = static_cast<uint8_t>(w(s, 0x2a3c));
		sps.log2_min_pcm_luma_coding_block_size_minus3 = static_cast<uint8_t>(w(s, 0x2a40));
		sps.log2_diff_max_min_pcm_luma_coding_block_size = static_cast<uint8_t>(w(s, 0x2a44));
	}
	for (uint32_t i = 0; i <= sps.sps_max_sub_layers_minus1; i++)
		dpbManager.max_dec_pic_buffering_minus1[i] = static_cast<uint8_t>(w(s, 0xe3c + 4 * i));

	StdVideoH265PictureParameterSet pps {};
	pps.flags.dependent_slice_segments_enabled_flag = b(p, 0x8);
	pps.flags.output_flag_present_flag = b(p, 0x9);
	pps.flags.sign_data_hiding_enabled_flag = b(p, 0x10);
	pps.flags.cabac_init_present_flag = b(p, 0x11);
	pps.flags.constrained_intra_pred_flag = b(p, 0x20);
	pps.flags.transform_skip_enabled_flag = b(p, 0x21);
	pps.flags.cu_qp_delta_enabled_flag = b(p, 0x22);
	pps.flags.pps_slice_chroma_qp_offsets_present_flag = b(p, 0x30);
	pps.flags.weighted_pred_flag = b(p, 0x31);
	pps.flags.weighted_bipred_flag = b(p, 0x32);
	pps.flags.transquant_bypass_enabled_flag = b(p, 0x33);
	pps.flags.tiles_enabled_flag = b(p, 0x34);
	pps.flags.entropy_coding_sync_enabled_flag = b(p, 0x35);
	pps.flags.uniform_spacing_flag = b(p, 0x40);
	pps.flags.loop_filter_across_tiles_enabled_flag = b(p, 0xec);
	pps.flags.pps_loop_filter_across_slices_enabled_flag = b(p, 0xed);
	pps.flags.deblocking_filter_override_enabled_flag = b(p, 0xef);
	pps.flags.pps_deblocking_filter_disabled_flag = b(p, 0xf0);
	pps.flags.lists_modification_present_flag = b(p, 0x19dc);
	pps.flags.slice_segment_header_extension_present_flag = b(p, 0x19e4);
	pps.num_extra_slice_header_bits = static_cast<uint8_t>(w(p, 0xc));
	pps.num_ref_idx_l0_default_active_minus1 = b(p, 0x14);
	pps.num_ref_idx_l1_default_active_minus1 = b(p, 0x18);
	pps.init_qp_minus26 = static_cast<int8_t>(b(p, 0x1c));
	pps.diff_cu_qp_delta_depth = b(p, 0x24);
	pps.pps_cb_qp_offset = static_cast<int8_t>(b(p, 0x28));
	pps.pps_cr_qp_offset = static_cast<int8_t>(b(p, 0x2c));
	pps.pps_beta_offset_div2 = static_cast<int8_t>(b(p, 0xf4));
	pps.pps_tc_offset_div2 = static_cast<int8_t>(b(p, 0xf8));
	pps.log2_parallel_merge_level_minus2 = b(p, 0x19e0);
	pps.num_tile_columns_minus1 = static_cast<uint8_t>(w(p, 0x38));
	pps.num_tile_rows_minus1 = static_cast<uint8_t>(w(p, 0x3c));
	for (uint32_t i = 0; i < STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_COLS_LIST_SIZE; i++)
		pps.column_width_minus1[i] = static_cast<uint16_t>(w(p, 0x44 + 4 * i));
	for (uint32_t i = 0; i < STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_ROWS_LIST_SIZE; i++)
		pps.row_height_minus1[i] = static_cast<uint16_t>(w(p, 0x94 + 4 * i));

	sps.pProfileTierLevel = &d.tierLevel;   // (as d.sps has them, for the comparison)
	sps.pDecPicBufMgr = &d.dpbManager;
	StdVideoH265ScalingLists lists {};
	if (sps.flags.scaling_list_enabled_flag && readScalingLists(b(p, 0xfc) ? p + 0x100 : s + 0x1158, lists)) {
		pps.flags.pps_scaling_list_data_present_flag = 1;   // (Vulkan takes the PPS's lists before anything else)
		pps.pScalingLists = &d.scalingLists;
	}
	if (d.parameters && !memcmp(&lists, &d.scalingLists, sizeof(lists)) && !memcmp(&sps, &d.sps, sizeof(sps)) && !memcmp(&pps, &d.pps, sizeof(pps)) &&
	    !memcmp(&dpbManager, &d.dpbManager, sizeof(dpbManager)))
		return true;
	if (sps.flags.scaling_list_enabled_flag && !pps.pScalingLists)
		LOG("the stream uses scaling lists, AppleGVA gave none: decoded with H.265's default ones");
	d.scalingLists = lists;
	d.sps = sps;
	d.pps = pps;
	d.dpbManager = dpbManager;
	d.tierLevel.general_profile_idc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
	d.tierLevel.general_level_idc = STD_VIDEO_H265_LEVEL_IDC_6_2;
	StdVideoH265VideoParameterSet vps {};
	vps.vps_max_sub_layers_minus1 = sps.sps_max_sub_layers_minus1;
	vps.pDecPicBufMgr = &d.dpbManager;
	vps.pProfileTierLevel = &d.tierLevel;
	VkVideoDecodeH265SessionParametersAddInfoKHR add { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr, 1,
		                                               &vps, 1, &d.sps, 1, &d.pps };
	VkVideoDecodeH265SessionParametersCreateInfoKHR h265 { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR,
		                                                   nullptr, 1, 1, 1, &add };
	VkVideoSessionParametersCreateInfoKHR ci { VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, &h265, 0,
		                                       VK_NULL_HANDLE, d.session };
	if (d.parameters)
		vk.vkDestroyVideoSessionParametersKHR(vk.device, d.parameters, nullptr);
	d.parameters = VK_NULL_HANDLE;
	if (VkResult r = vk.vkCreateVideoSessionParametersKHR(vk.device, &ci, nullptr, &d.parameters); r != VK_SUCCESS) {
		LOG("session parameters: %d", r);
		return false;
	}
	LOG("parameters: AppleGVA's size %ux%u, %ux%u, %u short-term sets, max DPB %u, sub-layers %u", w(s, 0xe10), w(s, 0xe14), d.width, d.height, sps.num_short_term_ref_pic_sets,
	    dpbManager.max_dec_pic_buffering_minus1[sps.sps_max_sub_layers_minus1] + 1u, sps.sps_max_sub_layers_minus1 + 1u);
	return true;
}

void barrier(VkCommandBuffer cmd, VkImage image, uint32_t layers, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 stage,
             VkAccessFlags2 access) {
	VkImageMemoryBarrier2 ib { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
		                       VK_ACCESS_2_MEMORY_WRITE_BIT, stage, access, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
		                       image, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers } };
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

// The decoded picture into AppleGVA's output surface (NV12: plane 0 luma, plane 1 interleaved chroma), at (x, y): VideoToolbox's
// tile decoding (CMPhoto's HEIC grids) puts each tile at its place in one surface.
bool copyOut(Decoder &d, IOSurfaceRef surface, uint32_t x, uint32_t y) {
	begin(d.copyCmd);
	barrier(d.copyCmd, d.out, 1, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
	const VkBufferImageCopy regions[2] {
		{ 0, 0, 0, { VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1 }, {}, { d.width, d.height, 1 } },
		{ VkDeviceSize(d.width) * d.height * d.profile->bytes, 0, 0, { VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1 }, {}, { d.width / 2, d.height / 2, 1 } },
	};
	vk.vkCmdCopyImageToBuffer(d.copyCmd, d.out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.staging.buffer, 2, regions);
	if (!run(d.copyCmd, vk.copyQueue))
		return false;
	const size_t row = size_t(d.width) * d.profile->bytes;   // (chroma: width / 2 pairs, as many bytes)
	if (IOSurfaceGetPlaneCount(surface) != 2 || IOSurfaceGetBytesPerElementOfPlane(surface, 0) != d.profile->bytes) {
		LOG("output surface: %zu planes, %zu bytes a sample, not the decoder's %u", IOSurfaceGetPlaneCount(surface),
		    IOSurfaceGetBytesPerElementOfPlane(surface, 0), d.profile->bytes);
		return false;
	}
	IOSurfaceLock(surface, 0, nullptr);
	const auto *src = static_cast<const uint8_t *>(d.staging.map);
	for (size_t plane = 0; plane < 2; plane++) {
		const size_t stride = IOSurfaceGetBytesPerRowOfPlane(surface, plane), top = plane ? y / 2 : y;
		const size_t left = size_t(x) * d.profile->bytes;   // (chroma pairs: the same byte offset)
		const size_t height = IOSurfaceGetHeightOfPlane(surface, plane);
		if (left >= stride || top >= height)
			break;
		auto *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surface, plane)) + top * stride + left;
		const size_t rows = std::min<size_t>(height - top, plane ? d.height / 2 : d.height);
		const size_t bytes = std::min(stride - left, row);
		for (size_t r = 0; r < rows; r++)
			memcpy(dst + r * stride, src + r * row, bytes);
		src += row * d.height;
	}
	IOSurfaceUnlock(surface, 0, nullptr);
	return true;
}

// HEVC NAL unit type of the first NAL unit in `p` (after its start code).
int nalType(const uint8_t *p, size_t n) {
	for (size_t i = 0; i + 1 < n; i++)
		if (p[i] == 1)
			return p[i + 1] >> 1 & 0x3f;
		else if (p[i])
			break;
	return -1;
}

bool decode(Decoder &d, const uint8_t *data, IOSurfaceRef surface) {
	const uint8_t *sps = ptr<const uint8_t>(data, 0x18), *pps = ptr<const uint8_t>(data, 0x20);
	const uint32_t sliceCount = w(data, 0x28);
	const uint8_t *slices = ptr<const uint8_t>(data, 0x30);
	if (!sps || !pps || !slices || !sliceCount || sliceCount > 600) {
		LOG("decode data without parameter sets or slices (%u)", sliceCount);
		return false;
	}
	const uint32_t depthMinus8 = d.profile->bytes == 2 ? 2 : 0;   // the session's: Main 10 or Main
	if (w(sps, 0xe2c) != depthMinus8 || w(sps, 0xe30) != depthMinus8) {
		LOG("%u/%u bits in a %u-byte session: not decoded", w(sps, 0xe2c) + 8, w(sps, 0xe30) + 8, d.profile->bytes);
		return false;
	}
	// The slices: 0x328 bytes each, {bitstream buffer at 0, offset in it at 0x10, size at 0x18, the parsed slice header at 0x20}.
	const uint8_t *bitstream = ptr<const uint8_t>(slices, 0);
	uint32_t offsets[600], end = 0;
	for (uint32_t i = 0; i < sliceCount; i++) {
		const uint8_t *e = slices + 0x328 * i;
		offsets[i] = w(e, 0x10);
		if (offsets[i] + w(e, 0x18) > end)
			end = offsets[i] + w(e, 0x18);
	}
	const uint8_t *header = ptr<const uint8_t>(slices, 0x20);
	if (!bitstream || !header || !end)
		return false;
	if (!updateParameters(d, sps, pps))
		return false;
	const VkDeviceSize align = d.profile->caps.minBitstreamBufferSizeAlignment ?: 1;
	const VkDeviceSize size = (end + align - 1) / align * align;
	if (size > d.bits.size) {
		freeBuffer(d.bits);
		if (!makeBuffer(d.bits, size > (1 << 20) ? size * 2 : 1 << 20, VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR, &d.profile->list))
			return false;
	}
	memcpy(d.bits.map, bitstream, end);
	memset(static_cast<uint8_t *>(d.bits.map) + end, 0, size - end);

	const uint32_t slot = b(data, 0);
	int32_t poc;
	memcpy(&poc, data + 4, 4);
	const int type = nalType(bitstream + offsets[0], end - offsets[0]);
	StdVideoDecodeH265PictureInfo pic {};
	pic.flags.IrapPicFlag = type >= 16 && type <= 23;
	pic.flags.IdrPicFlag = type == 19 || type == 20;
	pic.flags.IsReference = 1;
	pic.flags.short_term_ref_pic_set_sps_flag = b(header, 0x24);
	if (!b(header, 0x24)) {   // the slice's own set, predicted from set num_short_term_ref_pic_sets - (delta_idx_minus1 + 1) (AMD's)
		const int k = int(d.sps.num_short_term_ref_pic_sets) - int(w(header, 0x30)) - 1;
		pic.NumDeltaPocsOfRefRpsIdx = k >= 0 ? b(sps, 0x2b34 + 0x188 * size_t(k)) : 0;
	}
	pic.PicOrderCntVal = poc;
	memset(pic.RefPicSetStCurrBefore, 0xff, sizeof(pic.RefPicSetStCurrBefore));
	memset(pic.RefPicSetStCurrAfter, 0xff, sizeof(pic.RefPicSetStCurrAfter));
	memset(pic.RefPicSetLtCurr, 0xff, sizeof(pic.RefPicSetLtCurr));
	if (pic.flags.IdrPicFlag)
		memset(d.slotUsed, 0, sizeof(d.slotUsed));

	// The references: the slice header's short-term set as POCs, found among the kept pictures (AMD's decodeRPS).
	// ponytail: long-term references not handled (no stream here has them); they would come from S+0x1b4 on.
	if (w(header, 0x1b4) || w(header, 0x1b8))
		LOG("long-term references (%u, %u) not handled", w(header, 0x1b4), w(header, 0x1b8));
	bool inSet[kSlots] {};
	uint32_t before = 0, after = 0;
	const uint32_t negatives = std::min(w(header, 0x108), 16u), positives = std::min(w(header, 0x10c), 16u);
	for (uint32_t i = 0; i < negatives + positives; i++) {
		const bool negative = i < negatives;
		const uint32_t j = negative ? i : i - negatives;
		int32_t delta;
		memcpy(&delta, header + (negative ? 0x134 : 0x174) + 4 * j, 4);
		const bool used = b(header, (negative ? 0x114 : 0x124) + j);
		uint32_t s = 0;
		while (s < kSlots && !(d.slotUsed[s] && d.slotPoc[s] == poc + delta))
			s++;
		if (s == kSlots) {
			if (used)
				LOG("POC %d: reference POC %d missing", poc, poc + delta);
			continue;
		}
		inSet[s] = true;
		if (used && negative && before < 8)
			pic.RefPicSetStCurrBefore[before++] = uint8_t(s);
		if (used && !negative && after < 8)
			pic.RefPicSetStCurrAfter[after++] = uint8_t(s);
	}

	StdVideoDecodeH265ReferenceInfo refInfo[kSlots] {};
	VkVideoDecodeH265DpbSlotInfoKHR refSlotInfo[kSlots] {};
	VkVideoPictureResourceInfoKHR resources[kSlots] {};
	VkVideoReferenceSlotInfoKHR refs[kSlots + 1] {};
	uint32_t refCount = 0;
	for (uint32_t s = 0; s < kSlots; s++) {
		resources[s] = { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, { d.width, d.height }, s, d.dpbView };
		refSlotInfo[s] = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR, nullptr, &refInfo[s] };
		if (!inSet[s] || s == slot)
			continue;
		refInfo[s].PicOrderCntVal = d.slotPoc[s];
		refs[refCount++] = { VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, &refSlotInfo[s], int32_t(s), &resources[s] };
	}
	if (slot >= kSlots) {
		LOG("slot %u out of range", slot);
		return false;
	}
	refInfo[slot].PicOrderCntVal = poc;
	VkVideoReferenceSlotInfoKHR setup { VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, &refSlotInfo[slot], int32_t(slot),
		                                &resources[slot] };
	refs[refCount] = setup;
	refs[refCount].slotIndex = -1;   // (bound for the session, being set up by this decode)

	begin(d.decodeCmd);
	if (!d.started)
		barrier(d.decodeCmd, d.dpb, kSlots, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR,
		        VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
	barrier(d.decodeCmd, d.out, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
	        VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
	VkVideoBeginCodingInfoKHR bci { VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR, nullptr, 0, d.session, d.parameters, refCount + 1,
		                            refs };
	vk.vkCmdBeginVideoCodingKHR(d.decodeCmd, &bci);
	if (!d.started) {
		VkVideoCodingControlInfoKHR reset { VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, nullptr, VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
		vk.vkCmdControlVideoCodingKHR(d.decodeCmd, &reset);
	}
	VkVideoDecodeH265PictureInfoKHR h265 { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR, nullptr, &pic, sliceCount, offsets };
	VkVideoPictureResourceInfoKHR dst { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, { d.width, d.height }, 0, d.outView };
	VkVideoDecodeInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, &h265, 0, d.bits.buffer, 0, size, dst, &setup, refCount, refs };
	vk.vkCmdDecodeVideoKHR(d.decodeCmd, &info);
	VkVideoEndCodingInfoKHR eci { VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR };
	vk.vkCmdEndVideoCodingKHR(d.decodeCmd, &eci);
	if (!run(d.decodeCmd, vk.decodeQueue)) {
		LOG("POC %d: decode submission failed", poc);
		return false;
	}
	d.started = true;
	// Kept for reference from now on: this picture and those in its set (the rest are no longer referenced, H.265 8.3.2).
	for (uint32_t s = 0; s < kSlots; s++)
		d.slotUsed[s] = d.slotUsed[s] && inSet[s];
	d.slotUsed[slot] = true;
	d.slotPoc[slot] = poc;
	// The tile's place (decode data +0x38, +0x3c: AMD's DecodePicture takes them when the context is in tile mode, multiples of 16).
	const uint32_t x = w(data, 0x38), y = w(data, 0x3c);
	if ((x || y) && !d.tiles++)
		LOG("tile at %u,%u (0x40 %u, 0x44 %08x %08x %08x %08x)", x, y, w(data, 0x40), w(data, 0x44), w(data, 0x48), w(data, 0x4c), w(data, 0x50));
	return copyOut(d, surface, x, y);
}

std::once_flag vkOnce;
bool vkReady;

} // namespace

bool hevcAvailable() {
	std::call_once(vkOnce, [] { vkReady = vkInit(); });
	return vkReady;
}

void *hevcDecoderCreate() {
	return hevcAvailable() ? new Decoder : nullptr;
}

void hevcDecoderDestroy(void *decoder) {
	auto *d = static_cast<Decoder *>(decoder);
	if (!d)
		return;
	{
		std::lock_guard<std::mutex> hold(d->lock);   // (no decode in flight: decoding waits for the queues)
		if (d->parameters)
			vk.vkDestroyVideoSessionParametersKHR(vk.device, d->parameters, nullptr);
		if (d->session)
			vk.vkDestroyVideoSessionKHR(vk.device, d->session, nullptr);
		for (uint32_t i = 0; i < d->sessionMemoryCount; i++)
			vk.vkFreeMemory(vk.device, d->sessionMemory[i], nullptr);
		for (VkImageView v : { d->dpbView, d->outView })
			if (v)
				vk.vkDestroyImageView(vk.device, v, nullptr);
		for (VkImage i : { d->dpb, d->out })
			if (i)
				vk.vkDestroyImage(vk.device, i, nullptr);
		for (VkDeviceMemory m : { d->dpbMemory, d->outMemory })
			if (m)
				vk.vkFreeMemory(vk.device, m, nullptr);
		freeBuffer(d->bits);
		freeBuffer(d->staging);
		for (VkCommandPool pool : { d->decodePool, d->copyPool })   // (their command buffers with them)
			if (pool)
				vk.vkDestroyCommandPool(vk.device, pool, nullptr);
	}
	delete d;
}

bool hevcDecode(void *decoder, const uint8_t *data, uint32_t width, uint32_t height, IOSurfaceRef surface) {
	auto *d = static_cast<Decoder *>(decoder);
	if (!d || !data || !surface)
		return false;
	std::lock_guard<std::mutex> hold(d->lock);
	if (!d->session && !d->broken) {   // the profile from the first picture's SPS: Main 10 when its luma has 10 bits
		const uint8_t *sps = ptr<const uint8_t>(data, 0x18);
		const Profile &p = profiles[sps && w(sps, 0xe2c) == 2];
		d->broken = !p.ok || !setUp(*d, p, width, height);
	}
	if (d->broken)
		return false;
	return decode(*d, data, surface);
}
