// A whole-image texture copy whose step fails when it runs: the command buffer must go on, with that image left as it was, not stop there and
// drop the steps after it (the iOS Simulator takes any command buffer error as fatal). No copy that the driver accepts is known to fail by
// itself, so the failure is put in by the probe, inside its own process: after encoding and before the commit it replaces one driver method
// (the source's level:slice: for the copies the CPU makes, the device's gpuBarrier:count:fresh: for those the card makes) so that one copy
// of the command buffer fails. A copy of a region, which is not a whole-image copy, still fails its command buffer. Each case also runs
// with nothing put in. On the card, through a driver executable given by path: nothing has to be installed.
//
//   clang++ -std=c++17 -fobjc-arc -O1 test/blit-failed-copy-probe.mm -framework Foundation -framework Metal -framework IOKit -o /tmp/blit-failed-copy-probe
//   /tmp/blit-failed-copy-probe <bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
@end
@protocol ProbeTexture <MTLTexture>
- (uint64_t)gpuBase;
@end

struct Copy { uint64_t src, dst, bytes; uint32_t pattern; };   // the driver's RDNA4Copy

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int cases, failures;

static void report(const char *name, bool ok, NSString *detail)
{
	cases++;
	failures += !ok;
	printf("%s %-66s %s\n", ok ? "ok  " : "FAIL", name, detail.UTF8String);
}

// the failures put in: one method replaced between encoding and the end of the command buffer
static Method replaced;
static IMP original;
static int struck;

static void failSourceLevel(id<MTLTexture> source, NSUInteger level)
{
	replaced = class_getInstanceMethod(object_getClass(source), sel_registerName("level:slice:"));
	original = method_getImplementation(replaced);
	__unsafe_unretained id target = source;
	method_setImplementation(replaced, imp_implementationWithBlock(^id(__unsafe_unretained id self, NSUInteger l, NSUInteger s) {
		if (self == target && l == level) {
			struck++;
			return nil;
		}
		return ((id (*)(id, SEL, NSUInteger, NSUInteger))original)(self, sel_registerName("level:slice:"), l, s);
	}));
}

static void failCardCopyInto(id<MTLTexture> destination)
{
	replaced = class_getInstanceMethod(object_getClass(dev), sel_registerName("gpuBarrier:count:fresh:"));
	original = method_getImplementation(replaced);
	const uint64_t into = [(id<ProbeTexture>)destination gpuBase];
	method_setImplementation(replaced, imp_implementationWithBlock(^id(__unsafe_unretained id self, const Copy *copies, uint32_t count, BOOL fresh) {
		if (count && copies[0].dst == into) {
			struck++;
			return [NSError errorWithDomain:@"probe" code:1 userInfo:@{ NSLocalizedDescriptionKey : @"the failure the probe put in" }];
		}
		return ((id (*)(id, SEL, const Copy *, uint32_t, BOOL))original)(self, sel_registerName("gpuBarrier:count:fresh:"), copies, count, fresh);
	}));
}

static uint8_t value(NSUInteger x, NSUInteger y, NSUInteger level) { return (uint8_t)(1 + x * 3 + y * 7 + level * 31); }

static id<MTLTexture> make(NSUInteger size, NSUInteger levels, MTLStorageMode storage, MTLTextureUsage usage)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:size height:size mipmapped:NO];
	d.mipmapLevelCount = levels;
	d.storageMode = storage;
	d.usage = usage;
	return [dev newTextureWithDescriptor:d];
}

static NSError *run(id<MTLCommandBuffer> cb)
{
	[cb commit];
	[cb waitUntilCompleted];
	if (replaced) {
		method_setImplementation(replaced, original);
		replaced = nil;
	}
	return cb.status == MTLCommandBufferStatusError ? (cb.error ?: [NSError errorWithDomain:@"probe" code:2 userInfo:nil]) : nil;
}

// writes a level (its pattern, or zeroes), through a buffer so that a texture only the card reaches takes it too
static void fill(id<MTLTexture> t, NSUInteger level, bool pattern)
{
	const NSUInteger side = t.width >> level, pitch = (side * 4 + 255) & ~(NSUInteger)255;
	id<MTLBuffer> b = [dev newBufferWithLength:pitch * side options:MTLResourceStorageModeShared];
	uint8_t *p = (uint8_t *)b.contents;
	for (NSUInteger y = 0; y < side; y++)
		for (NSUInteger x = 0; x < side * 4; x++)
			p[y * pitch + x] = pattern ? value(x, y, level) : 0;
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
	[e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:pitch * side sourceSize:MTLSizeMake(side, side, 1)
	        toTexture:t destinationSlice:0 destinationLevel:level destinationOrigin:MTLOriginMake(0, 0, 0)];
	[e endEncoding];
	run(cb);
}

// "copied" (the source's pattern), "untouched" (zeroes) or "wrong"
static NSString *holds(id<MTLTexture> t, NSUInteger level)
{
	const NSUInteger side = t.width >> level, pitch = (side * 4 + 255) & ~(NSUInteger)255;
	id<MTLBuffer> b = [dev newBufferWithLength:pitch * side options:MTLResourceStorageModeShared];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
	[e copyFromTexture:t sourceSlice:0 sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
	          toBuffer:b destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch * side];
	[e endEncoding];
	if (run(cb))
		return @"unread";
	const uint8_t *p = (const uint8_t *)b.contents;
	bool copied = true, zero = true;
	for (NSUInteger y = 0; y < side; y++)
		for (NSUInteger x = 0; x < side * 4; x++) {
			copied &= p[y * pitch + x] == value(x, y, level);
			zero &= !p[y * pitch + x];
		}
	return copied ? @"copied" : zero ? @"untouched" : @"wrong";
}

