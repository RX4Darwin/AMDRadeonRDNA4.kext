// Buffers over the kext's largest (256 MiB), which the driver builds from pieces at GPU addresses that follow one another: new they are
// zero, every word goes through a kernel, also bound past the first piece, blits and fills cross the joins, also beside holes in the
// process's GPU addresses that do not hold them, with other buffers made and freed beside them and from several threads at once. Over
// 2 GiB, or more than 4 GiB of them at once, is refused, and their memory goes with them. A texture whose memory is that large, and
// newBufferWithBytesNoCopy: of that much (never a copy). Checked on the card.
//
//   clang -fobjc-arc -O2 test/large-buffer-probe.m -framework Foundation -framework Metal -framework IOKit -o /tmp/large-buffer-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/large-buffer-probe
// RDNA4_TEST_DRIVER names the driver executable to load by path (the bundle's air2amdgpu in Contents/Helpers is its translator);
// without it the probe runs on Metal's default device. It holds up to about 4 GB of wired memory: run one at a time, with nothing else
// large on the card. It stops at the first command buffer that fails, so as not to go on into a queue that is stuck.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>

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
static id<MTLComputePipelineState> mix, texels;
static int failed;
static const NSUInteger kAsked = 573723936;   // Geekbench 7's

static void check(bool ok, NSString *what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what.UTF8String);
	fflush(stdout);
	failed += !ok;
}

static id<MTLBuffer> shared(NSUInteger length) { return [device newBufferWithLength:length options:MTLResourceStorageModeShared]; }
static id<MTLBuffer> managed(NSUInteger length) { return [device newBufferWithLength:length options:MTLResourceStorageModeManaged]; }

static double footprintMB(void)
{
	task_vm_info_data_t info;
	mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
	return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) ? -1 : info.phys_footprint / 1e6;
}

static void finish(id<MTLCommandBuffer> cb)
{
	[cb commit];
	[cb waitUntilCompleted];
	if (cb.status != MTLCommandBufferStatusCompleted) {
		printf("FAIL a command buffer ended with status %lu (%s): stopping\n", (unsigned long)cb.status, cb.error.localizedDescription.UTF8String);
		exit(1);
	}
}

