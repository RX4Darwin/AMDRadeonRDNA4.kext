// What a reader of an IOSurface finds the moment the command buffer that drew it counts as scheduled (waitUntilScheduled returns, or its
// scheduled handler runs): the drawing process itself, from the surface's memory, and a second process that copies it with a blit. The iOS
// Simulator's graphics helper (SimMetalHost) hands a frame to the display at that point and another process reads it, so the driver has
// that helper wait for its draws first. Elsewhere it does so with RDNA4_DRAWNFIRST=1, which the probe sets for itself; run it with
// RDNA4_DRAWNFIRST=0 to see the driver without the wait. This is more than Metal promises for "scheduled".
//
//   clang -fobjc-arc -O1 -Wno-deprecated-declarations test/scheduled-drawn-probe.m -framework Foundation -framework Metal \
//       -framework IOSurface -framework IOKit -o /tmp/scheduled-drawn-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/scheduled-drawn-probe
// RDNA4_TEST_DRIVER names the driver executable to load by path (nothing has to be installed); without it the probe runs on Metal's
// default device. RDNA4_APPHELD=0: the run without held surfaces.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>

static NSString *const source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "vertex float4 full(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
     "fragment float4 colour(constant float4 &c [[buffer(0)]]) { return c; }\n";

// An iPhone 17 Pro's screen, in rows the card can draw in place, and enough full-screen draws to take most of a second on an RX 9070 XT.
enum { W = 1206, H = 2622, ROW = 4864, SLOW = 200, ROUNDS = 3, POINTS = 48 * 24 };

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
@end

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
    const char *image = cls ? class_getImageName(cls) : NULL;
    struct stat requested = {0}, loaded = {0};
    if (!image || stat(path, &requested) || stat(image, &loaded) || requested.st_dev != loaded.st_dev || requested.st_ino != loaded.st_ino) {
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

static id<MTLTexture> over(id<MTLDevice> d, IOSurfaceRef s, MTLTextureUsage usage)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    td.usage = usage;
    return [d newTextureWithDescriptor:td iosurface:s plane:0];
}

// Of POINTS points spread over a frame, those that are not `want`.
static int undrawn(const uint8_t *p, size_t row, uint32_t want)
{
    int wrong = 0;
    for (int i = 0; i < 48; i++)
        for (int j = 0; j < 24; j++)
            wrong += *(const uint32_t *)(p + (i * H / 48) * row + (j * W / 24) * 4) != want;
    return wrong;
}

static int inMemory(IOSurfaceRef s, uint32_t want)
{
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const int wrong = undrawn(IOSurfaceGetBaseAddress(s), ROW, want);
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    return wrong;
}

