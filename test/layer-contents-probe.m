// A window whose layer shows an IOSurface drawn by Metal, handed to Core Animation right after commit (-[CALayer setContents:], or
// -setContentsChanged on a surface it already shows), once scheduled, or once completed, and the window as the window server composes it
// read back at once. "unfinished": black or the blue of the draws before the last one, which no finished frame has. "still the one
// before" is a frame the window server has not picked up yet, and passes. "queued": other work of the app's is ahead of the frame.
// A small window shows for about a minute.
//
//   clang -fobjc-arc -O1 -Wno-deprecated-declarations test/layer-contents-probe.m -framework Cocoa -framework Metal -framework IOSurface \
//       -framework QuartzCore -framework IOKit -o /tmp/layer-contents-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/layer-contents-probe
// RDNA4_TEST_DRIVER names the driver executable to load by path (nothing has to be installed); without it the probe runs on Metal's
// default device. RDNA4_HANDOVERWAIT=0: the driver without the wait. RDNA4_APPHELD=0: the run without held surfaces.
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>

static NSString *const source =
  @"#include <metal_stdlib>\nusing namespace metal;\n"
   "vertex float4 full(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
   "fragment float4 colour(constant float4 &c [[buffer(0)]]) { return c; }\n";

enum { H = 600, SLOW = 150, ROUNDS = 24 };

@interface CALayer (Changed)
- (void)setContentsChanged;
@end

static void pump(void) {
  NSEvent *e;
  while ((e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:nil inMode:NSDefaultRunLoopMode dequeue:YES])) [NSApp sendEvent:e];
}

// The window's picture at nine points: which of the four final colours (0..3), or -1 for none of them.
static int shown(NSWindow *window) {
  CGImageRef (*capture)(CGRect, uint32_t, uint32_t, uint32_t) = dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");
  CGImageRef shot = capture(CGRectNull, 1 << 3, (uint32_t)window.windowNumber, 1 << 0 | 1 << 4);
  if (!shot) return -2;
  const size_t w = CGImageGetWidth(shot), h = CGImageGetHeight(shot);
  uint8_t *px = calloc(w * h, 4);
  CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef c = CGBitmapContextCreate(px, w, h, 8, w * 4, srgb, (uint32_t)kCGImageAlphaPremultipliedLast);
  CGContextDrawImage(c, CGRectMake(0, 0, w, h), shot);
  int seen = -3;
  for (int j = 1; j <= 3; j++)
    for (int i = 1; i <= 3; i++) {
      const uint8_t *p = px + ((h * (j + 1) / 5) * w + w * i / 4) * 4;
      const BOOL r = p[0] > 150, g = p[1] > 150, b = p[2] > 150;
      const int is = r && !g && !b ? 0 : !r && g && !b ? 1 : r && g && !b ? 2 : r && !g && b ? 3 : -1;
      if (is < 0) seen = -1;
      else if (seen == -3) seen = is;
      else if (seen != is) seen = -1;
    }
  CGContextRelease(c), CGColorSpaceRelease(srgb), CGImageRelease(shot), free(px);
  return seen;
}

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
@end

static id<MTLDevice> openDevice(void) {
  const char *path = getenv("RDNA4_TEST_DRIVER");
  if (!path) return MTLCreateSystemDefaultDevice();
  if (!dlopen(path, RTLD_NOW | RTLD_LOCAL)) { fprintf(stderr, "load: %s\n", dlerror()); return nil; }
  Class cls = NSClassFromString(@"RDNA4MTLDevice");
  const char *image = cls ? class_getImageName(cls) : NULL;
  struct stat requested = {0}, loaded = {0};
  if (!image || stat(path, &requested) || stat(image, &loaded) || requested.st_dev != loaded.st_dev || requested.st_ino != loaded.st_ino) {
    fprintf(stderr, "the device class did not come from the requested executable\n");
    return nil;
  }
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
  if (!service) { fprintf(stderr, "no RDNA4 accelerator service\n"); return nil; }
  id<MTLDevice> device = [(id<ProbeDevice>)[cls alloc] initNativeWithAcceleratorPort:service];
  IOObjectRelease(service);
  return device;
}

