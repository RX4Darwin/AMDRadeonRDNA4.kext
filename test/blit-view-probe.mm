// Texture-to-texture blits (the whole-texture form and the slice-and-level range form) and the parent-relative level and slice of
// views, checked on the card through a driver executable given by path: nothing has to be installed.
//
//   clang++ -std=c++17 -fobjc-arc -O1 test/blit-view-probe.mm -framework Foundation -framework Metal -framework IOKit -o /tmp/blit-view-probe
//   /tmp/blit-view-probe <bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
@end
@protocol ProbeTexture <MTLTexture>
- (BOOL)mipInVram:(NSUInteger)level;
- (id<MTLBuffer>)memory;
@end

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int cases, failures;

struct Shape {
    MTLTextureType type;
    MTLPixelFormat format;
    NSUInteger bpp, width, height, levels, length;   // length: array slices or cubes
    MTLStorageMode storage;
    MTLTextureUsage usage;
};

static const MTLTextureUsage kRead = MTLTextureUsageShaderRead, kTarget = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;

static NSUInteger side(NSUInteger s, NSUInteger level) { return MAX(s >> level, (NSUInteger)1); }

static NSUInteger images(const Shape &s) { return s.length * (s.type == MTLTextureTypeCube || s.type == MTLTextureTypeCubeArray ? 6 : 1); }

static uint8_t value(NSUInteger x, NSUInteger y, NSUInteger level, NSUInteger slice, NSUInteger byte)
{
    return (uint8_t)(1 + x * 3 + y * 7 + level * 31 + slice * 57 + byte * 101);
}

static id<MTLTexture> make(const Shape &s)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = s.type;
    d.pixelFormat = s.format;
    d.width = s.width, d.height = s.height;
    d.mipmapLevelCount = s.levels;
    d.arrayLength = s.length;
    d.storageMode = s.storage;
    d.usage = s.usage;
    return [dev newTextureWithDescriptor:d];
}

static NSError *blit(void (^encode)(id<MTLBlitCommandEncoder>))
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    encode(e);
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    return cb.status == MTLCommandBufferStatusError ? (cb.error ?: [NSError errorWithDomain:@"probe" code:1 userInfo:nil]) : nil;
}

// One image written (the pattern, or zeroes) through a buffer, or read back and its wrong bytes counted against the pattern of
// (patternLevel, patternSlice), zeroes for a patternLevel of -1. A texture only the card reaches takes buffer copies of whole words only,
// so its rows are asked for rounded up (into the padding after them).
static int image(id<MTLTexture> t, const Shape &s, NSUInteger level, NSUInteger slice, bool write, NSInteger patternLevel,
                 NSUInteger patternSlice)
{
    const NSUInteger w = side(s.width, level), h = side(s.height, level), pitch = (w * s.bpp + 255) & ~(NSUInteger)255;
    id<MTLBuffer> b = [dev newBufferWithLength:pitch * h options:MTLResourceStorageModeShared];
    uint8_t *p = (uint8_t *)b.contents;
    id<ProbeTexture> pt = (id<ProbeTexture>)t;
    NSUInteger asked = w;
    if (!pt.memory && ![pt mipInVram:0])
        while (asked * s.bpp % 4)
            asked++;
    if (write)
        for (NSUInteger y = 0; y < h; y++)
            for (NSUInteger x = 0; x < w * s.bpp; x++)
                p[y * pitch + x] = patternLevel < 0 ? 0 : value(x / s.bpp, y, patternLevel, patternSlice, x % s.bpp);
    NSError *why = blit(^(id<MTLBlitCommandEncoder> e) {
        if (write)
            [e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:pitch * h sourceSize:MTLSizeMake(asked, h, 1)
                    toTexture:t destinationSlice:slice destinationLevel:level destinationOrigin:MTLOriginMake(0, 0, 0)];
        else
            [e copyFromTexture:t sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(asked, h, 1)
                      toBuffer:b destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch * h];
    });
    int wrong = why ? 1 : 0;
    if (!write)
        for (NSUInteger y = 0; y < h; y++)
            for (NSUInteger x = 0; x < w * s.bpp; x++)
                wrong += p[y * pitch + x] != (patternLevel < 0 ? 0 : value(x / s.bpp, y, patternLevel, patternSlice, x % s.bpp));
    return wrong;
}

static void report(const char *name, bool ok, NSString *detail)
{
    cases++;
    failures += !ok;
    if (!ok)
        printf("FAIL %s: %s\n", name, detail.UTF8String);
}

