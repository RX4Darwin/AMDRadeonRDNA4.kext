// Integer 2D textures sampled by compute kernels, checked on the card: texture2d<uint> and texture2d<int> with a nearest sampler
// (air.sample_texture_2d.u.v4i32 and .s.v4i32). The hardware gives the stored integers as they are, signed formats sign-extended; every
// value is compared with the data the texture was filled with. A kernel the translator refuses fails its case with the translator's
// message. It prints one line per case ("ok", "FAIL" or "skip") and "N cases, F failed, S skipped"; exit 0 when none failed.
//
//   clang -fobjc-arc -O1 test/int-texture-probe.m -framework Foundation -framework Metal -framework IOKit -o /tmp/int-texture-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/int-texture-probe
//
// With RDNA4_TEST_DRIVER set the driver executable is loaded by path and its own device is used (as test/cull-clip-probe.m: nothing has to
// be installed, and the bundle's Contents/Helpers/air2amdgpu is the translator that runs). Without it the system's default Metal device is tested.
// A format that the driver's texture table lacks makes no texture: that case is skipped. (The signed R8, R16, RG8, RG16, RGBA8, RGBA16 and
// RGBA32 rows are a change of their own; R32 and RG32 are in the table.)
//
// Not covered: integer buffer textures (texture_buffer<uint> and <int>, read_texture_buffer_1d). A kernel compiled from source by this
// macOS's compiler gives that call a sampler operand before the coordinate, which the translator does not take yet (float buffer textures
// included), so such a kernel reads zeros past its first texel.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static int cases, failed, skipped;

static void check(bool ok, NSString *what) {
	cases++;
	failed += !ok;
	printf("%s %s\n", ok ? "ok  " : "FAIL", what.UTF8String);
	fflush(stdout);
}

static void skip(NSString *what) {
	cases++;
	skipped++;
	printf("skip %s\n", what.UTF8String);
	fflush(stdout);
}

static id<MTLComputePipelineState> make(NSString *source, NSString *name, NSError **error) {
	id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:error];
	return library ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:error] : nil;
}

static bool run(id<MTLComputePipelineState> state, void (^bind)(id<MTLComputeCommandEncoder>), MTLSize grid, MTLSize group) {
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
	[e setComputePipelineState:state];
	bind(e);
	[e dispatchThreads:grid threadsPerThreadgroup:group];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	if (cb.status != MTLCommandBufferStatusCompleted)
		printf("     command buffer status %lu: %s\n", (unsigned long)cb.status, cb.error.localizedDescription.UTF8String);
	return cb.status == MTLCommandBufferStatusCompleted;
}

// What a kernel reads at texel `i` of data of `channels` channels of `bytes` bytes each: the channels the format has, then 0, 0, 1.
static uint32_t expected(const uint8_t *d, int i, int c, int channels, int bytes, bool isSigned) {
	if (c >= channels)
		return c == 3;
	const uint8_t *s = d + i * channels * bytes + c * bytes;
	uint32_t want = 0;
	for (int b = bytes - 1; b >= 0; b--)
		want = want << 8 | s[b];
	if (isSigned && bytes < 4 && (want >> (8 * bytes - 1) & 1))
		want |= ~0u << (8 * bytes);
	return want;
}

static NSMutableData *randomData(int count, uint32_t seed) {
	NSMutableData *data = [NSMutableData dataWithLength:count];
	uint8_t *d = data.mutableBytes;
	for (int i = 0; i < count; i++) {
		seed = seed * 1664525u + 1013904223u;
		d[i] = seed >> 24;
	}
	return data;
}

