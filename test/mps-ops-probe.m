// MPSGraph operations a machine-learning workload leans on (softmax, reductions, argmax, matrix products, pooling, resizing,
// transposes and joins, an elementwise chain, layer normalisation, a transposed convolution), in float and half, each compared with
// the same work done on the CPU. MPS runs its own kernels for them (stitched reductions, linked functions, constant attribute
// globals, SIMD-group functions), which air2amdgpu has to translate.
//
//   clang -fobjc-arc -O2 test/mps-ops-probe.m -framework Foundation -framework Metal -framework MetalPerformanceShadersGraph \
//       -framework IOKit -o /tmp/mps-ops-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/mps-ops-probe [case [0 float | 1 half]]
// "list" prints the cases. RDNA4_TEST_DRIVER names the driver executable to load by path; without it the probe runs on Metal's
// default device. A shader MPS cannot load aborts the process ("MPSKernel MTLComputePipelineStateCache unable to load function ...").
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>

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

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static int half;   // 16-bit floats

static NSData *pack(const float *f, size_t n) {
	if (!half) return [NSData dataWithBytes:f length:n * 4];
	NSMutableData *d = [NSMutableData dataWithLength:n * 2];
	for (size_t i = 0; i < n; i++) ((__fp16 *)d.mutableBytes)[i] = f[i];
	return d;
}
static MPSDataType type(void) { return half ? MPSDataTypeFloat16 : MPSDataTypeFloat32; }
static float *randoms(size_t n, unsigned seed, float lo, float hi) {
	float *f = malloc(n * 4);
	for (size_t i = 0; i < n; i++) f[i] = lo + (hi - lo) * (float)((seed = seed * 1103515245 + 12345) >> 16) / 65536.f;
	if (half) for (size_t i = 0; i < n; i++) f[i] = (__fp16)f[i];
	return f;
}
static MPSShape *shape4(int a, int b, int c, int d) { return @[ @(a), @(b), @(c), @(d) ]; }
static MPSGraphTensorData *data(const float *f, MPSShape *s) {
	size_t n = 1;
	for (NSNumber *x in s) n *= x.unsignedLongValue;
	return [[MPSGraphTensorData alloc] initWithDevice:[MPSGraphDevice deviceWithMTLDevice:device] data:pack(f, n) shape:s dataType:type()];
}
// runs the graph on the feeds and compares `out` with want[n]
static int check(const char *name, MPSGraph *g, NSDictionary *feeds, MPSGraphTensor *out, const float *want, size_t n, float slack) {
	MPSGraphTensorData *r = [g runWithMTLCommandQueue:queue feeds:feeds targetTensors:@[ out ] targetOperations:nil][out];
	NSMutableData *got = [NSMutableData dataWithLength:n * (half ? 2 : 4)];
	[r.mpsndarray readBytes:got.mutableBytes strideBytes:nil];
	size_t bad = 0, first = 0;
	float worst = 0;
	for (size_t i = 0; i < n; i++) {
		const float v = half ? (float)((__fp16 *)got.bytes)[i] : ((const float *)got.bytes)[i];
		const float off = fabsf(v - want[i]);
		if (!(off <= slack * (half ? 12 : 1) * (1 + fabsf(want[i])))) { if (!bad) first = i; bad++; }
		if (off > worst) worst = off;
	}
	if (bad) {
		const float v = half ? (float)((__fp16 *)got.bytes)[first] : ((const float *)got.bytes)[first];
		printf("FAIL %s%s: %zu of %zu values off, worst %g (value %zu: %g, wanted %g)\n", name, half ? "-half" : "", bad, n, worst, first, v, want[first]);
	} else {
		printf("ok   %s%s: %zu values, worst %g\n", name, half ? "-half" : "", n, worst);
	}
	return bad != 0;
}

// ---- cases; N H W C throughout
enum { H = 48, W = 40, C = 24 };

