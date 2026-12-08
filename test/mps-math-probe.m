// The AIR math functions air2amdgpu builds out of others (exp10, log10, tan, sinpi, cospi, sinh, cosh, tanh, asinh, acosh, atanh), run
// on the card against the CPU: float, float4 and half4, with and without fast math, over a range of arguments and around the points
// where the series and the closed forms hand over. Metal Performance Shaders' convolutions with a tanh after them use them.
//
//   clang -fobjc-arc -O2 test/mps-math-probe.m -framework Foundation -framework Metal -framework IOKit -o /tmp/mps-math-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/mps-math-probe [function]
// RDNA4_TEST_DRIVER names the driver executable to load by path (the Metal compiler of the system compiles the test kernels, the
// driver's translator turns them into code for the card); without it the probe runs on Metal's default device.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>
#include <math.h>

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
@end

// The device the probe runs on: the driver executable RDNA4_TEST_DRIVER names, loaded by path (nothing has to be installed), else Metal's
// default device (the installed driver, or one a shim loaded first).
static id<MTLDevice> openDevice(void)
{
	const char *path = getenv("RDNA4_TEST_DRIVER");
	if (!path)
		return MTLCreateSystemDefaultDevice();
	if (!dlopen(path, RTLD_NOW | RTLD_LOCAL)) {
		fprintf(stderr, "load: %s\n", dlerror());
		return nil;
	}
	Class cls = NSClassFromString(@"RDNA4MTLDevice");
	const char *loadedImage = cls ? class_getImageName(cls) : NULL;
	struct stat requested, loaded;
	if (!loadedImage || stat(path, &requested) || stat(loadedImage, &loaded) || requested.st_dev != loaded.st_dev ||
	    requested.st_ino != loaded.st_ino) {
		fprintf(stderr, "the device class did not come from the requested executable\n");
		return nil;
	}
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
	if (!service) {
		fprintf(stderr, "no RDNA4 accelerator service\n");
		return nil;
	}
	id<MTLDevice> device = [(id<ProbeDevice>)[cls alloc] initNativeWithAcceleratorPort:service];
	IOObjectRelease(service);
	return device;
}

static double sinpi_(double x) { return sin(M_PI * fmod(x, 2.0)); }
static double cospi_(double x) { return cos(M_PI * fmod(x, 2.0)); }
static double exp10_(double x) { return pow(10.0, x); }

typedef struct { const char *name; double (*f)(double); float lo, hi, halfLo, halfHi; int logSpaced; float floor; } Case;
static const Case cases[] = {
	{"exp10", exp10_, -20, 20, -4, 4, 0, 0},        {"log10", log10, 1e-6f, 1e6f, 1e-3f, 1e4f, 1, 1e-6f},
	{"tan", tan, -1.5f, 1.5f, -1.4f, 1.4f, 0, 0},   {"sinpi", sinpi_, -10, 10, -4, 4, 0, 4e-6f},
	{"cospi", cospi_, -10, 10, -4, 4, 0, 4e-6f},    {"sinh", sinh, -10, 10, -6, 6, 0, 0},
	{"cosh", cosh, -10, 10, -6, 6, 0, 0},           {"tanh", tanh, -10, 10, -6, 6, 0, 0},
	{"asinh", asinh, -1000, 1000, -100, 100, 0, 0}, {"acosh", acosh, 1, 1000, 1.1f, 100, 0, 4e-4f},
	{"atanh", atanh, -0.999f, 0.999f, -0.9f, 0.9f, 0, 0},
};
enum { N = 4096 };

