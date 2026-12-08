// What a command buffer holds after it has run, and how many uncompleted ones a queue allows, checked on the card.
//
//   limit  a queue with all its places taken (64 unless asked otherwise) makes commandBuffer wait for one to complete; one released
//          uncommitted gives its place back, a completion handler can take the next one, and a wait that nothing ends gives up after 5 s
//   kept   500 command buffers kept alive after they ran, each given a 16 MB buffer: the buffers are given up, after the handlers
//   graph  an MPSGraph run 600 times into one result with no autorelease pool drained in between
//   tiles  500 times a kernel, an MPSGraph run that is not waited for and a kernel again, every command buffer kept
//
// A driver that keeps what a command buffer bound reached the kext's 4 GiB of host memory per process with such loops (Geekbench 7),
// MPS retried the refused allocation without end, and with an earlier form of this test the card's compute queues stayed dead until a
// restart. So a case fails at 2.5 GB of GPU memory, and the probe stops itself at 5 GB of footprint or 120 s. Run one case at a time
// on a driver that may fail. graph and tiles need a driver and translator that take MPSGraph's kernels.
//
//   clang++ -std=c++17 -fobjc-arc -O2 test/command-buffer-memory-probe.mm -framework Foundation -framework Metal -framework IOKit \
//       -framework MetalPerformanceShadersGraph -o /tmp/command-buffer-memory-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/command-buffer-memory-probe [limit|kept|graph|tiles]
// RDNA4_TEST_DRIVER names the driver executable to load by path (the bundle's air2amdgpu in Contents/Helpers is its translator);
// without it the probe runs on Metal's default device. All cases without a name.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#import <IOKit/IOKitLib.h>
#include <atomic>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
@end

static id<MTLDevice> dev;

static const double kEnough = 2500;   // MB of GPU memory at which a case gives up: well short of the refusal

static double allocatedMB() { return dev.currentAllocatedSize / 1e6; }

static uint64_t footprint()
{
    task_vm_info_data_t info;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) ? 0 : info.phys_footprint;
}

static void *watch(void *)
{
    for (int i = 0;; i++) {
        if (footprint() > 5ull << 30 || i > 1200) {
            printf("FAIL stopped by the watchdog: footprint %.1f GB after %d s\n", footprint() / 1e9, i / 10);
            fflush(stdout);
            _exit(3);
        }
        usleep(100000);
    }
}

static id<MTLComputePipelineState> markPipeline()
{
    NSString *source = @"#include <metal_stdlib>\n"
        "kernel void mark(device uint *out [[buffer(0)]], constant uint &value [[buffer(1)]], uint i [[thread_position_in_grid]])\n"
        "{ out[i] = value + i; }\n";
    NSError *error = nil;
    id<MTLFunction> f = [[dev newLibraryWithSource:source options:nil error:&error] newFunctionWithName:@"mark"];
    id<MTLComputePipelineState> p = f ? [dev newComputePipelineStateWithFunction:f error:&error] : nil;
    if (!p)
        printf("FAIL the kernel: %s\n", error.localizedDescription.UTF8String);
    return p;
}

static void mark(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> p, id<MTLBuffer> out, uint32_t value)
{
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:p];
    [e setBuffer:out offset:0 atIndex:0];
    [e setBytes:&value length:4 atIndex:1];
    [e dispatchThreads:MTLSizeMake(1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding];
}

// commandBuffer asked for on another thread: the semaphore is signalled once it has returned, the command buffer then in `into`
static dispatch_semaphore_t ask(id<MTLCommandQueue> queue, NSMutableArray *into)
{
    dispatch_semaphore_t got = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        @synchronized(into) {
            [into addObject:cb];
        }
        dispatch_semaphore_signal(got);
    });
    return got;
}

static bool within(dispatch_semaphore_t s, double seconds)
{
    return !dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)));
}

// `places` command buffers taken and not committed: the next is not given until one of them has run
static int full(id<MTLCommandQueue> queue, NSUInteger places, const char *what)
{
    NSMutableArray<id<MTLCommandBuffer>> *taken = [NSMutableArray array], *more = [NSMutableArray array];
    for (NSUInteger i = 0; i < places; i++)
        [taken addObject:[queue commandBuffer]];
    dispatch_semaphore_t got = ask(queue, more);
    const bool early = within(got, 0.5);
    [taken[0] commit];
    const bool after = early || within(got, 2);
    printf("%s limit, %s: one past %lu %s\n", !early && after ? "ok  " : "FAIL", what, (unsigned long)places,
           early ? "was given at once" : after ? "waited until one had run" : "was not given after one had run");
    for (NSUInteger i = 1; i < places; i++)
        [taken[i] commit];
    if (!after)
        within(got, 10);
    for (id<MTLCommandBuffer> cb in more)
        [cb commit];
    return early || !after;
}

