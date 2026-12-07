// MPSGraph convolutions on the card, each compared with the same sum worked out on the CPU: 3x3, 1x1, 5x5, 7x7, strided, dilated, odd sizes,
// depthwise, grouped, in float and half, and with a tanh, sigmoid, leaky ReLU or ReLU6 after them (Metal Performance Shaders runs the
// activation inside the convolution's own kernel). MPS's AMD convolution kernels are among the shaders air2amdgpu has to translate:
// quad_broadcast, is_uniform used only by llvm.assume, constant attribute globals, null textures, linked functions and tanh.
//
//   clang -fobjc-arc -O2 test/mps-conv-probe.m -framework Foundation -framework Metal -framework MetalPerformanceShadersGraph \
//       -framework IOKit -o /tmp/mps-conv-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/mps-conv-probe [case]
// RDNA4_TEST_DRIVER names the driver executable to load by path (the bundle's air2amdgpu in Contents/Helpers is its translator);
// without it the probe runs on Metal's default device. All cases without a name. A shader MPS cannot load aborts the process
// ("MPSKernel MTLComputePipelineStateCache unable to load function ...").
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>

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

typedef struct { const char *name; int h, w, ci, co, k, stride, dilation, groups, half, act; } Case;
// act: 0 none, 1 tanh, 2 sigmoid, 3 leaky ReLU, 4 ReLU6 (MPS runs it inside the convolution's kernel)

static const Case cases[] = {
	{"3x3", 64, 64, 16, 32, 3, 1, 1, 1, 0},       {"3x3-half", 64, 64, 16, 32, 3, 1, 1, 1, 1},
	{"3x3-stride2", 96, 80, 24, 48, 3, 2, 1, 1, 0}, {"1x1", 64, 64, 32, 16, 1, 1, 1, 1, 0},
	{"depthwise", 64, 64, 32, 32, 3, 1, 1, 32, 0},  {"depthwise-half", 128, 128, 64, 64, 3, 2, 1, 64, 1},
	{"5x5", 48, 48, 8, 8, 5, 1, 1, 1, 0},           {"dilated", 64, 64, 16, 16, 3, 1, 2, 1, 0},
	{"7x7-stride2", 112, 112, 3, 64, 7, 2, 1, 1, 0}, {"odd", 37, 53, 5, 7, 3, 1, 1, 1, 0},
	{"large-half", 256, 256, 64, 128, 3, 1, 1, 1, 1},
	{"3x3-tanh", 64, 64, 16, 32, 3, 1, 1, 1, 0, 1},     {"3x3-tanh-half", 64, 64, 16, 32, 3, 1, 1, 1, 1, 1},
	{"depthwise-tanh", 64, 64, 32, 32, 3, 1, 1, 32, 0, 1}, {"3x3-sigmoid", 64, 64, 16, 32, 3, 1, 1, 1, 0, 2},
	{"3x3-leaky-half", 64, 64, 16, 32, 3, 1, 1, 1, 1, 3},  {"3x3-relu6", 64, 64, 16, 32, 3, 1, 1, 1, 0, 4},
};