// usage: mathtest [function]
int main(int argc, const char **argv) {
	@autoreleasepool {
		id<MTLDevice> device = openDevice();
		if (!device) { printf("FAIL no Metal device\n"); return 1; }
		id<MTLCommandQueue> queue = [device newCommandQueue];
		printf("     device: %s\n", device.name.UTF8String);
		int failed = 0, ran = 0;
		const char *types[] = {"float", "float4", "half4"};
		for (int fast = 1; fast >= 0; fast--)
			for (size_t c = 0; c < sizeof cases / sizeof *cases; c++)
				for (int t = 0; t < 3; t++) @autoreleasepool {
					const Case *k = &cases[c];
					if (argc > 1 && strcmp(argv[1], k->name)) continue;
					const int lanes = t ? 4 : 1, half = t == 2;
					NSString *source = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
						"kernel void m(device const %@ *in [[buffer(0)]], device %@ *out [[buffer(1)]], uint i [[thread_position_in_grid]])\n"
						"{ out[i] = %@(%s(%@(in[i]))); }\n",
						t ? @"float4" : @"float", t ? @"float4" : @"float", t ? @"float4" : @"float", k->name, @(types[t])];
					MTLCompileOptions *options = [MTLCompileOptions new];
					options.fastMathEnabled = fast;
					NSError *error = nil;
					id<MTLLibrary> library = [device newLibraryWithSource:source options:options error:&error];
					id<MTLComputePipelineState> state = library ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"m"] error:&error] : nil;
					ran++;
					if (!state) { printf("FAIL %s %s%s: %s\n", k->name, types[t], fast ? " fast" : "", error.localizedDescription.UTF8String); failed++; continue; }
					id<MTLBuffer> in = [device newBufferWithLength:N * 4 options:0], out = [device newBufferWithLength:N * 4 options:0];
					float *x = in.contents;
					const float lo = half ? k->halfLo : k->lo, hi = half ? k->halfHi : k->hi;
					for (int i = 0; i < N; i++) {
						const float at = (float)i / (N - 1);
						x[i] = k->logSpaced ? lo * powf(hi / lo, at) : lo + (hi - lo) * at;
					}
					// values near zero and on both sides of where the series hand over, for those defined there
					const float near[] = {0, 1e-7f, -1e-7f, 1e-4f, -1e-3f, 0.01f, 0.3499f, 0.3501f, -0.3501f, 0.4999f, 0.5001f, -0.5001f};
					if (lo < 0 && hi > 0.6f)
						for (int i = 0; i < (int)(sizeof near / sizeof *near); i++) x[100 + 7 * i] = near[i];
					if (half)
						for (int i = 0; i < N; i++) x[i] = (__fp16)x[i];
					id<MTLCommandBuffer> cb = [queue commandBuffer];
					id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
					[e setComputePipelineState:state];
					[e setBuffer:in offset:0 atIndex:0];
					[e setBuffer:out offset:0 atIndex:1];
					[e dispatchThreads:MTLSizeMake(N / lanes, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
					[e endEncoding];
					[cb commit];
					[cb waitUntilCompleted];
					const float *y = out.contents;
					double worst = 0;
					int bad = 0, first = 0;
					for (int i = 0; i < N; i++) {
						const double want = k->f(x[i]);
						const double wanted = half ? (double)(__fp16)want : (double)(float)want;
						const double allowed = half ? 3e-3 * fabs(want) + 1e-3 : 1e-5 * fabs(want) + k->floor + 1e-12;
						const double off = y[i] == wanted ? 0 : fabs(y[i] - want);
						if (!(off <= allowed)) { if (!bad) first = i; bad++; }
						if (want != 0 && off / fabs(want) > worst) worst = off / fabs(want);
					}
					if (cb.status != MTLCommandBufferStatusCompleted || bad) {
						printf("FAIL %s %s%s: %d of %d off, first %g -> %.9g, wanted %.9g (status %lu)\n", k->name, types[t], fast ? " fast" : "", bad, N,
						       x[first], y[first], k->f(x[first]), (unsigned long)cb.status);
						failed++;
					} else if (t == 0) {
						printf("ok   %s %s%s: worst relative %.2g\n", k->name, types[t], fast ? " fast" : "", worst);
					}
				}
		printf("%d of %d cases failed\n", failed, ran);
		return failed != 0;
	}
}