// A copy from `from` into a zeroed `to`: whole-texture, or the range form. Images of the destination inside the copied range must hold
// the source's, the others stay zero, and the command buffer must not fail.
static void copyCase(const char *name, const Shape &from, const Shape &to, bool whole, NSUInteger fromSlice, NSUInteger fromLevel,
                     NSUInteger toSlice, NSUInteger toLevel, NSUInteger slices, NSUInteger levels)
{
    @autoreleasepool {
        id<MTLTexture> a = make(from), b = make(to);
        if (!a || !b) {
            report(name, false, @"no texture");
            return;
        }
        int setup = 0;
        for (NSUInteger l = 0; l < from.levels; l++)
            for (NSUInteger s = 0; s < images(from); s++)
                setup += image(a, from, l, s, true, l, s);
        for (NSUInteger l = 0; l < to.levels; l++)
            for (NSUInteger s = 0; s < images(to); s++)
                setup += image(b, to, l, s, true, -1, 0);
        NSError *why = blit(^(id<MTLBlitCommandEncoder> e) {
            if (whole)
                [e copyFromTexture:a toTexture:b];
            else
                [e copyFromTexture:a sourceSlice:fromSlice sourceLevel:fromLevel toTexture:b destinationSlice:toSlice destinationLevel:toLevel
                        sliceCount:slices levelCount:levels];
        });
        int wrong = 0;
        for (NSUInteger l = 0; l < to.levels; l++)
            for (NSUInteger s = 0; s < images(to); s++) {
                const bool copied = l >= toLevel && l < toLevel + levels && s >= toSlice && s < toSlice + slices;
                wrong += image(b, to, l, s, false, copied ? (NSInteger)(fromLevel + l - toLevel) : -1, copied ? fromSlice + s - toSlice : 0);
            }
        report(name, !why && !wrong && !setup,
               [NSString stringWithFormat:@"%d wrong bytes%@%@", wrong, setup ? @", setup failed" : @"",
                                          why ? [@", " stringByAppendingString:why.localizedDescription] : @""]);
    }
}

// A copy the driver leaves out (or can only partly do) must not fail the command buffer.
static void noError(const char *name, const Shape &from, const Shape &to, bool whole)
{
    @autoreleasepool {
        id<MTLTexture> a = make(from), b = make(to);
        NSError *why = a && b ? blit(^(id<MTLBlitCommandEncoder> e) {
            if (whole)
                [e copyFromTexture:a toTexture:b];
            else
                [e copyFromTexture:a sourceSlice:0 sourceLevel:0 toTexture:b destinationSlice:0 destinationLevel:0 sliceCount:images(from)
                        levelCount:from.levels];
        }) : nil;
        report(name, a && b && !why, why ? why.localizedDescription : @"no texture");
    }
}

static void copies()
{
    const struct { MTLStorageMode storage; MTLTextureUsage usage; const char *name; } kinds[] = {
        {MTLStorageModeShared, kRead, "shared"},
        {MTLStorageModePrivate, kRead, "private"},
        {MTLStorageModePrivate, kTarget, "private target"},
    };
    for (auto &k : kinds) {
        const Shape flat = {MTLTextureType2D, MTLPixelFormatBGRA8Unorm, 4, 256, 256, 5, 1, k.storage, k.usage};
        const Shape array = {MTLTextureType2DArray, MTLPixelFormatBGRA8Unorm, 4, 128, 128, 3, 3, k.storage, k.usage};
        const Shape cube = {MTLTextureTypeCube, MTLPixelFormatBGRA8Unorm, 4, 64, 64, 3, 1, k.storage, k.usage};
        const Shape cubes = {MTLTextureTypeCubeArray, MTLPixelFormatBGRA8Unorm, 4, 32, 32, 2, 2, k.storage, k.usage};
        Shape half = flat;
        half.width = half.height = 128, half.levels = 4;
        NSString *n = @(k.name);
        copyCase([NSString stringWithFormat:@"range 2D, %@", n].UTF8String, flat, flat, false, 0, 0, 0, 0, 1, 5);
        copyCase([NSString stringWithFormat:@"range array, %@", n].UTF8String, array, array, false, 0, 0, 0, 0, 3, 3);
        copyCase([NSString stringWithFormat:@"range part of an array, %@", n].UTF8String, array, array, false, 1, 1, 0, 1, 2, 2);
        copyCase([NSString stringWithFormat:@"range cube, %@", n].UTF8String, cube, cube, false, 0, 0, 0, 0, 6, 3);
        copyCase([NSString stringWithFormat:@"whole 2D, %@", n].UTF8String, flat, flat, true, 0, 0, 0, 0, 1, 5);
        copyCase([NSString stringWithFormat:@"whole array, %@", n].UTF8String, array, array, true, 0, 0, 0, 0, 3, 3);
        copyCase([NSString stringWithFormat:@"whole cube, %@", n].UTF8String, cube, cube, true, 0, 0, 0, 0, 6, 3);
        copyCase([NSString stringWithFormat:@"range cube array, %@", n].UTF8String, cubes, cubes, false, 0, 0, 0, 0, 12, 2);
        copyCase([NSString stringWithFormat:@"whole cube array, %@", n].UTF8String, cubes, cubes, true, 0, 0, 0, 0, 12, 2);
        copyCase([NSString stringWithFormat:@"whole into half the size, %@", n].UTF8String, flat, half, true, 0, 1, 0, 0, 1, 4);
        copyCase([NSString stringWithFormat:@"whole into double the size, %@", n].UTF8String, half, flat, true, 0, 0, 0, 1, 1, 4);
    }
    // narrow formats and odd sizes: rows that are not whole 4-byte words. With one level, a private render target is in the card's
    // memory only, where the card does the copying; with a full chain of levels these small ones are the CPU's.
    const struct { MTLPixelFormat format; NSUInteger bpp; const char *name; } formats[] = {
        {MTLPixelFormatR8Unorm, 1, "R8"}, {MTLPixelFormatRG8Unorm, 2, "RG8"}, {MTLPixelFormatBGRA8Unorm, 4, "BGRA8"}};
    const NSUInteger sizes[][2] = {{256, 256}, {10, 10}, {37, 19}, {1, 1}};
    for (auto &f : formats)
        for (auto &z : sizes) {
            NSUInteger chain = 1;
            while (MAX(z[0], z[1]) >> chain)
                chain++;
            for (NSUInteger levels = 1; levels <= chain; levels += MAX(chain - 1, (NSUInteger)1)) {   // one level, then all
                const Shape priv = {MTLTextureType2D, f.format, f.bpp, z[0], z[1], levels, 1, MTLStorageModePrivate, kRead};
                Shape target = priv, shared = priv;
                target.usage = kTarget;
                shared.storage = MTLStorageModeShared;
                NSString *what = [NSString stringWithFormat:@"%s %lux%lu, %lu level(s)", f.name, (unsigned long)z[0], (unsigned long)z[1],
                                                            (unsigned long)levels];
                const struct { const Shape &from, &to; const char *name; } pairs[] = {
                    {priv, priv, "private"}, {target, target, "private target"}, {shared, target, "shared to target"}};
                for (auto &p : pairs)
                    for (int whole = 0; whole < 2; whole++)
                        copyCase([NSString stringWithFormat:@"%s %@, %s", whole ? "whole" : "range", what, p.name].UTF8String,
                                 p.from, p.to, whole, 0, 0, 0, 0, 1, levels);
                // back out of the card's memory, narrow rows are left out: no error
                for (int whole = 0; whole < 2; whole++)
                    noError([NSString stringWithFormat:@"%s %@, target to shared", whole ? "whole" : "range", what].UTF8String,
                            target, shared, whole);
            }
        }
    const Shape depth = {MTLTextureType2D, MTLPixelFormatDepth32Float, 4, 64, 64, 1, 1, MTLStorageModePrivate, kTarget};
    noError("range of a depth texture (left out)", depth, depth, false);
}