static int limit()
{
    int fail = 0;
    @autoreleasepool {
        fail |= full([dev newCommandQueue], 64, "newCommandQueue");
        fail |= full([dev newCommandQueueWithMaxCommandBufferCount:4], 4, "WithMaxCommandBufferCount:4");
        if (@available(macOS 15.0, *)) {
            MTLCommandQueueDescriptor *d = [MTLCommandQueueDescriptor new];
            d.maxCommandBufferCount = 2;
            fail |= full([dev newCommandQueueWithDescriptor:d], 2, "WithDescriptor, 2");
        }
    }
    @autoreleasepool {
        id<MTLCommandQueue> one = [dev newCommandQueueWithMaxCommandBufferCount:1];
        @autoreleasepool {
            [one commandBuffer];
        }
        NSMutableArray<id<MTLCommandBuffer>> *next = [NSMutableArray array];
        const bool back = within(ask(one, next), 2);
        printf("%s limit, released uncommitted: its place %s\n", back ? "ok  " : "FAIL", back ? "came back" : "stayed taken");
        fail |= !back;
        [next.firstObject commit];
        [next.firstObject waitUntilCompleted];

        __block double took = -1;
        id<MTLCommandBuffer> cb = [one commandBuffer];
        [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
            const double began = CFAbsoluteTimeGetCurrent();
            id<MTLCommandBuffer> another = [one commandBuffer];
            took = CFAbsoluteTimeGetCurrent() - began;
            [another commit];
        }];
        [cb commit];
        [cb waitUntilCompleted];
        printf("%s limit, from a completion handler: the next command buffer after %.2f s\n", took >= 0 && took < 1 ? "ok  " : "FAIL", took);
        fail |= !(took >= 0 && took < 1);
    }
    @autoreleasepool {
        id<MTLCommandQueue> one = [dev newCommandQueueWithMaxCommandBufferCount:1];
        id<MTLCommandBuffer> kept = [one commandBuffer];
        const double began = CFAbsoluteTimeGetCurrent();
        id<MTLCommandBuffer> past = [one commandBuffer];
        const double took = CFAbsoluteTimeGetCurrent() - began;
        const bool gaveUp = past && took > 4 && took < 10;
        printf("%s limit, nothing to wait for: the next command buffer after %.1f s\n", gaveUp ? "ok  " : "FAIL", took);
        fail |= !gaveUp;
        [kept commit];
        [past commit];
        [past waitUntilCompleted];
    }
    return fail;
}

// 500 times a new 16 MB buffer, written by a kernel in a command buffer that is then kept
static int kept()
{
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    id<MTLComputePipelineState> p = markPipeline();
    if (!p)
        return 1;
    NSMutableArray<id<MTLCommandBuffer>> *buffers = [NSMutableArray array];
    __block int handled = 0;
    for (int i = 0; i < 500; i++) @autoreleasepool {
        if (allocatedMB() > kEnough) {
            printf("FAIL kept: %.0f MB held after %d command buffers\n", allocatedMB(), i);
            return 1;
        }
        id<MTLBuffer> out = [dev newBufferWithLength:16 << 20 options:MTLResourceStorageModeShared];
        if (!out) {
            printf("FAIL kept: buffer %d refused, %.0f MB allocated\n", i, allocatedMB());
            return 1;
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        const uint32_t value = 1000 * i;
        mark(cb, p, out, value);
        // the handler still finds the buffer whole: it is given up after the handlers have run
        [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
            if (((const uint32_t *)out.contents)[1023] == value + 1023)
                handled++;
        }];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || ((const uint32_t *)out.contents)[7] != value + 7) {
            printf("FAIL kept: command buffer %d, status %lu\n", i, (unsigned long)cb.status);
            return 1;
        }
        [buffers addObject:cb];
    }
    const double mb = allocatedMB();
    const bool bad = handled != 500 || mb > 600;
    printf("%s kept: %lu command buffers alive, %d handlers saw their buffer, %.0f MB allocated\n", bad ? "FAIL" : "ok  ",
           (unsigned long)buffers.count, handled, mb);
    return bad;
}