static int softmax(int axis, int h, int w, int c, const char *name) {
	const size_t n = (size_t)h * w * c;
	float *in = randoms(n, 3, -4, 4), *want = malloc(n * 4);
	const size_t len = axis == 3 ? c : axis == 2 ? w : h, stride = axis == 3 ? 1 : axis == 2 ? c : (size_t)w * c;
	for (size_t at = 0; at < n; at++) {
		if ((at / stride) % len) continue;
		float top = -INFINITY, sum = 0;
		for (size_t k = 0; k < len; k++) top = fmaxf(top, in[at + k * stride]);
		for (size_t k = 0; k < len; k++) sum += expf(in[at + k * stride] - top);
		for (size_t k = 0; k < len; k++) want[at + k * stride] = expf(in[at + k * stride] - top) / sum;
	}
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *x = [g placeholderWithShape:shape4(1, h, w, c) dataType:type() name:nil];
	return check(name, g, @{x : data(in, shape4(1, h, w, c))}, [g softMaxWithTensor:x axis:axis name:nil], want, n, 2e-4f);
}
static int softmaxChannels(void) { return softmax(3, H, W, C, "softmax-channels"); }
static int softmaxWidth(void) { return softmax(2, H, W, C, "softmax-width"); }
static int softmaxLong(void) { return softmax(3, 4, 5, 1000, "softmax-1000"); }

static int reduce(int kind, NSArray<NSNumber *> *axes, const char *name) {
	const size_t n = (size_t)H * W * C;
	float *in = randoms(n, 5, -2, 3);
	const bool rh = [axes containsObject:@1], rw = [axes containsObject:@2], rc = [axes containsObject:@3];
	const int oh = rh ? 1 : H, ow = rw ? 1 : W, oc = rc ? 1 : C;
	const size_t on = (size_t)oh * ow * oc;
	float *want = malloc(on * 4);
	size_t *count = calloc(on, sizeof *count);
	for (size_t i = 0; i < on; i++) want[i] = kind == 2 ? -INFINITY : kind == 3 ? INFINITY : kind == 4 ? 1 : 0;
	for (int y = 0; y < H; y++) for (int xx = 0; xx < W; xx++) for (int c = 0; c < C; c++) {
		const size_t o = ((size_t)(rh ? 0 : y) * ow + (rw ? 0 : xx)) * oc + (rc ? 0 : c);
		float v = in[((size_t)y * W + xx) * C + c];
		if (kind == 4) v = 1 + v / 4096;
		if (kind == 2) want[o] = fmaxf(want[o], v); else if (kind == 3) want[o] = fminf(want[o], v); else if (kind == 4) want[o] *= v; else want[o] += v;
		count[o]++;
	}
	if (kind == 1) for (size_t i = 0; i < on; i++) want[i] /= count[i];
	if (kind == 4) for (size_t i = 0; i < n; i++) in[i] = 1 + in[i] / 4096;
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *x = [g placeholderWithShape:shape4(1, H, W, C) dataType:type() name:nil];
	MPSGraphTensor *y = kind == 0 ? [g reductionSumWithTensor:x axes:axes name:nil] : kind == 1 ? [g meanOfTensor:x axes:axes name:nil]
		: kind == 2 ? [g reductionMaximumWithTensor:x axes:axes name:nil] : kind == 3 ? [g reductionMinimumWithTensor:x axes:axes name:nil]
		: [g reductionProductWithTensor:x axis:axes[0].intValue name:nil];
	return check(name, g, @{x : data(in, shape4(1, H, W, C))}, y, want, on, 3e-4f);
}
static int sumChannels(void) { return reduce(0, @[ @3 ], "sum-channels"); }
static int meanSpatial(void) { return reduce(1, @[ @1, @2 ], "mean-spatial"); }
static int maxChannels(void) { return reduce(2, @[ @3 ], "max-channels"); }
static int minSpatial(void) { return reduce(3, @[ @1, @2 ], "min-spatial"); }
static int sumAll(void) { return reduce(0, @[ @1, @2, @3 ], "sum-all"); }
static int productChannels(void) { return reduce(4, @[ @3 ], "product-channels"); }

static int argmax(void) {
	const size_t n = (size_t)H * W * C, on = (size_t)H * W;
	float *in = randoms(n, 9, -2, 3), *want = malloc(on * 4);
	for (size_t o = 0; o < on; o++) { int best = 0; for (int c = 1; c < C; c++) if (in[o * C + c] > in[o * C + best]) best = c; want[o] = best; }
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *x = [g placeholderWithShape:shape4(1, H, W, C) dataType:type() name:nil];
	MPSGraphTensor *y = [g castTensor:[g reductionArgMaximumWithTensor:x axis:3 name:nil] toType:type() name:nil];
	return check("argmax", g, @{x : data(in, shape4(1, H, W, C))}, y, want, on, 0);
}

