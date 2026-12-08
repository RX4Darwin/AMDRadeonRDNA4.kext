// Blits into and out of a large managed 2D texture after a render pass has moved it to the card's memory (RDNA4MTLTexture moveToVram:,
// from 4 MiB), checked on the card through a driver executable given by path: nothing has to be installed. The texture has no memory the CPU
// can see from then on, and a blit recorded before the pass ran after it: it was refused, and a command buffer stops at its first refused
// step and drops the rest. Firefox's WebRender (OpenGL) keeps its glyph and icon atlases as such textures, and lost the uploads recorded
// before the first pass (tab titles and the URL bar missing letters, toolbar icons missing).
//
//   clang++ -std=c++17 -fobjc-arc -O1 test/blit-vram-probe.mm -framework Foundation -framework Metal -framework IOKit -o /tmp/blit-vram-probe
//   /tmp/blit-vram-probe <bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>
#include <vector>

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
@end
@protocol ProbeTexture <MTLTexture>
- (id<MTLBuffer>)memory;
@end

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int checks, failures;

static const NSUInteger kSide = 2048;   // 2048 x 2048 BGRA8, 16 MiB: WebRender's atlas
static const uint32_t kBase = 0xff112233, kA = 0xffaabbcc, kB = 0xff445566;

static void check(const char *name, bool ok, NSString *detail)
{
    checks++;
    failures += !ok;
    if (!ok)
        printf("FAIL %s: %s\n", name, detail.UTF8String);
}

static id<MTLTexture> atlas()
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:kSide height:kSide
                                                                             mipmapped:NO];
    d.storageMode = MTLStorageModeManaged;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    std::vector<uint32_t> all(kSide * kSide, kBase);
    [t replaceRegion:MTLRegionMake2D(0, 0, kSide, kSide) mipmapLevel:0 withBytes:all.data() bytesPerRow:kSide * 4];
    return t;
}

// A pass that keeps what the texture holds: the first one moves it to the card's memory, when it is encoded.
static void pass(id<MTLCommandBuffer> cb, id<MTLTexture> t)
{
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
}

static void run(id<MTLCommandBuffer> cb)
{
    [cb commit];
    [cb waitUntilCompleted];
}

static NSString *status(id<MTLCommandBuffer> cb) { return cb.error ? cb.error.localizedDescription : @"no error"; }

static id<MTLBuffer> patch(uint32_t word)   // 64 x 64 texels, 256 bytes a row
{
    id<MTLBuffer> b = [dev newBufferWithLength:64 * 256 options:MTLResourceStorageModeShared];
    uint32_t *p = (uint32_t *)b.contents;
    for (int i = 0; i < 64 * 64; i++)
        p[i] = word;
    return b;
}

static void upload(id<MTLBlitCommandEncoder> e, id<MTLBuffer> b, id<MTLTexture> t, NSUInteger x, NSUInteger y)
{
    [e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:0 sourceSize:MTLSizeMake(64, 64, 1) toTexture:t
        destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(x, y, 0)];
}

static uint32_t pixel(id<MTLTexture> t, NSUInteger x, NSUInteger y)
{
    uint32_t word = 0;
    [t getBytes:&word bytesPerRow:4 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0];
    return word;
}

static void expect(const char *name, id<MTLTexture> t, NSUInteger x, NSUInteger y, uint32_t want)
{
    const uint32_t got = pixel(t, x, y);
    check(name, got == want, [NSString stringWithFormat:@"%08x at (%lu, %lu), wanted %08x", got, (unsigned long)x, (unsigned long)y, want]);
}

static void expectCompleted(const char *name, id<MTLCommandBuffer> cb)
{
    check(name, cb.status == MTLCommandBufferStatusCompleted, status(cb));
}

// After the pass the texture is in the card's memory only: the cases below test nothing otherwise.
static void expectMoved(const char *name, id<MTLTexture> t)
{
    check(name, ![(id<ProbeTexture>)t memory], @"the texture is still in host memory");
}

static void cases()
{
    // 1. The pass ran in an earlier command buffer: blits into the texture are recorded with it in the card's memory.
    @autoreleasepool {
        id<MTLTexture> t = atlas();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        pass(cb, t);
        run(cb);
        expectMoved("after the pass: texture moved", t);
        cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        upload(e, patch(kA), t, 128, 128);
        upload(e, patch(kB), t, 512, 512);
        [e endEncoding];
        run(cb);
        expectCompleted("after the pass: command buffer", cb);
        expect("after the pass: first blit", t, 130, 130, kA);
        expect("after the pass: second blit", t, 514, 514, kB);
        expect("after the pass: rest of the texture", t, 5, 5, kBase);
    }

    // 2. A blit, the first pass, a blit, in one command buffer (Firefox's order): the first blit runs after the pass has moved the texture.
    @autoreleasepool {
        id<MTLTexture> t = atlas();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        upload(e, patch(kA), t, 128, 128);
        [e endEncoding];
        pass(cb, t);
        e = [cb blitCommandEncoder];
        upload(e, patch(kB), t, 512, 512);
        [e endEncoding];
        run(cb);
        expectMoved("blit, pass, blit: texture moved", t);
        expectCompleted("blit, pass, blit: command buffer", cb);
        expect("blit, pass, blit: blit before the pass", t, 130, 130, kA);
        expect("blit, pass, blit: blit after the pass", t, 514, 514, kB);
    }

    // 3. Texture-to-texture copies into the texture and, from there, out of it, both recorded before the pass.
    @autoreleasepool {
        id<MTLTexture> t = atlas();
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64
                                                                                 mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> from = [dev newTextureWithDescriptor:d], out = [dev newTextureWithDescriptor:d];
        std::vector<uint32_t> rows(64 * 64, kA);
        [from replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:rows.data() bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1) toTexture:t
            destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(256, 256, 0)];
        [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(256, 256, 0) sourceSize:MTLSizeMake(64, 64, 1) toTexture:out
            destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [e endEncoding];
        pass(cb, t);
        run(cb);
        expectMoved("texture copies: texture moved", t);
        expectCompleted("texture copies: command buffer", cb);
        expect("texture copies: into the texture", t, 260, 260, kA);
        expect("texture copies: out of the texture", out, 4, 4, kA);
    }

    // 4. A copy out of the texture into a buffer, recorded before the pass.
    @autoreleasepool {
        id<MTLTexture> t = atlas();
        id<MTLBuffer> b = patch(0);
        std::vector<uint32_t> rows(64 * 64, kA);
        [t replaceRegion:MTLRegionMake2D(128, 128, 64, 64) mipmapLevel:0 withBytes:rows.data() bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(128, 128, 0) sourceSize:MTLSizeMake(64, 64, 1) toBuffer:b
            destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:0];
        [e endEncoding];
        pass(cb, t);
        run(cb);
        expectMoved("read back: texture moved", t);
        expectCompleted("read back: command buffer", cb);
        check("read back: bytes", ((uint32_t *)b.contents)[0] == kA && ((uint32_t *)b.contents)[64 * 64 - 1] == kA,
              [NSString stringWithFormat:@"%08x and %08x, wanted %08x", ((uint32_t *)b.contents)[0], ((uint32_t *)b.contents)[64 * 64 - 1], kA]);
    }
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
        cases();
        printf("%d of %d checks failed on %s\n", failures, checks, dev.name.UTF8String);
        return failures ? 1 : 0;
    }
}
