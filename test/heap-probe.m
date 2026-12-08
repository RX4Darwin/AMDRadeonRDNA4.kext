// A heap's buffers as pieces of its own memory (MPS's temporaries, which it makes aliasable while the objects live on): no two buffers
// still in use overlap, what each holds stays put, usedSize counts the buffers in use, memory given back is used again, also by compute
// work encoded after the work that used it, a heap over the kext's largest buffer is filled in chunks, a buffer it has no room for gets
// memory of its own, and a heap's memory goes with it. Checked on the card.
//
//   clang -fobjc-arc -O2 test/heap-probe.m -framework Foundation -framework Metal -framework IOKit -o /tmp/heap-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/heap-probe
// RDNA4_TEST_DRIVER names the driver executable to load by path (the bundle's air2amdgpu in Contents/Helpers is its translator);
// without it the probe runs on Metal's default device. With RDNA4_HEAPS=0 the driver gives every buffer memory of its own again, and the
// cases that look for a heap's own memory fail. It takes up to about 1.5 GB of memory.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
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

static int failed;
static void check(int ok, NSString *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what.UTF8String); failed += !ok; }

static id<MTLHeap> heapOf(id<MTLDevice> device, NSUInteger size)
{
	MTLHeapDescriptor *d = [MTLHeapDescriptor new];
	d.size = size;
	d.storageMode = MTLStorageModeShared;
	return [device newHeapWithDescriptor:d];
}

static void fill(id<MTLBuffer> b, uint32_t seed)
{
	uint32_t *p = b.contents;
	for (NSUInteger i = 0; i < b.length / 4; i++)
		p[i] = seed + (uint32_t)i;
}

static int holds(id<MTLBuffer> b, uint32_t seed)
{
	const uint32_t *p = b.contents;
	for (NSUInteger i = 0; i < b.length / 4; i++)
		if (p[i] != seed + (uint32_t)i)
			return 0;
	return 1;
}

// buffers made, made aliasable and let go in a random order
static void randomOrder(id<MTLDevice> device)
{
	id<MTLHeap> heap = heapOf(device, 96 << 20);
	NSMutableArray<id<MTLBuffer>> *live = [NSMutableArray array], *gone = [NSMutableArray array];
	NSMutableArray<NSNumber *> *seeds = [NSMutableArray array];
	int overlaps = 0, spoiled = 0, inside = 0, outside = 0, wrongUse = 0;
	srandom(1);
	for (int i = 0; i < 4000; i++) {
		@autoreleasepool {
			if (live.count < 4 || (random() % 100 < 52 && live.count < 60)) {
				const NSUInteger length = 4 + 4 * (random() % (random() % 8 ? 20000 : 600000));
				id<MTLBuffer> b = [heap newBufferWithLength:length options:MTLResourceStorageModeShared];
				if (!b || b.length != length) {
					check(0, @"a buffer of the heap's");
					return;
				}
				if (b.heap)
					inside++;
				else
					outside++;
				for (id<MTLBuffer> o in live)
					overlaps += b.gpuAddress < o.gpuAddress + o.length && o.gpuAddress < b.gpuAddress + length;
				fill(b, i * 7919);
				[live addObject:b];
				[seeds addObject:@(i * 7919)];
			} else {
				const NSUInteger at = random() % live.count;
				spoiled += !holds(live[at], seeds[at].unsignedIntValue);
				if (random() % 2) {
					[live[at] makeAliasable];
					[gone addObject:live[at]];   // (the object lives on, as in an autorelease pool)
				}
				[live removeObjectAtIndex:at];
				[seeds removeObjectAtIndex:at];
			}
		}
		if (i % 200 == 199) {
			@autoreleasepool {
				NSUInteger pages = 0;
				for (id<MTLBuffer> b in live)
					if (b.heap)
						pages += (b.length + 4095) & ~(NSUInteger)4095;
				wrongUse += heap.usedSize != pages;
			}
		}
	}
	@autoreleasepool {
		for (NSUInteger at = 0; at < live.count; at++)
			spoiled += !holds(live[at], seeds[at].unsignedIntValue);
	}
	check(!overlaps && !spoiled, [NSString stringWithFormat:@"4000 steps: %d buffers in the heap, %d beside it, %d overlaps, %d spoiled",
	                                                        inside, outside, overlaps, spoiled]);
	check(inside > 100 && !wrongUse, [NSString stringWithFormat:@"usedSize counts the buffers in use (%d of 20 times wrong)", wrongUse]);
	@autoreleasepool {
		[live removeAllObjects];
	}
	check(heap.usedSize == 0 && [heap maxAvailableSizeWithAlignment:4096] >= 32 << 20,
	      [NSString stringWithFormat:@"emptied: %lu used, %lu in one piece", heap.usedSize, [heap maxAvailableSizeWithAlignment:4096]]);
}

// MPS's way: given back at once, every object kept
static void givenBackAndKept(id<MTLDevice> device, double before)
{
	id<MTLHeap> heap = heapOf(device, 32 << 20);
	NSMutableArray<id<MTLBuffer>> *kept = [NSMutableArray array];
	double most = 0;
	for (int i = 0; i < 2000 && most < 500; i++) {   // (500 MB: not the heap's memory, stop well before the process's limit)
		id<MTLBuffer> b = [heap newBufferWithLength:8 << 20 options:MTLResourceStorageModeShared];
		if (!b)
			break;
		[kept addObject:b];
		[b makeAliasable];
		most = MAX(most, device.currentAllocatedSize / 1e6 - before);
	}
	check(kept.count == 2000 && most < 250,
	      [NSString stringWithFormat:@"%lu of 2000 buffers of 8 MB given back and kept: at most %.0f MB more allocated", kept.count, most]);
	check(kept.count > 1 && kept.firstObject.isAliasable && kept.firstObject.heap == heap &&
	          kept.firstObject.gpuAddress == kept.lastObject.gpuAddress,
	      @"they were the same memory");
}

