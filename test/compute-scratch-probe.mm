// Compute kernels that need scratch memory (a local array indexed at run time, or more live values than there are registers, both kept
// in the private segment), checked on the card against the CPU, through a driver executable given by path: nothing has to be installed.
//
// WARNING: a kext without RDNA4_FLAG_SCRATCH sizes compute scratch for the chip's waves in all, but the register counts them per shader
// engine: such a kernel writes past the buffer, a VM fault, and the compute queues stay dead until a restart. The probe asks the kext
// first and dispatches nothing unless it reports the flag. Without the flag, or with RDNA4_SCRATCH=0, it only checks that the driver
// refuses the kernels: no pipeline is made and nothing runs. Do not remove that check to "try it anyway".
//
// The translator has to be the same tree's (<bundle>/Contents/Helpers/air2amdgpu, or $RDNA4_AIR2AMDGPU).
//
//   clang++ -std=c++17 -fobjc-arc -O2 -Iinclude -Iuserspace/rdna4-run test/compute-scratch-probe.mm -framework Foundation -framework Metal -framework IOKit -o /tmp/compute-scratch-probe
//   /tmp/compute-scratch-probe <bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>
#include <vector>
#include "librdna4.h"

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
- (rdna4_t *)gpu;
@end

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int cases, failures;
static bool allowed;   // the kext reports RDNA4_FLAG_SCRATCH and RDNA4_SCRATCH=0 is not set: the only case in which anything is dispatched
static bool stopped;   // a dispatch went wrong: no more of them

static void report(NSString *name, bool ok, NSString *detail)
{
    cases++;
    failures += !ok;
    printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", name.UTF8String, detail ? ": " : "", detail ? detail.UTF8String : "");
    fflush(stdout);
}

static NSError *dispatch(id<MTLComputePipelineState> state, id<MTLBuffer> in, id<MTLBuffer> out, NSUInteger threads)
{
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:state];
    [e setBuffer:in offset:0 atIndex:0];
    [e setBuffer:out offset:0 atIndex:1];
    [e dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    return cb.status == MTLCommandBufferStatusCompleted ? nil : (cb.error ?: [NSError errorWithDomain:@"probe" code:1 userInfo:nil]);
}

// One kernel `scr` (an index per thread in, a float out) and what the CPU says its thread i with index x gets; at most `most` threads
// (a dispatch has a second, and one that times out ends compute until a restart too).
static void check(NSString *what, NSUInteger most, NSString *body, float (^expect)(uint32_t i, uint32_t x))
{
    NSString *source = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void scr(device const uint *idx [[buffer(0)]], device float *out [[buffer(1)]], uint i [[thread_position_in_grid]])\n"
        "{\n%@}\n", body];
    NSError *error = nil;
    id<MTLLibrary> library = [dev newLibraryWithSource:source options:nil error:&error];
    if (!library) {
        report(what, false, error.localizedDescription);
        return;
    }
    id<MTLComputePipelineState> state = [dev newComputePipelineStateWithFunction:[library newFunctionWithName:@"scr"] error:&error];
    if (!allowed) {
        // the refusal, as the app gets it
        NSString *said = [error.localizedDescription stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        const bool refused = !state && [said containsString:@"bytes of scratch memory"];
        NSRange at = [said rangeOfString:@"the kernel needs"];
        report(what, refused, refused ? [NSString stringWithFormat:@"refused, \"%@\"; not dispatched", at.length ? [said substringFromIndex:at.location] : said]
                                      : state ? @"a pipeline was made, but it must be refused; not dispatched" : said);
        return;
    }
    if (!state) {
        report(what, false, error.localizedDescription);
        return;
    }
    // Growing dispatches, so that a failure shows how small it already is: two waves, then waves on every engine, then far more waves
    // than the scratch holds at once (the slots are used again as waves finish).
    for (NSUInteger n : {(NSUInteger)64, (NSUInteger)4096, (NSUInteger)1 << 16, (NSUInteger)1 << 20}) {
        if (stopped || n > most)
            return;
        id<MTLBuffer> idx = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
        uint32_t *x = (uint32_t *)idx.contents, seed = 99;
        for (NSUInteger i = 0; i < n; i++) {
            seed = seed * 22695477u + 1u;
            x[i] = seed;
        }
        memset(out.contents, 0, n * 4);
        NSError *why = dispatch(state, idx, out, n);
        NSUInteger wrong = 0;
        const float *got = (const float *)out.contents;
        for (NSUInteger i = 0; !why && i < n; i++)
            wrong += got[i] != expect((uint32_t)i, x[i]);
        stopped = why || wrong;
        report([NSString stringWithFormat:@"%@, %lu threads", what, (unsigned long)n], !why && !wrong,
               why ? why.localizedDescription : wrong ? [NSString stringWithFormat:@"%lu wrong", (unsigned long)wrong] : nil);
    }
}