// MPSGraph's pad and add over 16 MB into one result, run 600 times with no autorelease pool drained in between, as Geekbench 7 runs
// its graphs
static int graph()
{
    enum { N = 1022, C = 4, RUNS = 600 };
    @autoreleasepool {
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        MPSGraph *g = [MPSGraph new];
        MPSGraphTensor *x = [g placeholderWithShape:@[ @1, @(N), @(N), @(C) ] dataType:MPSDataTypeFloat32 name:nil];
        MPSGraphTensor *p = [g padTensor:x withPaddingMode:MPSGraphPaddingModeZero leftPadding:@[ @0, @1, @1, @0 ]
                            rightPadding:@[ @0, @1, @1, @0 ] constantValue:0 name:nil];
        MPSGraphTensor *y = [g additionWithPrimaryTensor:p secondaryTensor:[g constantWithScalar:1 dataType:MPSDataTypeFloat32] name:nil];
        NSMutableData *in = [NSMutableData dataWithLength:(size_t)N * N * C * 4];
        for (size_t i = 0; i < in.length / 4; i++)
            ((float *)in.mutableBytes)[i] = i % 251;
        MPSGraphDevice *on = [MPSGraphDevice deviceWithMTLDevice:dev];
        MPSGraphTensorData *feed = [[MPSGraphTensorData alloc] initWithDevice:on data:in shape:@[ @1, @(N), @(N), @(C) ]
                                                                     dataType:MPSDataTypeFloat32];
        MPSGraphTensorData *last = [[MPSGraphTensorData alloc] initWithDevice:on
                                                                         data:[NSMutableData dataWithLength:(size_t)(N + 2) * (N + 2) * C * 4]
                                                                        shape:@[ @1, @(N + 2), @(N + 2), @(C) ]
                                                                     dataType:MPSDataTypeFloat32];
        NSDictionary *feeds = @{ x : feed }, *results = @{ y : last };
        for (int i = 0; i < RUNS; i++) {
            [g runWithMTLCommandQueue:queue feeds:feeds targetOperations:nil resultsDictionary:results];
            if (allocatedMB() > kEnough) {
                printf("FAIL graph: %.0f MB held after %d runs\n", allocatedMB(), i + 1);
                return 1;
            }
            if (i % 100 == 99)
                printf("     graph: run %d, %.0f MB allocated, footprint %.1f GB\n", i + 1, allocatedMB(), footprint() / 1e9);
        }
        NSMutableData *got = [NSMutableData dataWithLength:(size_t)(N + 2) * (N + 2) * C * 4];
        [last.mpsndarray readBytes:got.mutableBytes strideBytes:nil];
        const float *f = (const float *)got.bytes, *s = (const float *)in.bytes;
        size_t bad = 0;
        for (size_t r = 0; r < N + 2; r++)
            for (size_t c = 0; c < N + 2; c++)
                for (size_t k = 0; k < C; k++) {
                    const float want = r && c && r <= N && c <= N ? s[((r - 1) * N + c - 1) * C + k] + 1 : 1;
                    bad += f[(r * (N + 2) + c) * C + k] != want;
                }
        printf("%s graph: %d runs, %zu values off\n", bad ? "FAIL" : "ok  ", RUNS, bad);
        return bad != 0;
    }
}