// b[i] = (a[i] ^ 0x5a5a5a5a) + i over `words` words from the two offsets, then checked word by word. Nothing is dispatched without both
// buffers.
static bool through(id<MTLBuffer> a, NSUInteger aAt, id<MTLBuffer> b, NSUInteger bAt, NSUInteger words, uint32_t salt)
{
	if (!a || !b)
		return false;
	uint32_t *in = (uint32_t *)((uint8_t *)a.contents + aAt), *out = (uint32_t *)((uint8_t *)b.contents + bAt);
	for (NSUInteger i = 0; i < words; i++)
		in[i] = (uint32_t)i * 2654435761u + salt;
	if (a.storageMode == MTLStorageModeManaged)
		[a didModifyRange:NSMakeRange(aAt, words * 4)];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
	[e setComputePipelineState:mix];
	[e setBuffer:a offset:aAt atIndex:0];
	[e setBuffer:b offset:bAt atIndex:1];
	[e dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
	[e endEncoding];
	if (b.storageMode == MTLStorageModeManaged) {
		id<MTLBlitCommandEncoder> s = [cb blitCommandEncoder];
		[s synchronizeResource:b];
		[s endEncoding];
	}
	finish(cb);
	NSUInteger bad = 0, first = 0;
	for (NSUInteger i = 0; i < words; i++)
		if (out[i] != (in[i] ^ 0x5a5a5a5au) + (uint32_t)i) {
			if (!bad)
				first = i;
			bad++;
		}
	if (bad)
		printf("     %lu of %lu words wrong, first at word %lu: 0x%08x\n", (unsigned long)bad, (unsigned long)words, (unsigned long)first, out[first]);
	return !bad;
}

static bool allZero(id<MTLBuffer> b)
{
	const uint64_t *p = (const uint64_t *)b.contents;
	for (NSUInteger i = 0; i < b.length / 8; i++)
		if (p[i])
			return false;
	return true;
}

// two buffers of Geekbench's size: zero, through a kernel, and blits and fills across the pieces' joins
static bool basics(void)
{
	id<MTLBuffer> a = managed(kAsked), b = managed(kAsked), small = shared(16 << 20);
	check(a && b && a.length == kAsked && a.allocatedSize >= kAsked, @"two managed buffers of 573723936 bytes");
	if (!a || !b || !small)
		return false;
	printf("     GPU addresses 0x%llx and 0x%llx\n", a.gpuAddress, b.gpuAddress);
	check(allZero(a) && allZero(b), @"new, they are zero");
	check(through(a, 0, b, 0, kAsked / 4, 1), @"every word through a kernel");
	check(through(a, 400000000, b, 123456 * 4, (kAsked - 400000000) / 4, 2), @"bound at offsets past the first pieces");

	const NSUInteger third = (kAsked / 3) & ~4095ul;
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> s = [cb blitCommandEncoder];
	[s copyFromBuffer:a sourceOffset:third - (4 << 20) toBuffer:small destinationOffset:0 size:8 << 20];
	[s copyFromBuffer:a sourceOffset:2 * third - (4 << 20) toBuffer:small destinationOffset:8 << 20 size:8 << 20];
	[s copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:kAsked];
	[s synchronizeResource:b];
	[s endEncoding];
	finish(cb);
	check(!memcmp(small.contents, (uint8_t *)a.contents + third - (4 << 20), 8 << 20) &&
	      !memcmp((uint8_t *)small.contents + (8 << 20), (uint8_t *)a.contents + 2 * third - (4 << 20), 8 << 20),
	      @"blits from across the joins");
	check(!memcmp(a.contents, b.contents, kAsked), @"a blit of the whole buffer");

	cb = [queue commandBuffer];
	s = [cb blitCommandEncoder];
	[s fillBuffer:b range:NSMakeRange(third - 1000, third + 2000) value:0x77];
	[s synchronizeResource:b];
	[s endEncoding];
	finish(cb);
	const uint8_t *p = (const uint8_t *)b.contents, *q = (const uint8_t *)a.contents;
	bool ok = p[third - 1001] == q[third - 1001] && p[2 * third + 1000] == q[2 * third + 1000];
	for (NSUInteger i = third - 1000; ok && i < 2 * third + 1000; i++)
		ok = p[i] == 0x77;
	check(ok, @"a fill across both joins");
	return true;
}

static void fromBytes(void)
{
	NSMutableData *data = [NSMutableData dataWithLength:300 << 20];
	uint32_t *w = (uint32_t *)data.mutableBytes;
	for (NSUInteger i = 0; i < data.length / 4; i++)
		w[i] = (uint32_t)i * 40503u + 7;
	id<MTLBuffer> made = [device newBufferWithBytes:data.bytes length:data.length options:MTLResourceStorageModeShared];
	id<MTLBuffer> back = shared(data.length);
	if (made && back) {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLBlitCommandEncoder> s = [cb blitCommandEncoder];
		[s copyFromBuffer:made sourceOffset:0 toBuffer:back destinationOffset:0 size:data.length];
		[s endEncoding];
		finish(cb);
	}
	check(made && back && !memcmp(back.contents, data.bytes, data.length), @"newBufferWithBytes: of 300 MiB, read back by the GPU");
}

// holes in the GPU addresses that hold one piece or two, but not all three
static void holes(void)
{
	NSMutableArray<id<MTLBuffer>> *keep = [NSMutableArray array];
	@autoreleasepool {
		NSMutableArray *gone = [NSMutableArray array];
		const NSUInteger sizes[] = { 200 << 20, 195 << 20, 195 << 20, 250 << 20 };
		const int follows[] = { 1, 0, 1, 1 };   // whether a kept buffer follows
		for (int i = 0; i < 4; i++) {
			[gone addObject:shared(sizes[i])];
			if (follows[i])
				[keep addObject:shared(1 << 20)];
		}
	}
	id<MTLBuffer> a = managed(kAsked), b = managed(kAsked);
	check(a && b, @"large buffers beside holes that do not hold them");
	if (!a || !b)
		return;
	printf("     GPU addresses 0x%llx and 0x%llx\n", a.gpuAddress, b.gpuAddress);
	check(through(a, 0, b, 0, kAsked / 4, 3), @"every word through a kernel there");
	bool apart = true;
	for (id<MTLBuffer> k in keep)
		for (id<MTLBuffer> big in @[ a, b ])
			apart = apart && (k.gpuAddress + k.length <= big.gpuAddress || big.gpuAddress + big.length <= k.gpuAddress);
	check(apart, @"overlapping none of the buffers kept");
}

// One hole of a third of the buffer, rounded down to 64 KiB: none of three equal pieces fits it, but a last piece smaller than the
// others would, and would be put there every time.
static void lastPieceHole(void)
{
	const NSUInteger third = (kAsked / 3) & ~0xfffful;
	NSMutableArray *keep = [NSMutableArray array];
	bool behind = false;
	@autoreleasepool {
		id<MTLBuffer> gap = shared(third);
		const uint64_t after = gap.gpuAddress + third;
		for (int i = 0; gap && i < 256 && !behind; i++) {   // small ones until one lands right behind it
			id<MTLBuffer> k = shared(1 << 20);
			if (!k)
				break;
			[keep addObject:k];
			behind = k.gpuAddress == after;
		}
	}
	check(behind, @"a hole of a third of the buffer set up");
	id<MTLBuffer> a = managed(kAsked), out = shared(64 << 20);
	check(a && through(a, kAsked - (32 << 20), out, 0, (32 << 20) / 4, 5), @"a large buffer beside it, its end through a kernel");
}

static void churn(void)
{
	static atomic_bool stop;
	static atomic_int churned;
	dispatch_group_t group = dispatch_group_create();
	for (int t = 0; t < 3; t++)
		dispatch_group_async(group, dispatch_get_global_queue(0, 0), ^{
			NSMutableArray *ring = [NSMutableArray array];
			uint32_t r = 12345 + t;
			while (!stop) @autoreleasepool {
				r = r * 1103515245u + 12345;
				id<MTLBuffer> x = shared(4096 + (r >> 8) % (24 << 20));
				if (x)
					[ring addObject:x];
				if (ring.count > 8)
					[ring removeObjectAtIndex:(r >> 3) % ring.count];
				churned++;
			}
		});
	bool ok = true;
	for (int i = 0; ok && i < 8; i++) @autoreleasepool {
		id<MTLBuffer> a = managed(kAsked), out = shared(64 << 20);
		ok = through(a, kAsked / 3 - (30 << 20), out, 0, (60 << 20) / 4, 100 + i) &&
		     through(a, 2 * (kAsked / 3) - (30 << 20), out, 0, (60 << 20) / 4, 200 + i);
	}
	stop = true;
	dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
	check(ok, [NSString stringWithFormat:@"8 large buffers with %d others made and freed beside them", atomic_load(&churned)]);
}

static void threads(void)
{
	static atomic_int refused, wrong;
	dispatch_group_t group = dispatch_group_create();
	for (int t = 0; t < 3; t++)
		dispatch_group_async(group, dispatch_get_global_queue(0, 0), ^{
			for (int i = 0; i < 10; i++) @autoreleasepool {
				id<MTLBuffer> a = shared(300 << 20), out = shared(16 << 20);
				if (!a || !out)
					refused++;
				else if (!through(a, (150 << 20) - (8 << 20), out, 0, (16 << 20) / 4, 1000 * t + i))
					wrong++;
			}
		});
	dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
	check(!refused && !wrong, [NSString stringWithFormat:@"30 buffers of 300 MiB from 3 threads at once (%d refused, %d wrong)",
	                                                     atomic_load(&refused), atomic_load(&wrong)]);
}

static void repeated(void)
{
	bool ok = true;
	const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
	int n = 0;
	for (; ok && n < 40; n++) @autoreleasepool {
		id<MTLBuffer> a = managed(kAsked);
		ok = a != nil;
		if (ok)
			((uint32_t *)a.contents)[kAsked / 4 - 1] = n;
	}
	check(ok, [NSString stringWithFormat:@"made and freed %d times (%.0f ms each)", n, (CFAbsoluteTimeGetCurrent() - t0) * 1000 / n]);
}

static void limits(void)
{
	check(shared((2ull << 30) + 4096) == nil, @"over 2 GiB: refused");
	NSMutableArray *held = [NSMutableArray array];
	for (int i = 0; i < 12; i++) {
		id<MTLBuffer> a = managed(kAsked);
		if (!a)
			break;
		[held addObject:a];
	}
	check(held.count >= 3 && held.count <= 7, [NSString stringWithFormat:@"%lu held at once, then refused", (unsigned long)held.count]);
}

// a texture of 320 MiB in host memory, every texel read by a kernel
static void largeTexture(void)
{
	const NSUInteger w = 8192, h = 10240;
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
	d.storageMode = MTLStorageModeShared;
	d.usage = MTLTextureUsageShaderRead;
	id<MTLTexture> t = [device newTextureWithDescriptor:d];
	id<MTLBuffer> out = shared(w * h * 4);
	bool ok = t && out;
	if (ok) {
		NSMutableData *data = [NSMutableData dataWithLength:w * h * 4];
		uint32_t *p = (uint32_t *)data.mutableBytes;
		for (NSUInteger i = 0; i < w * h; i++)
			p[i] = (uint32_t)i * 2654435761u;
		[t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:p bytesPerRow:w * 4];
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
		[e setComputePipelineState:texels];
		[e setTexture:t atIndex:0];
		[e setBuffer:out offset:0 atIndex:0];
		[e dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
		[e endEncoding];
		finish(cb);
		ok = !memcmp(out.contents, p, w * h * 4);
	}
	check(ok, @"an 8192x10240 texture, every texel read by a kernel");
}

// newBufferWithBytesNoCopy: promises the caller's memory itself, which the GPU may write: a copy in its place would lose the writes
static void noCopy(void)
{
	const vm_size_t length = 300 << 20;
	vm_address_t memory = 0;
	if (vm_allocate(mach_task_self(), &memory, length, VM_FLAGS_ANYWHERE)) {
		check(false, @"memory for the caller");
		return;
	}
	@autoreleasepool {
		id<MTLBuffer> b = [device newBufferWithBytesNoCopy:(void *)memory length:length options:MTLResourceStorageModeShared deallocator:nil];
		check(!b || b.contents == (void *)memory,
		      [NSString stringWithFormat:@"newBufferWithBytesNoCopy: of 300 MiB: the caller's memory or nothing (%s)", b ? "a buffer" : "nil"]);
	}
	vm_deallocate(mach_task_self(), memory, length);
}

static id<MTLComputePipelineState> pipeline(id<MTLLibrary> library, NSString *name)
{
	NSError *error = nil;
	id<MTLFunction> f = [library newFunctionWithName:name];
	id<MTLComputePipelineState> p = f ? [device newComputePipelineStateWithFunction:f error:&error] : nil;
	if (!p)
		printf("FAIL pipeline %s: %s\n", name.UTF8String, error.localizedDescription.UTF8String);
	return p;
}

int main(void)
{
	@autoreleasepool {
		device = openDevice();
		if (!device) {
			printf("FAIL no Metal device\n");
			return 1;
		}
		queue = [device newCommandQueue];
		NSError *error = nil;
		id<MTLLibrary> library = [device newLibraryWithSource:
			@"#include <metal_stdlib>\nusing namespace metal;\n"
			 "kernel void mix_(device const uint *a [[buffer(0)]], device uint *b [[buffer(1)]], uint i [[thread_position_in_grid]])\n"
			 "{ b[i] = (a[i] ^ 0x5a5a5a5au) + i; }\n"
			 "kernel void texels(texture2d<float> t [[texture(0)]], device uint *o [[buffer(0)]], uint2 at [[thread_position_in_grid]])\n"
			 "{ uint4 c = uint4(t.read(at) * 255.0f + 0.5f); o[at.y * t.get_width() + at.x] = c.x | c.y << 8 | c.z << 16 | c.w << 24; }\n"
			options:nil error:&error];
		mix = library ? pipeline(library, @"mix_") : nil;
		texels = library ? pipeline(library, @"texels") : nil;
		if (!mix || !texels) {
			printf("FAIL library: %s\n", error.localizedDescription.UTF8String);
			return 1;
		}
		printf("     device: %s, maxBufferLength %lu\n", device.name.UTF8String, (unsigned long)device.maxBufferLength);
		const double start = footprintMB();

		@autoreleasepool {
			if (!basics()) {
				printf("%d failed (the rest not run)\n", failed);
				return 1;
			}
		}
		@autoreleasepool { fromBytes(); }
		@autoreleasepool { holes(); }
		@autoreleasepool { lastPieceHole(); }
		@autoreleasepool { churn(); }
		@autoreleasepool { threads(); }
		@autoreleasepool { repeated(); }
		@autoreleasepool { limits(); }
		@autoreleasepool {
			id<MTLBuffer> a = managed(kAsked), b = managed(kAsked);
			check(through(a, 0, b, 0, kAsked / 4, 4), @"and working again after that");
		}
		@autoreleasepool { largeTexture(); }
		@autoreleasepool { noCopy(); }
		sleep(3);
		const double now = footprintMB();
		check(now < start + 400, [NSString stringWithFormat:@"memory returned (%.0f MB at the start, %.0f now)", start, now]);
		printf("%d failed\n", failed);
		return failed != 0;
	}
}