static int matmul(int m, int k, int n, int batch, const char *name) {
	const size_t na = (size_t)batch * m * k, nb = (size_t)batch * k * n, no = (size_t)batch * m * n;
	float *a = randoms(na, 11, -1, 1), *b = randoms(nb, 13, -1, 1), *want = calloc(no, 4);
	for (int t = 0; t < batch; t++) for (int i = 0; i < m; i++) for (int p = 0; p < k; p++) for (int j = 0; j < n; j++)
		want[((size_t)t * m + i) * n + j] += a[((size_t)t * m + i) * k + p] * b[((size_t)t * k + p) * n + j];
	MPSGraph *g = [MPSGraph new];
	MPSShape *sa = @[ @(batch), @(m), @(k) ], *sb = @[ @(batch), @(k), @(n) ];
	MPSGraphTensor *x = [g placeholderWithShape:sa dataType:type() name:nil], *y = [g placeholderWithShape:sb dataType:type() name:nil];
	return check(name, g, @{x : data(a, sa), y : data(b, sb)}, [g matrixMultiplicationWithPrimaryTensor:x secondaryTensor:y name:nil], want, no, 3e-4f * sqrtf(k) / 4);
}
static int matmulSmall(void) { return matmul(31, 17, 23, 3, "matmul-small"); }
static int matmulLarge(void) { return matmul(256, 384, 192, 2, "matmul-large"); }
static int matvec(void) { return matmul(1, 512, 300, 1, "vector-matrix"); }

static int pool(bool max, const char *name) {
	const int oh = H / 2, ow = W / 2;
	const size_t n = (size_t)H * W * C, no = (size_t)oh * ow * C;
	float *in = randoms(n, 17, -2, 3), *want = malloc(no * 4);
	for (int y = 0; y < oh; y++) for (int x = 0; x < ow; x++) for (int c = 0; c < C; c++) {
		float v = max ? -INFINITY : 0;
		for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) { const float s = in[((size_t)(y * 2 + j) * W + x * 2 + i) * C + c]; v = max ? fmaxf(v, s) : v + s / 4; }
		want[((size_t)y * ow + x) * C + c] = v;
	}
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *t = [g placeholderWithShape:shape4(1, H, W, C) dataType:type() name:nil];
	MPSGraphPooling2DOpDescriptor *d = [MPSGraphPooling2DOpDescriptor descriptorWithKernelWidth:2 kernelHeight:2 strideInX:2 strideInY:2
		paddingStyle:MPSGraphPaddingStyleTF_VALID dataLayout:MPSGraphTensorNamedDataLayoutNHWC];
	MPSGraphTensor *o = max ? [g maxPooling2DWithSourceTensor:t descriptor:d name:nil] : [g avgPooling2DWithSourceTensor:t descriptor:d name:nil];
	return check(name, g, @{t : data(in, shape4(1, H, W, C))}, o, want, no, 2e-4f);
}
static int maxpool(void) { return pool(true, "max-pool"); }
static int avgpool(void) { return pool(false, "average-pool"); }

static int resize(bool linear, const char *name) {
	const int oh = H * 2, ow = W * 2;
	const size_t n = (size_t)H * W * C, no = (size_t)oh * ow * C;
	float *in = randoms(n, 19, -2, 3), *want = malloc(no * 4);
	for (int y = 0; y < oh; y++) for (int x = 0; x < ow; x++) for (int c = 0; c < C; c++) {
		float v;
		if (linear) {   // half-pixel centres
			const float sy = fminf(fmaxf((y + .5f) / 2 - .5f, 0), H - 1), sx = fminf(fmaxf((x + .5f) / 2 - .5f, 0), W - 1);
			const int y0 = sy, x0 = sx, y1 = MIN(y0 + 1, H - 1), x1 = MIN(x0 + 1, W - 1);
			const float fy = sy - y0, fx = sx - x0;
#define S(a, b) in[((size_t)(a) * W + (b)) * C + c]
			v = (S(y0, x0) * (1 - fx) + S(y0, x1) * fx) * (1 - fy) + (S(y1, x0) * (1 - fx) + S(y1, x1) * fx) * fy;
		} else {
			v = S(MIN((y + 1) / 2, H - 1), MIN((x + 1) / 2, W - 1));
#undef S
		}
		want[((size_t)y * ow + x) * C + c] = v;
	}
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *t = [g placeholderWithShape:shape4(1, H, W, C) dataType:type() name:nil];
	MPSGraphTensor *o = [g resizeTensor:t size:@[ @(oh), @(ow) ] mode:linear ? MPSGraphResizeBilinear : MPSGraphResizeNearest
		centerResult:linear alignCorners:NO layout:MPSGraphTensorNamedDataLayoutNHWC name:nil];
	return check(name, g, @{t : data(in, shape4(1, H, W, C))}, o, want, no, 3e-4f);
}
static int resizeBilinear(void) { return resize(true, "resize-bilinear"); }
static int resizeNearest(void) { return resize(false, "resize-nearest"); }