static void views()
{
    const Shape s = {MTLTextureType2DArray, MTLPixelFormatBGRA8Unorm, 4, 256, 256, 9, 4, MTLStorageModePrivate,
                     MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView};
    id<MTLTexture> t = make(s);
    int wrong = t.parentRelativeLevel != 0 || t.parentRelativeSlice != 0;
    for (int i = 0; i < 12; i++) {
        const NSUInteger level = 1 + i % 3, slice = i % 4;
        id<MTLTexture> v = [t newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm textureType:MTLTextureType2D
                                                     levels:NSMakeRange(level, 1) slices:NSMakeRange(slice, 1)];
        wrong += !v || v.parentTexture != t || v.parentRelativeLevel != level || v.parentRelativeSlice != slice;
    }
    report("views: parent-relative level and slice", !wrong, [NSString stringWithFormat:@"%d wrong", wrong]);
}

int main(int argc, const char **argv)
{
    @autoreleasepool {
        if (argc != 2) {
            fprintf(stderr, "usage: %s <native Metal bundle executable>\n", argv[0]);
            return 1;
        }
        if (!dlopen(argv[1], RTLD_NOW | RTLD_LOCAL)) {
            fprintf(stderr, "load: %s\n", dlerror());
            return 1;
        }
        Class cls = NSClassFromString(@"RDNA4MTLDevice");
        const char *loadedImage = cls ? class_getImageName(cls) : nullptr;
        struct stat requested{}, loaded{};
        if (!loadedImage || stat(argv[1], &requested) || stat(loadedImage, &loaded) ||
            requested.st_dev != loaded.st_dev || requested.st_ino != loaded.st_ino) {
            fprintf(stderr, "the device class did not come from the requested executable\n");
            return 1;
        }
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
        if (!service) {
            fprintf(stderr, "no RDNA4 accelerator service\n");
            return 1;
        }
        dev = [(id<ProbeDevice>)[cls alloc] initNativeWithAcceleratorPort:service];
        IOObjectRelease(service);
        if (!dev) {
            fprintf(stderr, "cannot open native RDNA4 Metal device\n");
            return 1;
        }
        queue = [dev newCommandQueue];
        copies();
        views();
        printf("%d of %d cases failed on %s\n", failures, cases, dev.name.UTF8String);
        return failures ? 1 : 0;
    }
}