// the card: work that used a buffer before it was given back, work that uses its memory again after
static void aliasedOnCard(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
	NSError *error = nil;
	id<MTLLibrary> library = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
		"kernel void mark(device uint *t [[buffer(0)]], constant uint &v [[buffer(1)]], uint i [[thread_position_in_grid]]) { t[i] = v + i; }\n"
		"kernel void move(device const uint *s [[buffer(0)]], device uint *d [[buffer(1)]], uint i [[thread_position_in_grid]]) { d[i] = s[i]; }\n"
		options:nil error:&error];
	id<MTLComputePipelineState> mark = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"mark"] error:&error];
	id<MTLComputePipelineState> move = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"move"] error:&error];
	if (!mark || !move) {
		check(0, [NSString stringWithFormat:@"the kernels: %@", error.localizedDescription]);
		return;
	}
	id<MTLHeap> heap = heapOf(device, 8 << 20);
	enum { N = 1 << 19, ROUNDS = 200 };
	NSMutableArray<id<MTLBuffer>> *outs = [NSMutableArray array], *temps = [NSMutableArray array];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	for (uint32_t r = 0; r < ROUNDS; r++) {
		id<MTLBuffer> t = [heap newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
		id<MTLBuffer> out = [device newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
		[temps addObject:t];
		[outs addObject:out];
		id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
		const uint32_t v = r * 1000003;
		[e setComputePipelineState:mark];
		[e setBuffer:t offset:0 atIndex:0];
		[e setBytes:&v length:4 atIndex:1];
		[e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
		[e setComputePipelineState:move];
		[e setBuffer:t offset:0 atIndex:0];
		[e setBuffer:out offset:0 atIndex:1];
		[e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
		[e endEncoding];
		[t makeAliasable];
		if (r % 20 == 19) {
			[cb commit];
			cb = [queue commandBuffer];
		}
	}
	[cb commit];
	[cb waitUntilCompleted];
	int wrong = 0;
	for (uint32_t r = 0; r < ROUNDS; r++)
		wrong += !holds(outs[r], r * 1000003);
	check(cb.status == MTLCommandBufferStatusCompleted && !wrong,
	      [NSString stringWithFormat:@"%d rounds on the card, each through a buffer given back: %d wrong", ROUNDS, wrong]);
	check(temps[0].gpuAddress == temps[ROUNDS - 1].gpuAddress, @"the rounds went through one piece of memory");
}

// a heap larger than the kext's largest buffer, and a buffer with no room left
static void largeHeap(id<MTLDevice> device)
{
	id<MTLHeap> heap = heapOf(device, 600 << 20);
	NSMutableArray<id<MTLBuffer>> *all = [NSMutableArray array];
	int inside = 0, misplaced = 0;
	for (int i = 0; i < 11; i++) {
		id<MTLBuffer> b = [heap newBufferWithLength:60 << 20 options:MTLResourceStorageModeShared];
		if (!b)
			break;
		((uint32_t *)b.contents)[(60 << 18) - 1] = i + 5;
		if (b.heap) {
			inside++;
			misplaced += b.heapOffset + b.length > heap.size;
			for (id<MTLBuffer> o in all)
				misplaced += o.heap && b.heapOffset < o.heapOffset + o.length && o.heapOffset < b.heapOffset + b.length;
		}
		[all addObject:b];
	}
	int good = 0;
	for (int i = 0; i < (int)all.count; i++)
		good += ((uint32_t *)all[i].contents)[(60 << 18) - 1] == i + 5;
	check(all.count == 11 && inside == 10 && good == 11 && !misplaced,
	      [NSString stringWithFormat:@"600 MB heap: %lu buffers of 60 MB, %d of them in it, %d intact, %d heap offsets wrong", all.count,
	                                 inside, good, misplaced]);
}

int main(void)
{
	alarm(150);
	setvbuf(stdout, NULL, _IOLBF, 0);
	@autoreleasepool {
		id<MTLDevice> device = openDevice();
		if (!device) {
			printf("FAIL no Metal device\n");
			return 1;
		}
		id<MTLCommandQueue> queue = [device newCommandQueue];
		const double before = device.currentAllocatedSize / 1e6;

		@autoreleasepool { randomOrder(device); }
		@autoreleasepool { givenBackAndKept(device, before); }
		@autoreleasepool { aliasedOnCard(device, queue); }
		@autoreleasepool { largeHeap(device); }

		sleep(3);   // (freed memory is pooled for 2 s, let go at the next free)
		@autoreleasepool { (void)[device newBufferWithLength:1 << 20 options:MTLResourceStorageModeShared]; }
		const double after = device.currentAllocatedSize / 1e6;
		check(after - before < 40, [NSString stringWithFormat:@"the heaps gone, their memory too: %.0f MB allocated before, %.0f after",
		                                                      before, after]);
		printf("%d failed on %s\n", failed, device.name.UTF8String);
		return failed != 0;
	}
}
