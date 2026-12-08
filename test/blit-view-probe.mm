// Texture-to-texture blits (the whole-texture form and the slice-and-level range form), colour and depth, and the parent-relative level
// and slice of views, checked on the card through a driver executable given by path: nothing has to be installed.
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
    d.sampleCount = s.type == MTLTextureType2DMultisample ? 4 : 1;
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
    noError("range of a depth texture", depth, depth, false);
}

// Depth textures have no CPU copy and take no buffer copies, so they are written and read by draws: a full-screen triangle whose
// fragment shader gives each pixel a depth of its own (of: the level, the slice, and 1 for 1.0 everywhere instead). Written with the
// test Always; read with Equal and no depth writes, the colour target white where the depth block finds that very value.
static const char *const kDepthShaders = R"(
#include <metal_stdlib>
using namespace metal;
vertex float4 full(uint i [[vertex_id]]) { return float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0.5, 1.0); }
struct Out { float4 colour [[color(0)]]; float depth [[depth(any)]]; };
fragment Out pattern(float4 p [[position]], constant uint *of [[buffer(0)]])
{
    const uint v = (uint(p.x) * 3 + uint(p.y) * 7 + of[0] * 311 + of[1] * 1117) % 4093;
    return {float4(1.0), of[2] ? 1.0 : float(v + 1) / 4096.0};
}
)";

static NSMutableDictionary<NSNumber *, id<MTLRenderPipelineState>> *depthPipelines;
static id<MTLDepthStencilState> depthAlways, depthEqual;

static bool depthSetup()
{
    NSError *why = nil;
    id<MTLLibrary> library = [dev newLibraryWithSource:@(kDepthShaders) options:nil error:&why];
    depthPipelines = [NSMutableDictionary dictionary];
    const MTLPixelFormat formats[] = {MTLPixelFormatDepth32Float, MTLPixelFormatDepth16Unorm};
    for (MTLPixelFormat f : formats) {
        MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = [library newFunctionWithName:@"full"];
        p.fragmentFunction = [library newFunctionWithName:@"pattern"];
        p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        p.depthAttachmentPixelFormat = f;
        id<MTLRenderPipelineState> state = library ? [dev newRenderPipelineStateWithDescriptor:p error:&why] : nil;
        if (!state) {
            report("depth: the probe's own pipeline", false, why.localizedDescription ?: @"none");
            return false;
        }
        depthPipelines[@(f)] = state;
    }
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    d.depthCompareFunction = MTLCompareFunctionAlways;
    d.depthWriteEnabled = YES;
    depthAlways = [dev newDepthStencilStateWithDescriptor:d];
    d.depthCompareFunction = MTLCompareFunctionEqual;
    d.depthWriteEnabled = NO;
    depthEqual = [dev newDepthStencilStateWithDescriptor:d];
    return true;
}

static id<MTLTexture> colourFor(id<MTLTexture> t, NSUInteger level)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:side(t.width, level)
                                                                                height:side(t.height, level) mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = kTarget;
    return [dev newTextureWithDescriptor:d];
}

// One pass over one image of a depth texture: its depths written, or compared into `colour` (of the image's size).
static void depthPass(id<MTLCommandBuffer> cb, id<MTLTexture> t, NSUInteger level, NSUInteger slice, id<MTLTexture> colour, bool write,
                      uint32_t patternLevel, uint32_t patternSlice, bool one)
{
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = colour;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.depthAttachment.texture = t;
    pass.depthAttachment.level = level;
    pass.depthAttachment.slice = slice;
    pass.depthAttachment.loadAction = write ? MTLLoadActionDontCare : MTLLoadActionLoad;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    const uint32_t of[3] = {patternLevel, patternSlice, one};
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:depthPipelines[@(t.pixelFormat)]];
    [e setDepthStencilState:write ? depthAlways : depthEqual];
    [e setFragmentBytes:of length:sizeof of atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}

static NSError *run(id<MTLCommandBuffer> cb)
{
    [cb commit];
    [cb waitUntilCompleted];
    return cb.status == MTLCommandBufferStatusError ? (cb.error ?: [NSError errorWithDomain:@"probe" code:1 userInfo:nil]) : nil;
}

static NSError *depthWrite(id<MTLTexture> t, NSUInteger level, NSUInteger slice, bool one)
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    depthPass(cb, t, level, slice, colourFor(t, level), true, (uint32_t)level, (uint32_t)slice, one);
    return run(cb);
}

