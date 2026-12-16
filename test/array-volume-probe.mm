// clang++ -fobjc-arc -std=c++17 test/array-volume-probe.mm -framework Metal -framework Foundation -framework IOKit -o /tmp/array-volume-probe
// RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/array-volume-probe
// Without RDNA4_TEST_DRIVER the probe uses Metal's default device.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
@end

static id<MTLDevice> openDevice(void) {
    const char *path = getenv("RDNA4_TEST_DRIVER");
    if (!path) return MTLCreateSystemDefaultDevice();
    if (!dlopen(path, RTLD_NOW | RTLD_LOCAL)) {
        fprintf(stderr, "load: %s\n", dlerror());
        return nil;
    }
    Class cls = NSClassFromString(@"RDNA4MTLDevice");
    const char *image = cls ? class_getImageName(cls) : NULL;
    struct stat requested, loaded;
    if (!image || stat(path, &requested) || stat(image, &loaded) ||
        requested.st_dev != loaded.st_dev || requested.st_ino != loaded.st_ino) {
        fprintf(stderr, "the device class did not come from the requested executable\n");
        return nil;
    }
    fprintf(stderr, "driver classes from: %s\n", image);
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
    if (!service) {
        fprintf(stderr, "no RDNA4 accelerator service\n");
        return nil;
    }
    id<MTLDevice> device = [(id<ProbeDevice>)[cls alloc] initNativeWithAcceleratorPort:service];
    IOObjectRelease(service);
    return device;
}

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = openDevice();
        if (!dev) return 1;
        NSLog(@"Metal device %@", dev.name);
        NSError *error = nil;
        NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void checkArrayVolume(texture2d_array<float, access::read> a [[texture(0)]],"
            "texture3d<float, access::read> v [[texture(1)]], device uint4 *out [[buffer(0)]],"
            "uint i [[thread_position_in_grid]]) {"
            "out[i] = uint4(v.get_width(), v.get_height(), v.get_depth(), uint(a.read(uint2(1,2),i).x)); }";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&error];
        if (!lib) { NSLog(@"library %@", error); return 1; }
        id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"checkArrayVolume"] error:&error];
        if (!p) { NSLog(@"pipeline %@", error); return 1; }
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:8 height:4 mipmapped:NO];
        d.textureType = MTLTextureType2DArray;
        d.arrayLength = 3;
        d.storageMode = MTLStorageModeManaged;
        id<MTLTexture> a = [dev newTextureWithDescriptor:d];
        d.textureType = MTLTextureType3D;
        d.arrayLength = 1;
        d.width = 17;
        d.height = 11;
        d.depth = 5;
        d.mipmapLevelCount = 1;
        id<MTLTexture> v = [dev newTextureWithDescriptor:d];
        id<MTLBuffer> out = [dev newBufferWithLength:48 options:MTLResourceStorageModeShared];
        if (!a || !v || !out) { NSLog(@"allocation %@ %@ %@",a,v,out); return 1; }
        for (unsigned i = 0; i < 3; ++i) {
            float pixels[32] = {};
            pixels[17] = 42 + i;
            [a replaceRegion:MTLRegionMake2D(0,0,8,4) mipmapLevel:0 slice:i withBytes:pixels bytesPerRow:32 bytesPerImage:128];
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:p];
        [enc setTexture:a atIndex:0];
        [enc setTexture:v atIndex:1];
        [enc setBuffer:out offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(3,1,1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"command %@", cb.error); return 1; }
        int failed = 0;
        for (unsigned i = 0; i < 3; ++i) {
            unsigned *r = (unsigned *)out.contents + i * 4;
            printf("slice %u: %u x %u x %u, value %u\n", i, r[0], r[1], r[2], r[3]);
            failed |= r[0] != 17u || r[1] != 11u || r[2] != 5u || r[3] != 42 + i;
        }
        return failed;
    }
}
