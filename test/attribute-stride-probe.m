// Calls from issues #111 and #122, checked on the card:
//  - vertex buffers of MTLBufferLayoutStrideDynamic layouts, their stride given at bind time by each of the four attributeStride calls,
//    and two draws of one encoder with different strides (each draw keeps the stride bound when it was recorded);
//  - dispatchThreadgroupsWithIndirectBuffer: with counts written by the CPU, by a kernel just before it (also into a private buffer),
//    and a count of 0;
//  - visibility results (boolean and counting) answered as visible;
//  - newTextureViewWithDescriptor: (macOS 26).
// Prints one line per wrong case and "N of M cases wrong"; exit 0 when none is.
//
//   clang -fobjc-arc -O1 test/attribute-stride-probe.m -framework Foundation -framework Metal -framework IOKit -o /tmp/attribute-stride-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/attribute-stride-probe
//
// With RDNA4_TEST_DRIVER set the driver executable is loaded by path and its own device is used (as test/cull-clip-probe.m).
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>

static int failed, cases;
static void check(int ok, NSString *what)
{
    cases++;
    if (!ok) { failed++; printf("FAIL %s\n", what.UTF8String); }
}

// vertices of `stride` bytes: float2 position at 0, float4 colour at 8, the rest garbage
static id<MTLBuffer> vertices(id<MTLDevice> dev, const float (*pos)[2], int count, const float colour[4], int stride)
{
    NSMutableData *d = [NSMutableData dataWithLength:(NSUInteger)(count * stride)];
    memset(d.mutableBytes, 0x7f, d.length);
    for (int i = 0; i < count; i++) {
        memcpy((uint8_t *)d.mutableBytes + i * stride, pos[i], 8);
        memcpy((uint8_t *)d.mutableBytes + i * stride + 8, colour, 16);
    }
    return [dev newBufferWithBytes:d.bytes length:d.length options:MTLResourceStorageModeShared];
}