static int run(id<MTLDevice> device, id<MTLCommandQueue> queue, Case c) {
	const int cig = c.ci / c.groups, oh = (c.h + c.stride - 1) / c.stride, ow = (c.w + c.stride - 1) / c.stride;
	const size_t nin = (size_t)c.h * c.w * c.ci, nw = (size_t)c.k * c.k * cig * c.co, nout = (size_t)oh * ow * c.co;
	float *in = malloc(nin * 4), *wt = malloc(nw * 4), *want = malloc(nout * 4);
	unsigned seed = 7;
	for (size_t i = 0; i < nin; i++) in[i] = (float)(int)((seed = seed * 1103515245 + 12345) >> 24) / 128.f - 1.f;
	for (size_t i = 0; i < nw; i++) wt[i] = ((float)(int)((seed = seed * 1103515245 + 12345) >> 24) / 128.f - 1.f) / (c.k * 2);
	const int effective = (c.k - 1) * c.dilation + 1;
	const int padH = MAX((oh - 1) * c.stride + effective - c.h, 0) / 2, padW = MAX((ow - 1) * c.stride + effective - c.w, 0) / 2;
	for (int y = 0; y < oh; y++)
		for (int x = 0; x < ow; x++)
			for (int o = 0; o < c.co; o++) {
				float sum = 0;
				const int first = (o / (c.co / c.groups)) * cig;
				for (int j = 0; j < c.k; j++)
					for (int i = 0; i < c.k; i++) {
						const int sy = y * c.stride + j * c.dilation - padH, sx = x * c.stride + i * c.dilation - padW;
						if (sy < 0 || sx < 0 || sy >= c.h || sx >= c.w) continue;
						for (int n = 0; n < cig; n++)
							sum += in[((size_t)sy * c.w + sx) * c.ci + first + n] * wt[(((size_t)j * c.k + i) * cig + n) * c.co + o];
					}
				want[((size_t)y * ow + x) * c.co + o] = c.act == 1 ? tanhf(sum) : c.act == 2 ? 1 / (1 + expf(-sum))
					: c.act == 3 ? (sum > 0 ? sum : 0.1f * sum) : c.act == 4 ? fminf(fmaxf(sum, 0), 6) : sum;
			}
	const MPSDataType type = c.half ? MPSDataTypeFloat16 : MPSDataTypeFloat32;
	NSData *(^pack)(const float *, size_t) = ^NSData *(const float *f, size_t n) {
		if (!c.half) return [NSData dataWithBytes:f length:n * 4];
		NSMutableData *d = [NSMutableData dataWithLength:n * 2];
		for (size_t i = 0; i < n; i++) ((__fp16 *)d.mutableBytes)[i] = f[i];
		return d;
	};
	MPSGraph *g = [MPSGraph new];
	MPSShape *shape = @[ @1, @(c.h), @(c.w), @(c.ci) ];
	MPSGraphTensor *x = [g placeholderWithShape:shape dataType:type name:nil];
	MPSGraphTensor *w = [g constantWithData:pack(wt, nw) shape:@[ @(c.k), @(c.k), @(cig), @(c.co) ] dataType:type];
	MPSGraphConvolution2DOpDescriptor *d = [MPSGraphConvolution2DOpDescriptor descriptorWithStrideInX:c.stride strideInY:c.stride
		dilationRateInX:c.dilation dilationRateInY:c.dilation groups:c.groups paddingStyle:MPSGraphPaddingStyleTF_SAME
		dataLayout:MPSGraphTensorNamedDataLayoutNHWC weightsLayout:MPSGraphTensorNamedDataLayoutHWIO];
	MPSGraphTensor *y = [g convolution2DWithSourceTensor:x weightsTensor:w descriptor:d name:nil];
	if (c.act == 1) y = [g tanhWithTensor:y name:nil];
	if (c.act == 2) y = [g sigmoidWithTensor:y name:nil];
	if (c.act == 3) y = [g leakyReLUWithTensor:y alpha:0.1 name:nil];
	if (c.act == 4) y = [g clampWithTensor:y minValueTensor:[g constantWithScalar:0 dataType:type] maxValueTensor:[g constantWithScalar:6 dataType:type] name:nil];
	MPSGraphTensorData *feed = [[MPSGraphTensorData alloc] initWithDevice:[MPSGraphDevice deviceWithMTLDevice:device]
		data:pack(in, nin) shape:shape dataType:type];
	MPSGraphTensorData *out = [g runWithMTLCommandQueue:queue feeds:@{x : feed} targetTensors:@[ y ] targetOperations:nil][y];
	NSMutableData *got = [NSMutableData dataWithLength:nout * (c.half ? 2 : 4)];
	[out.mpsndarray readBytes:got.mutableBytes strideBytes:nil];
	size_t bad = 0;
	float worst = 0;
	for (size_t i = 0; i < nout; i++) {
		const float v = c.half ? (float)((__fp16 *)got.bytes)[i] : ((const float *)got.bytes)[i];
		const float off = fabsf(v - want[i]), allowed = (c.half ? 0.02f : 0.001f) * (1 + fabsf(want[i]));
		if (!(off <= allowed)) bad++;
		if (off > worst) worst = off;
	}
	printf("%s %s: %zu of %zu values off, worst %g\n", bad ? "FAIL" : "ok  ", c.name, bad, nout, worst);
	free(in); free(wt); free(want);
	return bad != 0;
}

int main(int argc, char **argv) {
	@autoreleasepool {
		setvbuf(stdout, NULL, _IONBF, 0);
		id<MTLDevice> device = openDevice();
		if (!device) { printf("FAIL no Metal device\n"); return 1; }
		id<MTLCommandQueue> queue = [device newCommandQueue];
		printf("%s\n", device.name.UTF8String);
		int failed = 0, ran = 0;
		for (size_t i = 0; i < sizeof cases / sizeof *cases; i++)
			if (argc < 2 || !strcmp(argv[1], cases[i].name)) {
				@autoreleasepool { failed += run(device, queue, cases[i]); ran++; }
			}
		printf("%d of %d cases failed\n", failed, ran);
		return failed != 0;
	}
}