static int shapes(void) {   // transpose to N C H W, join with itself along channels, reshape
	const size_t n = (size_t)H * W * C, no = n * 2;
	float *in = randoms(n, 23, -2, 3), *want = malloc(no * 4);
	for (int c = 0; c < C; c++) for (int y = 0; y < H; y++) for (int x = 0; x < W; x++)
		want[((size_t)c * H + y) * W + x] = want[((size_t)(c + C) * H + y) * W + x] = in[((size_t)y * W + x) * C + c];
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *t = [g placeholderWithShape:shape4(1, H, W, C) dataType:type() name:nil];
	MPSGraphTensor *p = [g transposeTensor:[g transposeTensor:t dimension:3 withDimension:2 name:nil] dimension:2 withDimension:1 name:nil];
	MPSGraphTensor *o = [g reshapeTensor:[g concatTensors:@[ p, p ] dimension:1 name:nil] withShape:@[ @(2 * C), @(H * W) ] name:nil];
	return check("transpose-concat", g, @{t : data(in, shape4(1, H, W, C))}, o, want, no, 0);
}

static int unary(void) {   // relu, sigmoid, gelu-like erf, sqrt, exp, divide: one stitched elementwise chain
	const size_t n = (size_t)H * W * C;
	float *in = randoms(n, 29, -3, 3), *want = malloc(n * 4);
	for (size_t i = 0; i < n; i++) {
		const float s = 1 / (1 + expf(-in[i])), r = fmaxf(in[i], 0), e = .5f * in[i] * (1 + erff(in[i] / sqrtf(2)));
		want[i] = sqrtf(r + 1) * s + e / (1 + expf(-r));
	}
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *t = [g placeholderWithShape:shape4(1, H, W, C) dataType:type() name:nil];
	MPSGraphTensor *one = [g constantWithScalar:1 dataType:type()], *r = [g reLUWithTensor:t name:nil];
	MPSGraphTensor *e = [g multiplicationWithPrimaryTensor:[g multiplicationWithPrimaryTensor:t secondaryTensor:[g constantWithScalar:.5 dataType:type()] name:nil]
		secondaryTensor:[g additionWithPrimaryTensor:one secondaryTensor:[g erfWithTensor:[g multiplicationWithPrimaryTensor:t secondaryTensor:[g constantWithScalar:M_SQRT1_2 dataType:type()] name:nil] name:nil] name:nil] name:nil];
	MPSGraphTensor *a = [g multiplicationWithPrimaryTensor:[g squareRootWithTensor:[g additionWithPrimaryTensor:r secondaryTensor:one name:nil] name:nil]
		secondaryTensor:[g sigmoidWithTensor:t name:nil] name:nil];
	MPSGraphTensor *b = [g divisionWithPrimaryTensor:e secondaryTensor:[g additionWithPrimaryTensor:one secondaryTensor:[g exponentWithTensor:[g negativeWithTensor:r name:nil] name:nil] name:nil] name:nil];
	return check("elementwise", g, @{t : data(in, shape4(1, H, W, C))}, [g additionWithPrimaryTensor:a secondaryTensor:b name:nil], want, n, 5e-4f);
}

