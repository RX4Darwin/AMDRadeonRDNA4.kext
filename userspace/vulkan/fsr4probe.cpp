//
//  fsr4probe.cpp
//  AMDRadeonRDNA4
//
//  AMD's FSR upscaler on the card through Vulkan: a Windows program for Wine, through Wine's vulkan-1.dll onto our RADV.
//  It loads the signed FSR SDK DLLs (amd_fidelityfx_loader_vk.dll, amd_fidelityfx_upscaler_vk.dll from AMD's FSR SDK,
//  Kits/FidelityFX/signedbin; not in this repository) from its own directory and runs fsr4common.h's test: quality on a
//  moving scene against a supersampled reference, and GPU time at 1080p and 4K.
//
//  Build (Homebrew's mingw-w64; <sdk> = the FSR SDK's Kits/FidelityFX, <work>/mesa/include for the Vulkan headers):
//    x86_64-w64-mingw32-g++ -O2 -std=gnu++17 -I <sdk> -I <work>/mesa/include userspace/vulkan/fsr4probe.cpp -static -o fsr4probe.exe
//  Run beside the two DLLs: wine fsr4probe.exe [version index from the list it prints | -] [q|t]
//
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "fsr4common.h"
#include "api/include/vk/ffx_api_vk.h"

#define VKFN(X) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFeatures2) \
	X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumeratePhysicalDevices)
#define DVFN(X) X(vkGetDeviceQueue) X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkBindImageMemory) \
	X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateCommandPool) \
	X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) \
	X(vkCmdCopyImageToBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkCreateQueryPool) X(vkCmdResetQueryPool) \
	X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults) X(vkDeviceWaitIdle) \
	X(vkDestroyImage) X(vkDestroyBuffer) X(vkFreeMemory)
#define DECL(n) static PFN_##n n;
VKFN(DECL) DVFN(DECL)

#define OK(call) do { VkResult r_ = (call); if (r_ < 0) { printf("%s -> %d\n", #call, r_); exit(1); } } while (0)

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties memProps;

static uint32_t memType(uint32_t bits, VkMemoryPropertyFlags want) {
	for (uint32_t i = 0; i < memProps.memoryTypeCount; i++)
		if (bits >> i & 1 && (memProps.memoryTypes[i].propertyFlags & want) == want) return i;
	printf("no memory type for 0x%x\n", want); exit(1);
}

struct Image { VkImage image; VkImageCreateInfo info; VkDeviceMemory memory; };
static Image makeImage(VkFormat fmt, uint32_t w, uint32_t h) {
	Image im {};
	im.info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, 0, 0, VK_IMAGE_TYPE_2D, fmt, { w, h, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT,
	            VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
	            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };
	OK(vkCreateImage(dev, &im.info, 0, &im.image));
	VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, im.image, &mr);
	VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
	OK(vkAllocateMemory(dev, &ai, 0, &im.memory)); OK(vkBindImageMemory(dev, im.image, im.memory, 0));
	return im;
}
static void freeImage(Image &im) { if (im.image) { vkDestroyImage(dev, im.image, 0); vkFreeMemory(dev, im.memory, 0); im = {}; } }

struct Buffer { VkBuffer buffer; VkDeviceMemory memory; void *map; };
static Buffer makeBuffer(VkDeviceSize size) {
	Buffer b {};
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
	OK(vkCreateBuffer(dev, &bi, 0, &b.buffer));
	VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b.buffer, &mr);
	VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size,
	                            memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
	OK(vkAllocateMemory(dev, &ai, 0, &b.memory)); OK(vkBindBufferMemory(dev, b.buffer, b.memory, 0));
	OK(vkMapMemory(dev, b.memory, 0, size, 0, &b.map));
	return b;
}
static void freeBuffer(Buffer &b) { if (b.buffer) { vkDestroyBuffer(dev, b.buffer, 0); vkFreeMemory(dev, b.memory, 0); b = {}; } }

static void barrier(VkCommandBuffer cb, VkImage im, VkImageLayout from, VkImageLayout to) {
	VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, 0, VK_ACCESS_MEMORY_WRITE_BIT,
	                           VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, from, to, VK_QUEUE_FAMILY_IGNORED,
	                           VK_QUEUE_FAMILY_IGNORED, im, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
}

