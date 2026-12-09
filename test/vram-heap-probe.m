// Video memory past the device heap's old top, half of VRAM and at most 8 GiB (RDNA4Compute::devHeapInit). Holds private render targets of 256 MiB until
// more is held than the old heap could hand out, so part of it must lie past that limit, gives each its own value, then reads every
// texel of every one back: memory that does not keep its data, or two targets in one place, shows as a wrong texel. The kext's own
// counts (PerformanceStatistics) say whether the targets are in video memory; it stops as soon as one is not.
//
//   clang -fobjc-arc -O2 test/vram-heap-probe.m -framework Foundation -framework Metal -framework IOKit -o /tmp/vram-heap-probe
//   /tmp/vram-heap-probe [GiB to hold, default 10]
// It runs on Metal's default device (what is under test is in the kext), holds that much video memory for a few seconds and leaves at
// least 2 GiB free for everything else, else it does not start. 8 GiB or less only tries the probe itself: nothing is certain to lie
// past the old limit then. Exit 0 pass, 1 fail, 2 not run.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <unistd.h>

static const NSUInteger kSide = 4096, kSlice = 1024;   // RGBA32Float: 256 MiB a target, read back 64 MiB at a time
static const uint64_t kTarget = 256ull << 20, kSpare = 2ull << 30, kOld = 8ull << 30;

// The kext's video memory heap: what is handed out and what is free.
static bool heapNow(uint64_t *used, uint64_t *free_)
{
	sleep(2);   // the kext keeps a sample for a second
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
	if (!service)
		return false;
	NSDictionary *stats = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR("PerformanceStatistics"), NULL, 0));
	IOObjectRelease(service);
	NSNumber *u = stats[@"vramUsedBytes"], *f = stats[@"vramFreeBytes"];
	if (!u || !f)
		return false;
	*used = u.unsignedLongLongValue;
	*free_ = f.unsignedLongLongValue;
	return true;
}

static bool finish(id<MTLCommandBuffer> cb)
{
	[cb commit];
	[cb waitUntilCompleted];
	if (cb.status == MTLCommandBufferStatusCompleted)
		return true;
	printf("FAIL a command buffer did not complete: %s\n", cb.error.localizedDescription.UTF8String);
	return false;
}

static void value(NSUInteger target, float v[4])
{
	v[0] = (float)(target + 1);
	v[1] = (float)(target + 1001);
	v[2] = (float)(target + 2001);
	v[3] = 1;
}

static int run(NSUInteger gib)
{
	id<MTLDevice> device = MTLCreateSystemDefaultDevice();
	if (!device) {
		printf("no Metal device\n");
		return 2;
	}
	const uint64_t hold = (uint64_t)gib << 30;
	uint64_t used0, free0;
	if (!heapNow(&used0, &free0)) {
		printf("no vramUsedBytes/vramFreeBytes from RDNA4Accelerator\n");
		return 2;
	}
	printf("%s: heap %llu MiB, %llu in use\n", device.name.UTF8String, (used0 + free0) >> 20, used0 >> 20);
	if (hold > kOld && used0 + free0 <= kOld) {
		printf("not run: this kext's heap has the old limit, there is nothing past 8 GiB to test\n");
		return 2;
	}
	if (free0 < hold + kSpare) {
		printf("not run: %llu MiB free, %llu wanted and 2048 to spare\n", free0 >> 20, hold >> 20);
		return 2;
	}

	id<MTLCommandQueue> queue = [device newCommandQueue];
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:kSide height:kSide
	                                                                         mipmapped:NO];
	d.storageMode = MTLStorageModePrivate;
	d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	NSMutableArray<id<MTLTexture>> *targets = [NSMutableArray array];
	const NSUInteger count = (NSUInteger)(hold / kTarget);

	for (NSUInteger i = 0; i < count; i++)
		@autoreleasepool {
			id<MTLTexture> t = [device newTextureWithDescriptor:d];
			if (!t) {
				printf("FAIL no texture after %lu MiB\n", (unsigned long)(i * 256));
				return 1;
			}
			[targets addObject:t];
			uint64_t used, freeNow;
			// every GiB: host memory in place of video memory must not go on
			if ((i + 1) % 4 == 0 && (!heapNow(&used, &freeNow) || used < used0 + (i + 1) * kTarget - (512ull << 20))) {
				printf("FAIL %lu MiB of targets made, but the video memory in use did not grow with them\n", (unsigned long)((i + 1) * 256));
				return 1;
			}
			MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
			float v[4];
			value(i, v);
			pass.colorAttachments[0].texture = t;
			pass.colorAttachments[0].loadAction = MTLLoadActionClear;
			pass.colorAttachments[0].clearColor = MTLClearColorMake(v[0], v[1], v[2], v[3]);
			pass.colorAttachments[0].storeAction = MTLStoreActionStore;
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			[[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
			if (!finish(cb))
				return 1;
		}
	uint64_t used1, free1;
	if (!heapNow(&used1, &free1))
		return 2;
	printf("holding %lu targets, %llu MiB in use\n", (unsigned long)targets.count, used1 >> 20);

	id<MTLBuffer> back = [device newBufferWithLength:kSide * kSlice * 16 options:MTLResourceStorageModeShared];
	if (!back) {
		printf("FAIL no readback buffer\n");
		return 1;
	}
	uint64_t wrong = 0;
	for (NSUInteger i = 0; i < count; i++)
		for (NSUInteger y = 0; y < kSide; y += kSlice)
			@autoreleasepool {
				memset(back.contents, 0, back.length);
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
				[blit copyFromTexture:targets[i] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, y, 0)
				           sourceSize:MTLSizeMake(kSide, kSlice, 1) toBuffer:back destinationOffset:0
				    destinationBytesPerRow:kSide * 16 destinationBytesPerImage:kSide * kSlice * 16];
				[blit endEncoding];
				if (!finish(cb))
					return 1;
				float v[4];
				value(i, v);
				const float *p = back.contents;
				for (NSUInteger n = 0; n < kSide * kSlice; n++)
					wrong += memcmp(p + n * 4, v, sizeof v) != 0;
			}
	printf("%s %llu of %llu texels wrong\n", wrong ? "FAIL" : "ok  ", wrong, (uint64_t)count * kSide * kSide);

	[targets removeAllObjects];
	return wrong != 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	const NSUInteger gib = argc > 1 ? (NSUInteger)atoi(argv[1]) : 10;
	if (!gib) {
		printf("usage: vram-heap-probe [GiB]\n");
		return 2;
	}
	int result;
	@autoreleasepool {
		result = run(gib);
	}
	uint64_t used, free_;
	if (heapNow(&used, &free_))
		printf("after: %llu MiB in use\n", used >> 20);
	return result;
}