int main(void) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    id<MTLDevice> d = openDevice();
    if (!d) return 2;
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
    if (!state) { printf("pipeline: %s\n", error.description.UTF8String); return 2; }

    const int widths[] = { 768, 712 };   // rows of 3072 bytes (drawn in place) and 2848 (drawn into a copy)
    const char *ways[] = { "at commit", "once scheduled", "once completed", "at commit, queued", "changed, queued" };
    int failed = 0;
    for (int n = 0; n < 2; n++) {
      const int W = widths[n];
      NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(40, 80, W, H) styleMask:NSWindowStyleMaskTitled
                                                       backing:NSBackingStoreBuffered defer:NO];
      window.title = @"driver test window";
      window.releasedWhenClosed = NO;
      NSView *view = window.contentView;
      view.wantsLayer = YES;
      CALayer *layer = [CALayer layer];
      layer.frame = view.bounds;
      [view.layer addSublayer:layer];
      [window orderFrontRegardless];
      IOSurfaceRef surfaces[3];
      id<MTLTexture> textures[3];
      for (int i = 0; i < 3; i++) {
        NSDictionary *props = @{ (id)kIOSurfaceWidth : @(W), (id)kIOSurfaceHeight : @(H), (id)kIOSurfaceBytesPerElement : @4,
                                 (id)kIOSurfaceBytesPerRow : @(W * 4), (id)kIOSurfacePixelFormat : @(0x42475241u) };
        surfaces[i] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        textures[i] = [d newTextureWithDescriptor:td iosurface:surfaces[i] plane:0];
      }
      for (int how = 0; how < 5; how++) {
        int fresh = 0, stale = 0, unfinished = 0, last = -1;
        for (int k = 0; k < ROUNDS; k++) @autoreleasepool {
          const int want = k % 4;
          const float final[4] = { want == 0 || want >= 2, want == 1 || want == 2, want == 3, 1 }, faint[4] = { 0, 0, 1, 0.01f };
          if (how >= 3) {   // work of the app's own ahead of the frame, off screen, as raster work before a composite
            MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:2048 height:2048 mipmapped:NO];
            od.usage = MTLTextureUsageRenderTarget;
            od.storageMode = MTLStorageModePrivate;
            static id<MTLTexture> off; if (!off) off = [d newTextureWithDescriptor:od];
            id<MTLCommandBuffer> ahead = [q commandBuffer];
            MTLRenderPassDescriptor *op = [MTLRenderPassDescriptor new];
            op.colorAttachments[0].texture = off;
            op.colorAttachments[0].loadAction = MTLLoadActionClear;
            op.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> oe = [ahead renderCommandEncoderWithDescriptor:op];
            [oe setRenderPipelineState:state];
            [oe setFragmentBytes:faint length:sizeof faint atIndex:0];
            for (int i = 0; i < 400; i++) [oe drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [oe endEncoding];
            [ahead commit];
          }
          id<MTLCommandBuffer> cb = [q commandBuffer];
          MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
          const int on = how == 4 ? 0 : k % 3;   // "changed": the layer keeps one surface and is told it changed
          rp.colorAttachments[0].texture = textures[on];
          rp.colorAttachments[0].loadAction = MTLLoadActionClear;
          rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
          rp.colorAttachments[0].storeAction = MTLStoreActionStore;
          id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
          [e setRenderPipelineState:state];
          [e setFragmentBytes:faint length:sizeof faint atIndex:0];
          for (int i = 0; i < SLOW; i++) [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
          [e setFragmentBytes:final length:sizeof final atIndex:0];
          [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
          [e endEncoding];
          [cb commit];
          if (how == 1) [cb waitUntilScheduled];
          if (how == 2) [cb waitUntilCompleted];
          [CATransaction begin];
          [CATransaction setDisableActions:YES];
          if (how != 4 || !k) layer.contents = (__bridge id)surfaces[on];
          else [layer setContentsChanged];
          [CATransaction commit];
          [CATransaction flush];
          const int got = shown(window);
          if (got == want) fresh++;
          else if (got >= 0 && got == last) stale++;
          else unfinished++;
          [cb waitUntilCompleted];
          last = want;
          pump();
          usleep(120000);
        }
        failed += unfinished != 0;
        printf("%d wide, handed over %-14s %s: of %d frames %d complete, %d still the one before, %d unfinished\n", W, ways[how],
               unfinished ? "FAIL" : "PASS", ROUNDS, fresh, stale, unfinished);
        fflush(stdout);
      }
      [window close];
    }
    return failed != 0;
  }
}