// Shared textures with three levels (the CPU copies them, one step a level), all levels copied, then a fill of a buffer as the step after.
static void levels(const char *name, bool wholeTexture, bool inject)
{
	@autoreleasepool {
		id<MTLTexture> a = make(64, 3, MTLStorageModeShared, MTLTextureUsageShaderRead);
		id<MTLTexture> b = make(64, 3, MTLStorageModeShared, MTLTextureUsageShaderRead);
		id<MTLBuffer> after = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
		memset(after.contents, 0, 256);
		for (NSUInteger l = 0; l < 3; l++)
			fill(a, l, true), fill(b, l, false);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
		if (wholeTexture)
			[e copyFromTexture:a toTexture:b];
		else
			[e copyFromTexture:a sourceSlice:0 sourceLevel:0 toTexture:b destinationSlice:0 destinationLevel:0 sliceCount:1 levelCount:3];
		[e fillBuffer:after range:NSMakeRange(0, 256) value:0x5a];
		[e endEncoding];
		struck = 0;
		if (inject)
			failSourceLevel(a, 1);
		NSError *why = run(cb);
		NSString *l0 = holds(b, 0), *l1 = holds(b, 1), *l2 = holds(b, 2);
		const bool went = *(const uint8_t *)after.contents == 0x5a;
		const bool ok = struck == (inject ? 1 : 0) && !why && went && [l0 isEqual:@"copied"] && [l1 isEqual:inject ? @"untouched" : @"copied"] &&
		                [l2 isEqual:@"copied"];
		report(name, ok, [NSString stringWithFormat:@"levels %@/%@/%@, next step %s, %@", l0, l1, l2, went ? "ran" : "dropped",
		                                            why ? why.localizedDescription : @"no error"]);
	}
}

// Private render targets (in the card's memory, which copies them): one image into b, then the same into c.
static void card(const char *name, bool inject)
{
	@autoreleasepool {
		const MTLTextureUsage usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		id<MTLTexture> a = make(256, 1, MTLStorageModePrivate, usage), b = make(256, 1, MTLStorageModePrivate, usage),
		               c = make(256, 1, MTLStorageModePrivate, usage);
		fill(a, 0, true), fill(b, 0, false), fill(c, 0, false);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
		[e copyFromTexture:a sourceSlice:0 sourceLevel:0 toTexture:b destinationSlice:0 destinationLevel:0 sliceCount:1 levelCount:1];
		[e copyFromTexture:a sourceSlice:0 sourceLevel:0 toTexture:c destinationSlice:0 destinationLevel:0 sliceCount:1 levelCount:1];
		[e endEncoding];
		struck = 0;
		if (inject)
			failCardCopyInto(b);
		NSError *why = run(cb);
		NSString *first = holds(b, 0), *second = holds(c, 0);
		const bool ok = struck == (inject ? 1 : 0) && !why && [first isEqual:inject ? @"untouched" : @"copied"] && [second isEqual:@"copied"];
		report(name, ok, [NSString stringWithFormat:@"first %@, second %@, %@", first, second, why ? why.localizedDescription : @"no error"]);
	}
}

// A copy of a region is not a whole-image copy: its failure still fails the command buffer.
static void region(void)
{
	@autoreleasepool {
		id<MTLTexture> a = make(64, 3, MTLStorageModeShared, MTLTextureUsageShaderRead);
		id<MTLTexture> b = make(64, 3, MTLStorageModeShared, MTLTextureUsageShaderRead);
		fill(a, 1, true), fill(b, 1, false);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
		[e copyFromTexture:a sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1) toTexture:b
		    destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(0, 0, 0)];
		[e endEncoding];
		struck = 0;
		failSourceLevel(a, 1);
		NSError *why = run(cb);
		report("a region copy that fails still fails the command buffer", struck == 1 && why, why ? why.localizedDescription : @"no error");
	}
}

int main(int argc, const char **argv)
{
	@autoreleasepool {
		if (argc != 2) {
			fprintf(stderr, "usage: %s <native Metal bundle executable>\n", argv[0]);
			return 2;
		}
		if (!dlopen(argv[1], RTLD_NOW | RTLD_LOCAL)) {
			fprintf(stderr, "load: %s\n", dlerror());
			return 2;
		}
		io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
		dev = [(id<ProbeDevice>)[NSClassFromString(@"RDNA4MTLDevice") alloc] initNativeWithAcceleratorPort:service];
		IOObjectRelease(service);
		if (!dev) {
			fprintf(stderr, "no device\n");
			return 2;
		}
		queue = [dev newCommandQueue];
		levels("range of levels, nothing put in", false, false);
		levels("range of levels, the copy of level 1 fails", false, true);
		levels("whole texture, nothing put in", true, false);
		levels("whole texture, the copy of level 1 fails", true, true);
		card("copies on the card, nothing put in", false);
		card("copies on the card, the first fails", true);
		region();
		printf("%d of %d cases failed\n", failures, cases);
		return failures != 0;
	}
}
