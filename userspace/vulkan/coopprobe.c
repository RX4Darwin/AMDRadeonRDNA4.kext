//
//  coopprobe.c
//  AMDRadeonRDNA4
//
//  Whether RADV's matrix instructions work on the card: the first thing FSR 4 (through vkd3d-proton) needs of it.
//  Lists what VK_KHR_cooperative_matrix offers, then multiplies two 16x16 matrices on the GPU with it, A and B in
//  fp16 and then in FP8 E4M3 (VK_EXT_shader_float8), sums in fp32, and compares with the CPU. The inputs are small
//  numbers both formats hold exactly, so the results have to match exactly. With "bench" after the library's path
//  it also measures how fast each runs, all in registers (shaders/coopbench.comp): the instructions' rate, not a GEMM's.
//
//    make mesa        (the driver and this program, into the product directory's bin/), or by hand:
//    clang -arch x86_64 -mmacosx-version-min=11.0 -std=gnu11 -I <work>/mesa/include -I userspace/vulkan userspace/vulkan/coopprobe.c -o coopprobe
//    ./coopprobe <path>/libvulkan_radeon.dylib [bench]
//  For Windows (under Wine, through its vulkan-1.dll), with Homebrew's mingw-w64:
//    x86_64-w64-mingw32-gcc -O2 -std=gnu11 -I <work>/mesa/include -I userspace/vulkan userspace/vulkan/coopprobe.c -o coopprobe.exe
//    wine coopprobe.exe vulkan-1.dll [bench]
//  The shaders are shaders/coopprobe.comp and coopbench.comp (their headers say how the .h files are made).
//
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "shaders/coopprobe_f16.h"
#include "shaders/coopprobe_f8.h"
#include "shaders/coopbench_f16.h"   /* shaders/coopbench.comp */
#include "shaders/coopbench_f8.h"

typedef PFN_vkVoidFunction (*GetProc)(VkInstance, const char *);
#define F(inst, name) PFN_##name name = (PFN_##name)gip(inst, #name); if (!name) { printf("no %s\n", #name); return 1; }
#define D(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name); if (!name) { printf("no %s\n", #name); return 1; }
#define OK(call) do { VkResult r_ = (call); if (r_ < 0) { printf("%s -> %d\n", #call, r_); return 1; } } while (0)

enum { N = 16 };
/* shaders/coopbench.comp: per subgroup 8 accumulators x 512 iterations of a 16x16x16 multiply-add, 2*16^3 flops each */
static const double kBenchFlopsPerGroup = 8.0 * 512 * 2 * 16 * 16 * 16;

static double now(void) {
#ifdef _WIN32
	LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
	return (double)t.QuadPart / f.QuadPart;
#else
	struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
#endif
}

static const char *component(VkComponentTypeKHR t) {
	switch ((int)t) {
	case VK_COMPONENT_TYPE_FLOAT16_KHR: return "f16";
	case VK_COMPONENT_TYPE_FLOAT32_KHR: return "f32";
	case VK_COMPONENT_TYPE_SINT8_KHR: return "s8";
	case VK_COMPONENT_TYPE_UINT8_KHR: return "u8";
	case VK_COMPONENT_TYPE_SINT32_KHR: return "s32";
	case VK_COMPONENT_TYPE_UINT32_KHR: return "u32";
	case VK_COMPONENT_TYPE_BFLOAT16_KHR: return "bf16";
	case VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT: return "e4m3";
	case VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT: return "e5m2";
	default: return "?";
	}
}

/* OCP FP8 E4M3: 1 sign, 4 exponent (bias 7), 3 mantissa bits; no infinities. Only exact values are asked for. */
static unsigned char e4m3(float f) {
	for (unsigned c = 0; c < 256; c++) {
		const unsigned e = c >> 3 & 15, m = c & 7;
		if (e == 15 && m == 7) continue;  /* NaN */
		const float v = (c & 0x80 ? -1 : 1) * (e ? ldexpf(1 + m / 8.0f, (int)e - 7) : ldexpf(m / 8.0f, -6));
		if (v == f) return (unsigned char)c;
	}
	return 0x7f;
}

