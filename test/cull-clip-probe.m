// Face culling and depth clipping of a render pipeline with openGLModeEnabled (what Apple's OpenGL-on-Metal renderer sets) and of a plain
// Metal pipeline, checked on the card. A triangle that is clockwise or counter-clockwise on screen is drawn with every cull mode and
// front-face winding, at ndc z -0.25 and 0.5, once as Metal and once as OpenGL (48 cases), on a viewport of positive height as a window's
// drawable has. The OpenGL pipeline gets the viewport's depth range as that renderer hands it over (znear 0.5, zfar 1) and is expected to
// cull as asked and to keep clip depth -w..w. The Metal pipeline culls nothing, as before, and clips depth below 0. It prints one line
// per wrong case and "N of 48 cases wrong"; exit 0 when none is.
//
//   clang -fobjc-arc -O1 test/cull-clip-probe.m -framework Foundation -framework Metal -framework IOKit -o /tmp/cull-clip-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/cull-clip-probe
//
// With RDNA4_TEST_DRIVER set the driver executable is loaded by path and its own device is used: nothing has to be installed. Without it
// the system's default Metal device is tested.
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
int main(void) { @autoreleasepool {
    const char *driver = getenv("RDNA4_TEST_DRIVER");
    if (driver && !dlopen(driver, RTLD_NOW | RTLD_LOCAL)) { printf("load: %s\n", dlerror()); return 2; }
    id<MTLDevice> dev = nil;
    if (driver) {   // (as test/blit-view-probe.mm: the loaded executable's own device, nothing installed)
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
        dev = ((id (*)(id, SEL, io_service_t))objc_msgSend)([NSClassFromString(@"RDNA4MTLDevice") alloc], NSSelectorFromString(@"initNativeWithAcceleratorPort:"), service);
        IOObjectRelease(service);
    } else
        dev = MTLCreateSystemDefaultDevice();
    if (!dev) { printf("no device\n"); return 2; }
    printf("device class from: %s\n", class_getImageName([dev class]));
    NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
     "vertex float4 v(uint i [[vertex_id]], constant float2 &p [[buffer(0)]]) {\n"   // p.x: ndc z, p.y: 1 clockwise on screen
     "  uint j = p.y > 0.5 ? (i == 0 ? 0 : 3 - i) : i;\n"   // (no local arrays: the translator keeps those in scratch, which it lacks)
     "  return float4(j == 1 ? 3.0 : -1.0, j == 2 ? 3.0 : -1.0, p.x, 1); }\n"
     "fragment float4 f() { return float4(1,0,0,1); }\n";
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&e];
    if (!lib) { printf("library: %s\n", e.localizedDescription.UTF8String); return 2; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> colour = [dev newTextureWithDescriptor:td];
    MTLTextureDescriptor *zd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
    zd.usage = MTLTextureUsageRenderTarget; zd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> depth = [dev newTextureWithDescriptor:zd];
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> ds = [dev newDepthStencilStateWithDescriptor:dd];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    int failed = 0, n = 0;
    for (int gl = 0; gl < 2; gl++) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v"]; pd.fragmentFunction = [lib newFunctionWithName:@"f"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        if (gl) ((void (*)(id, SEL, BOOL))objc_msgSend)(pd, NSSelectorFromString(@"setOpenGLModeEnabled:"), YES);
        id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
        if (!p) { printf("pipeline: %s\n", e.localizedDescription.UTF8String); return 2; }
        for (int cull = 0; cull < 3; cull++) for (int ccwFront = 0; ccwFront < 2; ccwFront++) for (int cw = 0; cw < 2; cw++) for (int zi = 0; zi < 2; zi++) {
            const float params[2] = {zi ? -0.25f : 0.5f, (float)cw};
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = colour; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rp.depthAttachment.texture = depth; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
            [en setRenderPipelineState:p]; [en setDepthStencilState:ds];
            [en setViewport:(MTLViewport){0, 0, 64, 64, gl ? 0.5 : 0.0, 1.0}];   // (as Apple's OpenGL hands over its 0..1)
            [en setCullMode:(MTLCullMode)cull];
            [en setFrontFacingWinding:ccwFront ? MTLWindingCounterClockwise : MTLWindingClockwise];
            [en setVertexBytes:params length:sizeof params atIndex:0];
            [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [en endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint8_t px[4] = {0};
            [colour getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
            const int front = cw != ccwFront;
            // Metal's draws here: nothing culled (as before this change), z below 0 clipped. OpenGL's: culled as asked, -w..w kept.
            const int want = gl ? !((cull == 1 && front) || (cull == 2 && !front)) : !zi;
            n++;
            if ((px[0] > 128) != want) { failed++; printf("FAIL %s cull %d, %s front, drawn %s on screen, z %g: %s\n", gl ? "OpenGL" : "Metal", cull, ccwFront ? "CCW" : "CW", cw ? "CW" : "CCW", params[0], want ? "missing" : "drawn"); }
        }
    }
    printf("%d of %d cases wrong\n", failed, n);
    return failed ? 1 : 0;
} }