// The pixels of one image that do not hold the depth asked for, counted at the end of `cb` (which is run here).
static NSUInteger depthWrong(id<MTLCommandBuffer> cb, id<MTLTexture> t, NSUInteger level, NSUInteger slice, NSUInteger patternLevel,
                             NSUInteger patternSlice, bool one)
{
    id<MTLTexture> colour = colourFor(t, level);
    const NSUInteger w = colour.width, h = colour.height, pitch = (w * 4 + 255) & ~(NSUInteger)255;
    id<MTLBuffer> b = [dev newBufferWithLength:pitch * h options:MTLResourceStorageModeShared];
    depthPass(cb, t, level, slice, colour, false, (uint32_t)patternLevel, (uint32_t)patternSlice, one);
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:colour sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
              toBuffer:b destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch * h];
    [e endEncoding];
    if (run(cb))
        return w * h;
    NSUInteger wrong = 0;
    for (NSUInteger y = 0; y < h; y++)
        for (NSUInteger x = 0; x < w; x++)
            wrong += *(const uint32_t *)((const uint8_t *)b.contents + y * pitch + x * 4) != 0xffffffffu;
    return wrong;
}

// A depth copy, as copyCase: every image of the source its own depths, the destination's 1.0, and after the copy the destination's
// images in the copied range must hold the source's depths, the others 1.0 still.
static void depthCase(const char *name, const Shape &from, const Shape &to, bool whole, NSUInteger fromSlice, NSUInteger fromLevel,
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
                setup += depthWrite(a, l, s, false) != nil;
        for (NSUInteger l = 0; l < to.levels; l++)
            for (NSUInteger s = 0; s < images(to); s++)
                setup += depthWrite(b, l, s, true) != nil;
        NSError *why = blit(^(id<MTLBlitCommandEncoder> e) {
            if (whole)
                [e copyFromTexture:a toTexture:b];
            else
                [e copyFromTexture:a sourceSlice:fromSlice sourceLevel:fromLevel toTexture:b destinationSlice:toSlice destinationLevel:toLevel
                        sliceCount:slices levelCount:levels];
        });
        NSUInteger wrong = 0;
        for (NSUInteger l = 0; l < to.levels; l++)
            for (NSUInteger s = 0; s < images(to); s++) {
                const bool copied = l >= toLevel && l < toLevel + levels && s >= toSlice && s < toSlice + slices;
                wrong += depthWrong([queue commandBuffer], b, l, s, copied ? fromLevel + l - toLevel : 0,
                                    copied ? fromSlice + s - toSlice : 0, !copied);
            }
        report(name, !why && !wrong && !setup,
               [NSString stringWithFormat:@"%lu wrong pixels%@%@", (unsigned long)wrong, setup ? @", setup failed" : @"",
                                          why ? [@", " stringByAppendingString:why.localizedDescription] : @""]);
    }
}

// A whole-texture copy the driver refuses: the command buffer must say so, not go on as if copied.
static void refused(const char *name, const Shape &from, const Shape &to)
{
    @autoreleasepool {
        id<MTLTexture> a = make(from), b = make(to);
        NSError *why = a && b ? blit(^(id<MTLBlitCommandEncoder> e) { [e copyFromTexture:a toTexture:b]; }) : nil;
        report(name, why != nil, a && b ? @"no error" : @"no texture");
    }
}