static void copyIn(VkCommandBuffer cb, VkBuffer src, VkDeviceSize offset, Image &im, VkImageLayout layout) {
	barrier(cb, im.image, layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	VkBufferImageCopy r = { offset, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, {}, im.info.extent };
	vkCmdCopyBufferToImage(cb, src, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
	barrier(cb, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, layout);
}

// Inputs stay in SHADER_READ_ONLY_OPTIMAL (state COMPUTE_READ), the output in GENERAL (UNORDERED_ACCESS).
static const VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

struct VkBackend : Backend {
	VkDeviceContext dc;
	ffxCreateBackendVKDesc desc;
	VkQueue queue;
	VkCommandBuffer cb;
	VkQueryPool qpool;
	float period;   // ns a timestamp tick
	Mode m {};
	Image color {}, depth {}, mv {}, exposure {}, out {};
	Buffer inBuf {}, readBuf {};   // inBuf: colour, depth, motion vectors, exposure

	void *versionDevice() override { return &dc; }
	ffxApiHeader *backendDesc() override { return &desc.header; }

	// Runs `record` in the command buffer and waits for it.
	template <class F> void run(F record) {
		VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
		OK(vkBeginCommandBuffer(cb, &bi));
		record();
		OK(vkEndCommandBuffer(cb));
		VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb };
		OK(vkQueueSubmit(queue, 1, &si, 0)); OK(vkQueueWaitIdle(queue));
	}

	void makeImages(const Mode &mode) override {
		for (Image *im : { &color, &depth, &mv, &exposure, &out }) freeImage(*im);
		freeBuffer(inBuf); freeBuffer(readBuf);
		m = mode;
		color = makeImage(VK_FORMAT_R32G32B32A32_SFLOAT, m.rw, m.rh); depth = makeImage(VK_FORMAT_R32_SFLOAT, m.rw, m.rh);
		mv = makeImage(VK_FORMAT_R32G32_SFLOAT, m.rw, m.rh); exposure = makeImage(VK_FORMAT_R32_SFLOAT, 1, 1);
		out = makeImage(VK_FORMAT_R32G32B32A32_SFLOAT, m.dw, m.dh);
		inBuf = makeBuffer((VkDeviceSize)m.rw * m.rh * 28 + 4);
		readBuf = makeBuffer((VkDeviceSize)m.dw * m.dh * 16);
		((float *)inBuf.map)[(size_t)m.rw * m.rh * 7] = 1;   // exposure 1: the scene's values are what the output should hold
		run([&] {
			for (Image *im : { &color, &depth, &mv, &exposure }) barrier(cb, im->image, VK_IMAGE_LAYOUT_UNDEFINED, ro);
			barrier(cb, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
			copyIn(cb, inBuf.buffer, (VkDeviceSize)m.rw * m.rh * 28, exposure, ro);
		});
	}

	void upload(const float *rgba, const float *d, const float *v) override {
		const size_t n = (size_t)m.rw * m.rh;
		float *p = (float *)inBuf.map;
		memcpy(p, rgba, n * 16); memcpy(p + n * 4, d, n * 4); memcpy(p + n * 5, v, n * 8);
	}

	double frame(PfnFfxDispatch dispatch, ffxContext *ctx, ffxDispatchDescUpscale dd, bool fresh, bool readback, int repeat) override {
		auto res = [](Image &im, uint32_t state) {
			return ffxApiGetResourceVK((void *)im.image, ffxApiGetImageResourceDescriptionVK(im.image, im.info, 0), state);
		};
		dd.commandList = cb;
		dd.color = res(color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dd.depth = res(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dd.motionVectors = res(mv, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dd.exposure = res(exposure, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dd.output = res(out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
		const VkDeviceSize n = (VkDeviceSize)m.rw * m.rh;
		run([&] {
			if (fresh) {
				copyIn(cb, inBuf.buffer, 0, color, ro);
				copyIn(cb, inBuf.buffer, n * 16, depth, ro);
				copyIn(cb, inBuf.buffer, n * 20, mv, ro);
			}
			vkCmdResetQueryPool(cb, qpool, 0, 2);
			vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
			for (int k = 0; k < repeat; k++) FFX(dispatch(ctx, &dd.header));
			vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1);
			if (readback) {
				VkBufferImageCopy r = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, {}, out.info.extent };
				barrier(cb, out.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
				vkCmdCopyImageToBuffer(cb, out.image, VK_IMAGE_LAYOUT_GENERAL, readBuf.buffer, 1, &r);
			}
		});
		uint64_t ts[2] = {};
		OK(vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
		return (ts[1] - ts[0]) * period * 1e-6 / repeat;
	}

	const float *output(size_t *pitch) override { *pitch = (size_t)m.dw * 4; return (const float *)readBuf.map; }
};

int main(int argc, char **argv) {
	HMODULE vk = LoadLibraryA("vulkan-1.dll");
	PFN_vkGetInstanceProcAddr gip = vk ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr") : 0;
	if (!gip) { printf("no vulkan-1.dll\n"); return 1; }
	PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gip(0, "vkCreateInstance");
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "fsr4probe", 1, "none", 0, VK_API_VERSION_1_3 };
	VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app };
	VkInstance inst; OK(vkCreateInstance(&ici, 0, &inst));
#define LOADI(n) n = (PFN_##n)gip(inst, #n); if (!n) { printf("no %s\n", #n); return 1; }
	VKFN(LOADI)
	uint32_t n = 1; VkPhysicalDevice pd; OK(vkEnumeratePhysicalDevices(inst, &n, &pd));
	VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp);
	vkGetPhysicalDeviceMemoryProperties(pd, &memProps);
	printf("device: %s (vendor 0x%04x, device 0x%04x, driver %u.%u.%u)\n", pp.deviceName, pp.vendorID, pp.deviceID,
	       VK_VERSION_MAJOR(pp.driverVersion), VK_VERSION_MINOR(pp.driverVersion), VK_VERSION_PATCH(pp.driverVersion));
	for (uint32_t i = 0; i < memProps.memoryHeapCount; i++)
		printf("heap %u: %llu MiB flags 0x%x\n", i, (unsigned long long)(memProps.memoryHeaps[i].size >> 20), memProps.memoryHeaps[i].flags);
	for (uint32_t i = 0; i < memProps.memoryTypeCount; i++)
		printf("memory type %u: heap %u flags 0x%x\n", i, memProps.memoryTypes[i].heapIndex, memProps.memoryTypes[i].propertyFlags);

	// Everything the device offers, as a game's engine would turn on what FSR may want: the features, and the
	// extensions but those for windows and presenting (no surface here) and the EXT one that clashes with KHR's.
	VkPhysicalDeviceShaderFloat8FeaturesEXT f8 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT };
	VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR, &f8 };
	VkPhysicalDeviceVulkan13Features v13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &coop };
	VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13 };
	VkPhysicalDeviceVulkan11Features v11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12 };
	VkPhysicalDeviceFeatures2 feat = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v11 };
	vkGetPhysicalDeviceFeatures2(pd, &feat);
	printf("cooperativeMatrix %u, shaderFloat8 %u, shaderFloat8CooperativeMatrix %u, shaderFloat16 %u, shaderInt8 %u\n",
	       coop.cooperativeMatrix, f8.shaderFloat8, f8.shaderFloat8CooperativeMatrix, v12.shaderFloat16, v12.shaderInt8);
	uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(pd, 0, &ne, 0);
	VkExtensionProperties *ext = (VkExtensionProperties *)calloc(ne, sizeof *ext);
	vkEnumerateDeviceExtensionProperties(pd, 0, &ne, ext);
	const char **names = (const char **)calloc(ne, sizeof *names);
	uint32_t nn = 0;
	for (uint32_t i = 0; i < ne; i++) {
		const char *e = ext[i].extensionName;
		if (strstr(e, "swapchain") || strstr(e, "present") || strstr(e, "display") || strstr(e, "win32") ||
		    !strcmp(e, "VK_EXT_buffer_device_address"))
			continue;
		names[nn++] = e;
	}
	printf("%u device extensions, %u turned on\n", ne, nn);
	const float prio = 1;
	VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &prio };  // family 0: graphics+compute
	VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &feat, 0, 1, &qi, 0, 0, nn, names };
	OK(vkCreateDevice(pd, &dci, 0, &dev));
#define LOADD(n) n = (PFN_##n)vkGetDeviceProcAddr(dev, #n); if (!n) { printf("no %s\n", #n); return 1; }
	DVFN(LOADD)
	VkQueue queue; vkGetDeviceQueue(dev, 0, 0, &queue);

	VkBackend b;
	b.dc = { dev, pd, vkGetDeviceProcAddr };
	b.desc = { { FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK }, b.dc };
	b.queue = queue;
	b.period = pp.limits.timestampPeriod;
	VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0 };
	VkCommandPool pool; OK(vkCreateCommandPool(dev, &cpi, 0, &pool));
	VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
	OK(vkAllocateCommandBuffers(dev, &cai, &b.cb));
	VkQueryPoolCreateInfo qpi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, 0, 0, VK_QUERY_TYPE_TIMESTAMP, 2 };
	OK(vkCreateQueryPool(dev, &qpi, 0, &b.qpool));
	runTest(b, "amd_fidelityfx_loader_vk.dll", argc, argv);
	vkDeviceWaitIdle(dev);
	return 0;
}