// A network run over tiles, as Geekbench 7's inference workloads: a kernel of one's own, the graph run without waiting, a second
// kernel; 500 times with no autorelease pool drained
static int tiles()
{
    enum { N = 256, C = 4, W = 32, RUNS = 500 };
    @autoreleasepool {
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLComputePipelineState> p = markPipeline();
        if (!p)
            return 1;
        MPSGraph *g = [MPSGraph new];
        MPSGraphTensor *x = [g placeholderWithShape:@[ @1, @(N), @(N), @(C) ] dataType:MPSDataTypeFloat32 name:nil], *y = x;
        MPSGraphConvolution2DOpDescriptor *d =
            [MPSGraphConvolution2DOpDescriptor descriptorWithStrideInX:1 strideInY:1 dilationRateInX:1 dilationRateInY:1 groups:1
                                                          paddingStyle:MPSGraphPaddingStyleTF_SAME
                                                            dataLayout:MPSGraphTensorNamedDataLayoutNHWC
                                                         weightsLayout:MPSGraphTensorNamedDataLayoutHWIO];
        for (int layer = 0; layer < 5; layer++) {
            const int from = layer ? W : C, to = layer == 4 ? C : W;
            NSMutableData *w = [NSMutableData dataWithLength:(size_t)3 * 3 * from * to * 4];
            for (size_t i = 0; i < w.length / 4; i++)
                ((float *)w.mutableBytes)[i] = ((int)(i % 7) - 3) / (9.0f * from);
            MPSGraphTensor *weights = [g constantWithData:w shape:@[ @3, @3, @(from), @(to) ] dataType:MPSDataTypeFloat32];
            y = [g convolution2DWithSourceTensor:y weightsTensor:weights descriptor:d name:nil];
            if (layer < 4)
                y = [g reLUWithTensor:y name:nil];
        }
        NSMutableData *zeros = [NSMutableData dataWithLength:(size_t)N * N * C * 4];
        MPSGraphDevice *on = [MPSGraphDevice deviceWithMTLDevice:dev];
        MPSGraphTensorData *feed = [[MPSGraphTensorData alloc] initWithDevice:on data:zeros shape:@[ @1, @(N), @(N), @(C) ]
                                                                     dataType:MPSDataTypeFloat32];
        MPSGraphTensorData *out = [[MPSGraphTensorData alloc] initWithDevice:on data:zeros shape:@[ @1, @(N), @(N), @(C) ]
                                                                    dataType:MPSDataTypeFloat32];
        NSDictionary *feeds = @{ x : feed }, *results = @{ y : out };
        id<MTLBuffer> own = [dev newBufferWithLength:1 << 20 options:MTLResourceStorageModeShared];
        MPSGraphExecutionDescriptor *async = [MPSGraphExecutionDescriptor new];
        static std::atomic<int> done;
        NSMutableArray<id<MTLCommandBuffer>> *mine = [NSMutableArray array];
        double most = 0;
        for (int i = 0; i < RUNS; i++) {
            for (int half = 0; half < 2; half++) {
                if (half)
                    [g runAsyncWithMTLCommandQueue:queue feeds:feeds targetOperations:nil resultsDictionary:results executionDescriptor:async];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                mark(cb, p, own, i);
                [cb addCompletedHandler:^(id<MTLCommandBuffer>) { done++; }];
                [cb commit];
                [mine addObject:cb];
            }
            most = MAX(most, allocatedMB());
            const bool errored = i > 0 && mine[2 * i - 1].status == MTLCommandBufferStatusError;
            if (allocatedMB() > kEnough || errored) {
                printf("FAIL tiles: %s%.0f MB held after %d runs\n", errored ? "a command buffer failed, " : "", allocatedMB(), i + 1);
                [mine.lastObject waitUntilCompleted];
                return 1;
            }
            if (i % 100 == 99) {
                int running = 0;
                for (id<MTLCommandBuffer> b in mine)
                    running += b.status < MTLCommandBufferStatusCompleted;
                printf("     tiles: run %d, %.0f MB allocated, footprint %.1f GB, %d of my command buffers not run\n", i + 1, allocatedMB(),
                       footprint() / 1e9, running);
            }
        }
        [g runWithMTLCommandQueue:queue feeds:feeds targetOperations:nil resultsDictionary:results];
        [mine.lastObject waitUntilCompleted];
        int errors = 0;
        for (id<MTLCommandBuffer> b in mine)
            errors += b.status != MTLCommandBufferStatusCompleted;
        const double mb = allocatedMB();
        const bool bad = errors || done != 2 * RUNS || mb > 600;
        printf("%s tiles: %d runs, at most %.0f MB allocated, %.0f MB at the end, %d of %d command buffers failed\n", bad ? "FAIL" : "ok  ",
               RUNS, most, mb, errors, 2 * RUNS);
        return bad;
    }
}

// The device the probe runs on: the driver executable RDNA4_TEST_DRIVER names, loaded by path (nothing has to be installed), else Metal's
// default device (the installed driver, or one a shim loaded first).
static id<MTLDevice> openDevice()
{
    const char *path = getenv("RDNA4_TEST_DRIVER");
    if (!path)
        return MTLCreateSystemDefaultDevice();
    if (!dlopen(path, RTLD_NOW | RTLD_LOCAL)) {
        fprintf(stderr, "load: %s\n", dlerror());
        return nil;
    }
    Class cls = NSClassFromString(@"RDNA4MTLDevice");
    const char *loadedImage = cls ? class_getImageName(cls) : nullptr;
    struct stat requested{}, loaded{};
    if (!loadedImage || stat(path, &requested) || stat(loadedImage, &loaded) || requested.st_dev != loaded.st_dev ||
        requested.st_ino != loaded.st_ino) {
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

int main(int argc, const char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        const struct { const char *name; int (*run)(); } cases[] = { { "limit", limit }, { "kept", kept }, { "graph", graph },
                                                                      { "tiles", tiles } };
        const char *only = argc > 1 ? argv[1] : nullptr;
        bool known = !only;
        for (const auto &c : cases)
            known = known || !strcmp(only, c.name);
        if (!known) {
            fprintf(stderr, "usage: %s [limit|kept|graph|tiles]\n", argv[0]);
            return 1;
        }
        dev = openDevice();
        if (!dev) {
            fprintf(stderr, "no Metal device\n");
            return 1;
        }
        pthread_t t;
        pthread_create(&t, NULL, watch, NULL);
        printf("%s\n", dev.name.UTF8String);
        int fail = 0;
        for (const auto &c : cases)
            if (!only || !strcmp(only, c.name))
                fail |= c.run();
        printf("%s\n", fail ? "FAILED" : "passed");
        return fail;
    }
}