int main(void) { @autoreleasepool {
    const char *driver = getenv("RDNA4_TEST_DRIVER");
    if (driver && !dlopen(driver, RTLD_NOW | RTLD_LOCAL)) { printf("load: %s\n", dlerror()); return 2; }
    id<MTLDevice> dev = nil;
    if (driver) {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
        dev = ((id (*)(id, SEL, io_service_t))objc_msgSend)([NSClassFromString(@"RDNA4MTLDevice") alloc], NSSelectorFromString(@"initNativeWithAcceleratorPort:"), service);
        IOObjectRelease(service);
    } else
        dev = MTLCreateSystemDefaultDevice();
    if (!dev) { printf("no device\n"); return 2; }
    printf("device class from: %s\n", class_getImageName([dev class]));
    NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct VI { float2 p [[attribute(0)]]; float4 c [[attribute(1)]]; };\n"
     "struct VO { float4 p [[position]]; float4 c; };\n"
     "vertex VO v(VI i [[stage_in]]) { VO o; o.p = float4(i.p, 0, 1); o.c = i.c; return o; }\n"
     "fragment float4 f(VO i [[stage_in]]) { return i.c; }\n"
     "kernel void k(device uint *out [[buffer(0)]], uint t [[thread_position_in_grid]]) { out[t] = t + 1; }\n"
     "kernel void a(device uint *args [[buffer(0)]], uint t [[thread_position_in_grid]]) { if (t == 0) { args[0] = 3; args[1] = 1; args[2] = 1; } }\n";
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&e];
    if (!lib) { printf("library: %s\n", e.localizedDescription.UTF8String); return 2; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> colour = [dev newTextureWithDescriptor:td];
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = MTLBufferLayoutStrideDynamic;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"v"]; pd.fragmentFunction = [lib newFunctionWithName:@"f"];
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!p) { printf("pipeline: %s\n", e.localizedDescription.UTF8String); return 2; }
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLBuffer> visibility = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];

    const float full[3][2] = { {-1, -1}, {3, -1}, {-1, 3} };
    const float left[4][2] = { {-1, -1}, {0, -1}, {-1, 1}, {0, 1} }, right[4][2] = { {0, -1}, {1, -1}, {0, 1}, {1, 1} };
    const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1}, blue[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    // case 0-3: one call each; 4: two draws, two strides; 5: visibility results
    for (int c = 0; c < 6; c++) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = colour; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        if (c == 5) { memset(visibility.contents, 0, 16); rp.visibilityResultBuffer = visibility; }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
        [en setRenderPipelineState:p];
        const float *want = red;
        if (c == 0) {
            [en setVertexBuffer:vertices(dev, full, 3, red, 24) offset:0 attributeStride:24 atIndex:0];
        } else if (c == 1) {   // bound with another stride first, then its offset and stride changed
            id<MTLBuffer> b = vertices(dev, full, 3, green, 40);
            NSMutableData *pad = [NSMutableData dataWithLength:64 + b.length];
            memcpy((uint8_t *)pad.mutableBytes + 64, b.contents, b.length);
            id<MTLBuffer> padded = [dev newBufferWithBytes:pad.bytes length:pad.length options:MTLResourceStorageModeShared];
            [en setVertexBuffer:padded offset:0 attributeStride:24 atIndex:0];
            [en setVertexBufferOffset:64 attributeStride:40 atIndex:0];
            want = green;
        } else if (c == 2) {
            id<MTLBuffer> b = vertices(dev, full, 3, blue, 32);
            const id<MTLBuffer> bs[1] = { b }; const NSUInteger os[1] = { 0 }, ss[1] = { 32 };
            [en setVertexBuffers:bs offsets:os attributeStrides:ss withRange:NSMakeRange(0, 1)];
            want = blue;
        } else if (c == 3) {
            id<MTLBuffer> b = vertices(dev, full, 3, white, 28);
            [en setVertexBytes:b.contents length:b.length attributeStride:28 atIndex:0];
            want = white;
        } else if (c == 4) {
            [en setVertexBuffer:vertices(dev, left, 4, red, 24) offset:0 attributeStride:24 atIndex:0];
            [en drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [en setVertexBuffer:vertices(dev, right, 4, green, 48) offset:0 attributeStride:48 atIndex:0];
            [en drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        } else {
            [en setVertexBuffer:vertices(dev, full, 3, red, 24) offset:0 attributeStride:24 atIndex:0];
            [en setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
            [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [en setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
            [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [en setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        }
        if (c < 4)
            [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [en endEncoding]; [cb commit]; [cb waitUntilCompleted];
        check(cb.status == MTLCommandBufferStatusCompleted, [NSString stringWithFormat:@"render case %d: command buffer status %ld", c, (long)cb.status]);
        uint8_t px[4] = {0}, px2[4] = {0};
        [colour getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(16, 32, 1, 1) mipmapLevel:0];
        [colour getBytes:px2 bytesPerRow:256 fromRegion:MTLRegionMake2D(48, 32, 1, 1) mipmapLevel:0];
        const uint8_t *w8 = (const uint8_t[4]){ (uint8_t)(want[0] * 255), (uint8_t)(want[1] * 255), (uint8_t)(want[2] * 255), 255 };
        check(!memcmp(px, w8, 4), [NSString stringWithFormat:@"render case %d: left %u %u %u %u, want %u %u %u %u", c, px[0], px[1], px[2], px[3], w8[0], w8[1], w8[2], w8[3]]);
        const uint8_t *w8r = c == 4 ? (const uint8_t[4]){0, 255, 0, 255} : w8;
        check(!memcmp(px2, w8r, 4), [NSString stringWithFormat:@"render case %d: right %u %u %u %u, want %u %u %u %u", c, px2[0], px2[1], px2[2], px2[3], w8r[0], w8r[1], w8r[2], w8r[3]]);
        if (c == 5) {
            const uint64_t *v = visibility.contents;
            check(v[0] != 0, @"visibility: boolean result 0");
            check(v[1] != 0, @"visibility: counting result 0");
        }
    }

    // indirect dispatch: 8 threads a group; counts {4,1,1} from the CPU, {3,1,1} from kernel a (case 3: into a private buffer), {0,1,1}
    id<MTLComputePipelineState> k = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:&e];
    id<MTLComputePipelineState> a = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"a"] error:&e];
    if (!k || !a) { printf("compute pipeline: %s\n", e.localizedDescription.UTF8String); return 2; }
    for (int c = 0; c < 4; c++) {
        id<MTLBuffer> out = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> args = [dev newBufferWithLength:64 options:c == 3 ? MTLResourceStorageModePrivate : MTLResourceStorageModeShared];
        memset(out.contents, 0, 64 * 4);
        if (c != 3) {
            uint32_t *g = (uint32_t *)((uint8_t *)args.contents + 16);
            g[0] = c == 2 ? 0 : 4, g[1] = 1, g[2] = 1;
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> en = [cb computeCommandEncoder];
        if (c == 1 || c == 3) {
            [en setComputePipelineState:a];
            [en setBuffer:args offset:16 atIndex:0];
            [en dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [en setComputePipelineState:k];
        [en setBuffer:out offset:0 atIndex:0];
        [en dispatchThreadgroupsWithIndirectBuffer:args indirectBufferOffset:16 threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [en endEncoding]; [cb commit]; [cb waitUntilCompleted];
        check(cb.status == MTLCommandBufferStatusCompleted, [NSString stringWithFormat:@"indirect case %d: command buffer status %ld", c, (long)cb.status]);
        const int threads = c == 0 ? 32 : c == 2 ? 0 : 24;
        const uint32_t *o = out.contents;
        int wrong = 0;
        for (int i = 0; i < 64; i++)
            wrong += o[i] != (i < threads ? (uint32_t)i + 1 : 0);
        check(!wrong, [NSString stringWithFormat:@"indirect case %d: %d of 64 words wrong (out[0] %u, out[%d] %u)", c, wrong, o[0], threads, o[threads]]);
    }

    if (@available(macOS 26.0, *)) {
        MTLTextureViewDescriptor *vdesc = [MTLTextureViewDescriptor new];
        vdesc.pixelFormat = MTLPixelFormatRGBA8Unorm_sRGB; vdesc.textureType = MTLTextureType2D;
        vdesc.levelRange = NSMakeRange(0, 1); vdesc.sliceRange = NSMakeRange(0, 1);
        vdesc.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
        id<MTLTexture> view = [colour newTextureViewWithDescriptor:vdesc];
        check(view && view.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB && view.width == 64, @"newTextureViewWithDescriptor:");
    }
    printf("%d of %d cases wrong\n", failed, cases);
    return failed ? 1 : 0;
} }