int main(int argc, char **argv) {
	/* The driver itself (its ICD entry), or a Vulkan loader (vulkan-1.dll under Wine, libvulkan.1.dylib) */
#ifdef _WIN32
	HMODULE lib = LoadLibraryA(argc > 1 ? argv[1] : "vulkan-1.dll");
	if (!lib) { printf("LoadLibrary: error %lu\n", GetLastError()); return 1; }
	GetProc gip = (GetProc)(void *)GetProcAddress(lib, "vkGetInstanceProcAddr");
#else
	void *lib = dlopen(argc > 1 ? argv[1] : "libvulkan_radeon.dylib", RTLD_LAZY);  /* as the loader does: some symbols (libelf) are only bound if used */
	if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
	GetProc gip = (GetProc)dlsym(lib, "vk_icdGetInstanceProcAddr");
	if (!gip) gip = (GetProc)dlsym(lib, "vkGetInstanceProcAddr");
#endif
	if (!gip) { printf("no vk_icdGetInstanceProcAddr or vkGetInstanceProcAddr\n"); return 1; }
	F(NULL, vkCreateInstance)
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "coopprobe", 1, "none", 0, VK_API_VERSION_1_3 };
	VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app };
	VkInstance inst; OK(vkCreateInstance(&ici, 0, &inst));
	F(inst, vkEnumeratePhysicalDevices) F(inst, vkGetPhysicalDeviceProperties) F(inst, vkGetPhysicalDeviceMemoryProperties)
	F(inst, vkGetPhysicalDeviceFeatures2) F(inst, vkEnumerateDeviceExtensionProperties) F(inst, vkCreateDevice)
	F(inst, vkGetDeviceProcAddr) F(inst, vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)
	uint32_t n = 1; VkPhysicalDevice pd;
	OK(vkEnumeratePhysicalDevices(inst, &n, &pd));
	if (!n) { printf("no device\n"); return 2; }
	VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp);
	printf("device: %s\n", pp.deviceName);

	uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(pd, 0, &ne, 0);
	VkExtensionProperties ext[512]; if (ne > 512) ne = 512;
	vkEnumerateDeviceExtensionProperties(pd, 0, &ne, ext);
	int hasCoop = 0, hasF8 = 0;
	for (uint32_t i = 0; i < ne; i++) {
		hasCoop |= !strcmp(ext[i].extensionName, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
		hasF8 |= !strcmp(ext[i].extensionName, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
	}
	VkPhysicalDeviceShaderFloat8FeaturesEXT f8 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT };
	VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR, &f8 };
	VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &coop };
	VkPhysicalDeviceVulkan11Features v11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12 };
	VkPhysicalDeviceFeatures2 feat = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v11 };
	vkGetPhysicalDeviceFeatures2(pd, &feat);
	printf("%s: %s, cooperativeMatrix %u\n", VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, hasCoop ? "yes" : "NO", coop.cooperativeMatrix);
	printf("%s: %s, shaderFloat8 %u, shaderFloat8CooperativeMatrix %u\n", VK_EXT_SHADER_FLOAT8_EXTENSION_NAME,
	       hasF8 ? "yes" : "NO", f8.shaderFloat8, f8.shaderFloat8CooperativeMatrix);
	printf("shaderFloat16 %u, storageBuffer16BitAccess %u, vulkanMemoryModel %u\n", v12.shaderFloat16,
	       v11.storageBuffer16BitAccess, v12.vulkanMemoryModel);
	if (!hasCoop || !coop.cooperativeMatrix) return 3;

	uint32_t np = 0; vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(pd, &np, 0);
	VkCooperativeMatrixPropertiesKHR props[64]; if (np > 64) np = 64;
	for (uint32_t i = 0; i < np; i++) props[i] = (VkCooperativeMatrixPropertiesKHR){ VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR };
	vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(pd, &np, props);
	printf("matrix shapes (%u):", np);
	for (uint32_t i = 0; i < np; i++)
		printf("%s %ux%ux%u %s*%s+%s%s", i % 4 ? "," : "\n ", props[i].MSize, props[i].NSize, props[i].KSize,
		       component(props[i].AType), component(props[i].BType), component(props[i].CType), props[i].saturatingAccumulation ? " sat" : "");
	printf("\n");

	/* Only what the two shaders use. */
	const int runF8 = hasF8 && f8.shaderFloat8 && f8.shaderFloat8CooperativeMatrix;
	VkPhysicalDeviceShaderFloat8FeaturesEXT f8on = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT, 0, VK_TRUE, VK_TRUE };
	VkPhysicalDeviceCooperativeMatrixFeaturesKHR coopOn = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR, runF8 ? &f8on : 0, VK_TRUE };
	VkPhysicalDeviceVulkan12Features v12on = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &coopOn,
		.shaderFloat16 = VK_TRUE, .vulkanMemoryModel = VK_TRUE };
	VkPhysicalDeviceVulkan11Features v11on = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &v12on,
		.storageBuffer16BitAccess = VK_TRUE };
	const char *exts[] = { VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME };
	float prio = 1;
	VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &prio };  /* family 0: graphics+compute */
	VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v11on, 0, 1, &qci, 0, 0, runF8 ? 2 : 1, exts };
	VkDevice dev; OK(vkCreateDevice(pd, &dci, 0, &dev));
	D(vkGetDeviceQueue) D(vkCreateBuffer) D(vkGetBufferMemoryRequirements) D(vkAllocateMemory) D(vkBindBufferMemory)
	D(vkMapMemory) D(vkCreateShaderModule) D(vkCreateDescriptorSetLayout) D(vkCreatePipelineLayout)
	D(vkCreateComputePipelines) D(vkCreateDescriptorPool) D(vkAllocateDescriptorSets) D(vkUpdateDescriptorSets)
	D(vkCreateCommandPool) D(vkAllocateCommandBuffers) D(vkBeginCommandBuffer) D(vkEndCommandBuffer) D(vkCmdBindPipeline)
	D(vkCmdBindDescriptorSets) D(vkCmdDispatch) D(vkCreateFence) D(vkQueueSubmit) D(vkWaitForFences) D(vkResetFences)
	D(vkResetCommandBuffer) D(vkDestroyPipeline) D(vkDestroyShaderModule) D(vkDestroyDevice)
	VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

	/* One host-visible buffer: A at 0, B at 1 KiB, C at 2 KiB. */
	VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
	VkBuffer buf; OK(vkCreateBuffer(dev, &bci, 0, &buf));
	VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, buf, &mr);
	VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
	const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	uint32_t type = 0;
	while (type < mp.memoryTypeCount && !((mr.memoryTypeBits >> type & 1) && (mp.memoryTypes[type].propertyFlags & want) == want)) type++;
	if (type == mp.memoryTypeCount) { printf("no host-visible memory\n"); return 1; }
	VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, type };
	VkDeviceMemory mem; OK(vkAllocateMemory(dev, &mai, 0, &mem));
	OK(vkBindBufferMemory(dev, buf, mem, 0));
	char *p; OK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&p));

	VkDescriptorSetLayoutBinding b[3];
	for (int i = 0; i < 3; i++) b[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT };
	VkDescriptorSetLayoutCreateInfo dli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, 0, 0, 3, b };
	VkDescriptorSetLayout dsl; OK(vkCreateDescriptorSetLayout(dev, &dli, 0, &dsl));
	VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 1, &dsl };
	VkPipelineLayout layout; OK(vkCreatePipelineLayout(dev, &pli, 0, &layout));
	VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 };
	VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, 0, 0, 1, 1, &ps };
	VkDescriptorPool dp; OK(vkCreateDescriptorPool(dev, &dpi, 0, &dp));
	VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, dp, 1, &dsl };
	VkDescriptorSet set; OK(vkAllocateDescriptorSets(dev, &dai, &set));
	VkDescriptorBufferInfo bi[3] = { { buf, 0, 1024 }, { buf, 1024, 1024 }, { buf, 2048, 1024 } };
	VkWriteDescriptorSet w[3];
	for (int i = 0; i < 3; i++)
		w[i] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, 0, set, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, &bi[i] };
	vkUpdateDescriptorSets(dev, 3, w, 0, 0);
	VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0 };
	VkCommandPool pool; OK(vkCreateCommandPool(dev, &cpi, 0, &pool));
	VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
	VkCommandBuffer cb; OK(vkAllocateCommandBuffers(dev, &cai, &cb));
	VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	VkFence fence; OK(vkCreateFence(dev, &fci, 0, &fence));

	/* Inputs: multiples of 0.5 in [-4, 4] (exact in fp16 and E4M3); every sum of 16 products is exact in fp32. */
	float A[N * N], B[N * N], ref[N * N];
	for (int i = 0; i < N * N; i++) {
		A[i] = ((i * 7 + 3) % 17 - 8) * 0.5f;
		B[i] = ((i * 5 + 1) % 13 - 6) * 0.5f;
	}
	for (int r = 0; r < N; r++)
		for (int c = 0; c < N; c++) {
			float s = 0;
			for (int k = 0; k < N; k++) s += A[r * N + k] * B[k * N + c];
			ref[r * N + c] = s;
		}

	struct { const char *name; const uint32_t *code; size_t bytes; const uint32_t *bench; size_t benchBytes; int run; } kinds[2] = {
		{ "fp16", coopprobe_f16, sizeof coopprobe_f16, coopbench_f16, sizeof coopbench_f16, 1 },
		{ "fp8 e4m3", coopprobe_f8, sizeof coopprobe_f8, coopbench_f8, sizeof coopbench_f8, runF8 } };
	const int bench = argc > 2 && !strcmp(argv[2], "bench");
	int failed = 0;
	for (int k = 0; k < 2; k++) {
		if (!kinds[k].run) { printf("%s: not offered, skipped\n", kinds[k].name); failed++; continue; }
		for (int i = 0; i < N * N; i++) {
			if (k == 0) {
				((_Float16 *)p)[i] = (_Float16)A[i];
				((_Float16 *)(p + 1024))[i] = (_Float16)B[i];
			} else {
				((unsigned char *)p)[i] = e4m3(A[i]);
				((unsigned char *)(p + 1024))[i] = e4m3(B[i]);
			}
			((float *)(p + 2048))[i] = NAN;
		}
		for (int j = 0; j < (bench ? 2 : 1); j++) {  /* the multiply, then with "bench" the throughput run */
			VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0,
				j ? kinds[k].benchBytes : kinds[k].bytes, j ? kinds[k].bench : kinds[k].code };
			VkShaderModule sm; OK(vkCreateShaderModule(dev, &smi, 0, &sm));
			VkComputePipelineCreateInfo cpci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, 0, 0,
				{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main" }, layout };
			VkPipeline pipe; OK(vkCreateComputePipelines(dev, 0, 1, &cpci, 0, &pipe));
			/* bench: rounds of growing size until one takes about 0.3 s; the best rate of those over 0.1 s counts */
			uint64_t groups = j ? 1024 : 1;
			double best = 0, bestSecs = 0; uint64_t bestGroups = 0;
			for (int r = 0; r < (j ? 8 : 1); r++) {
				const uint32_t gx = groups < 65535 ? (uint32_t)groups : 65535, gy = (uint32_t)((groups + gx - 1) / gx);
				VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
				OK(vkResetCommandBuffer(cb, 0));
				OK(vkBeginCommandBuffer(cb, &cbi));
				vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
				vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, 0);
				vkCmdDispatch(cb, gx, gy, 1);
				OK(vkEndCommandBuffer(cb));
				VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb };
				const double t0 = now();
				OK(vkQueueSubmit(q, 1, &si, fence));
				VkResult wr = vkWaitForFences(dev, 1, &fence, VK_TRUE, 3000000000ull);
				const double secs = now() - t0;
				if (wr) { printf("%s: wait -> %d\n", kinds[k].name, wr); return 1; }
				OK(vkResetFences(dev, 1, &fence));
				if (!j) break;
				const uint64_t ran = (uint64_t)gx * gy;
				const double tflops = ran * kBenchFlopsPerGroup / secs / 1e12;
				if (secs > 0.1 && tflops > best) { best = tflops; bestSecs = secs; bestGroups = ran; }
				const double grow = secs > 0 ? 0.3 / secs : 256;
				groups = (uint64_t)(ran * (grow > 256 ? 256 : grow < 1 ? 1 : grow));
			}
			vkDestroyPipeline(dev, pipe, 0); vkDestroyShaderModule(dev, sm, 0);
			if (j) {
				if (best) printf("%s throughput: %.1f TFLOPS (%llu subgroups x 4096 multiply-adds in %.0f ms)\n", kinds[k].name,
				       best, (unsigned long long)bestGroups, bestSecs * 1e3);
				else printf("%s throughput: no round took 0.1 s\n", kinds[k].name);
				continue;
			}
			const float *C = (const float *)(p + 2048);
			int bad = 0, first = -1;
			for (int i = 0; i < N * N; i++)
				if (C[i] != ref[i]) { bad++; if (first < 0) first = i; }
			printf("%s 16x16x16 multiply: %s", kinds[k].name, bad ? "WRONG" : "ok, all 256 match\n");
			if (bad) printf(" (%d of 256; [%d][%d] is %g, not %g)\n", bad, first / N, first % N, C[first], ref[first]);
			failed += bad != 0;
			if (bad) break;
		}
	}
	vkDestroyDevice(dev, 0);  /* the pipelines are gone (RADV asserts on cached ones); the rest goes with the process */
	return failed ? 4 : 0;
}