// A thread fills `elements` floats of its own, then reads and bumps them at `steps` indices known only at run time.
static void localArray(int elements, int steps)
{
    NSString *body = [NSString stringWithFormat:
        @"  float tmp[%d];\n"
        "  for (uint k = 0; k < %d; k++) tmp[k] = (float)((k * 31u + i) & 1023u);\n"
        "  uint j = idx[i];\n"
        "  float s = 0;\n"
        "  for (uint k = 0; k < %d; k++) { j = j * 1664525u + 1013904223u; s += tmp[(j >> 8) %% %d]; tmp[(j >> 4) %% %d] += 1.0f; }\n"
        "  out[i] = s + tmp[idx[i] %% %d];\n", elements, elements, steps, elements, elements, elements];
    check([NSString stringWithFormat:@"a local array of %d floats", elements], 1 << 20, body, ^float(uint32_t i, uint32_t x) {
        std::vector<float> tmp(elements);
        for (int k = 0; k < elements; k++)
            tmp[k] = (float)((k * 31u + i) & 1023u);
        uint32_t j = x;
        float s = 0;
        for (int k = 0; k < steps; k++) {
            j = j * 1664525u + 1013904223u;
            s += tmp[(j >> 8) % elements];
            tmp[(j >> 4) % elements] += 1.0f;
        }
        return s + tmp[x % elements];
    });
}

// No array: `values` scalars carried through a loop, more than a wave has vector registers, so the compiler spills some of them.
// Small whole numbers throughout, so that float sums are exact in any order.
static void spills(int values)
{
    NSMutableString *body = [NSMutableString stringWithString:@"  uint x = idx[i];\n"];
    for (int v = 0; v < values; v++)
        [body appendFormat:@"  float v%d = float((x >> %d) & 15u);\n", v, v % 28];
    [body appendString:@"  for (uint k = 0; k < 2u + (x & 3u); k++) {\n"];
    for (int v = 0; v < values; v++)
        [body appendFormat:@"    v%d += v%d;\n", v, (v + 1) % values];
    [body appendString:@"  }\n  float s = 0;\n"];
    for (int v = 0; v < values; v++)
        [body appendFormat:@"  s += v%d * %d.0f;\n", v, 1 + v % 3];
    [body appendString:@"  out[i] = s;\n"];
    check([NSString stringWithFormat:@"%d live values, no array", values], 1 << 16, body, ^float(uint32_t, uint32_t x) {
        std::vector<float> v(values);
        for (int n = 0; n < values; n++)
            v[n] = (float)((x >> (n % 28)) & 15u);
        for (uint32_t k = 0; k < 2u + (x & 3u); k++)
            for (int n = 0; n < values; n++)
                v[n] += v[(n + 1) % values];
        float s = 0;
        for (int n = 0; n < values; n++)
            s += v[n] * (float)(1 + n % 3);
        return s;
    });
}

int main(int argc, const char **argv)
{
    @autoreleasepool {
        if (argc != 2) {
            fprintf(stderr, "usage: %s <native Metal bundle executable>\n", argv[0]);
            return 1;
        }
        unsetenv("RDNA4_ALLOW_SCRATCH");   // the driver decides what the translator is told
        void *driver = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!driver) {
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
        // asked of the device's own kext client; any doubt means no dispatch
        auto info = (kern_return_t (*)(rdna4_t *, rdna4_info_t *))dlsym(driver, "rdna4_info");
        rdna4_t *gpu = [(id<ProbeDevice>)dev gpu];
        rdna4_info_t now = {};
        if (!info || !gpu || info(gpu, &now)) {
            fprintf(stderr, "cannot ask the kext what it runs: nothing done\n");
            return 1;
        }
        if (now.flags & RDNA4_FLAG_WEDGED) {
            fprintf(stderr, "a dispatch has timed out on this boot: restart first\n");
            return 1;
        }
        const char *off = getenv("RDNA4_SCRATCH");
        allowed = (now.flags & RDNA4_FLAG_SCRATCH) && !(off && !atoi(off));
        printf("kext flags 0x%llx: RDNA4_FLAG_SCRATCH %s%s\n", (unsigned long long)now.flags, now.flags & RDNA4_FLAG_SCRATCH ? "set" : "not set",
               allowed ? ", dispatching" : ", nothing is dispatched, the kernels must be refused");
        fflush(stdout);
        queue = [dev newCommandQueue];
        localArray(64, 24);
        localArray(132, 24);
        localArray(1024, 16);
        spills(400);
        printf("%d of %d cases failed on %s\n", failures, cases, dev.name.UTF8String);
        return failures ? 1 : 0;
    }
}