// The second process: for each colour named on its input, a blit of the surface as it is then, and how many points are not that colour.
static int reader(uint32_t sid)
{
    id<MTLDevice> d = openDevice();
    IOSurfaceRef s = IOSurfaceLookup(sid);
    if (!d || !s)
        return 2;
    id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLTexture> from = over(d, s, MTLTextureUsageShaderRead);
    id<MTLBuffer> words = [d newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
    printf("ready\n");
    fflush(stdout);
    char line[64];
    while (fgets(line, sizeof line, stdin)) @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                  toBuffer:words destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
        [b endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        printf("%d\n", cb.error ? -1 : undrawn(words.contents, W * 4, (uint32_t)strtoul(line, NULL, 16)));
        fflush(stdout);
    }
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        setenv("RDNA4_DRAWNFIRST", "1", 0);
        if (argc == 3 && !strcmp(argv[1], "reader"))
            return reader((uint32_t)atoi(argv[2]));
        id<MTLDevice> d = openDevice();
        if (!d)
            return 2;
        id<MTLCommandQueue> q = [d newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:source options:nil error:&error];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"full"];
        pd.fragmentFunction = [lib newFunctionWithName:@"colour"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> state = [d newRenderPipelineStateWithDescriptor:pd error:&error];
        if (!state) {
            printf("pipeline: %s\n", error.description.UTF8String);
            return 2;
        }
        NSDictionary *props = @{ (id)kIOSurfaceWidth : @(W), (id)kIOSurfaceHeight : @(H), (id)kIOSurfaceBytesPerElement : @4,
                                 (id)kIOSurfaceBytesPerRow : @(ROW), (id)kIOSurfacePixelFormat : @(0x42475241u),
                                 (id)kIOSurfaceIsGlobal : @YES };

        const char *names[] = { "waitUntilScheduled, read from memory", "scheduled handler, read from memory",
                                "waitUntilScheduled, copied by a second process" };
        int failed = 0;
        for (int how = 0; how < 3; how++) @autoreleasepool {
            IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            id<MTLTexture> t = over(d, s, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            NSTask *child = nil;
            NSPipe *in = nil, *out = nil;
            FILE *from = NULL;
            char line[64] = "";
            if (how == 2) {
                child = [NSTask new];
                child.executableURL = [NSURL fileURLWithPath:@(argv[0])];
                child.arguments = @[ @"reader", [NSString stringWithFormat:@"%u", IOSurfaceGetID(s)] ];
                in = [NSPipe pipe], out = [NSPipe pipe];
                child.standardInput = in;
                child.standardOutput = out;
                if (![child launchAndReturnError:&error]) {
                    printf("second process: %s\n", error.description.UTF8String);
                    return 2;
                }
                from = fdopen(out.fileHandleForReading.fileDescriptor, "r");
                // (a driver loaded by path may print lines of its own first)
                while (fgets(line, sizeof line, from) && strcmp(line, "ready\n"))
                    ;
                if (strcmp(line, "ready\n")) {
                    printf("second process: not ready\n");
                    return 2;
                }
            }
            int frames = 0, worst = 0, errors = 0, lateWrong = 0;
            for (int k = 0; k < ROUNDS; k++) @autoreleasepool {
                const BOOL green = k & 1;
                const float final[4] = { green ? 0 : 1, green ? 1 : 0, 0, 1 }, faint[4] = { 0, 0, 1, 0.01f };
                const uint32_t want = green ? 0xff00ff00u : 0xffff0000u;
                id<MTLCommandBuffer> cb = [q commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
                rp.colorAttachments[0].texture = t;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e setRenderPipelineState:state];
                [e setFragmentBytes:faint length:sizeof faint atIndex:0];
                for (int i = 0; i < SLOW; i++)
                    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e setFragmentBytes:final length:sizeof final atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e endEncoding];

                __block int early = -1;
                dispatch_semaphore_t seen = dispatch_semaphore_create(0);
                if (how == 1)
                    [cb addScheduledHandler:^(id<MTLCommandBuffer> b) {
                        early = inMemory(s, want);
                        dispatch_semaphore_signal(seen);
                    }];
                [cb commit];
                if (how == 0) {
                    [cb waitUntilScheduled];
                    early = inMemory(s, want);
                } else if (how == 1) {
                    dispatch_semaphore_wait(seen, DISPATCH_TIME_FOREVER);
                } else {
                    [cb waitUntilScheduled];
                    NSString *ask = [NSString stringWithFormat:@"%08x\n", want];
                    [in.fileHandleForWriting writeData:[ask dataUsingEncoding:NSUTF8StringEncoding]];
                    // (the driver's own lines may come between)
                    while (fgets(line, sizeof line, from) && sscanf(line, "%d", &early) != 1)
                        ;
                }
                [cb waitUntilCompleted];
                errors += early < 0 || cb.status == MTLCommandBufferStatusError;
                frames += early != 0;
                worst = early > worst ? early : worst;
                lateWrong = how < 2 ? MAX(lateWrong, inMemory(s, want)) : 0;
                usleep(200000);
            }
            if (child) {
                [in.fileHandleForWriting closeFile];
                [child waitUntilExit];
                fclose(from);
            }
            failed += frames || errors || lateWrong;
            printf("%s %-46s %d of %d frames unfinished, worst %d of %d points", frames || errors || lateWrong ? "FAIL" : "PASS", names[how],
                   frames, ROUNDS, worst, POINTS);
            if (lateWrong)
                printf(", %d still not in memory after completion", lateWrong);
            if (errors)
                printf(", %d errors", errors);
            printf("\n");
            fflush(stdout);
            CFRelease(s);
        }
        return failed != 0;
    }
}