static int layernorm(void) {   // mean and variance over channels, then the normalisation
	const size_t n = (size_t)H * W * C;
	float *in = randoms(n, 31, -2, 3), *want = malloc(n * 4);
	for (size_t o = 0; o < n; o += C) {
		float mean = 0, var = 0;
		for (int c = 0; c < C; c++) mean += in[o + c] / C;
		for (int c = 0; c < C; c++) var += (in[o + c] - mean) * (in[o + c] - mean) / C;
		for (int c = 0; c < C; c++) want[o + c] = (in[o + c] - mean) / sqrtf(var + 1e-3f);
	}
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *t = [g placeholderWithShape:shape4(1, H, W, C) dataType:type() name:nil];
	MPSGraphTensor *mean = [g meanOfTensor:t axes:@[ @3 ] name:nil], *var = [g varianceOfTensor:t meanTensor:mean axes:@[ @3 ] name:nil];
	MPSGraphTensor *o = [g normalizationWithTensor:t meanTensor:mean varianceTensor:var gammaTensor:nil betaTensor:nil epsilon:1e-3f name:nil];
	return check("layer-norm", g, @{t : data(in, shape4(1, H, W, C))}, o, want, n, 1e-3f);
}

static int transposedConv(void) {   // 2x2 stride 2, no padding
	const int co = 12, oh = H * 2, ow = W * 2;
	const size_t n = (size_t)H * W * C, nw = 4 * (size_t)co * C, no = (size_t)oh * ow * co;
	float *in = randoms(n, 37, -1, 1), *wt = randoms(nw, 41, -.3f, .3f), *want = calloc(no, 4);
	for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) for (int o = 0; o < co; o++) for (int c = 0; c < C; c++)
		want[((size_t)(y * 2 + j) * ow + x * 2 + i) * co + o] += in[((size_t)y * W + x) * C + c] * wt[(((size_t)j * 2 + i) * co + o) * C + c];
	MPSGraph *g = [MPSGraph new];
	MPSGraphTensor *t = [g placeholderWithShape:shape4(1, H, W, C) dataType:type() name:nil];
	MPSGraphTensor *w = [g constantWithData:pack(wt, nw) shape:shape4(2, 2, co, C) dataType:type()];
	MPSGraphConvolution2DOpDescriptor *d = [MPSGraphConvolution2DOpDescriptor descriptorWithStrideInX:2 strideInY:2 dilationRateInX:1 dilationRateInY:1
		groups:1 paddingStyle:MPSGraphPaddingStyleTF_VALID dataLayout:MPSGraphTensorNamedDataLayoutNHWC weightsLayout:MPSGraphTensorNamedDataLayoutHWIO];
	// as the gradient of a convolution from `want`'s shape to the input's
	MPSGraphTensor *o = [g convolutionTranspose2DWithSourceTensor:t weightsTensor:w outputShape:shape4(1, oh, ow, co) descriptor:d name:nil];
	return check("transposed-conv", g, @{t : data(in, shape4(1, H, W, C))}, o, want, no, 1e-3f);
}

static const struct { const char *name; int (*run)(void); } cases[] = {
	{"softmax-channels", softmaxChannels}, {"softmax-width", softmaxWidth}, {"softmax-1000", softmaxLong},
	{"sum-channels", sumChannels}, {"mean-spatial", meanSpatial}, {"max-channels", maxChannels}, {"min-spatial", minSpatial},
	{"sum-all", sumAll}, {"product-channels", productChannels}, {"argmax", argmax},
	{"matmul-small", matmulSmall}, {"matmul-large", matmulLarge}, {"vector-matrix", matvec},
	{"max-pool", maxpool}, {"average-pool", avgpool}, {"resize-bilinear", resizeBilinear}, {"resize-nearest", resizeNearest},
	{"transpose-concat", shapes}, {"elementwise", unary}, {"layer-norm", layernorm}, {"transposed-conv", transposedConv},
};

int main(int argc, char **argv) {
	@autoreleasepool {
		setvbuf(stdout, NULL, _IONBF, 0);
		device = openDevice();
		if (!device) { printf("FAIL no Metal device\n"); return 1; }
		queue = [device newCommandQueue];
		const size_t count = sizeof cases / sizeof *cases;
		if (argc > 1 && !strcmp(argv[1], "list")) {
			for (size_t i = 0; i < count; i++) printf("%s\n", cases[i].name);
			return 0;
		}
		int failed = 0, ran = 0;
		for (half = 0; half < 2; half++)
			for (size_t i = 0; i < count; i++)
				if (argc < 2 || (!strcmp(argv[1], cases[i].name) && (argc < 3 || half == atoi(argv[2])))) {
					@autoreleasepool { failed += cases[i].run(); ran++; }
				}
		printf("%d of %d cases failed\n", failed, ran);
		return failed != 0;
	}
}