static void depths()
{
    if (!depthSetup())
        return;
    const MTLStorageMode priv = MTLStorageModePrivate;
    const struct { MTLPixelFormat format; NSUInteger bpp; const char *name; } formats[] = {
        {MTLPixelFormatDepth32Float, 4, "Depth32Float"}, {MTLPixelFormatDepth16Unorm, 2, "Depth16Unorm"}};
    for (auto &f : formats) {
        const Shape flat = {MTLTextureType2D, f.format, f.bpp, 300, 200, 1, 1, priv, kTarget};
        const Shape mips = {MTLTextureType2D, f.format, f.bpp, 300, 200, 4, 1, priv, kTarget};
        const Shape half = {MTLTextureType2D, f.format, f.bpp, 150, 100, 3, 1, priv, kTarget};
        const Shape array = {MTLTextureType2DArray, f.format, f.bpp, 128, 128, 3, 3, priv, kTarget};
        const Shape cube = {MTLTextureTypeCube, f.format, f.bpp, 64, 64, 3, 1, priv, kTarget};
        NSString *n = @(f.name);
        // the check itself: it finds the depths written and no others
        @autoreleasepool {
            id<MTLTexture> t = make(flat);
            const bool written = t && !depthWrite(t, 0, 0, false);
            const NSUInteger all = flat.width * flat.height;
            const NSUInteger same = written ? depthWrong([queue commandBuffer], t, 0, 0, 0, 0, false) : all;
            const NSUInteger other = written ? depthWrong([queue commandBuffer], t, 0, 0, 1, 0, false) : 0;
            const NSUInteger one = written ? depthWrong([queue commandBuffer], t, 0, 0, 0, 0, true) : 0;
            report([NSString stringWithFormat:@"depth written and read back, %@", n].UTF8String, !same && other == all && one == all,
                   [NSString stringWithFormat:@"%lu wrong, %lu and %lu of %lu told apart", (unsigned long)same, (unsigned long)other,
                                              (unsigned long)one, (unsigned long)all]);
        }
        depthCase([NSString stringWithFormat:@"whole 2D, %@", n].UTF8String, flat, flat, true, 0, 0, 0, 0, 1, 1);
        depthCase([NSString stringWithFormat:@"whole 2D with levels, %@", n].UTF8String, mips, mips, true, 0, 0, 0, 0, 1, 4);
        depthCase([NSString stringWithFormat:@"whole array, %@", n].UTF8String, array, array, true, 0, 0, 0, 0, 3, 3);
        depthCase([NSString stringWithFormat:@"whole cube, %@", n].UTF8String, cube, cube, true, 0, 0, 0, 0, 6, 3);
        depthCase([NSString stringWithFormat:@"whole into half the size, %@", n].UTF8String, mips, half, true, 0, 1, 0, 0, 1, 3);
        depthCase([NSString stringWithFormat:@"whole into double the size, %@", n].UTF8String, half, mips, true, 0, 0, 0, 1, 1, 3);
        depthCase([NSString stringWithFormat:@"range part of an array, %@", n].UTF8String, array, array, false, 1, 1, 0, 1, 2, 2);
        // drawn, copied, drawn over and read with no wait between: the destination keeps what the source held at the copy
        @autoreleasepool {
            id<MTLTexture> a = make(flat), b = make(flat);
            NSUInteger wrong = flat.width * flat.height;
            if (a && b) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                depthPass(cb, a, 0, 0, colourFor(a, 0), true, 0, 0, false);
                depthPass(cb, b, 0, 0, colourFor(b, 0), true, 0, 0, true);
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                [e copyFromTexture:a toTexture:b];
                [e endEncoding];
                depthPass(cb, a, 0, 0, colourFor(a, 0), true, 1, 0, false);
                wrong = depthWrong(cb, b, 0, 0, 0, 0, false);
            }
            report([NSString stringWithFormat:@"whole in the command buffer that draws, %@", n].UTF8String, !wrong,
                   [NSString stringWithFormat:@"%lu wrong pixels", (unsigned long)wrong]);
        }
    }
    // what is not copied, as before: the whole-texture form fails the command buffer, the range form leaves it out
    const Shape d32 = {MTLTextureType2D, MTLPixelFormatDepth32Float, 4, 64, 64, 1, 1, priv, kTarget};
    Shape d16 = d32, smaller = d32, stencil = d32, both = d32, samples = d32;
    d16.format = MTLPixelFormatDepth16Unorm;
    smaller.width = smaller.height = 48;
    stencil.format = MTLPixelFormatStencil8;
    both.format = MTLPixelFormatDepth32Float_Stencil8;
    samples.type = MTLTextureType2DMultisample;
    refused("whole Depth16Unorm into Depth32Float (refused)", d16, d32);
    refused("whole depth into another size (refused)", d32, smaller);
    refused("whole Stencil8 (refused)", stencil, stencil);
    refused("whole Depth32Float_Stencil8 (refused)", both, both);
    refused("whole multisampled depth (refused)", samples, samples);
    noError("range of depth into another size (left out)", d32, smaller, false);
    noError("range of a Stencil8 texture (left out)", stencil, stencil, false);
    noError("range of a Depth32Float_Stencil8 texture (left out)", both, both, false);
    noError("range of a multisampled depth texture (left out)", samples, samples, false);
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
        depths();
        printf("%d of %d cases failed on %s\n", failures, cases, dev.name.UTF8String);
        return failures ? 1 : 0;
    }
}