// A texture of `format` (`channels` of `bytes` each) with random texels, sampled where a nearest sampler picks each of them (and a
// little off their centres).
static void sampled(MTLPixelFormat format, const char *label, int channels, int bytes, bool isSigned, const char *address) {
	const int W = 37, H = 21;   // not powers of two
	NSString *what = [NSString stringWithFormat:@"%s sampled, %s addressing", label, address];
	const char *type = isSigned ? "int" : "uint";
	NSString *source = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
		"kernel void smp(texture2d<%s, access::sample> t [[texture(0)]], device %s4 *out [[buffer(0)]], uint2 p [[thread_position_in_grid]])\n"
		"{ constexpr sampler s(coord::normalized, address::%s, filter::nearest);\n"
		"  float2 uv = (float2(p) + float2(0.5 + 0.2 * (p.x & 1) - 0.1, 0.5 - 0.2 * (p.y & 1) + 0.1)) / float2(t.get_width(), t.get_height());\n"
		"  out[p.y * t.get_width() + p.x] = t.sample(s, uv); }\n", type, type, address];
	NSError *error = nil;
	id<MTLComputePipelineState> state = make(source, @"smp", &error);
	if (!state) { check(false, [NSString stringWithFormat:@"%@: %@", what, error.localizedDescription]); return; }
	const int texel = channels * bytes;
	NSMutableData *data = randomData(W * H * texel, 12345);
	const uint8_t *d = data.bytes;
	MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:W height:H mipmapped:NO];
	desc.usage = MTLTextureUsageShaderRead;
	id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
	if (!tex) { skip([NSString stringWithFormat:@"%@: the driver has no such texture", what]); return; }
	[tex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:d bytesPerRow:W * texel];
	id<MTLBuffer> out = [device newBufferWithLength:W * H * 16 options:MTLResourceStorageModeShared];
	memset(out.contents, 0xee, W * H * 16);
	bool ok = run(state, ^(id<MTLComputeCommandEncoder> e) { [e setTexture:tex atIndex:0]; [e setBuffer:out offset:0 atIndex:0]; }, MTLSizeMake(W, H, 1), MTLSizeMake(8, 4, 1));
	int bad = 0, first = -1;
	const uint32_t *got = out.contents;
	for (int y = 0; ok && y < H; y++)
		for (int x = 0; x < W; x++) {
			// the texel the sampler picks: floor(uv * size), made to wrap
			const float u = x + 0.5f + 0.2f * (x & 1) - 0.1f, v = y + 0.5f - 0.2f * (y & 1) + 0.1f;
			const int tx = (int)floorf(u), ty = (int)floorf(v);
			for (int c = 0; c < 4; c++)
				if (got[(y * W + x) * 4 + c] != expected(d, (ty % H) * W + (tx % W), c, channels, bytes, isSigned)) {
					if (!bad) first = (y * W + x) * 4 + c;
					bad++;
				}
		}
	if (bad) printf("     %d of %d values wrong, first at %d: got 0x%08x\n", bad, W * H * 4, first, got[first]);
	check(ok && !bad, what);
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
		sampled(MTLPixelFormatR8Uint, "r8uint", 1, 1, false, "repeat");
		sampled(MTLPixelFormatRG16Uint, "rg16uint", 2, 2, false, "repeat");
		sampled(MTLPixelFormatRGBA8Uint, "rgba8uint", 4, 1, false, "repeat");
		sampled(MTLPixelFormatRGBA8Uint, "rgba8uint", 4, 1, false, "clamp_to_edge");
		sampled(MTLPixelFormatR32Uint, "r32uint", 1, 4, false, "repeat");
		sampled(MTLPixelFormatRGBA32Uint, "rgba32uint", 4, 4, false, "repeat");
		sampled(MTLPixelFormatR32Sint, "r32sint", 1, 4, true, "repeat");
		sampled(MTLPixelFormatRG32Sint, "rg32sint", 2, 4, true, "repeat");
		sampled(MTLPixelFormatRG16Sint, "rg16sint", 2, 2, true, "repeat");
		sampled(MTLPixelFormatRGBA8Sint, "rgba8sint", 4, 1, true, "repeat");
		printf("%d cases, %d failed, %d skipped\n", cases, failed, skipped);
		return failed != 0;
	}
}
