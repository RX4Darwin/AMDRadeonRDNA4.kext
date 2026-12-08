// Buffer textures read by compute kernels, checked on the card: texture_buffer<float>, <half>, <uint> and <int>, read(i)
// (air.read_texture_buffer_1d.*). A kernel compiled from source by macOS Tahoe 26.7's compiler passes that call a sampler before the
// coordinate; the translator took the sampler as the coordinate, so a kernel read texel 0 and zeros after it. Every texel is compared with
// the data in the buffer, in short textures and in ones longer than a row of 16384 texels. It prints one line per case and
// "N cases, F failed"; exit 0 when none failed, 2 when there is no device.
//
//   clang -fobjc-arc -O1 test/texture-buffer-probe.m -framework Foundation -framework Metal -framework IOKit -o /tmp/texture-buffer-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/texture-buffer-probe
//
// With RDNA4_TEST_DRIVER set the driver executable is loaded by path and its own device is used (as test/cull-clip-probe.m: nothing has to
// be installed, and the bundle's Contents/Helpers/air2amdgpu is the translator that runs). Without it the system's default Metal device is tested.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static int cases, failed;

typedef enum { kFloat, kUnorm, kUint, kSint, kByte } Kind;

// texel i, channel c, as the kernel should give it (a float's bits, or the integer)
static uint32_t expected(const void *data, Kind kind, int channels, int i, int c) {
	if (c >= channels) {   // channels the format has not: 0, 0, 1
		const float one = 1;
		uint32_t bits;
		memcpy(&bits, &one, 4);
		return c == 3 ? (kind == kFloat || kind == kUnorm ? bits : 1) : 0;
	}
	if (kind == kUnorm) {
		const float v = ((const uint8_t *)data)[i * channels + c] / 255.0f;
		uint32_t bits;
		memcpy(&bits, &v, 4);
		return bits;
	}
	return kind == kByte ? ((const uint8_t *)data)[i * channels + c] : ((const uint32_t *)data)[i * channels + c];
}

// A buffer texture of `n` texels of `format`, every one read by a kernel with a texture_buffer<`type`>.
static void readBack(MTLPixelFormat format, const char *label, const char *type, Kind kind, int channels, int n) {
	NSString *what = [NSString stringWithFormat:@"%s as texture_buffer<%s>, %d texels", label, type, n];
	const char *out = kind == kFloat || kind == kUnorm ? "float" : kind == kSint ? "int" : "uint";
	NSString *source = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
		"kernel void rd(texture_buffer<%s, access::read> t [[texture(0)]], device %s4 *out [[buffer(0)]], uint i [[thread_position_in_grid]])\n"
		"{ out[i] = %s4(t.read(i)); }\n", type, out, out];
	NSError *error = nil;
	id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
	id<MTLComputePipelineState> state = library ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"rd"] error:&error] : nil;
	cases++;
	if (!state) {
		failed++;
		printf("FAIL %s: %s\n", what.UTF8String, error.localizedDescription.UTF8String);
		return;
	}
	const int bytes = (kind == kUnorm || kind == kByte ? 1 : 4) * channels;
	const NSUInteger row = ((NSUInteger)n * bytes + 255) & ~(NSUInteger)255;
	id<MTLBuffer> data = [device newBufferWithLength:row options:MTLResourceStorageModeShared];
	for (int i = 0; i < n * channels; i++) {   // different for every texel and channel, and exact as floats
		if (kind == kFloat)
			((float *)data.contents)[i] = i * 0.25f - 100;
		else if (kind == kUnorm || kind == kByte)
			((uint8_t *)data.contents)[i] = (uint8_t)(i * 7 + 3);
		else
			((uint32_t *)data.contents)[i] = (uint32_t)(kind == kSint ? i - 1000 : i * 3 + 1);
	}
	MTLTextureDescriptor *desc = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:format width:n resourceOptions:MTLResourceStorageModeShared
	                                                                                    usage:MTLTextureUsageShaderRead];
	id<MTLTexture> texture = [data newTextureWithDescriptor:desc offset:0 bytesPerRow:row];
	if (!texture) {
		failed++;
		printf("FAIL %s: no texture\n", what.UTF8String);
		return;
	}
	id<MTLBuffer> result = [device newBufferWithLength:(NSUInteger)n * 16 options:MTLResourceStorageModeShared];
	memset(result.contents, 0xee, (NSUInteger)n * 16);
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
	[e setComputePipelineState:state];
	[e setTexture:texture atIndex:0];
	[e setBuffer:result offset:0 atIndex:0];
	[e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	const uint32_t *got = result.contents;
	int bad = 0, first = -1;
	for (int i = 0; i < n; i++)
		for (int c = 0; c < 4; c++)
			if (got[i * 4 + c] != expected(data.contents, kind, channels, i, c)) {
				if (!bad++)
					first = i * 4 + c;
			}
	const bool ok = cb.status == MTLCommandBufferStatusCompleted && !bad;
	failed += !ok;
	printf("%s %s", ok ? "ok  " : "FAIL", what.UTF8String);
	if (bad)
		printf(": %d of %d values wrong, first at texel %d channel %d (got 0x%08x)", bad, n * 4, first / 4, first % 4, got[first]);
	if (cb.status != MTLCommandBufferStatusCompleted)
		printf(": command buffer status %lu", (unsigned long)cb.status);
	printf("\n");
	fflush(stdout);
}

int main(void) {
	@autoreleasepool {
		const char *driver = getenv("RDNA4_TEST_DRIVER");
		if (driver && !dlopen(driver, RTLD_NOW | RTLD_LOCAL)) { printf("load: %s\n", dlerror()); return 2; }
		if (driver) {   // (as test/cull-clip-probe.m: the loaded executable's own device, nothing installed)
			io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
			device = ((id (*)(id, SEL, io_service_t))objc_msgSend)([NSClassFromString(@"RDNA4MTLDevice") alloc], NSSelectorFromString(@"initNativeWithAcceleratorPort:"), service);
			IOObjectRelease(service);
		} else
			device = MTLCreateSystemDefaultDevice();
		if (!device) { printf("no device\n"); return 2; }
		queue = [device newCommandQueue];
		printf("     device class from: %s\n", class_getImageName([device class]));
		readBack(MTLPixelFormatR32Float, "r32float", "float", kFloat, 1, 1000);
		readBack(MTLPixelFormatR32Float, "r32float", "float", kFloat, 1, 20000);
		readBack(MTLPixelFormatRGBA32Float, "rgba32float", "float", kFloat, 4, 1000);
		readBack(MTLPixelFormatRGBA8Unorm, "rgba8unorm", "float", kUnorm, 4, 1000);
		readBack(MTLPixelFormatR32Float, "r32float", "half", kFloat, 1, 200);   // (200: every value exact as a half)
		readBack(MTLPixelFormatR32Uint, "r32uint", "uint", kUint, 1, 20000);
		readBack(MTLPixelFormatRGBA8Uint, "rgba8uint", "uint", kByte, 4, 1000);
		readBack(MTLPixelFormatR32Sint, "r32sint", "int", kSint, 1, 1000);
		readBack(MTLPixelFormatRG32Sint, "rg32sint", "int", kSint, 2, 1000);
		printf("%d cases, %d failed\n", cases, failed);
		return failed != 0;
	}
}
