/*
 * RDNA4MTLDevice.m
 * AMDRadeonRDNA4
 *
 * The native-Metal spike's driver bundle (docs/native-metal-spike.md): the class Metal makes for our IOAccelerator service
 * (src/accelcensus.cpp, level 3: MetalPluginName "AMDRadeonRDNA4MTLDriver", MetalPluginClassName "RDNA4MTLDevice").
 *
 * Metal's loader (Tahoe 26.6.2, x86_64, read from the shared cache): getMetalPluginClassForService reads MetalPluginName,
 * gpu_bundle_find_trusted (libsystem_sandbox) finds <name>.bundle in /Library/GPUBundles (trusted: SIP filesystem protection off) or
 * /System/Library/Extensions, the class is MetalPluginClassName's (else the principal class) and must be a subclass of _MTLDevice; then
 * -[MTLIOAccelService initWithAcceleratorPort:deviceClass:] makes the device with [[class alloc] initWithAcceleratorPort:service].
 *
 * Gate 1: the device exists. Metal sends it MTLIOAccelDevice's private messages (_setAcceleratorService: right after the init,
 * _removeRequested on safe eject): those are answered here. Every class here logs a message it does not answer once
 * ("RDNA4MTL: <class> does not implement <selector>") and returns zeros of the protocol's return type, so the spike lists what is missing.
 *
 * Gate 2: buffers and compute. The device drives the card through the kext's runtime client (librdna4, RDNA4ComputeService: root only,
 * a GPU address space of the client's own):
 *   - buffers: rdna4_alloc_host, snooped system memory mapped into the task and the GPU (shared storage);
 *   - libraries: a metallib (file, URL or data), kept as it is; functions are names in it;
 *   - compute pipelines: the function translated from AIR by the translator in file mode (/usr/local/libexec/rdna4-air2amdgpu, or
 *     $RDNA4_AIR2AMDGPU) into a code object, loaded with rdna4_load; kernargs are the translator's ABI (tools/metal/m3/air2amdgpu.cpp);
 *   - command buffers run their dispatches in order, one rdna4_dispatch each (gate 8: on the device's work queue).
 * Gate 3: a render pass. Textures are linear 2D RGBA8 / BGRA8 in shared memory; a render pipeline's vertex and fragment functions are
 * translated into RGFX blobs (air2amdgpu.cpp translateShader); each draw is the PV host's (src/pvgpu.cpp runDraw), cut down: the proven
 * triangle stream (userspace/rdna4-run/gfx12tri.h, gfx12tricol.h with values between the stages) with the shaders' registers, target,
 * viewport and draw patched in, the stages' buffer tables in a state page, submitted as the client's own gfx IB (rdna4_submit_gfx_ib, a
 * boot with rdna4-gfx=2). A clear load action is done by the CPU (shared memory).
 * ponytail: one host allocation per set*Bytes.
 *
 * Gate 8: a queue. commit returns at once; one serial work queue per device runs the committed command buffers in commit order, calls
 * their scheduled and completed handlers and presents their drawables. Draws go out behind each other without waiting, each with its own
 * IB page and state page out of kSlots; anything else (a dispatch, a CPU clear, blit or build) first waits for the draws before it
 * (drainGfx), and so does the end of a command buffer. Blits are the CPU's (shared memory).
 * ponytail: one IB per draw (two rdna4_write calls and a submit each, ~64 us); one IB for a command buffer's draws when that matters.
 *
 * Gate 7: libraries from source. Metal's own compiler makes them for this device (_MTLDevice's newLibraryWithSource: and the rest, not
 * overridden): their functions (_MTLFunctionInternal) give their AIR as -bitcodeData, which the translator takes as it takes a metallib.
 *
 * Gate 9: on the screen. IOSurfaces (CAMetalLayer's drawables) and newBufferWithBytesNoCopy: memory are the app's own pages, mapped into
 * its GPU address space by the kext (rdna4_import_host); a command buffer presents its drawables once its work has run.
 *
 * Gate 10: 3D. Depth32Float textures in VRAM (64KB_2D, cleared by a copy of the value), the depth test and write; textures (linear RGBA8 /
 * BGRA8) and samplers in shaders, as T#s and S#s in the stages' tables; indexed and instanced draws.
 *
 * Gate 5: ray queries. Acceleration structures of triangle geometry are the device's own format (a stackless BVH, built by the CPU
 * as a command buffer's step, below); a kernel's intersect is translated into tools/metal/m3/rtlib.c's traversal of it.
 * Instances since 4b18ea6; a refit is a build afresh. ponytail: no compaction, cull modes or intersection functions.
 *
 * The device exists only in processes started with RDNA4_NATIVE_MTL=1 (the init returns nil elsewhere, which Metal skips): published
 * for every process, it was made in ControlCenter and the like, which crashed on the first missing message (2026-11-19).
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/CAMetalLayer.h>
#import <MetalFX/MetalFX.h>   // (its types; the classes are found by name, MetalFX is not linked)
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
@interface NSObject (RDNA4MetalPrivate)
- (id)newSerializedDescriptor;   // MTLVertexDescriptorInternal's (Metal.framework)
@end
#include <memory>
#include <os/lock.h>
#include <malloc/malloc.h>
#include <CommonCrypto/CommonDigest.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <dlfcn.h>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <map>
#include <spawn.h>
#include <sys/wait.h>
#include <crt_externs.h>
#include <execinfo.h>
#import <os/log.h>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <sys/sysctl.h>
#include <vector>
#include <unistd.h>
#include <stdlib.h>
#include <string>

// NSLog's %@ arguments are <private> in the unified log (WindowServer's messages were unreadable): the text, formatted, as public
#define RLOG(...) os_log(OS_LOG_DEFAULT, "%{public}s", [NSString stringWithFormat:__VA_ARGS__].UTF8String)
// The first `n` of a kind, logged ("RDNA4MTL trace: ..."), to see what a process (WindowServer) does with the device.
// A diagnostic switch: the environment's, else the first line of /var/tmp/<name> (WindowServer's environment cannot be set; read when
// the process first asks, so it takes a restart of it), else NULL. The file's value is kept for the process.
static const char *diagEnv(const char *name)
{
	if (const char *env = getenv(name))
		return env;

	// never destroyed: threads still commit while the process exits, and a destroyed mutex throws (screencapture crashed at its end
	// in VideoToolbox's pixel transfer, 2026-12-02)
	static std::mutex &lock = *new std::mutex;
	static std::map<std::string, std::string> &read = *new std::map<std::string, std::string>;
	std::lock_guard<std::mutex> hold(lock);
	auto it = read.find(name);

	if (it == read.end()) {
		char path[256], line[64] = "";
		snprintf(path, sizeof path, "/var/tmp/%s", name);
		if (FILE *f = fopen(path, "r")) {
			if (!fgets(line, sizeof line, f))
				line[0] = 0;
			fclose(f);
		}
		it = read.emplace(name, line).first;
	}

	return it->second.empty() ? NULL : it->second.c_str();
}

#define RTRACE(n, ...) do { static int seen_; if (__atomic_fetch_add(&seen_, 1, __ATOMIC_RELAXED) < (n)) RLOG(@"RDNA4MTL trace: " __VA_ARGS__); } while (0)

extern "C" {
#include "librdna4.h"
}
// Where WindowServer's time goes (window drags were slow, 2026-11-20): totals, logged every 5 s while there is work ("RDNA4MTL stats: ...").
enum RDNA4Stat { kStatBuffers, kStatDraws, kStatDrawUs, kStatDrainUs, kStatShadowBytes, kStatShadowUs, kStatSelfReads, kStatSelfReadBytes,
	             kStatDispatches, kStatDispatchUs, kStatSlotUs, kStatBuildUs, kStatWriteUs, kStatSubmitUs, kStatBarriers, kStatWaitUs, kStatRunUs, kStatEncodeUs, kStatRecordUs, kStatAllocs, kStatAllocUs, kStatFreeUs, kStatImports, kStatImportBytes, kStatAllocBytes, kStatSteps, kStatStepUs, kStatDrawnSurface, kStatDrawnOwn, kStatHeldIn, kStatHeldOut, kStatFramed, kStatVblMade, kStatVblCommitted, kStatVblDone, kStatMade0, kStatMade1, kStatMade2, kStatMade3, kStatMade4, kStatMade5, kStatIndexCpu, kStatIndexCpuUs, kStatIndexBusy, kStatCommitEarly, kStatCommitSurface, kStatCommitDrawable, kStatCommitHandler, kStatCommitBacklog, kStatCommitWaitUs, kStatCount };
static std::atomic<uint64_t> gStats[kStatCount], gLatencyMaxUs, gEncodeMaxUs, gStepMaxUs;   // gLatencyMaxUs: the longest commit to done since the last report
static std::atomic<int64_t> gHostLive, gHostCount, gOrderWaiting, gShadowLive, gShadowCount, gTexturesLive, gBuffersLive;   // gauges: host memory allocated (bytes, buffers), command buffers held back
static std::atomic<uint64_t> gLargeMipBytes, gLargeMipCount;
static std::atomic<uint64_t> gLargeMipHostPeak, gMipTailBytes, gMipTailCount;
static std::atomic<int64_t> gHeapBytes, gHeapTaken;   // heaps' memory, and their buffers' pieces of it
static uint64_t nowUs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000; }
static void statAdd(RDNA4Stat s, uint64_t v) { gStats[s] += v; }
static void statMax(std::atomic<uint64_t> &m, uint64_t v)
{
	for (uint64_t was = m; v > was && !m.compare_exchange_weak(was, v);)
		;
}
struct StatTime {   // the time until the end of the scope, added to a stat
	RDNA4Stat stat;
	uint64_t t0 = nowUs();
	~StatTime() { statAdd(stat, nowUs() - t0); }
};
static void statReport(void)
{
	static std::atomic<uint64_t> last;
	const uint64_t now = nowUs();
	uint64_t then = last;
	if (!then) {
		last = now;
		return;
	}
	if (now - then < 5000000 || !last.compare_exchange_strong(then, now))
		return;
	uint64_t v[kStatCount];
	for (int i = 0; i < kStatCount; i++)
		v[i] = gStats[i].exchange(0);
	const uint64_t worst = gLatencyMaxUs.exchange(0), worstEncode = gEncodeMaxUs.exchange(0), worstStep = gStepMaxUs.exchange(0), n = v[kStatBuffers] ?: 1;
	const double sec = (now - then) / 1e6;
	RLOG(@"RDNA4MTL stats: %.1f s: %llu command buffers, %llu draws (%.1f ms submitting), %.1f ms waiting for draws, shadows %.1f MB (%.1f ms), "
	     @"self-reads %llu %.1f MB copied on the card, %llu barriers on the card, %llu dispatches (%.1f ms); a draw's slot wait %.1f ms, build %.1f, writes %.1f, submit %.1f",
	     sec, v[kStatBuffers], v[kStatDraws], v[kStatDrawUs] / 1e3, v[kStatDrainUs] / 1e3, v[kStatShadowBytes] / 1e6, v[kStatShadowUs] / 1e3,
	     v[kStatSelfReads], v[kStatSelfReadBytes] / 1e6, v[kStatBarriers], v[kStatDispatches], v[kStatDispatchUs] / 1e3, v[kStatSlotUs] / 1e3,
	     v[kStatBuildUs] / 1e3, v[kStatWriteUs] / 1e3, v[kStatSubmitUs] / 1e3);
	RLOG(@"RDNA4MTL stats: a command buffer from commit to done %.2f ms (%.2f waiting for the queue, %.2f running), at most %.2f ms; "
	     @"made to committed %.2f ms (%.2f in its draw calls), at most %.2f", (v[kStatWaitUs] + v[kStatRunUs]) / 1e3 / n, v[kStatWaitUs] / 1e3 / n,
	     v[kStatRunUs] / 1e3 / n, worst / 1e3, v[kStatEncodeUs] / 1e3 / n, v[kStatRecordUs] / 1e3 / n, worstEncode / 1e3);
	RLOG(@"RDNA4MTL stats: drawn (covered) %.1f MB into IOSurfaces, %.1f MB into the device's own textures; surfaces held in VRAM: %.1f MB "
	     @"filled, %.1f MB written back", v[kStatDrawnSurface] / 1e6, v[kStatDrawnOwn] / 1e6, v[kStatHeldIn] / 1e6, v[kStatHeldOut] / 1e6);
	if (v[kStatIndexCpu] || v[kStatIndexBusy])
		RLOG(@"RDNA4MTL stats: index jobs on the CPU %llu (%.1f ms), %llu left to the card for memory in flight", v[kStatIndexCpu],
		     v[kStatIndexCpuUs] / 1e3, v[kStatIndexBusy]);
	if (v[kStatCommitEarly] || v[kStatCommitWaitUs])   // (a GL app's flushes: where its render thread waits for the work queue)
		RLOG(@"RDNA4MTL stats: commitAndWaitUntilSubmitted: %llu returned early; waited (%.1f ms) for a surface written %llu, drawables %llu, "
		     @"scheduled handlers %llu, the backlog %llu", v[kStatCommitEarly], v[kStatCommitWaitUs] / 1e3, v[kStatCommitSurface],
		     v[kStatCommitDrawable], v[kStatCommitHandler], v[kStatCommitBacklog]);
	if (v[kStatFramed])
		RLOG(@"RDNA4MTL stats: from display 0's VBL event (%llu command buffers within 20 ms of one): made %.2f ms, committed %.2f, done %.2f; "
		     @"made under 1, 2, 4, 6, 8 ms and later: %llu/%llu/%llu/%llu/%llu/%llu", v[kStatFramed], v[kStatVblMade] / 1e3 / v[kStatFramed],
		     v[kStatVblCommitted] / 1e3 / v[kStatFramed], v[kStatVblDone] / 1e3 / v[kStatFramed], v[kStatMade0], v[kStatMade1], v[kStatMade2],
		     v[kStatMade3], v[kStatMade4], v[kStatMade5]);
	RLOG(@"RDNA4MTL stats: %llu steps other than draws (%.1f ms, the longest %.2f ms)", v[kStatSteps], v[kStatStepUs] / 1e3, worstStep / 1e3);
	RLOG(@"RDNA4MTL stats: %llu buffers allocated (%.1f MB), %llu imported (%.1f MB): %.1f ms, freeing %.1f ms", v[kStatAllocs] - v[kStatImports],
	     v[kStatAllocBytes] / 1e6, v[kStatImports], v[kStatImportBytes] / 1e6, v[kStatAllocUs] / 1e3, v[kStatFreeUs] / 1e3);
	RLOG(@"RDNA4MTL stats: host memory %.1f MB in %lld buffers (shadows %.1f MB in %lld), %lld command buffers held back for one enqueued before them; "
	     @"%lld textures, %lld command buffers alive", gHostLive / 1e6, (long long)gHostCount, gShadowLive / 1e6, (long long)gShadowCount,
	     (long long)gOrderWaiting, (long long)gTexturesLive, (long long)gBuffersLive);
	if (gMipTailCount.load())
		RLOG(@"RDNA4MTL stats: VRAM mip tails %llu bytes in %llu textures, large mip host peak %llu bytes",
		     gMipTailBytes.load(), gMipTailCount.load(), gLargeMipHostPeak.load());
	if (gHeapBytes.load())
		RLOG(@"RDNA4MTL stats: heaps %.1f MB, %.1f MB of it in buffers", gHeapBytes / 1e6, gHeapTaken / 1e6);
}

#include "pvdraw.hpp"
#include "pm4.hpp"
#include "gfx12tri.h"
#include "gfx12tricol.h"
#include "gfx12trirun.h"
#include "rdna4mtlc.h"
#include "mtlkernels.h"
#include "fsr1_codeobj.h"

// The return-type-correct signature of a protocol method the class adopts (protocols it adopts included), else nil.
static const char *protocolTypes(Protocol *p, SEL sel)
{
	for (int required = 1; required >= 0; required--) {
		struct objc_method_description d = protocol_getMethodDescription(p, sel, required, YES);
		if (d.types)
			return d.types;
	}
	unsigned n = 0;
	Protocol *__unsafe_unretained *inner = protocol_copyProtocolList(p, &n);
	const char *types = NULL;
	for (unsigned i = 0; i < n && !types; i++)
		types = protocolTypes(inner[i], sel);
	free(inner);
	return types;
}

static NSMethodSignature *missingSignature(Class cls, SEL sel)
{
	// Looked up once a class and selector: walking the protocols for each call was 10 % of WindowServer's main thread while a window was
	// dragged (2026-12-01)
	static NSMutableDictionary<NSString *, NSMethodSignature *> *known;
	NSString *key = [NSString stringWithFormat:@"%p %p", (__bridge void *)cls, (void *)sel];
	@synchronized ([NSMethodSignature class]) {
		known = known ?: [NSMutableDictionary dictionary];
		if (NSMethodSignature *sig = known[key])
			return sig;
	}
	const char *types = NULL;
	for (Class c = cls; c && !types; c = class_getSuperclass(c)) {
		unsigned n = 0;
		Protocol *__unsafe_unretained *list = class_copyProtocolList(c, &n);
		for (unsigned i = 0; i < n && !types; i++)
			types = protocolTypes(list[i], sel);
		free(list);
	}
	NSMethodSignature *sig = [NSMethodSignature signatureWithObjCTypes:types ?: "@@:"];
	@synchronized ([NSMethodSignature class]) {
		known[key] = sig;
	}
	return sig;
}

static void missingCall(id obj, NSInvocation *inv)
{
	static NSMutableSet *logged;
	NSString *name = [NSString stringWithFormat:@"%@ does not implement %@", [obj class], NSStringFromSelector(inv.selector)];
	BOOL first;
	@synchronized ([NSObject class]) {
		if (!logged)
			logged = [NSMutableSet set];
		first = ![logged containsObject:name];
		[logged addObject:name];
	}
	if (first)
		RLOG(@"RDNA4MTL: %@", name);
	NSUInteger len = inv.methodSignature.methodReturnLength;
	if (len) {
		void *zero = calloc(1, len);
		[inv setReturnValue:zero];
		free(zero);
	}
}

#define RDNA4_ANSWER_MISSING                                                                                                               \
	-(NSMethodSignature *)methodSignatureForSelector : (SEL)sel                                                                         \
	{                                                                                                                                  \
		return [super methodSignatureForSelector:sel] ?: missingSignature([self class], sel);                                         \
	}                                                                                                                                  \
	-(void)forwardInvocation : (NSInvocation *)inv                                                                                     \
	{                                                                                                                                  \
		missingCall(self, inv);                                                                                                        \
	}

@interface _MTLDevice : NSObject   // Metal's own base class (exported by Metal.framework)
- (id)targetDeviceArchitecture;
- (id)compiler;
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error;
@end

@class RDNA4MTLBuffer, RDNA4MTLCommandBuffer;

@interface RDNA4MTLDevice : _MTLDevice <MTLDevice>   // MTLAddDevice asserts conformsToProtocol:@protocol(MTLDevice)
- (instancetype)initWithAcceleratorPort:(io_service_t)service;         // nil unless RDNA4_NATIVE_MTL is set
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;   // whatever the environment (the router's choice)
- (rdna4_t *)gpu;   // nil until the kext's runtime client is open
- (BOOL)gfx;
- (const rdna4_program_t *)mipPlanesKernel;
- (const rdna4_program_t *)copyPlaneKernel;
- (const rdna4_program_t *)copyPlane4Kernel;
- (NSError *)drainGfx;   // waits for the draws submitted so far (the work queue)
- (void)drainForUnload;
- (BOOL)canDispatchOnRing:(const rdna4_program_t *)k privateBytes:(uint32_t)privateBytes;
// A resource's gpuResourceID (argument buffers, MoltenVK's descriptor sets): the address of a 32-byte slot holding its T# or S#, which the
// translated shader loads as it loads a bound one's (air2amdgpu.cpp). handle 0: a new slot (0 back: none left); `words` written into it.
- (uint64_t)handle:(uint64_t)handle words:(const uint32_t *)words count:(unsigned)count;
- (void)freeHandle:(uint64_t)handle;
- (void)spareImage:(uint32_t[8])t;   // the T# of an unbound texture slot: one texel of the zeroed spare buffer
- (uint64_t)spareHandle;              // a T# slot holding that T# (an unbound texture handle)
- (BOOL)dropStandIns;
- (BOOL)registerDirtyVramBuffer:(RDNA4MTLBuffer *)buf;
- (void)snapshotDirtyVramForCommandBuffer:(RDNA4MTLCommandBuffer *)cb inPlace:(BOOL)inPlace;
- (uint64_t)vramRetireFence;
- (uint64_t)vramFencePassed;
- (void)invalidateComputeL2;
- (void)noteComputeL2Invalidated;
- (uint64_t)l2InvGen;
@end

static NSError *rdna4Error(NSString *what, kern_return_t kr)
{
	NSString *text = kr ? [NSString stringWithFormat:@"%@: %s (0x%x)", what, rdna4_error(kr), kr] : what;
	RLOG(@"RDNA4MTL: %@", text);
	return [NSError errorWithDomain:@"RDNA4MTL" code:kr userInfo:@{ NSLocalizedDescriptionKey : text }];
}

static void antiLagPace(id<MTLCommandBuffer> presenting);   // (Anti-Lag, at the end of the file)

// ---- buffers

// A piece of a heap's memory: its buffer's, until that is made aliasable or goes. (offset: from the heap's start; chunk, at: where it lies)
struct HeapPiece { rdna4_buffer_t buf; void *cpu; size_t chunk; uint64_t at, offset; bool vram; };
@interface RDNA4MTLHeap : NSObject <MTLHeap>
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLHeapDescriptor *)descriptor;
- (void)giveBack:(const HeapPiece *)piece;
@end

@interface RDNA4MTLBuffer : NSObject <MTLBuffer>
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device length:(NSUInteger)length options:(MTLResourceOptions)options;
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device heap:(RDNA4MTLHeap *)heap piece:(const HeapPiece *)piece length:(NSUInteger)length
                       options:(MTLResourceOptions)options;
// (memory the caller writes before the card reads any of it: not zeroed first)
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device length:(NSUInteger)length options:(MTLResourceOptions)options zeroed:(BOOL)zeroed;
// The caller's own page-aligned memory (newBufferWithBytesNoCopy:, an IOSurface's), mapped into the GPU (rdna4_import_host), not copied.
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device bytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options
                   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (void)keepOwner:(void (^)(void))release;   // called when the buffer goes
- (void)countAsShadow;                         // (the stats' gauge)
- (void)usedBy:(id<MTLCommandBuffer>)commandBuffer;   // (encoding) see resourceIdle
@property (readonly) BOOL imported, readOnly, vram, lazyUnimported;   // the caller's memory; mapped for the GPU to read only; in card VRAM; deferred import
@property BOOL stageChunk;
@property uint64_t l2UsedGen;
@property (readonly) BOOL reusedSameL2Gen;
- (const rdna4_buffer_t *)runtimeBuffer;        // its runtime buffer (an import's handle: rdna4_share_source)
- (kern_return_t)readVramAt:(uint64_t)offset into:(void *)dst length:(uint64_t)len;
- (kern_return_t)writeVramAt:(uint64_t)offset from:(const void *)src length:(uint64_t)len;
- (uint64_t)syncHostGpu;
- (BOOL)takeDirtyVramLo:(uint64_t *)lo hi:(uint64_t *)hi;
- (void)flushDirtyVramSync;
- (void)markGpuDirty;
- (BOOL)consumeGpuDirty;
- (void)ensureImported;
@end

// Host memory freed, kept 2 s for an allocation of the same size (at most kPoolBytes): Core Animation makes and drops a few textures and
// buffers a frame, each allocation and free a kext call of about 1 ms (2026-11-20). Handed out zeroed, as new memory is. At most kPoolCount:
// each holds one of the client's 8192 kext buffers (OpenMW makes 20000 small ones a second: with no limit on their number, its new
// textures were refused and showed black, 2026-11-23), and every allocation and free walks the list.
namespace {
struct Pooled { rdna4_t *gpu; rdna4_buffer_t buf; void *cpu; uint64_t bytes; CFAbsoluteTime at; uint64_t gen; };
constexpr uint64_t kPoolBytes = 128ull << 20;
constexpr size_t kPoolCount = 1024;
// The kext enforces 4 GiB of host memory per client (RDNA4Compute::kHostMaxClient). Leave headroom for new
// textures while the compositor still holds the previous frame's resources.
constexpr uint64_t kHostWorkingSet = 3ull << 30;
std::mutex &gPoolLock = *new std::mutex;
std::vector<Pooled> &gPool = *new std::vector<Pooled>;
uint64_t gPooledBytes;

uint64_t hostLiveBytes()
{
	return static_cast<uint64_t>(MAX(gHostLive.load(), (int64_t)0));
}

uint64_t hostWorkingSetBytes()
{
	std::lock_guard<std::mutex> hold(gPoolLock);
	return hostLiveBytes() + gPooledBytes;
}

// The entries older than 2 s out of the pool, freed by the caller (outside the lock).
void poolExpired(std::vector<Pooled> &out, CFAbsoluteTime now)
{
	for (size_t i = 0; i < gPool.size();)
		if (now - gPool[i].at > 2) {
			gPooledBytes -= gPool[i].bytes;
			out.push_back(gPool[i]);
			gPool[i] = gPool.back();
			gPool.pop_back();
		} else {
			i++;
		}
}

void poolFree(std::vector<Pooled> &freed)
{
	for (Pooled &p : freed)
		rdna4_free(p.gpu, &p.buf);
}

// (diagnostic, RDNA4_ALLOC_TRACE=n: every nth host buffer's maker logged, with the live buffers by length; RDNA4_ALLOC_LEN=bytes: only
// those of that length. Mixxx's leak, 2026-11-21)
void allocTrace(NSUInteger length, int change)
{
	static const int every = getenv("RDNA4_ALLOC_TRACE") ? atoi(getenv("RDNA4_ALLOC_TRACE")) : 0;
	static const unsigned long only = getenv("RDNA4_ALLOC_LEN") ? strtoul(getenv("RDNA4_ALLOC_LEN"), nullptr, 0) : 0;   // (or those of one length)
	static std::mutex lock;
	static std::map<NSUInteger, int64_t> live;
	static int made;
	if (every <= 0)
		return;
	std::lock_guard<std::mutex> hold(lock);
	live[length] += change;
	if (change < 0 || (only && length != only) || ++made % every)
		return;
	void *frames[16];
	const int n = backtrace(frames, 16);
	char **names = backtrace_symbols(frames, n);
	NSMutableString *stack = [NSMutableString string], *lengths = [NSMutableString string];
	for (int i = 2; i < n; i++)
		[stack appendFormat:@" | %s", names[i] + 4];
	free(names);
	for (auto &e : live)
		if (e.second > 20)
			[lengths appendFormat:@" %lu:%lld", (unsigned long)e.first, (long long)e.second];
	RLOG(@"RDNA4MTL: buffer %d of %lu bytes (live by length%@):%@", made, (unsigned long)length, lengths, stack);
}

bool poolTake(rdna4_t *gpu, uint64_t bytes, rdna4_buffer_t *buf, void **cpu, bool zero = true, uint64_t curGen = 0, bool *sameGen = nullptr)
{
	std::vector<Pooled> freed;
	uint64_t takenBytes = 0;
	bool pickedSameGen = false;
	const uint64_t maxOversize = bytes + std::max(bytes / 2, 256ull << 10);
	{
		std::lock_guard<std::mutex> hold(gPoolLock);
		poolExpired(freed, CFAbsoluteTimeGetCurrent());
		size_t bestFresh = gPool.size(), bestAny = gPool.size();
		for (size_t i = 0; i < gPool.size(); i++) {
			if (gPool[i].gpu != gpu || gPool[i].bytes < bytes || gPool[i].bytes > maxOversize)
				continue;
			if (bestAny == gPool.size() || gPool[i].bytes < gPool[bestAny].bytes)
				bestAny = i;
			if ((curGen == 0 || gPool[i].gen != curGen) &&
			    (bestFresh == gPool.size() || gPool[i].bytes < gPool[bestFresh].bytes)) {
				bestFresh = i;
				if (gPool[bestFresh].bytes == bytes)
					break;
			}
		}
		const size_t best = bestFresh < gPool.size() ? bestFresh : bestAny;
		if (best < gPool.size()) {
			*buf = gPool[best].buf, *cpu = gPool[best].cpu, takenBytes = gPool[best].bytes;
			pickedSameGen = curGen != 0 && gPool[best].gen == curGen;
			gPooledBytes -= takenBytes;
			gPool[best] = gPool.back();
			gPool.pop_back();
		}
	}
	if (sameGen)
		*sameGen = pickedSameGen;
	poolFree(freed);
	if (takenBytes && zero)
		memset(*cpu, 0, bytes);
	return takenBytes != 0;
}

void poolPut(rdna4_t *gpu, rdna4_buffer_t buf, void *cpu, uint64_t bytes, uint64_t gen = 0)
{
	const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
	std::vector<Pooled> freed;
	{
		std::lock_guard<std::mutex> hold(gPoolLock);
		poolExpired(freed, now);
		// The buffer being returned is still included in gHostLive.
		if (hostLiveBytes() + gPooledBytes <= kHostWorkingSet &&
		    gPooledBytes + bytes <= kPoolBytes && gPool.size() < kPoolCount) {
			gPool.push_back({ gpu, buf, cpu, bytes, now, gen });
			gPooledBytes += bytes;
		} else {
			freed.push_back({ gpu, buf, cpu, bytes, now, gen });
		}
	}
	poolFree(freed);
}

// Cached buffers still occupy the kext's memory and buffer quotas until freed.
bool poolPurge(rdna4_t *gpu)
{
	std::vector<Pooled> freed;
	{
		std::lock_guard<std::mutex> hold(gPoolLock);
		for (size_t i = 0; i < gPool.size();) {
			if (gPool[i].gpu != gpu) {
				i++;
				continue;
			}
			gPooledBytes -= gPool[i].bytes;
			freed.push_back(gPool[i]);
			gPool[i] = gPool.back();
			gPool.pop_back();
		}
	}
	poolFree(freed);
	return !freed.empty();
}

// Buffers of up to kSlabMax bytes out of 1 MiB slabs: a piece is no buffer of its own to the kext (handle 0), so it takes none of the
// client's 8192 buffer slots. Apple's GL renderer flushes its command buffer every 2048 draws when nothing else makes it (a GL app
// that draws without swapping: Mixxx behind the lock screen), and holds three or four buffers a draw until then, most of them 4096-byte
// index buffers: the 8192nd allocation was refused and the renderer aborted, 8 s after the screen was locked (2026-11-29). Slabs are
// kept for the process's life; a piece is handed out zeroed, as new memory is.
struct SlabPiece { rdna4_t *gpu; uint64_t at; void *cpu; uint64_t gen; };
constexpr uint64_t kSlabBytes = 1ull << 20, kSlabMax = 16384;
std::mutex &gSlabLock = *new std::mutex;
std::map<uint64_t, std::vector<SlabPiece>> &gSlabFree = *new std::map<uint64_t, std::vector<SlabPiece>>;   // by the pieces' size

bool slabTake(rdna4_t *gpu, uint64_t bytes, rdna4_buffer_t *buf, void **cpu, bool zero = true, uint64_t curGen = 0, bool *sameGen = nullptr)
{
	SlabPiece piece {};
	bool pickedSameGen = false;
	{
		std::lock_guard<std::mutex> hold(gSlabLock);
		std::vector<SlabPiece> &free = gSlabFree[bytes];

		size_t pick = free.size(), fallback = free.size();
		for (size_t i = 0; i < free.size(); i++) {
			if (free[i].gpu != gpu)
				continue;
			if (fallback == free.size())
				fallback = i;
			if (curGen == 0 || free[i].gen != curGen) {
				pick = i;
				break;
			}
		}
		if (pick == free.size())
			pick = fallback;
		if (pick < free.size()) {
			piece = free[pick];
			pickedSameGen = curGen != 0 && piece.gen == curGen;
			free.erase(free.begin() + static_cast<std::ptrdiff_t>(pick));
		}
	}

	if (!piece.cpu) {
		rdna4_buffer_t slab;
		void *base = nullptr;

		if (rdna4_alloc_host(gpu, kSlabBytes, &slab, &base))
			return false;

		std::lock_guard<std::mutex> hold(gSlabLock);
		std::vector<SlabPiece> &free = gSlabFree[bytes];

		for (uint64_t at = bytes; at + bytes <= kSlabBytes; at += bytes)
			free.push_back({ gpu, slab.gpu + at, static_cast<uint8_t *>(base) + at, 0 });

		piece = { gpu, slab.gpu, base, 0 };
		pickedSameGen = false;
	}

	if (sameGen)
		*sameGen = pickedSameGen;
	*buf = { 0, piece.at, bytes };
	*cpu = piece.cpu;
	if (zero)
		memset(*cpu, 0, bytes);

	return true;
}

// A device going away: its pieces must not be handed to another device made at its address (the client's close frees the slabs).
void slabForget(rdna4_t *gpu)
{
	std::lock_guard<std::mutex> hold(gSlabLock);

	for (auto &sized : gSlabFree) {
		std::vector<SlabPiece> &free = sized.second;

		free.erase(std::remove_if(free.begin(), free.end(), [gpu](const SlabPiece &p) { return p.gpu == gpu; }), free.end());
	}
}

void slabPut(rdna4_t *gpu, rdna4_buffer_t buf, void *cpu, uint64_t gen = 0)
{
	std::lock_guard<std::mutex> hold(gSlabLock);

	gSlabFree[buf.bytes].push_back({ gpu, buf.gpu, cpu, gen });
}

// `zero`: handed out zeroed, as new memory is; not for memory the caller writes all of before the card reads it (staging chunks)
kern_return_t allocHostBuffer(rdna4_t *gpu, uint64_t bytes, rdna4_buffer_t *buf, void **cpu, bool zero = true, uint64_t curGen = 0, bool *sameGen = nullptr)
{
	if (bytes <= kSlabMax && slabTake(gpu, bytes, buf, cpu, zero, curGen, sameGen))
		return KERN_SUCCESS;

	if (poolTake(gpu, bytes, buf, cpu, zero, curGen, sameGen))
		return KERN_SUCCESS;
	if (sameGen)
		*sameGen = false;
	kern_return_t kr = rdna4_alloc_host(gpu, bytes, buf, cpu);
	if (kr == kIOReturnNoResources && poolPurge(gpu))
		kr = rdna4_alloc_host(gpu, bytes, buf, cpu);
	return kr;
}

// A buffer over the kext's largest (RDNA4Compute::kHostMaxBuffer, 256 MiB): memory of this process's own, imported in pieces whose GPU
// addresses follow one another. The kext hands out a client's addresses first fit, so pieces imported one after another do, unless they
// fell into a hole that does not hold them all: those are held aside, which fills the hole, and the pieces are taken again. The pieces
// are all of one size, the memory rounded up to hold them: a smaller last piece fitted a hole the others did not, every time. The kext
// does not count imports in a client's host memory (kHostMaxClient), so there are limits here. Geekbench 7 asks for a managed buffer of
// 573723936 bytes (2026-12-05).
constexpr uint64_t kPieceMax = 256ull << 20, kLargeMax = 2ull << 30, kLargeTotal = 4ull << 30;
constexpr size_t kPiecesAside = 32;
std::mutex &gLargeLock = *new std::mutex;   // one buffer's pieces at a time: made at the same time, two take each other's next addresses
std::atomic<uint64_t> gLargeBytes;

void largeFree(rdna4_t *gpu, std::vector<rdna4_buffer_t> &pieces, void *cpu, uint64_t span)
{
	for (rdna4_buffer_t &piece : pieces)
		rdna4_free(gpu, &piece);   // unmapped and unwired
	pieces.clear();
	vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(cpu), span);
	gLargeBytes -= span;
}

// `bytes`: over kPieceMax, a multiple of 4096. The memory is new, so zeroed.
kern_return_t largeAlloc(rdna4_t *gpu, uint64_t bytes, rdna4_buffer_t *buf, void **cpu, std::vector<rdna4_buffer_t> &pieces)
{
	if (bytes > kLargeMax)
		return kIOReturnNoResources;
	const uint64_t count = (bytes + kPieceMax - 1) / kPieceMax;
	const uint64_t size = ((bytes + count - 1) / count + 0xffff) & ~0xffffull;   // the kext's addresses come in 64 KiB
	const uint64_t span = count * size;
	if (gLargeBytes.fetch_add(span) + span > kLargeTotal) {
		gLargeBytes -= span;
		return kIOReturnNoResources;
	}
	vm_address_t base = 0;
	if (vm_allocate(mach_task_self(), &base, span, VM_FLAGS_ANYWHERE)) {
		gLargeBytes -= span;
		return kIOReturnNoMemory;
	}
	kern_return_t kr = KERN_SUCCESS;
	{
		std::lock_guard<std::mutex> hold(gLargeLock);
		std::vector<rdna4_buffer_t> aside;
		while (!kr && pieces.size() < count) {
			rdna4_buffer_t piece;
			if ((kr = rdna4_import_host(gpu, reinterpret_cast<uint8_t *>(base) + pieces.size() * size, size, 0, &piece)))
				break;
			if (pieces.empty() || piece.gpu == pieces.back().gpu + size) {
				pieces.push_back(piece);
				continue;
			}
			rdna4_free(gpu, &piece);   // (its addresses may be where the next run starts)
			aside.insert(aside.end(), pieces.begin(), pieces.end());
			pieces.clear();
			if (aside.size() > kPiecesAside)
				kr = kIOReturnNoMemory;
		}
		if (!aside.empty())
			RTRACE(16, @"a buffer of %llu bytes: %zu pieces held aside for addresses that follow%s", bytes, aside.size(), kr ? ", and none did" : "");
		for (rdna4_buffer_t &piece : aside)
			rdna4_free(gpu, &piece);
	}
	if (kr) {
		largeFree(gpu, pieces, reinterpret_cast<void *>(base), span);
		return kr;
	}
	*buf = { pieces[0].handle, pieces[0].gpu, bytes };
	*cpu = reinterpret_cast<void *>(base);
	return KERN_SUCCESS;
}
}   // namespace

static void deviceIdle(RDNA4MTLDevice *device);   // (below: the device's work queue declared first)

// Whether the card is done with a resource, as Apple's GL-on-Metal renderer asks before the CPU writes it (glTexSubImage2D: -isWriteComplete):
// the last command buffer that used it (usedBy:, at encoding) complete, not waited for unless `wait`. deviceIdle waited for all of the
// device's work, the card's included, for a texture the card never used: Mixxx made one a frame from an image and its main thread stood
// there 4 % of the time (2026-11-30). One still encoding is not waited for (deviceIdle, as before). The work queue runs command buffers in
// commit order, so the last user complete is every earlier committed one too. IOSurfaces' textures drain as before: one surface can be
// several textures. RDNA4_RESIDLE=0 drains for every resource.
static BOOL resourceIdle(RDNA4MTLDevice *device, id<MTLCommandBuffer> last, BOOL onSurface, BOOL wait)
{
	static const BOOL on = !getenv("RDNA4_RESIDLE") || atoi(getenv("RDNA4_RESIDLE"));

	if (!on || onSurface) {
		deviceIdle(device);

		return YES;
	}

	if (!last || last.status >= MTLCommandBufferStatusCompleted)
		return YES;

	if (last.status < MTLCommandBufferStatusCommitted) {
		deviceIdle(device);

		return YES;
	}

	if (!wait)
		return NO;

	[last waitUntilCompleted];

	return YES;
}

// What the caches hold back for reuse (surfaces' imports, video planes' copies, freed host memory, held copies) given up; NO when they
// held nothing. Tried once where memory ran out: WindowServer's address space did with three 4K video players, and the texture it then
// lacked aborted it (2026-12-02).
static BOOL dropKept(rdna4_t *gpu, BOOL syncEvict = NO);
static std::atomic<bool> gClPrograms;    // this process runs OpenCL compute kernels via compiler plugin (canDispatchOnRing)

static BOOL isOpenCLProcess(void)
{
	if (gClPrograms.load(std::memory_order_acquire))
		return YES;
	static std::atomic<bool> gClLoaded{false};
	if (gClLoaded.load(std::memory_order_acquire))
		return YES;
	static std::atomic<uint32_t> gClCheckedCount{0};
	const uint32_t count = _dyld_image_count();
	if (count == gClCheckedCount.load(std::memory_order_acquire))
		return NO;
	for (uint32_t i = 0; i < count; i++) {
		const char *name = _dyld_get_image_name(i);
		if (name && strstr(name, "/OpenCL.framework/Versions/A/Libraries/")) {
			gClLoaded.store(true, std::memory_order_release);
			return YES;
		}
	}
	gClCheckedCount.store(count, std::memory_order_release);
	return NO;
}

static bool outOfMemory(kern_return_t kr)
{
	return kr == kIOReturnNoMemory || kr == kIOReturnNoResources;
}

static BOOL isWindowServer(void)
{
	static const BOOL ws = !strcmp(getprogname(), "WindowServer");
	return ws;
}

static BOOL vramManagedOn(void)
{
	static const char *const env = getenv("RDNA4_VRAM_MANAGED");
	if (env)
		return atoi(env) != 0;
	return !isWindowServer();
}

static BOOL deferredVramUploadOn(void)
{
	static const BOOL on = (!getenv("RDNA4_DEFERRED_UPLOAD") || atoi(getenv("RDNA4_DEFERRED_UPLOAD"))) && !isWindowServer();
	return on;
}

static BOOL asyncImportFreeOn(void)
{
	static const char *const env = getenv("RDNA4_ASYNC_IMPORT_FREE");
	return !env || atoi(env) != 0;
}

static BOOL lazyImportOn(void)
{
	static const char *const env = getenv("RDNA4_LAZY_IMPORT");
	return !env || atoi(env) != 0;
}

static BOOL clImportCacheOn(void)
{
	static const char *const env = getenv("RDNA4_CL_IMPORT_CACHE");
	return !env || atoi(env) != 0;
}

static uint64_t vmRegionObjectId(const void *ptr, uint64_t bytes)
{
	if (!ptr || !bytes)
		return 0;
	mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)ptr;
	mach_vm_size_t size = 0;
	natural_t depth = 1;
	vm_region_submap_info_data_64_t info = {};
	for (int tries = 0; tries < 8; tries++) {
		mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
		const kern_return_t kr = mach_vm_region_recurse(mach_task_self(), &addr, &size, &depth,
		                                                (vm_region_recurse_info_t)&info, &count);
		if (kr != KERN_SUCCESS)
			return 0;
		if (!info.is_submap) {
			const mach_vm_address_t start = (mach_vm_address_t)(uintptr_t)ptr;
			return (addr <= start && bytes <= size && start - addr <= size - bytes) ? info.object_id_full : 0;
		}
		depth++;
	}
	return 0;
}

static std::atomic<uint32_t> gAsyncImportFreePending{0};

static void asyncImportFreeInit(dispatch_queue_t *q, dispatch_group_t *grp, dispatch_semaphore_t *workers,
                                dispatch_semaphore_t *backpressure)
{
	static dispatch_queue_t sQueue;
	static dispatch_group_t sGroup;
	static dispatch_semaphore_t sWorkers;
	static dispatch_semaphore_t sBackpressure;
	static std::once_flag once;
	std::call_once(once, ^{
		sQueue = dispatch_queue_create("RDNA4MTL import free pool",
		                               dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_UTILITY, 0));
		sGroup = dispatch_group_create();
		sWorkers = dispatch_semaphore_create(4);
		sBackpressure = dispatch_semaphore_create(64);
	});
	*q = sQueue;
	*grp = sGroup;
	*workers = sWorkers;
	*backpressure = sBackpressure;
}

static bool drainImportedFree(void)
{
	if (!gAsyncImportFreePending.load(std::memory_order_acquire))
		return false;
	dispatch_queue_t q;
	dispatch_group_t grp;
	dispatch_semaphore_t workers, backpressure;
	asyncImportFreeInit(&q, &grp, &workers, &backpressure);
	dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
	return true;
}

static void importedFreeAsync(RDNA4MTLDevice *device, rdna4_buffer_t buf, void *cpu, NSUInteger length,
                              void (^deallocator)(void *, NSUInteger), void (^owner)(void))
{
	dispatch_queue_t q;
	dispatch_group_t grp;
	dispatch_semaphore_t workers, backpressure;
	asyncImportFreeInit(&q, &grp, &workers, &backpressure);
	dispatch_semaphore_wait(backpressure, DISPATCH_TIME_FOREVER);
	gAsyncImportFreePending.fetch_add(1, std::memory_order_release);
	dispatch_group_async(grp, q, ^{
		dispatch_semaphore_wait(workers, DISPATCH_TIME_FOREVER);
		{
			const StatTime timed { kStatFreeUs };
			rdna4_buffer_t b = buf;
			rdna4_free(device.gpu, &b);
		}
		dispatch_semaphore_signal(workers);
		if (deallocator)
			deallocator(cpu, length);
		if (owner)
			owner();
		gAsyncImportFreePending.fetch_sub(1, std::memory_order_release);
		dispatch_semaphore_signal(backpressure);
	});
}

struct CachedImport {
	rdna4_t *gpu;
	void *cpu;
	uint64_t bytes;
	uint64_t objId;
	BOOL readOnly;
	rdna4_buffer_t buf;
	CFAbsoluteTime at;
};
constexpr size_t kClImportCacheCount = 256;
constexpr uint64_t kClImportCacheBytes = 2048ull << 20;
constexpr double kClImportCacheTtl = 10.0;
static std::mutex &gClImportCacheLock = *new std::mutex;
static std::vector<CachedImport> &gClImportCache = *new std::vector<CachedImport>;
static uint64_t gClImportCacheBytes;

static bool clImportCacheTake(RDNA4MTLDevice *device, void *cpu, uint64_t bytes, uint64_t objId,
                              rdna4_buffer_t *outBuf, BOOL *outReadOnly)
{
	if (!device || !device.gpu || !objId)
		return false;
	rdna4_t *const gpu = device.gpu;
	const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
	std::vector<CachedImport> evicted;
	bool found = false;
	{
		std::lock_guard<std::mutex> hold(gClImportCacheLock);
		for (size_t i = 0; i < gClImportCache.size();) {
			CachedImport &e = gClImportCache[i];
			if (e.gpu == gpu && now - e.at > kClImportCacheTtl) {
				gClImportCacheBytes -= e.bytes;
				evicted.push_back(e);
				gClImportCache[i] = gClImportCache.back();
				gClImportCache.pop_back();
				continue;
			}
			if (e.gpu == gpu && e.cpu == cpu && e.bytes == bytes) {
				gClImportCacheBytes -= e.bytes;
				if (e.objId == objId) {
					*outBuf = e.buf;
					*outReadOnly = e.readOnly;
					found = true;
				} else {
					evicted.push_back(e);
				}
				gClImportCache[i] = gClImportCache.back();
				gClImportCache.pop_back();
				if (found)
					break;
				continue;
			}
			i++;
		}
	}
	for (const CachedImport &e : evicted) {
		if (asyncImportFreeOn()) {
			importedFreeAsync(device, e.buf, e.cpu, (NSUInteger)e.bytes, nil, nil);
		} else {
			const StatTime timed { kStatFreeUs };
			rdna4_buffer_t b = e.buf;
			rdna4_free(gpu, &b);
		}
	}
	return found;
}

static void clImportCachePut(RDNA4MTLDevice *device, void *cpu, uint64_t bytes, uint64_t objId,
                             BOOL readOnly, rdna4_buffer_t buf)
{
	if (!device || !device.gpu)
		return;
	if (!objId || bytes > kClImportCacheBytes) {
		if (asyncImportFreeOn()) {
			importedFreeAsync(device, buf, cpu, (NSUInteger)bytes, nil, nil);
		} else {
			const StatTime timed { kStatFreeUs };
			rdna4_buffer_t b = buf;
			rdna4_free(device.gpu, &b);
		}
		return;
	}
	rdna4_t *const gpu = device.gpu;
	const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
	std::vector<CachedImport> evicted;
	{
		std::lock_guard<std::mutex> hold(gClImportCacheLock);
		size_t gpuCount = 0;
		for (size_t i = 0; i < gClImportCache.size();) {
			CachedImport &e = gClImportCache[i];
			if (e.gpu == gpu && (now - e.at > kClImportCacheTtl || (e.cpu == cpu && e.bytes == bytes))) {
				gClImportCacheBytes -= e.bytes;
				evicted.push_back(e);
				gClImportCache[i] = gClImportCache.back();
				gClImportCache.pop_back();
				continue;
			}
			if (e.gpu == gpu)
				gpuCount++;
			i++;
		}
		while (gpuCount >= kClImportCacheCount || gClImportCacheBytes + bytes > kClImportCacheBytes) {
			size_t oldestIdx = SIZE_MAX;
			double oldestAt = HUGE_VAL;
			for (size_t i = 0; i < gClImportCache.size(); i++) {
				if (gClImportCache[i].gpu == gpu && gClImportCache[i].at < oldestAt) {
					oldestAt = gClImportCache[i].at;
					oldestIdx = i;
				}
			}
			if (oldestIdx == SIZE_MAX)
				break;
			gClImportCacheBytes -= gClImportCache[oldestIdx].bytes;
			evicted.push_back(gClImportCache[oldestIdx]);
			gClImportCache[oldestIdx] = gClImportCache.back();
			gClImportCache.pop_back();
			gpuCount--;
		}
		gClImportCache.push_back({ gpu, cpu, bytes, objId, readOnly, buf, now });
		gClImportCacheBytes += bytes;
	}
	for (const CachedImport &e : evicted) {
		if (asyncImportFreeOn()) {
			importedFreeAsync(device, e.buf, e.cpu, (NSUInteger)e.bytes, nil, nil);
		} else {
			const StatTime timed { kStatFreeUs };
			rdna4_buffer_t b = e.buf;
			rdna4_free(gpu, &b);
		}
	}
}

static bool clImportCachePurge(rdna4_t *gpu)
{
	std::vector<CachedImport> evicted;
	{
		std::lock_guard<std::mutex> hold(gClImportCacheLock);
		for (size_t i = 0; i < gClImportCache.size();) {
			if (!gpu || gClImportCache[i].gpu == gpu) {
				gClImportCacheBytes -= gClImportCache[i].bytes;
				evicted.push_back(gClImportCache[i]);
				gClImportCache[i] = gClImportCache.back();
				gClImportCache.pop_back();
			} else {
				i++;
			}
		}
	}
	for (CachedImport &e : evicted) {
		const StatTime timed { kStatFreeUs };
		rdna4_free(e.gpu, &e.buf);
	}
	return !evicted.empty();
}

static BOOL vramPoolOn(void)
{
	static const char *const env = getenv("RDNA4_VRAM_POOL");
	return !env || atoi(env) != 0;
}

struct PooledVram {
	rdna4_t *gpu;
	uint64_t bytes;
	rdna4_buffer_t buf;
	CFAbsoluteTime at;
	uint64_t readyFence;
	void *cpu;
	uint64_t cpuBytes;
	rdna4_buffer_t syncHost;
	bool dcc;   // mapped with AMDGPU_PTE_DCC (never cross-matched with a linear mapping)
};
constexpr size_t kVramPoolCount = 64;
constexpr uint64_t kVramPoolBytes = 1024ull << 20;
constexpr uint64_t kVramPoolHostBytes = 256ull << 20;
constexpr double kVramPoolTtl = 5.0;
static std::mutex &gVramPoolLock = *new std::mutex;
static std::vector<PooledVram> &gVramPool = *new std::vector<PooledVram>;
static uint64_t gVramPoolBytes;
static uint64_t gVramPoolHostBytes;

static void vramPoolFreeEntry(PooledVram e)
{
	if (e.syncHost.handle)
		rdna4_free(e.gpu, &e.syncHost);
	if (e.cpu && e.cpuBytes)
		vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(e.cpu), e.cpuBytes);
	if (e.buf.handle)
		rdna4_free(e.gpu, &e.buf);
}

static bool vramPoolTake(rdna4_t *gpu, uint64_t bytes, uint64_t passedFence, rdna4_buffer_t *out, void **outCpu = nullptr, rdna4_buffer_t *outSyncHost = nullptr, bool dcc = false)
{
	if (!gpu || !vramPoolOn())
		return false;
	const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
	std::vector<PooledVram> expired;
	PooledVram picked = {};
	bool found = false;
	{
		std::lock_guard<std::mutex> hold(gVramPoolLock);
		size_t exactIdx = SIZE_MAX, fallbackIdx = SIZE_MAX;
		for (size_t i = 0; i < gVramPool.size();) {
			PooledVram &e = gVramPool[i];
			if (e.gpu == gpu && now - e.at > kVramPoolTtl) {
				gVramPoolBytes -= e.bytes;
				gVramPoolHostBytes -= e.cpuBytes;
				expired.push_back(e);
				gVramPool[i] = gVramPool.back();
				gVramPool.pop_back();
				continue;
			}
			if (e.gpu == gpu && e.bytes == bytes && e.dcc == dcc && e.readyFence <= passedFence) {
				const bool hasCpu = e.cpu != nullptr;
				if (hasCpu == (outCpu != nullptr) && exactIdx == SIZE_MAX)
					exactIdx = i;
				else if (fallbackIdx == SIZE_MAX)
					fallbackIdx = i;
			}
			i++;
		}
		const size_t pick = exactIdx != SIZE_MAX ? exactIdx : fallbackIdx;
		if (pick != SIZE_MAX) {
			picked = gVramPool[pick];
			gVramPoolBytes -= picked.bytes;
			gVramPoolHostBytes -= picked.cpuBytes;
			gVramPool[pick] = gVramPool.back();
			gVramPool.pop_back();
			found = true;
		}
	}
	for (PooledVram &e : expired)
		vramPoolFreeEntry(e);
	if (!found)
		return false;
	*out = picked.buf;
	if (outCpu) {
		*outCpu = picked.cpu;
		if (outSyncHost)
			*outSyncHost = picked.syncHost;
	} else if (picked.cpu || picked.syncHost.handle) {
		picked.buf.handle = 0;
		vramPoolFreeEntry(picked);
	}
	return true;
}

static void vramPoolPut(rdna4_t *gpu, uint64_t bytes, rdna4_buffer_t buf, uint64_t readyFence = 0, void *cpu = nullptr, uint64_t cpuBytes = 0, rdna4_buffer_t syncHost = {}, bool dcc = false)
{
	if (!gpu || !buf.handle || !vramPoolOn() || bytes > kVramPoolBytes) {
		vramPoolFreeEntry({ gpu, bytes, buf, 0, 0, cpu, cpuBytes, syncHost, dcc });
		return;
	}
	const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
	std::vector<PooledVram> evicted;
	{
		std::lock_guard<std::mutex> hold(gVramPoolLock);
		size_t gpuCount = 0;
		for (size_t i = 0; i < gVramPool.size();) {
			PooledVram &e = gVramPool[i];
			if (e.gpu == gpu && now - e.at > kVramPoolTtl) {
				gVramPoolBytes -= e.bytes;
				gVramPoolHostBytes -= e.cpuBytes;
				evicted.push_back(e);
				gVramPool[i] = gVramPool.back();
				gVramPool.pop_back();
				continue;
			}
			if (e.gpu == gpu)
				gpuCount++;
			i++;
		}
		while (gpuCount >= kVramPoolCount || gVramPoolBytes + bytes > kVramPoolBytes) {
			size_t oldestIdx = SIZE_MAX;
			double oldestAt = HUGE_VAL;
			for (size_t i = 0; i < gVramPool.size(); i++) {
				if (gVramPool[i].gpu == gpu && gVramPool[i].at < oldestAt) {
					oldestAt = gVramPool[i].at;
					oldestIdx = i;
				}
			}
			if (oldestIdx == SIZE_MAX)
				break;
			gVramPoolBytes -= gVramPool[oldestIdx].bytes;
			gVramPoolHostBytes -= gVramPool[oldestIdx].cpuBytes;
			evicted.push_back(gVramPool[oldestIdx]);
			gVramPool[oldestIdx] = gVramPool.back();
			gVramPool.pop_back();
			gpuCount--;
		}
		const bool keepHost = cpu && cpuBytes == bytes && gVramPoolHostBytes + cpuBytes <= kVramPoolHostBytes;
		if (keepHost) {
			gVramPool.push_back({ gpu, bytes, buf, now, readyFence, cpu, cpuBytes, syncHost, dcc });
			gVramPoolHostBytes += cpuBytes;
		} else {
			gVramPool.push_back({ gpu, bytes, buf, now, readyFence, nullptr, 0, {}, dcc });
			if (cpu || syncHost.handle)
				evicted.push_back({ gpu, 0, {}, 0, 0, cpu, cpuBytes, syncHost });
		}
		gVramPoolBytes += bytes;
	}
	for (PooledVram &e : evicted)
		vramPoolFreeEntry(e);
}

static bool vramPoolPurge(rdna4_t *gpu)
{
	std::vector<PooledVram> evicted;
	{
		std::lock_guard<std::mutex> hold(gVramPoolLock);
		for (size_t i = 0; i < gVramPool.size();) {
			if (!gpu || gVramPool[i].gpu == gpu) {
				gVramPoolBytes -= gVramPool[i].bytes;
				gVramPoolHostBytes -= gVramPool[i].cpuBytes;
				evicted.push_back(gVramPool[i]);
				gVramPool[i] = gVramPool.back();
				gVramPool.pop_back();
			} else {
				i++;
			}
		}
	}
	for (PooledVram &e : evicted)
		vramPoolFreeEntry(e);
	return !evicted.empty();
}

@implementation RDNA4MTLBuffer {
	RDNA4MTLDevice *_device;
	rdna4_buffer_t _buf;
	void *_cpu;
	std::vector<rdna4_buffer_t> _large;   // a large buffer's pieces (largeAlloc): _buf is all of it, at the first one's address
	NSUInteger _length;
	MTLResourceOptions _options;
	void (^_deallocator)(void *, NSUInteger);   // an imported buffer's owner's
	void (^_owner)(void);
	uint64_t _allocated;   // host memory it allocated (the gauge)
	uint64_t _vramOwnedCpu;
	BOOL _shadow;
	BOOL _vram;
	uint64_t _vramOffset;
	RDNA4MTLHeap *_heap;   // a heap's buffer: its memory is _piece of the heap's, until it is made aliasable
	HeapPiece _piece;
	std::atomic<bool> _aliasable;
	std::atomic<bool> _lazyImport;
	os_unfair_lock _importLock;
	uint64_t _importObjId;
	rdna4_buffer_t _syncHost;
	BOOL _syncHostFailed;
	uint64_t _dirtyLo, _dirtyHi;
	std::atomic<bool> _hasDirty;
	std::atomic<bool> _gpuDirty;
	BOOL _inDirtyList;
	BOOL _stageChunk;
	uint64_t _l2UsedGen;
	BOOL _reusedSameL2Gen;
	__weak id<MTLCommandBuffer> _lastUser;   // (usedBy:)
}
@synthesize stageChunk = _stageChunk, l2UsedGen = _l2UsedGen, reusedSameL2Gen = _reusedSameL2Gen;
- (BOOL)isComplete { return resourceIdle(_device, _lastUser, NO, NO); }
- (void)waitUntilComplete { resourceIdle(_device, _lastUser, NO, YES); }   // (Sublime Text's GL)
- (void)usedBy:(id<MTLCommandBuffer>)commandBuffer { _lastUser = commandBuffer; }
- (id<MTLHeap>)heap { return _heap; }
- (NSUInteger)heapOffset { return _heap ? (NSUInteger)_piece.offset : 0; }
- (void)makeAliasable
{
	if (_heap && !_aliasable.exchange(true))
		[_heap giveBack:&_piece];
}
- (BOOL)isAliasable { return _aliasable; }
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device heap:(RDNA4MTLHeap *)heap piece:(const HeapPiece *)piece length:(NSUInteger)length
                       options:(MTLResourceOptions)options
{
	if (!(self = [super init]))
		return nil;
	_device = device;
	_heap = heap;
	_piece = *piece;
	_buf = piece->buf;
	_cpu = piece->cpu;
	_vram = piece->vram;
	_vramOffset = piece->vram ? piece->at : 0;
	_length = length;
	_options = options;
	return self;
}

- (void)keepOwner:(void (^)(void))release { _owner = release; }
- (void)countAsShadow
{
	_shadow = YES;
	gShadowLive += _allocated, gShadowCount += 1;
}
@synthesize label;

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device bytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options
                   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	if (!(self = [super init]) || !device.gpu)
		return nil;
	_importLock = OS_UNFAIR_LOCK_INIT;
	const uint64_t bytes = ((length ?: 1) + 4095) & ~4095ull;
	const MTLStorageMode sm = (MTLStorageMode)((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
	if (sm == MTLStorageModeManaged && length >= 2048 && isOpenCLProcess() && vramManagedOn()) {
		kern_return_t kr = vramPoolTake(device.gpu, bytes, [device vramFencePassed], &_buf) ? KERN_SUCCESS : rdna4_alloc(device.gpu, bytes, &_buf);
		if (outOfMemory(kr) && dropKept(device.gpu))
			kr = rdna4_alloc(device.gpu, bytes, &_buf);
		if (kr == KERN_SUCCESS) {
			if (!length || !rdna4_write(device.gpu, &_buf, 0, pointer, length)) {
				[device invalidateComputeL2];
				_vram = YES;
				_cpu = pointer;
				_device = device;
				_length = length;
				_options = options;
				_deallocator = deallocator;
				return self;
			}
			rdna4_free(device.gpu, &_buf);
			_buf = {};
		}
	}
	[device invalidateComputeL2];
	if (gClPrograms.load() && sm == MTLStorageModeShared && ((uintptr_t)pointer & 4095) == 0 && lazyImportOn()) {
		_lazyImport.store(true, std::memory_order_release);
		_cpu = pointer;
		_device = device;
		_length = length;
		_options = options;
		_deallocator = deallocator;
		return self;
	}
	const StatTime timed { kStatAllocUs };
	statAdd(kStatAllocs, 1), statAdd(kStatImports, 1), statAdd(kStatImportBytes, bytes);
	kern_return_t kr = ((uintptr_t)pointer & 4095) ? kIOReturnBadArgument : rdna4_import_host(device.gpu, pointer, bytes, 0, &_buf);

	if (outOfMemory(kr) && dropKept(device.gpu))
		kr = rdna4_import_host(device.gpu, pointer, bytes, 0, &_buf);

	// memory this process may only read (Core Animation's shared with WindowServer): for the GPU to read, so its updates are seen (copied,
	// the menu bar's app menus never changed after the first)
	if (kr == KERN_PROTECTION_FAILURE && !(kr = rdna4_import_host(device.gpu, pointer, bytes, RDNA4_HOST_READ_ONLY, &_buf)))
		_readOnly = YES;
	_imported = !kr;
	if (kr) {
		rdna4Error([NSString stringWithFormat:@"%lu bytes at %p into the GPU", (unsigned long)length, pointer], kr);
		return nil;
	}
	_cpu = pointer;
	_device = device;
	_length = length;
	_options = options;
	_deallocator = deallocator;
	return self;
}

- (void)ensureImported
{
	if (!_lazyImport.load(std::memory_order_acquire))
		return;
	os_unfair_lock_lock(&_importLock);
	if (_lazyImport.load(std::memory_order_relaxed)) {
		const uint64_t bytes = ((_length ?: 1) + 4095) & ~4095ull;
		const uint64_t objId = (gClPrograms.load() && clImportCacheOn() && !_deallocator && !_owner) ? vmRegionObjectId(_cpu, bytes) : 0;
		if (objId && clImportCacheTake(_device, _cpu, bytes, objId, &_buf, &_readOnly)) {
			_imported = YES;
			_importObjId = objId;
			_lazyImport.store(false, std::memory_order_release);
			os_unfair_lock_unlock(&_importLock);
			return;
		}
		const StatTime timed { kStatAllocUs };
		statAdd(kStatAllocs, 1), statAdd(kStatImports, 1), statAdd(kStatImportBytes, bytes);
		kern_return_t kr = rdna4_import_host(_device.gpu, _cpu, bytes, 0, &_buf);
		if (outOfMemory(kr) && dropKept(_device.gpu))
			kr = rdna4_import_host(_device.gpu, _cpu, bytes, 0, &_buf);
		if (kr == KERN_PROTECTION_FAILURE && !(kr = rdna4_import_host(_device.gpu, _cpu, bytes, RDNA4_HOST_READ_ONLY, &_buf)))
			_readOnly = YES;
		_imported = !kr;
		_importObjId = !kr ? objId : 0;
		if (kr)
			rdna4Error([NSString stringWithFormat:@"%lu bytes at %p into the GPU", (unsigned long)_length, _cpu], kr);
		_lazyImport.store(false, std::memory_order_release);
	}
	os_unfair_lock_unlock(&_importLock);
}

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device length:(NSUInteger)length options:(MTLResourceOptions)options
{
	return [self initWithDevice:device length:length options:options zeroed:YES];
}

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device length:(NSUInteger)length options:(MTLResourceOptions)options zeroed:(BOOL)zeroed
{
	if (!(self = [super init]) || !device.gpu)
		return nil;
	_importLock = OS_UNFAIR_LOCK_INIT;
	const uint64_t bytes = ((length ?: 1) + 4095) & ~4095ull;
	const MTLStorageMode sm = (MTLStorageMode)((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
	// Small buffers stay in the process's own memory whatever the process: a 4-byte counter in VRAM needs an upload (a copy the card
	// waits for) on every didModifyRange:, and Geekbench's 4 KiB-a-piece uploads raised its barrier count 20-170 % when the floor was
	// 1 byte (2026-12-11). A size that is worth a copy is worth VRAM; below 2048 it is not. RDNA4_VRAM_MIN_BYTES overrides the floor.
	static const char *const minVramEnv = getenv("RDNA4_VRAM_MIN_BYTES");
	static const NSUInteger kMinVramBytes = minVramEnv ? (NSUInteger)strtoull(minVramEnv, nullptr, 0) : 2048;
	if ((sm == MTLStorageModeManaged || (sm == MTLStorageModePrivate && !isWindowServer())) && length >= kMinVramBytes && vramManagedOn()) {
		void *pooledCpu = nullptr;
		rdna4_buffer_t pooledSyncHost = {};
		const bool wantManagedCpu = (sm == MTLStorageModeManaged);
		const uint64_t passedFence = [device vramFencePassed];
		kern_return_t kr = (wantManagedCpu ? vramPoolTake(device.gpu, bytes, passedFence, &_buf, &pooledCpu, &pooledSyncHost)
		                                   : vramPoolTake(device.gpu, bytes, passedFence, &_buf))
		                       ? KERN_SUCCESS
		                       : rdna4_alloc(device.gpu, bytes, &_buf);
		if (outOfMemory(kr) && dropKept(device.gpu))
			kr = rdna4_alloc(device.gpu, bytes, &_buf);
		if (kr == KERN_SUCCESS && wantManagedCpu) {
			if (pooledCpu) {
				_cpu = pooledCpu;
				_vramOwnedCpu = bytes;
				_syncHost = pooledSyncHost;
				if (zeroed && length)
					memset(_cpu, 0, length);
			} else {
				vm_address_t base = 0;
				if (!vm_allocate(mach_task_self(), &base, bytes, VM_FLAGS_ANYWHERE)) {
					_cpu = reinterpret_cast<void *>(base);
					_vramOwnedCpu = bytes;
				} else {
					rdna4_free(device.gpu, &_buf);
					_buf = {};
					kr = kIOReturnNoMemory;
				}
			}
		}
		const BOOL deferZero = zeroed && wantManagedCpu && deferredVramUploadOn() && length <= kPieceMax && (length & 3) == 0 && device.gfx;
		if (kr == KERN_SUCCESS && zeroed && !deferZero) {
			static const uint8_t kZeros[256 * 1024] = {};
			for (uint64_t off = 0; off < bytes && kr == KERN_SUCCESS; off += sizeof kZeros)
				kr = rdna4_write(device.gpu, &_buf, off, kZeros, MIN((uint64_t)sizeof kZeros, bytes - off));
			if (kr == KERN_SUCCESS)
				[device invalidateComputeL2];
			if (kr != KERN_SUCCESS) {
				if (_syncHost.handle) {
					rdna4_free(device.gpu, &_syncHost);
					_syncHost = {};
				}
				if (_vramOwnedCpu) {
					vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(_cpu), _vramOwnedCpu);
					_cpu = nullptr;
					_vramOwnedCpu = 0;
				}
				rdna4_free(device.gpu, &_buf);
				_buf = {};
			}
		}
		if (kr == KERN_SUCCESS) {
			_vram = YES;
			if (sm == MTLStorageModePrivate) {
				_cpu = nullptr;
				_vramOwnedCpu = 0;
			}
			_device = device;
			_length = length;
			_options = options;
			if (deferZero)
				[self deferVramUploadRange:NSMakeRange(0, length)];
			return self;
		}
	}
	const StatTime timed { kStatAllocUs };
	const uint64_t curGen = [device l2InvGen];
	bool sameGen = false;
	const auto take = [&] {
		return bytes <= kPieceMax ? allocHostBuffer(device.gpu, bytes, &_buf, &_cpu, zeroed, curGen, &sameGen)
		                          : (sameGen = false, largeAlloc(device.gpu, bytes, &_buf, &_cpu, _large));
	};
	kern_return_t kr = take();

	if (outOfMemory(kr) && dropKept(device.gpu))
		kr = take();

	_reusedSameL2Gen = sameGen ? YES : NO;

	const uint64_t actual = kr ? bytes : (_buf.bytes ?: bytes);
	statAdd(kStatAllocs, 1), statAdd(kStatAllocBytes, actual);
	if (kr) {
		rdna4Error([NSString stringWithFormat:@"a buffer of %lu bytes", (unsigned long)length], kr);
		if (kr == kIOReturnNoResources)
			RLOG(@"RDNA4MTL pressure: %llu bytes in %llu live large mipmapped textures, %llu host bytes including cache",
			     gLargeMipBytes.load(), gLargeMipCount.load(), hostWorkingSetBytes());
		return nil;
	}
	gHostLive += actual, gHostCount += 1;
	allocTrace(actual, +1);
	_allocated = actual;
	_device = device;
	_length = length;
	_options = options;
	return self;
}

- (void)dealloc
{
	if (_heap) {   // the memory is the heap's, which goes with its last buffer
		[self makeAliasable];
		if (_owner)
			_owner();
		return;
	}
	if (_lazyImport.load(std::memory_order_acquire)) {
		if (_deallocator)
			_deallocator(_cpu, _length);
		if (_owner)
			_owner();
		return;
	}
	if (_vram) {
		if (_buf.handle) {
			const uint64_t bytes = ((_length ?: 1) + 4095) & ~4095ull;
			const uint64_t retireFence = [_device vramRetireFence];
			if (_vramOwnedCpu == bytes && _cpu) {
				vramPoolPut(_device.gpu, bytes, _buf, retireFence, _cpu, _vramOwnedCpu, _syncHost);
				_syncHost = {};
				_vramOwnedCpu = 0;
				_cpu = nullptr;
			} else {
				vramPoolPut(_device.gpu, bytes, _buf, retireFence);
			}
			_buf.handle = 0;
		}
		if (_syncHost.handle) {
			rdna4_free(_device.gpu, &_syncHost);
			_syncHost = {};
		}
		if (_vramOwnedCpu)
			vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(_cpu), _vramOwnedCpu);
		if (_deallocator)
			_deallocator(_cpu, _length);
		if (_owner)
			_owner();
		return;
	}
	if (_imported && _buf.handle && gClPrograms.load()) {
		if (!_deallocator && !_owner && _importObjId && clImportCacheOn()) {
			const uint64_t bytes = ((_length ?: 1) + 4095) & ~4095ull;
			clImportCachePut(_device, _cpu, bytes, _importObjId, _readOnly, _buf);
			_buf.handle = 0;
			return;
		}
		if (asyncImportFreeOn()) {
			importedFreeAsync(_device, _buf, _cpu, _length, _deallocator, _owner);
			_buf.handle = 0;
			return;
		}
	}
	if (_cpu) {
		const StatTime timed { kStatFreeUs };
		if (!_large.empty())
			largeFree(_device.gpu, _large, _cpu, _large.size() * _large[0].bytes);
		else if (_allocated && !_buf.handle)
			slabPut(_device.gpu, _buf, _cpu, _l2UsedGen);
		else if (_allocated)
			poolPut(_device.gpu, _buf, _cpu, _allocated, _l2UsedGen);
		else
			rdna4_free(_device.gpu, &_buf);   // an imported range unmapped and unwired, not freed
	}
	gHostLive -= _allocated, gHostCount -= _allocated ? 1 : 0;
	if (_allocated)
		allocTrace(_allocated, -1);
	if (_shadow)
		gShadowLive -= _allocated, gShadowCount -= 1;
	if (_deallocator)
		_deallocator(_cpu, _length);
	if (_owner)
		_owner();
}


- (id<MTLDevice>)device { return _device; }
- (NSUInteger)length { return _length; }
- (void *)contents { return _cpu; }
- (uint64_t)gpuAddress { [self ensureImported]; return _buf.gpu; }
- (const rdna4_buffer_t *)runtimeBuffer { [self ensureImported]; return &_buf; }
- (MTLResourceOptions)resourceOptions { return _options; }
// the mode it was made with (its memory is host memory the card reads either way): Apple's GL-on-Metal renderer returns a buffer to the
// pool of its storageMode, and answered Shared, its Private index buffers went to the Shared pool, never taken again: Mixxx made a new
// one every frame until the client's buffer quota ran out (2026-11-21)
- (BOOL)vram { return _vram; }
- (BOOL)lazyUnimported { return _lazyImport.load(std::memory_order_acquire); }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (NSUInteger)allocatedSize { return (NSUInteger)_buf.bytes; }
- (kern_return_t)readVramAt:(uint64_t)offset into:(void *)dst length:(uint64_t)len
{
	[self flushDirtyVramSync];
	return rdna4_read(_device.gpu, &_buf, _vramOffset + offset, dst, len);
}
- (kern_return_t)writeVramAt:(uint64_t)offset from:(const void *)src length:(uint64_t)len
{
	[self flushDirtyVramSync];
	[_device invalidateComputeL2];
	return rdna4_write(_device.gpu, &_buf, _vramOffset + offset, src, len);
}
- (void)flushDirtyVramSync
{
	if (!_hasDirty.load(std::memory_order_acquire))
		return;
	os_unfair_lock_lock(&_importLock);
	if (!_hasDirty.load(std::memory_order_relaxed)) {
		os_unfair_lock_unlock(&_importLock);
		return;
	}
	const uint64_t lo = _dirtyLo, hi = _dirtyHi;
	_dirtyLo = _dirtyHi = 0;
	_hasDirty.store(false, std::memory_order_release);
	os_unfair_lock_unlock(&_importLock);
	if (lo < hi) {
		[_device invalidateComputeL2];
		rdna4_write(_device.gpu, &_buf, _vramOffset + lo, (const uint8_t *)_cpu + lo, hi - lo);
	}
}
- (BOOL)takeDirtyVramLo:(uint64_t *)lo hi:(uint64_t *)hi
{
	os_unfair_lock_lock(&_importLock);
	_inDirtyList = NO;
	if (!_hasDirty.load(std::memory_order_relaxed)) {
		os_unfair_lock_unlock(&_importLock);
		return NO;
	}
	*lo = _dirtyLo;
	*hi = _dirtyHi;
	_dirtyLo = _dirtyHi = 0;
	_hasDirty.store(false, std::memory_order_release);
	os_unfair_lock_unlock(&_importLock);
	return *lo < *hi;
}
- (BOOL)deferVramUploadRange:(NSRange)range
{
	if (!deferredVramUploadOn() || !_vram || !_cpu || _heap || !range.length || range.location >= _length ||
	    ((uintptr_t)_cpu & 4095) != 0 || _length > kPieceMax || (_length & 3) != 0 || !_device.gfx)
		return NO;
	const NSUInteger clampedLen = MIN(range.length, _length - range.location);
	const uint64_t lo = (uint64_t)range.location & ~3ull;
	const uint64_t hi = MIN((uint64_t)_length, ((uint64_t)(range.location + clampedLen) + 3ull) & ~3ull);
	if (lo >= hi)
		return YES;
	os_unfair_lock_lock(&_importLock);
	const bool hadDirty = _hasDirty.load(std::memory_order_relaxed);
	if (hadDirty && (lo > _dirtyHi + (256u << 10) || _dirtyLo > hi + (256u << 10))) {
		const uint64_t oldLo = _dirtyLo, oldHi = _dirtyHi;
		_dirtyLo = lo;
		_dirtyHi = hi;
		os_unfair_lock_unlock(&_importLock);
		if (oldLo < oldHi) {
			[_device invalidateComputeL2];
			rdna4_write(_device.gpu, &_buf, _vramOffset + oldLo, (const uint8_t *)_cpu + oldLo, oldHi - oldLo);
		}
		return YES;
	}
	if (hadDirty) {
		_dirtyLo = MIN(_dirtyLo, lo);
		_dirtyHi = MAX(_dirtyHi, hi);
	} else {
		_dirtyLo = lo;
		_dirtyHi = hi;
		_hasDirty.store(true, std::memory_order_release);
	}
	const BOOL needRegister = !_inDirtyList;
	if (needRegister)
		_inDirtyList = YES;
	os_unfair_lock_unlock(&_importLock);
	if (needRegister && ![_device registerDirtyVramBuffer:self]) {
		os_unfair_lock_lock(&_importLock);
		const uint64_t syncLo = _dirtyLo, syncHi = _dirtyHi;
		_dirtyLo = _dirtyHi = 0;
		_hasDirty.store(false, std::memory_order_release);
		_inDirtyList = NO;
		os_unfair_lock_unlock(&_importLock);
		if (syncLo < syncHi) {
			[_device invalidateComputeL2];
			rdna4_write(_device.gpu, &_buf, _vramOffset + syncLo, (const uint8_t *)_cpu + syncLo, syncHi - syncLo);
		}
	}
	return YES;
}
- (uint64_t)syncHostGpu
{
	if (!_vram || !_cpu || !_length || ((uintptr_t)_cpu & 4095) != 0)
		return 0;
	const uint64_t bytes = (_length + 4095) & ~4095ull;
	if (bytes > kPieceMax)
		return 0;
	os_unfair_lock_lock(&_importLock);
	if (!_syncHost.handle && !_syncHostFailed) {
		kern_return_t kr = rdna4_import_host(_device.gpu, _cpu, bytes, 0, &_syncHost);
		if (outOfMemory(kr) && dropKept(_device.gpu))
			kr = rdna4_import_host(_device.gpu, _cpu, bytes, 0, &_syncHost);
		if (kr != KERN_SUCCESS) {
			_syncHostFailed = YES;
			_syncHost = {};
		}
	}
	const uint64_t gpu = _syncHost.handle ? _syncHost.gpu : 0;
	os_unfair_lock_unlock(&_importLock);
	return gpu;
}
- (void)didModifyRange:(NSRange)range
{
	if (_vram && _cpu && range.length && range.location < _length) {
		const NSRange clamped = NSMakeRange(range.location, MIN(range.length, _length - range.location));
		if (![self deferVramUploadRange:clamped])
			[self writeVramAt:clamped.location from:(const uint8_t *)_cpu + clamped.location length:clamped.length];
	}
}
- (void)markGpuDirty { _gpuDirty.store(true, std::memory_order_release); }
- (BOOL)consumeGpuDirty { return _gpuDirty.exchange(false, std::memory_order_acq_rel); }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }

RDNA4_ANSWER_MISSING
@end

// ---- textures

static BOOL isBgra(MTLPixelFormat f) { return f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatBGRA8Unorm_sRGB; }

// What a colour attachment may be: the formats src/pvdraw.hpp colourInfo knows (as the PV host's targets).
static BOOL isTargetFormat(MTLPixelFormat f)
{
	switch (f) {
	case 70: case 71: case 80: case 81: case 115: case 110: case 65: case 10: case 25: case 90: case 94: case 103: case 104: case 63: case 53:
	case 55: case 105: case 125: case 92: case 30: case 13: case 12: case 32: case 72: case 22: case 62: case 112:
		return YES;
	default: return NO;
	}
}

// An IOSurface that WindowServer draws into (a display's frame: textures made as render targets), held in VRAM (rdna4-nativeheld=1, off
// by default): drawn and read there, and presented from there by the kext (rdna4_present_source). The rows drawn are written back into the
// surface when WindowServer goes idle, at least each second, and before a step of the CPU; the copy is filled from the surface again when
// its seed moved (the CPU wrote it) or the CPU touched it here. Drawn into in host memory, a blended 4K quad took 0.92 ms on the card, in
// VRAM 0.17 ms (2026-11-20); written back after every command buffer instead of presented from VRAM, the write-backs (3 GB/s) made it
// slower. One per surface, the same layout as the surface, decided when a texture is made (all its draws agree).
@interface RDNA4Held : NSObject
@property (readonly) RDNA4MTLDevice *device;
@property (readonly) uint64_t bytes;
@property (readonly) uint64_t gpu;   // the surface's first byte, in VRAM
- (NSError *)sync;                   // (work queue) the VRAM copy current before a use on the card
- (void)dirty:(uint64_t)lo to:(uint64_t)hi;   // (work queue) bytes of the surface drawn in VRAM
- (BOOL)writeBack:(NSError **)why;    // (work queue) the drawn bytes into the surface (on the card, not waited for): whether any were
- (void)owe;                          // (work queue) the bytes drawn so far owed to the surface, written back by writeBackOwed
- (uint64_t)writeBackOwed:(uint64_t)budget error:(NSError **)why;   // (work queue) up to `budget` of them (as writeBack): how many
- (void)present:(BOOL)on;             // the kext presents the surface's frames from the VRAM copy (or from its memory again)
@property (readonly) uint32_t surfaceID;
@property (readonly) IOSurfaceRef surface;
@property (readonly) BOOL drawn;       // (work queue) bytes drawn in VRAM are not written back yet
@property (readonly) BOOL presented;   // the kext presents it from VRAM (WindowServer's), or WindowServer reads it there (an app's)
@property (readonly) BOOL scanoutName; // WindowServer's internal CoreDisplay Scanout staging surface (kept idle-written only)
- (void)cpuTouched;                   // the CPU may have written the surface: filled again before the next use
@end
static RDNA4Held *heldFor(IOSurfaceRef surface, BOOL make, RDNA4MTLDevice *device, RDNA4MTLBuffer *host);
static BOOL isWindowServer(void);
static BOOL appHeld(void);
static BOOL heldOn(void);
static char kWorkQueueKey;   // (dispatch_get_specific) set on every device's work queue
static void heldReadBack(RDNA4Held *held, RDNA4MTLDevice *device);
static NSArray<RDNA4Held *> *heldDrainKept(void);
static void heldEvict(NSArray<RDNA4Held *> *evicted, BOOL sync);

// (WindowServer) An app's drawable that the app keeps in VRAM (an app's RDNA4Held, rdna4_share_source), mapped here for reading
// (rdna4_map_source): Core Animation composites it from the card's memory, not from the surface's (a 4K game's frame read over the bus
// each frame cost WindowServer ~18 ms of the card a frame: vkQuake 4K 18 fps, 2026-12-03). Checked again every 50 ms and when the
// surface's seed moves (the app may have stopped sharing it, or the CPU written the surface): then from the surface's memory again.
@interface RDNA4Shared : NSObject
- (uint64_t)gpu;   // the app's VRAM copy's first byte here, 0: none (read the surface's memory)
@end
static RDNA4Shared *sharedFor(IOSurfaceRef surface, RDNA4MTLDevice *device, uint64_t bytes);

// MTLTextureSwizzleChannels as RDNA4MTLTexture's _swizzle (pvdraw.hpp viewSel): red .. alpha a byte each
static uint32_t packSwizzle(MTLTextureSwizzleChannels s) { return s.red | s.green << 8 | s.blue << 16 | (uint32_t)s.alpha << 24; }

// BC1-BC3 (DXT1-5: Unity's textures, Daggerfall Unity's title and sky) kept as RGBA8 (sRGB for the sRGB ones: Metal's odd formats 131,
// 133, 135) and decoded on the CPU as their blocks come in (replaceRegion, the buffer-to-texture blits through it). The bytes of a block,
// 0: not one of them. ponytail: 4 bytes a texel in memory where the card could sample the blocks (IMG_FORMAT BC1-3) at 0.5-1.
static uint32_t bcBlockBytes(MTLPixelFormat f) { return f == 130 || f == 131 ? 8 : f >= 132 && f <= 135 ? 16 : 0; }

// A BC1 colour block's 4x4 texels as RGBA8 (`fourColour`: BC2's and BC3's, never the 3-colour mode with transparent black).
static void bcColour(const uint8_t *b, bool fourColour, uint8_t out[16][4])
{
	const uint32_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
	uint8_t pal[4][4];
	for (int k = 0; k < 2; k++) {
		const uint32_t c = k ? c1 : c0;
		pal[k][0] = (uint8_t)((c >> 11) * 255 / 31), pal[k][1] = (uint8_t)((c >> 5 & 63) * 255 / 63), pal[k][2] = (uint8_t)((c & 31) * 255 / 31);
		pal[k][3] = 255;
	}
	for (int ch = 0; ch < 3; ch++) {
		if (fourColour || c0 > c1) {
			pal[2][ch] = (uint8_t)((2 * pal[0][ch] + pal[1][ch] + 1) / 3);
			pal[3][ch] = (uint8_t)((pal[0][ch] + 2 * pal[1][ch] + 1) / 3);
		} else {
			pal[2][ch] = (uint8_t)((pal[0][ch] + pal[1][ch] + 1) / 2);
			pal[3][ch] = 0;
		}
	}
	pal[2][3] = 255, pal[3][3] = fourColour || c0 > c1 ? 255 : 0;
	const uint32_t idx = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
	for (int i = 0; i < 16; i++)
		memcpy(out[i], pal[idx >> (2 * i) & 3], 4);
}

// One block (`bytes` 8: BC1, 16: BC2 if `explicitAlpha`, else BC3) as 4x4 RGBA8 texels, row by row.
static void bcBlock(const uint8_t *b, uint32_t bytes, bool explicitAlpha, uint8_t out[16][4])
{
	if (bytes == 8) {
		bcColour(b, false, out);
		return;
	}
	bcColour(b + 8, true, out);
	if (explicitAlpha) {   // BC2: 4 bits a texel
		for (int i = 0; i < 16; i++)
			out[i][3] = (uint8_t)((b[i / 2] >> (4 * (i & 1)) & 15) * 17);
		return;
	}
	uint8_t a[8] = { b[0], b[1] };   // BC3: two end points, 3-bit indices
	for (int k = 2; k < 8; k++)
		a[k] = b[0] > b[1] ? (uint8_t)(((8 - k) * b[0] + (k - 1) * b[1] + 3) / 7)
		       : k < 6 ? (uint8_t)(((6 - k) * b[0] + (k - 1) * b[1] + 2) / 5) : k == 6 ? 0 : 255;
	uint64_t bits = 0;
	for (int k = 0; k < 6; k++)
		bits |= (uint64_t)b[2 + k] << (8 * k);
	for (int i = 0; i < 16; i++)
		out[i][3] = a[bits >> (3 * i) & 7];
}

@class RDNA4ReadCopy;
@interface RDNA4MTLTexture : NSObject <MTLTexture>
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLTextureDescriptor *)descriptor;
// Over an IOSurface (CAMetalLayer's drawables): its memory mapped into the GPU, its rows as the surface has them.
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)surface
                         plane:(NSUInteger)plane;
// The same, a view of the texture already over the surface if it is shadowed (one copy a surface and plane)
+ (instancetype)textureWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)surface
                            plane:(NSUInteger)plane;
- (void)clearTo:(MTLClearColor)colour;
// The clear as a 32-bit pattern over `bytes` from gpuBase (a 2D colour texture whose pixel is that pattern repeated), for the card to fill
- (BOOL)fillFor:(MTLClearColor)colour pattern:(uint32_t *)pattern bytes:(uint64_t *)bytes;
// A view (newTextureViewWithPixelFormat:...): the same memory from level `levels.location` on, read as `format` (of the same size a pixel).
- (instancetype)initViewOf:(RDNA4MTLTexture *)texture format:(MTLPixelFormat)format type:(MTLTextureType)type levels:(NSRange)levels
                    slices:(NSRange)slices;   // a Depth32Float texture: every pixel (the tiling does not matter for one value)
- (void)descriptor:(uint32_t[8])t;          // its T# for shaders (level 0)
- (void)descriptor:(uint32_t[8])t level:(NSUInteger)level;   // level `level` as an image of its own (explicit-LOD sampling)
- (BOOL)refresh;                            // an IOSurface's copy for the GPU made current (rows not 128-byte multiples); YES if copied
- (BOOL)refreshOnCard:(RDNA4MTLDevice *)device;   // (work queue) the same by the card, before the next draw; NO: not copied (refresh)
// The GPU drew into its copy (a shadowed render target): refresh leaves the copy alone until writeBack puts it into the surface (after the
// command buffer's draws). Before, the draws stayed in the copy and the next refresh put the surface's old pixels over them: WindowServer's
// menu titles strip on the 4K display (3752x60, 15040 bytes a row) read all zeros, its app menus never showed (2026-11-20).
- (void)viewMade:(RDNA4MTLTexture *)view;   // (a view's init) kept, weakly, by its root
- (void)usedBy:(id<MTLCommandBuffer>)commandBuffer;   // (encoding) see resourceIdle
- (void)moveToVram:(BOOL)keep;              // (encoding) see its definition
- (void)drewIntoShadow;
- (void)writeBack;
// (work queue) The copy's rows into the surface by the card, behind the draws on its ring, not waited for: NO when it cannot (too many
// rows, the surface's memory not mapped), and the CPU's writeBack is due once the draws are done. `generation`: the copy's state then;
// wroteBackOnCard: with it once the card is done: the surface is current again unless the copy was drawn since.
- (BOOL)writeBackOnCard:(RDNA4MTLDevice *)device generation:(uint32_t *)generation error:(NSError **)why;
- (void)wroteBackOnCard:(uint32_t)generation;
- (NSError *)generateMipmaps;
// (encoding) level `level` made from the one before by the card (rdna4_mip_planes): where both are and the kernel's layout; NO where the
// kernel cannot make it (an IOSurface's, an array, depth, samples, block compression, other than four bytes a pixel, a
// video plane's levels in VRAM: 16-bit channels, generateMipmapsInVram)
- (BOOL)mipLevel:(NSUInteger)level from:(uint64_t *)src to:(uint64_t *)dst layout:(uint32_t *)layout;
- (BOOL)mipInVram:(NSUInteger)level;
- (BOOL)vramTarget;
- (BOOL)managedInVram;   // a managed texture that moveToVram: moved to the card's memory: the CPU reaches it through the kext (transferTarget)
- (BOOL)copyVideoPlaneToMipBase:(RDNA4MTLTexture *)dst size:(MTLSize)size error:(NSError * __autoreleasing *)error;
- (NSError *)transferMip:(MTLRegion)region level:(NSUInteger)level bytes:(void *)bytes
                rowBytes:(NSUInteger)rowBytes upload:(BOOL)upload;
- (NSError *)transferTarget:(MTLRegion)region bytes:(void *)bytes rowBytes:(NSUInteger)rowBytes upload:(BOOL)upload;
// The same, `bytesPerImage` between the images of a 3D texture (0: rows only, as above)
- (NSError *)transferTarget:(MTLRegion)region bytes:(void *)bytes rowBytes:(NSUInteger)rowBytes bytesPerImage:(NSUInteger)bytesPerImage
                     upload:(BOOL)upload;
@property (readonly) RDNA4ReadCopy *readCopy;     // a copy kept current for draws reading their own target
@property (readonly) uint64_t spanBytes;          // from its first row's start to its last row's end
@property (readonly) uint64_t identity;           // where its first row is, as wrote() counts: in its IOSurface, else its GPU address
- (void)wroteAll;                                // all of its memory written (wrote())
- (void)written:(uint64_t)lo to:(uint64_t)hi;    // identity addresses written (wrote()): where its copy is behind
enum { kWrittenRanges = 8 };   // ranges kept apart (more: the two nearest merged); the menu bar's rows and the Dock's are two, not all between
- (uint32_t)takeWritten:(uint64_t[kWrittenRanges][2])out from:(uint64_t)lo to:(uint64_t)hi;   // those ranges' parts in [lo, hi) (their count),
                                                                                           // forgotten: the copy is to be made of them now
- (uint32_t)sampleOr;                       // the OR of some of its pixels' first 4 bytes (the trace)
- (NSString *)origin;                       // where its pixels are (the trace)
- (RDNA4MTLTexture *)level:(NSUInteger)level;   // level `level` as a texture of its own (kept): a render pass's attachment level
- (RDNA4MTLTexture *)level:(NSUInteger)level slice:(NSUInteger)slice;   // the same of an array's or a cube's slice
- (RDNA4MTLTexture *)depthLevel:(NSUInteger)level slice:(NSUInteger)slice;   // a depth cube's or array's image as a depth texture
@property (readonly) BOOL shadowed;         // the GPU reads a copy of an IOSurface's pixels (refresh)
@property (readonly) BOOL onSurface;        // an IOSurface's
@property (readonly) RDNA4Held *held;        // its IOSurface's pixels the GPU uses are in VRAM (rdna4-nativeheld=1)
@property (readonly) BOOL hasCustomSwizzle; // non-identity channel swizzle descriptor
- (void)holdAsDrawable;                     // (an app) a CAMetalLayer drawable's: drawn in VRAM, read there by WindowServer (appHeld)
- (void)heldRows:(uint32_t)y0 to:(uint32_t)y1 width:(uint32_t)x1;   // (work queue) rows drawn into its held copy (columns up to x1)
// A view of a buffer's memory (newLinearTextureWithDescriptor:): rows `bpr` apart from `offset`.
- (instancetype)initWithBuffer:(RDNA4MTLBuffer *)buffer descriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
                   bytesPerRow:(NSUInteger)bpr;
@property (readonly) BOOL isDepth;        // Depth32Float, Stencil8 or both in VRAM, 64KB_2D (as the PV host's buffers), for the depth block only
@property (readonly) BOOL sampleable;     // shaders may read it: a colour texture, or a depth texture's depth (not a Stencil8 one)
@property (readonly) uint64_t depthBytes;    // a depth texture's depth (Depth32Float) from gpuBase, 0: none
@property (readonly) uint64_t stencilBytes;  // its stencil (Stencil8) after the depth, 0: none
@property (readonly) uint64_t hizGpu;        // its GFX12 HiZ surface (own uncompressed VRAM), 0: none
@property (readonly) uint32_t hizWidth;      // HiZ width in 8x8 tiles (even)
@property (readonly) uint32_t hizHeight;     // HiZ height in 8x8 tiles (even)
@property BOOL hizValid;                     // YES after a full-surface depth clear; invalidated by depth writes with HiZ off or raw copies
@property (readonly) uint32_t samples;       // 2 or 4: a multisampled texture's samples, in VRAM, 64KB_2D (as the PV host's msaaSurface); else 1
@property (readonly) BOOL tiled2D;        // a 1x 2D private render target in SW_64KB_2D tiles (_tiledBytes bytes)
@property (readonly) uint64_t tiledBytes; // its whole 64 KiB tiles' bytes (spanBytes when tiled2D)
@property (readonly) BOOL dcc;            // its VRAM mapped with AMDGPU_PTE_DCC (gfx12 inline compression)
@property (readonly) uint64_t gpuBase;    // the first row's GPU address (page aligned)
@property (readonly) NSUInteger rowBytes; // a multiple of 256
@property (readonly) NSUInteger slicePitch; // a 3D texture's or an array's bytes from one image to the next (their rows 256-aligned)
@property (readonly) uint32_t bpp;        // bytes a pixel
@property (readonly) uint32_t gfxFormat;  // the image format of its T#s
@property (readonly) uint8_t *bytes;      // a colour texture's first pixel (the CPU's view)
@property (readonly) RDNA4MTLBuffer *memory;   // a colour texture's pixels
@end

static inline void markVramBufferGpuDirty(id resource)
{
	if ([resource isKindOfClass:[RDNA4MTLBuffer class]]) {
		RDNA4MTLBuffer *b = (RDNA4MTLBuffer *)resource;
		if (b.vram)
			[b markGpuDirty];
	} else if ([resource isKindOfClass:[RDNA4MTLTexture class]]) {
		RDNA4MTLBuffer *m = ((RDNA4MTLTexture *)resource).memory;
		if (m && m.vram)
			[m markGpuDirty];
	}
}

// The targets whose copies draws read (readCopy), with the range written since each was last copied: the card copies that only. All of a
// 4K target a pass, the copies were 4.4 GB/s on the bus while windows moved (2026-11-20). Kept by GPU address: views and textures of the
// same memory see each other's writes, by the IOSurface's ID where there is one (WindowServer makes several textures of a surface, each its
// own import at its own GPU address: by GPU address, their writes missed each other's copies, stale blocks in Safari's toolbar, 2026-11-20).
// Draws mark their scissor's rows; clears, CPU writes, compute and blits all of what they touch.
// ponytail: a write the device does not see (another process's, the CPU's through a buffer's contents) leaves its copy behind there.
// [lo, hi) into the sorted ranges r (n of them, kept apart: those that touch merged, the two nearest made one past kWrittenRanges)
static void rangesAdd(uint64_t r[kWrittenRanges][2], uint32_t *count, uint64_t lo, uint64_t hi)
{
	uint64_t t[kWrittenRanges + 1][2];
	uint32_t n = 0, k = 0;
	for (; k < *count && r[k][0] < lo; k++)
		memcpy(t[n++], r[k], sizeof t[0]);
	t[n][0] = lo, t[n++][1] = hi;
	for (; k < *count; k++)
		memcpy(t[n++], r[k], sizeof t[0]);
	uint32_t m = 0;
	for (uint32_t i = 0; i < n; i++)
		if (m && t[i][0] <= t[m - 1][1])
			t[m - 1][1] = MAX(t[m - 1][1], t[i][1]);
		else
			memcpy(t[m++], t[i], sizeof t[0]);
	if (m > kWrittenRanges) {
		uint32_t best = 0;
		for (uint32_t i = 1; i + 1 < m; i++)
			if (t[i + 1][0] - t[i][1] < t[best + 1][0] - t[best][1])
				best = i;
		t[best][1] = t[best + 1][1];
		memmove(t[best + 1], t[best + 2], (m - best - 2) * sizeof t[0]);
		m--;
	}
	memcpy(r, t, m * sizeof t[0]);
	*count = m;
}

struct RDNA4DirtyRect { uint32_t x0, y0, x1, y1; };
@interface RDNA4ReadCopy : NSObject {
@public
	RDNA4MTLTexture *_texture;
	RDNA4MTLDevice *__weak _device;
	uint64_t _identity, _spanBytes, _rowBytes;
	uint32_t _width, _height, _bpp, _seed;
	MTLPixelFormat _format;
	BOOL _fullDirty;
	std::vector<RDNA4DirtyRect> _rects;
}
- (instancetype)initWithTexture:(RDNA4MTLTexture *)texture device:(RDNA4MTLDevice *)device identity:(uint64_t)identity
                      spanBytes:(uint64_t)spanBytes rowBytes:(uint64_t)rowBytes width:(uint32_t)width height:(uint32_t)height
                            bpp:(uint32_t)bpp format:(MTLPixelFormat)format seed:(uint32_t)seed;
- (void)markAll;
- (void)markRectX0:(uint32_t)x0 y0:(uint32_t)y0 x1:(uint32_t)x1 y1:(uint32_t)y1;
- (void)markBytesFrom:(uint64_t)lo to:(uint64_t)hi;
- (uint32_t)takeWritten:(uint64_t[kWrittenRanges][2])out x0:(uint32_t)rx0 y0:(uint32_t)ry0 x1:(uint32_t)rx1 y1:(uint32_t)ry1;
- (uint32_t)takeWrittenRects:(RDNA4DirtyRect[kWrittenRanges])out x0:(uint32_t)rx0 y0:(uint32_t)ry0 x1:(uint32_t)rx1 y1:(uint32_t)ry1;
@end

static NSHashTable<RDNA4ReadCopy *> *gActiveReadCopies;
static std::atomic<BOOL> gHasReadCopies;
static NSMutableDictionary<NSNumber *, NSArray *> *gReadCopyKept;   // identity -> { RDNA4ReadCopy, last use (s), bytes }
static uint64_t gReadCopyKeptBytes;

static void wrote(uint64_t lo, uint64_t hi)
{
	if (lo >= hi || !gHasReadCopies.load(std::memory_order_relaxed))
		return;
	@synchronized([RDNA4MTLTexture class]) {
		for (RDNA4ReadCopy *rc in gActiveReadCopies)
			[rc markBytesFrom:lo to:hi];
	}
}

static void wroteRect(uint64_t identity, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
	if (x0 >= x1 || y0 >= y1 || !gHasReadCopies.load(std::memory_order_relaxed))
		return;
	@synchronized([RDNA4MTLTexture class]) {
		for (RDNA4ReadCopy *rc in gActiveReadCopies)
			if (rc->_identity == identity)
				[rc markRectX0:x0 y0:y0 x1:x1 y1:y1];
	}
}

static void readCopyInvalidate(uint64_t identity)
{
	if (!gHasReadCopies.load(std::memory_order_relaxed))
		return;
	@synchronized([RDNA4MTLTexture class]) {
		for (RDNA4ReadCopy *rc in gActiveReadCopies)
			if (rc->_identity == identity)
				[rc markAll];
	}
}

static void readCopyInvalidateSurface(uint32_t surfaceID)
{
	if (!surfaceID || !gHasReadCopies.load(std::memory_order_relaxed))
		return;
	const uint64_t tag = (1ull << 63) | ((uint64_t)surfaceID << 32);
	@synchronized([RDNA4MTLTexture class]) {
		for (RDNA4ReadCopy *rc in gActiveReadCopies)
			if ((rc->_identity & 0xffffffff00000000ull) == tag)
				[rc markAll];
	}
}

// (work queue) `rows` rows of `rowBytes` copied by the card, behind the draws on its ring, between memory of two row pitches
static NSError *copyRowsOnCard(RDNA4MTLDevice *device, uint64_t from, uint64_t fromPitch, uint64_t to, uint64_t toPitch, uint64_t rowBytes,
                               NSUInteger rows);

// (WindowServer) The copy of an IOSurface the card cannot use in place (a row pitch other than 128-byte multiples), shared by the textures
// it makes of the surface every frame and filled again only when the surface's seed moved: apps' GPU writes move it
// too (surfacesWritten). Kept 2 s after the last was made.
@interface RDNA4SharedShadow : NSObject
@property (readonly) RDNA4MTLBuffer *memory;   // in host memory; nil when the copy is in VRAM
@property (readonly) uint64_t vramGpu;          // the copy in VRAM (a video plane's: filled by the card only), 0 if not
- (BOOL)stale;          // the surface's seed moved since the copy was made: the seed now noted for refreshed
- (BOOL)writeRows:(const uint8_t *)rows pitch:(NSUInteger)pitch count:(NSUInteger)count bytes:(NSUInteger)bytes to:(NSUInteger)toPitch;   // (VRAM) by the CPU
- (void)refreshed;      // the copy made (or on its way, on the card)
@end

@implementation RDNA4SharedShadow {
	IOSurfaceRef _surface;
	RDNA4MTLDevice *_device;
	rdna4_buffer_t _vram;
	uint32_t _seed, _pending;
	BOOL _seeded;
}

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device surface:(IOSurfaceRef)surface bytes:(NSUInteger)bytes vram:(BOOL)vram
{
	if (!(self = [super init]))
		return nil;
	_device = device;
	if (vram) {   // (in host memory, as before, when VRAM cannot be had)
		kern_return_t kr = rdna4_alloc(device.gpu, bytes, &_vram);

		if (outOfMemory(kr) && dropKept(device.gpu))
			kr = rdna4_alloc(device.gpu, bytes, &_vram);

		static int logged;
		if (kr && logged++ < 4)
			rdna4Error([NSString stringWithFormat:@"a video plane's copy of %lu bytes in VRAM: in host memory instead", (unsigned long)bytes], kr);
		if (kr)
			_vram = rdna4_buffer_t {};
	}
	if (!_vram.handle && !(_memory = [[RDNA4MTLBuffer alloc] initWithDevice:device length:bytes options:MTLResourceStorageModeShared]))
		return nil;
	[_memory countAsShadow];
	_surface = (IOSurfaceRef)CFRetain(surface);
	return self;
}

- (uint64_t)vramGpu { return _vram.handle ? _vram.gpu : 0; }

- (BOOL)writeRows:(const uint8_t *)rows pitch:(NSUInteger)pitch count:(NSUInteger)count bytes:(NSUInteger)bytes to:(NSUInteger)toPitch
{
	for (NSUInteger y = 0; y < count; y++)
		if (rdna4_write(_device.gpu, &_vram, y * toPitch, rows + y * pitch, bytes))
			return NO;
	return YES;
}

- (void)dealloc
{
	if (_vram.handle)
		rdna4_free(_device.gpu, &_vram);
	if (_surface)   // (not when the init gave up)
		CFRelease(_surface);
}

- (BOOL)stale
{
	@synchronized(self) {
		_pending = IOSurfaceGetSeed(_surface);
		return !_seeded || _pending != _seed;
	}
}

- (void)refreshed
{
	@synchronized(self) {
		_seed = _pending, _seeded = YES;
	}
}
@end

static NSMutableDictionary<NSString *, NSArray *> *gShadowsKept;   // (sharedShadow's) {surface, plane, rows, height} -> {shadow, last use (s)}

static RDNA4SharedShadow *sharedShadow(RDNA4MTLDevice *device, IOSurfaceRef surface, NSUInteger plane, NSUInteger rowBytes, NSUInteger height,
                                       BOOL vram)
{
	NSMutableDictionary<NSString *, NSArray *> *kept;
	static CFAbsoluteTime swept;
	const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
	NSString *key = [NSString stringWithFormat:@"%u %lu %lu %lu", IOSurfaceGetID(surface), (unsigned long)plane, (unsigned long)rowBytes,
	                                           (unsigned long)height];
	@synchronized([RDNA4SharedShadow class]) {
		kept = gShadowsKept = gShadowsKept ?: [NSMutableDictionary dictionary];
		if (now - swept > 1) {
			swept = now;
			for (NSString *k in kept.allKeys)
				if (now - [kept[k][1] doubleValue] > 2)
					[kept removeObjectForKey:k];
		}
		RDNA4SharedShadow *s = kept[key][0];
		if (!s && !(s = [[RDNA4SharedShadow alloc] initWithDevice:device surface:surface bytes:rowBytes * height vram:vram]))
			return nil;
		kept[key] = @[ s, @(now) ];
		return s;
	}
}

// An IOSurface's memory mapped into the GPU, shared by the textures made of it and kept 2 s after the last was made: WindowServer makes
// textures of the same surfaces (the displays', the windows') every frame, and each import and its free were kext calls of about 1 ms,
// 2 s of every 5 while a window moved (2026-11-20). The import holds the surface.
static NSMutableDictionary<NSNumber *, NSArray *> *gImportsKept;   // (importedSurface's) ID -> {import, last use (s)}
static uint64_t gImportsKeptBytes;

// Release evicted IOSurface imports off the caller's thread so rdna4_free (which drains GPU work under rtLock)
// does not stall WindowServer's encoding/main thread.
static void importsReleaseAsync(NSArray<RDNA4MTLBuffer *> *evicted)
{
	if (!evicted.count)
		return;
	static dispatch_queue_t q;
	static std::once_flag once;
	std::call_once(once, ^{
		q = dispatch_queue_create("RDNA4MTL import free", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
	});
	dispatch_async(q, ^{ (void)evicted.count; });
}

// (@synchronized RDNA4MTLBuffer) Bound cached IOSurface host imports by TTL, count, and bytes (LRU).
static void importsTrimLocked(CFAbsoluteTime now, NSNumber *keepKey, NSMutableArray<RDNA4MTLBuffer *> *evicted)
{
	if (!gImportsKept.count)
		return;
	const BOOL ws = heldOn();
	const uint64_t maxBytes = ws ? (2048ull << 20) : (768ull << 20);
	const NSUInteger maxCount = ws ? 512 : 256;
	const double ttl = ws ? 8.0 : 5.0;

	for (NSNumber *k in gImportsKept.allKeys) {
		if (keepKey && [k isEqualToNumber:keepKey])
			continue;
		NSArray *entry = gImportsKept[k];
		if (now - [entry[1] doubleValue] > ttl) {
			RDNA4MTLBuffer *oldB = entry[0];
			gImportsKeptBytes = gImportsKeptBytes >= oldB.length ? gImportsKeptBytes - oldB.length : 0;
			[evicted addObject:oldB];
			[gImportsKept removeObjectForKey:k];
		}
	}

	while (gImportsKept.count > maxCount || gImportsKeptBytes > maxBytes) {
		NSNumber *oldestKey = nil;
		double oldestTime = HUGE_VAL;
		for (NSNumber *k in gImportsKept) {
			if (keepKey && [k isEqualToNumber:keepKey])
				continue;
			const double t = [gImportsKept[k][1] doubleValue];
			if (t < oldestTime) {
				oldestTime = t;
				oldestKey = k;
			}
		}
		if (!oldestKey)
			break;
		RDNA4MTLBuffer *oldB = gImportsKept[oldestKey][0];
		gImportsKeptBytes = gImportsKeptBytes >= oldB.length ? gImportsKeptBytes - oldB.length : 0;
		[evicted addObject:oldB];
		[gImportsKept removeObjectForKey:oldestKey];
	}
}

static RDNA4MTLBuffer *importedSurface(RDNA4MTLDevice *device, IOSurfaceRef surface, void *base, size_t bytes)
{
	NSMutableDictionary<NSNumber *, NSArray *> *kept;
	NSMutableArray<RDNA4MTLBuffer *> *evicted = [NSMutableArray array];
	static CFAbsoluteTime swept;
	const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
	NSNumber *key = @(IOSurfaceGetID(surface));
	RDNA4MTLBuffer *hit = nil;
	@synchronized([RDNA4MTLBuffer class]) {
		kept = gImportsKept = gImportsKept ?: [NSMutableDictionary dictionary];
		if (now - swept > 1) {
			swept = now;
			importsTrimLocked(now, key, evicted);
		}
		RDNA4MTLBuffer *b = kept[key][0];
		if (b && b.contents == base && b.length == bytes) {
			kept[key] = @[ b, @(now) ];
			hit = b;
		}
	}
	if (hit) {
		importsReleaseAsync(evicted);
		return hit;
	}
	CFRetain(surface);
	RDNA4MTLBuffer *b = [[RDNA4MTLBuffer alloc] initWithDevice:device bytesNoCopy:base length:bytes options:MTLResourceStorageModeShared
	                                               deallocator:^(void *p, NSUInteger n) { CFRelease(surface); }];
	if (!b) {
		CFRelease(surface);
		importsReleaseAsync(evicted);
		return nil;
	}
	@synchronized([RDNA4MTLBuffer class]) {
		if (NSArray *prev = kept[key]) {
			RDNA4MTLBuffer *oldB = prev[0];
			gImportsKeptBytes = gImportsKeptBytes >= oldB.length ? gImportsKeptBytes - oldB.length : 0;
			[evicted addObject:oldB];
		}
		kept[key] = @[ b, @(now) ];
		gImportsKeptBytes += b.length;
		importsTrimLocked(now, key, evicted);
	}
	importsReleaseAsync(evicted);
	return b;
}

// (WindowServer) Shadowed surfaces' first textures kept a while (textureWithDevice:...iosurface:): held weakly only, the copy was
// allocated and freed again for every frame, ~1400 host buffers each 5 s while a window moved (2026-12-08). Key -> {texture,
// last use (s), bytes}; at most 32 and 64 MiB, each 2 s after its last use (@synchronized RDNA4MTLTexture).
static NSMutableDictionary<NSString *, NSArray *> *gShadowKept;
static uint64_t gShadowKeptBytes;

static void shadowTrimLocked(CFAbsoluteTime now, NSString *keepKey)
{
	auto drop = [](NSString *k) {
		const uint64_t bytes = [gShadowKept[k][2] unsignedLongLongValue];
		gShadowKeptBytes = gShadowKeptBytes >= bytes ? gShadowKeptBytes - bytes : 0;
		[gShadowKept removeObjectForKey:k];
	};
	for (NSString *k in gShadowKept.allKeys)
		if (![k isEqualToString:keepKey] && now - [gShadowKept[k][1] doubleValue] > 2.0)
			drop(k);
	while (gShadowKept.count > 256 || gShadowKeptBytes > (128ull << 20)) {
		NSString *oldest = nil;
		double oldestAt = HUGE_VAL;
		for (NSString *k in gShadowKept)
			if (![k isEqualToString:keepKey] && [gShadowKept[k][1] doubleValue] < oldestAt)
				oldest = k, oldestAt = [gShadowKept[k][1] doubleValue];
		if (!oldest)
			break;
		drop(oldest);
	}
}

static NSUInteger shadowDropKept(void)
{
	@synchronized([RDNA4MTLTexture class]) {
		const NSUInteger n = gShadowKept.count;
		[gShadowKept removeAllObjects];
		gShadowKeptBytes = 0;
		return n;
	}
}

static void readCopyTrimLocked(CFAbsoluteTime now, NSNumber *keepKey, NSMutableArray<RDNA4ReadCopy *> *evicted)
{
	if (!gReadCopyKept.count)
		return;
	const BOOL ws = heldOn();
	const NSUInteger maxCount = ws ? 16 : 8;
	const uint64_t maxBytes = ws ? (256ull << 20) : (128ull << 20);
	auto drop = [&](NSNumber *k) {
		NSArray *entry = gReadCopyKept[k];
		const uint64_t bytes = [entry[2] unsignedLongLongValue];
		gReadCopyKeptBytes = gReadCopyKeptBytes >= bytes ? gReadCopyKeptBytes - bytes : 0;
		[evicted addObject:entry[0]];
		[gReadCopyKept removeObjectForKey:k];
	};
	for (NSNumber *k in gReadCopyKept.allKeys)
		if ((!keepKey || ![k isEqualToNumber:keepKey]) && now - [gReadCopyKept[k][1] doubleValue] > 5.0)
			drop(k);
	while (gReadCopyKept.count > maxCount || gReadCopyKeptBytes > maxBytes) {
		NSNumber *oldest = nil;
		double oldestAt = HUGE_VAL;
		for (NSNumber *k in gReadCopyKept)
			if ((!keepKey || ![k isEqualToNumber:keepKey]) && [gReadCopyKept[k][1] doubleValue] < oldestAt)
				oldest = k, oldestAt = [gReadCopyKept[k][1] doubleValue];
		if (!oldest)
			break;
		drop(oldest);
	}
}

static NSArray<RDNA4ReadCopy *> *readCopyDrainKept(void);
static void readCopyEvict(NSArray<RDNA4ReadCopy *> *evicted, BOOL sync);

static BOOL dropKept(rdna4_t *gpu, BOOL syncEvict)
{
	NSUInteger n = 0;

	@synchronized([RDNA4SharedShadow class]) {
		n += gShadowsKept.count;
		[gShadowsKept removeAllObjects];
	}

	// Drain and evict held VRAM copies before clearing gImportsKept so released RDNA4Held._host
	// references drop before we purge imported surfaces.
	NSArray<RDNA4Held *> *evicted = heldDrainKept();
	n += evicted.count;
	heldEvict(evicted, syncEvict);
	evicted = nil;

	NSArray<RDNA4ReadCopy *> *evictedCopies = readCopyDrainKept();
	n += evictedCopies.count;
	readCopyEvict(evictedCopies, syncEvict);
	evictedCopies = nil;

	@synchronized([RDNA4MTLBuffer class]) {
		n += gImportsKept.count;
		[gImportsKept removeAllObjects];
		gImportsKeptBytes = 0;
	}
	n += shadowDropKept();

	if (poolPurge(gpu))
		n++;

	if (vramPoolPurge(gpu))
		n++;

	if (clImportCachePurge(gpu))
		n++;

	if (drainImportedFree())
		n++;

	static int logged;

	if (n && logged++ < 8)
		RLOG(@"RDNA4MTL: out of memory: kept imports, copies, held VRAM copies and freed buffers given up");

	return n > 0;
}

static kern_return_t allocVram(RDNA4MTLDevice *device, uint64_t bytes, rdna4_buffer_t *out, BOOL syncEvict, BOOL allowPool = YES, BOOL dcc = NO)
{
	if (!device.gpu)
		return kIOReturnNotOpen;
	const uint64_t aligned = ((bytes ?: 1) + 4095) & ~4095ull;
	if (allowPool && vramPoolTake(device.gpu, aligned, [device vramFencePassed], out, nullptr, nullptr, dcc))
		return KERN_SUCCESS;
	kern_return_t kr = dcc ? rdna4_alloc_flags(device.gpu, aligned, RDNA4_VRAM_DCC, out) : rdna4_alloc(device.gpu, aligned, out);
	if (outOfMemory(kr)) {
		BOOL freed = dropKept(device.gpu, syncEvict);
		freed |= [device dropStandIns];
		if (freed)
			kr = dcc ? rdna4_alloc_flags(device.gpu, aligned, RDNA4_VRAM_DCC, out) : rdna4_alloc(device.gpu, aligned, out);
	}
	return kr;
}

// 1x private 2D render targets, MSAA and depth in GFX12 inline compression (AMDGPU_PTE_DCC + CB_FDCC_CONTROL + T# COMPRESSION_EN):
// RDNA4_DCC=0 turns it off for A/B.
static BOOL dccOn(void)
{
	static const char *const env = getenv("RDNA4_DCC");
	static const BOOL on = !(env && env[0] && !atoi(env));
	return on;
}

// GFX12 Hierarchical-Z (PA_SC_HIZ_*): RDNA4_HIZ=0 disables HiZ allocation and emission for A/B.
static BOOL hizOn(void)
{
	static const char *const env = diagEnv("RDNA4_HIZ");
	static const BOOL on = !env || !env[0] || atoi(env) != 0;
	return on;
}

// GFX12 hardware Pixel Wait Sync (PWS) for idleBarrier: keeps full CACHE_FLUSH_AND_INV_TS + GL2_WB, replaces the memory write +
// WAIT_REG_MEM polling loop with RELEASE_MEM(PWS_ENABLE) + ACQUIRE_MEM(CP_PFP, PWS_ENA). RDNA4_PWS_BARRIER=0 uses WAIT_REG_MEM.
static BOOL pwsBarrierOn(void)
{
	static const char *const env = getenv("RDNA4_PWS_BARRIER");
	static const BOOL on = !(env && env[0] && !atoi(env));
	return on;
}

// L1-B/L1-C: opt-in SDMA1 offload for gpuBarrier copies (RDNA4_SDMA_COPY=1). Synchronous gpuBarrier copies stay on inline
// CP_DMA by default: offloading multi-row copies breaks 128-slot batches and adds GFX<->SDMA1 round-trip latency.
static BOOL sdmaCopyOn(void)
{
	static const char *const env = getenv("RDNA4_SDMA_COPY");
	static const BOOL on = env && atoi(env) == 1;
	return on;
}

static uint64_t sdmaMinBytes(void)
{
	static const char *const env = getenv("RDNA4_SDMA_MIN_BYTES");
	static const uint64_t v = env && env[0] ? strtoull(env, NULL, 10) : 262144ull;
	return v;
}

// A render pass's colour 0 and depth/stencil load-action clears as one fullscreen draw (the fragment writes the clear colour as well),
// where both are the same target's. RDNA4_FUSED_CLEAR=0 turns it off for A/B.
static BOOL fusedClearOn(void)
{
	static const char *const env = getenv("RDNA4_FUSED_CLEAR");
	static const BOOL on = !(env && env[0] && !atoi(env));
	return on;
}

// L3-A: pack each batch's slots tightly before SubmitGfxIb instead of padding every slot to 4 KiB with NOPs (RDNA4_PACK_IB=0 disables).
static BOOL packIbOn(void)
{
	static const char *const env = getenv("RDNA4_PACK_IB");
	static const BOOL on = !(env && env[0] && !atoi(env));
	return on;
}

// Keep the layout fixed across all appends to an open batch.
static BOOL directPackIbOn(void)
{
	static const char *const env = diagEnv("RDNA4_DIRECT_PACK_IB");
	static const BOOL on = packIbOn() && (!env || !env[0] || atoi(env) != 0);
	return on;
}

// Write stage tables into the slot itself. RDNA4_DIRECT_MISC=0 rebuilds and copies them for every draw.
static BOOL directMiscOn(void)
{
	static const char *const env = diagEnv("RDNA4_DIRECT_MISC");
	static const BOOL on = !env || !env[0] || atoi(env) != 0;
	return on;
}

// RDNA4_FAST_PM4=0 keeps the full template, packet walk and preamble removal on every draw.
static BOOL fastPm4On(void)
{
	static const char *const env = diagEnv("RDNA4_FAST_PM4");
	static const BOOL on = !env || !env[0] || atoi(env) != 0;
	return on;
}

// RDNA4_DELTA_DRAW=0 keeps the full fast-PM4 prefix on every draw.
static BOOL deltaDrawOn(void)
{
	static const char *const env = diagEnv("RDNA4_DELTA_DRAW");
	static const BOOL on = !env || !env[0] || atoi(env) != 0;
	return on;
}

// L1-C: the gfx ring waits in hardware (WAIT_REG_MEM on the client's SDMA fence) for the pending SDMA copies instead of the CPU blocking.
static BOOL hwSdmaWaitOn(void)
{
	static const char *const env = getenv("RDNA4_HW_SDMA_WAIT");
	static const BOOL on = !(env && env[0] && !atoi(env));
	return on;
}

// Private render targets in the card's memory (_vramTarget), unless RDNA4_RTHOST is set (host memory, as before 2026-11-24).
enum { kManagedTargetBytes = 4 << 20 };   // a managed texture from this size on moves there when a pass draws into it (moveToVram:)
static BOOL vramTargets(void)
{
	static const BOOL on = !getenv("RDNA4_RTHOST");
	return on;
}

// 1x private 2D render targets in SW_64KB_2D tiles, as RDNA4's colour block and texture unit read them natively (MSAA and depth are
// 64KB_2D already; linear 1x targets are the remaining uncompressed, untitled bandwidth consumer). RDNA4_TILED_RT=0 turns it off for A/B.
static BOOL tiledRtOn(void)
{
	static const char *const env = getenv("RDNA4_TILED_RT");
	static const BOOL on = !(env && env[0] && !atoi(env));
	return on;
}

// The linear format that has the same bytes a pixel as `f` (sRGB copies done raw, without encode/decode): Invalid if `f` cannot be tiled.
static MTLPixelFormat tiledRtRawFormat(MTLPixelFormat f)
{
	switch (f) {
	case MTLPixelFormatBGRA8Unorm_sRGB: return MTLPixelFormatBGRA8Unorm;
	case MTLPixelFormatRGBA8Unorm_sRGB: return MTLPixelFormatRGBA8Unorm;
	case MTLPixelFormatR8Unorm:
	case MTLPixelFormatRG8Unorm:
	case MTLPixelFormatR16Unorm:
	case MTLPixelFormatR16Float:
	case MTLPixelFormatRG16Float:
	case MTLPixelFormatRGBA8Unorm:
	case MTLPixelFormatBGRA8Unorm:
	case MTLPixelFormatRGB10A2Unorm:
	case MTLPixelFormatBGR10A2Unorm:
	case MTLPixelFormatRGBA16Unorm:
	case MTLPixelFormatRGBA16Float:
		return f;
	default:
		return MTLPixelFormatInvalid;
	}
}

// Bytes of a w x h 64KB_2D surface (whole 64 KiB tiles: bpp 1 -> 256x256, 2 -> 256x128, 4 -> 128x128, 8 -> 128x64).
static uint64_t tiled64KBytes(NSUInteger w, NSUInteger h, NSUInteger bpp)
{
	const NSUInteger bw = bpp <= 2 ? 256 : bpp <= 8 ? 128 : 64;
	const NSUInteger bh = bpp == 1 ? 256 : bpp <= 4 ? 128 : 64;
	return (uint64_t)((w + bw - 1) & ~(bw - 1)) * ((h + bh - 1) & ~(bh - 1)) * bpp;
}

@class RDNA4MTLTexture;
// `tex` as its raw (non-sRGB) format, so blit/copy draws move bytes untouched.
static RDNA4MTLTexture *rawView(RDNA4MTLTexture *tex);

// 2D arrays, cubes and 3D images in the card's memory (a private one a VRAM target, a managed one behind a buffer there, and 1D arrays
// too): MetalPerformanceShaders' feature maps are 2D arrays, each channel a slice, and a filter's LUT a 3D image (2026-12-12).
// RDNA4_VRAM_TEX_ARRAYS=0 keeps them in host memory, as before, for an A/B.
static BOOL vramTexArraysOn(void)
{
	static const char *const env = getenv("RDNA4_VRAM_TEX_ARRAYS");
	static const BOOL on = !(env && env[0] && !atoi(env));
	return on;
}


static void trimDirtyRects(std::vector<RDNA4DirtyRect> &rects)
{
	while (rects.size() > 32) {
		size_t bi = 0, bj = 1;
		uint64_t bestWaste = UINT64_MAX;
		for (size_t i = 0; i < rects.size(); i++)
			for (size_t j = i + 1; j < rects.size(); j++) {
				const uint64_t ux0 = MIN(rects[i].x0, rects[j].x0), uy0 = MIN(rects[i].y0, rects[j].y0);
				const uint64_t ux1 = MAX(rects[i].x1, rects[j].x1), uy1 = MAX(rects[i].y1, rects[j].y1);
				const uint64_t ai = (uint64_t)(rects[i].x1 - rects[i].x0) * (rects[i].y1 - rects[i].y0);
				const uint64_t aj = (uint64_t)(rects[j].x1 - rects[j].x0) * (rects[j].y1 - rects[j].y0);
				const uint64_t ua = (ux1 - ux0) * (uy1 - uy0);
				const uint64_t waste = ua > ai + aj ? ua - ai - aj : 0;
				if (waste < bestWaste)
					bestWaste = waste, bi = i, bj = j;
			}
		rects[bi] = { MIN(rects[bi].x0, rects[bj].x0), MIN(rects[bi].y0, rects[bj].y0),
			          MAX(rects[bi].x1, rects[bj].x1), MAX(rects[bi].y1, rects[bj].y1) };
		rects[bj] = rects.back();
		rects.pop_back();
	}
}

@implementation RDNA4ReadCopy
- (instancetype)initWithTexture:(RDNA4MTLTexture *)texture device:(RDNA4MTLDevice *)device identity:(uint64_t)identity
                      spanBytes:(uint64_t)spanBytes rowBytes:(uint64_t)rowBytes width:(uint32_t)width height:(uint32_t)height
                            bpp:(uint32_t)bpp format:(MTLPixelFormat)format seed:(uint32_t)seed
{
	if (!(self = [super init]))
		return nil;
	_texture = texture;
	_device = device;
	_identity = identity;
	_spanBytes = spanBytes;
	_rowBytes = rowBytes;
	_width = width;
	_height = height;
	_bpp = bpp;
	_format = format;
	_seed = seed;
	_fullDirty = YES;
	return self;
}
- (void)markAll
{
	_fullDirty = YES;
	_rects.clear();
}
- (void)markRectX0:(uint32_t)x0 y0:(uint32_t)y0 x1:(uint32_t)x1 y1:(uint32_t)y1
{
	x1 = MIN(x1, _width), y1 = MIN(y1, _height);
	if (x0 >= x1 || y0 >= y1 || _fullDirty)
		return;
	if (!x0 && !y0 && x1 == _width && y1 == _height) {
		[self markAll];
		return;
	}
	bool merged = true;
	while (merged) {
		merged = false;
		for (size_t i = 0; i < _rects.size();) {
			const RDNA4DirtyRect &r = _rects[i];
			if (r.x0 <= x0 && r.y0 <= y0 && r.x1 >= x1 && r.y1 >= y1)
				return;
			if (x0 <= r.x0 && y0 <= r.y0 && x1 >= r.x1 && y1 >= r.y1) {
				_rects[i] = _rects.back();
				_rects.pop_back();
				continue;
			}
			if ((r.x0 == x0 && r.x1 == x1 && !(r.y1 < y0 || y1 < r.y0)) ||
			    (r.y0 == y0 && r.y1 == y1 && !(r.x1 < x0 || x1 < r.x0))) {
				x0 = MIN(x0, r.x0), y0 = MIN(y0, r.y0), x1 = MAX(x1, r.x1), y1 = MAX(y1, r.y1);
				_rects[i] = _rects.back();
				_rects.pop_back();
				merged = true;
				continue;
			}
			i++;
		}
	}
	_rects.push_back({ x0, y0, x1, y1 });
	trimDirtyRects(_rects);
}
- (void)markBytesFrom:(uint64_t)lo to:(uint64_t)hi
{
	if (_fullDirty || !_rowBytes || !_width || !_height)
		return;
	lo = MAX(lo, _identity), hi = MIN(hi, _identity + _spanBytes);
	if (lo >= hi)
		return;
	if (lo <= _identity && hi >= _identity + _spanBytes) {
		[self markAll];
		return;
	}
	const uint64_t rel0 = lo - _identity, rel1 = hi - _identity;
	const uint32_t y0 = (uint32_t)(rel0 / _rowBytes);
	const uint32_t y1 = (uint32_t)MIN((uint64_t)_height, (rel1 + _rowBytes - 1) / _rowBytes);
	if (y1 == y0 + 1) {
		const uint32_t x0 = MIN(_width, (uint32_t)((rel0 % _rowBytes) / _bpp));
		const uint32_t x1 = MIN(_width, (uint32_t)(((rel1 - (uint64_t)y0 * _rowBytes) + _bpp - 1) / _bpp));
		[self markRectX0:x0 y0:y0 x1:x1 y1:y1];
	} else {
		[self markRectX0:0 y0:y0 x1:_width y1:y1];
	}
}
- (uint32_t)takeWritten:(uint64_t[kWrittenRanges][2])out x0:(uint32_t)rx0 y0:(uint32_t)ry0 x1:(uint32_t)rx1 y1:(uint32_t)ry1
{
	rx1 = MIN(rx1, _width), ry1 = MIN(ry1, _height);
	if (rx0 >= rx1 || ry0 >= ry1)
		return 0;
	@synchronized([RDNA4MTLTexture class]) {
		if (_fullDirty) {
			_fullDirty = NO;
			_rects.clear();
			if (ry0 > 0)
				_rects.push_back({ 0, 0, _width, ry0 });
			if (ry1 < _height)
				_rects.push_back({ 0, ry1, _width, _height });
			out[0][0] = _identity + (uint64_t)ry0 * _rowBytes;
			out[0][1] = MIN(_identity + _spanBytes, _identity + (uint64_t)(ry1 - 1) * _rowBytes + (uint64_t)_width * _bpp);
			return out[0][0] < out[0][1] ? 1u : 0u;
		}
		uint64_t yRanges[kWrittenRanges][2];
		uint32_t yn = 0;
		for (const RDNA4DirtyRect &r : _rects)
			if (r.x1 > rx0 && r.x0 < rx1 && r.y1 > ry0 && r.y0 < ry1)
				rangesAdd(yRanges, &yn, MAX(r.y0, ry0), MIN(r.y1, ry1));
		if (!yn)
			return 0;
		for (uint32_t k = 0; k < yn; k++) {
			const uint32_t sy0 = (uint32_t)yRanges[k][0], sy1 = (uint32_t)yRanges[k][1];
			std::vector<RDNA4DirtyRect> next;
			next.reserve(_rects.size() + 1);
			for (const RDNA4DirtyRect &r : _rects) {
				if (r.y1 <= sy0 || r.y0 >= sy1) {
					next.push_back(r);
					continue;
				}
				if (r.y0 < sy0)
					next.push_back({ r.x0, r.y0, r.x1, sy0 });
				if (r.y1 > sy1)
					next.push_back({ r.x0, sy1, r.x1, r.y1 });
			}
			_rects.swap(next);
			out[k][0] = _identity + (uint64_t)sy0 * _rowBytes;
			out[k][1] = MIN(_identity + _spanBytes, _identity + (uint64_t)(sy1 - 1) * _rowBytes + (uint64_t)_width * _bpp);
		}
		return yn;
	}
}
- (uint32_t)takeWrittenRects:(RDNA4DirtyRect[kWrittenRanges])out x0:(uint32_t)rx0 y0:(uint32_t)ry0 x1:(uint32_t)rx1 y1:(uint32_t)ry1
{
	rx1 = MIN(rx1, _width), ry1 = MIN(ry1, _height);
	if (rx0 >= rx1 || ry0 >= ry1)
		return 0;
	@synchronized([RDNA4MTLTexture class]) {
		if (_fullDirty) {
			_fullDirty = NO;
			_rects.clear();
			if (ry0 > 0)
				_rects.push_back({ 0, 0, _width, ry0 });
			if (ry1 < _height)
				_rects.push_back({ 0, ry1, _width, _height });
			if (rx0 > 0)
				_rects.push_back({ 0, ry0, rx0, ry1 });
			if (rx1 < _width)
				_rects.push_back({ rx1, ry0, _width, ry1 });
			out[0] = { rx0, ry0, rx1, ry1 };
			return 1;
		}
		if (_rects.empty())
			return 0;
		uint32_t count = 0;
		std::vector<RDNA4DirtyRect> next;
		next.reserve(_rects.size() + 3);
		for (const RDNA4DirtyRect &r : _rects) {
			const uint32_t ix0 = MAX(r.x0, rx0), iy0 = MAX(r.y0, ry0), ix1 = MIN(r.x1, rx1), iy1 = MIN(r.y1, ry1);
			if (ix0 >= ix1 || iy0 >= iy1) {
				next.push_back(r);
				continue;
			}
			if (count < kWrittenRanges) {
				out[count++] = { ix0, iy0, ix1, iy1 };
			} else {
				uint32_t best = 0;
				uint64_t bestWaste = UINT64_MAX;
				for (uint32_t j = 0; j < count; j++) {
					const uint64_t ux0 = MIN(out[j].x0, ix0), uy0 = MIN(out[j].y0, iy0);
					const uint64_t ux1 = MAX(out[j].x1, ix1), uy1 = MAX(out[j].y1, iy1);
					const uint64_t aj = (uint64_t)(out[j].x1 - out[j].x0) * (out[j].y1 - out[j].y0);
					const uint64_t ai = (uint64_t)(ix1 - ix0) * (iy1 - iy0);
					const uint64_t ua = (ux1 - ux0) * (uy1 - uy0);
					const uint64_t waste = ua > ai + aj ? ua - ai - aj : 0;
					if (waste < bestWaste)
						bestWaste = waste, best = j;
				}
				out[best] = { MIN(out[best].x0, ix0), MIN(out[best].y0, iy0), MAX(out[best].x1, ix1), MAX(out[best].y1, iy1) };
			}
			if (r.y0 < iy0)
				next.push_back({ r.x0, r.y0, r.x1, iy0 });
			if (iy1 < r.y1)
				next.push_back({ r.x0, iy1, r.x1, r.y1 });
			if (r.x0 < ix0)
				next.push_back({ r.x0, iy0, ix0, iy1 });
			if (ix1 < r.x1)
				next.push_back({ ix1, iy0, r.x1, iy1 });
		}
		trimDirtyRects(next);
		_rects.swap(next);
		return count;
	}
}
@end

@implementation RDNA4MTLTexture {
	id<MTLBuffer> _overBuffer;   // made over a buffer (newTextureWithDescriptor:offset:bytesPerRow:): it, the offset and the row pitch given
	NSUInteger _overOffset, _overRowBytes;
	uint32_t _swizzle;   // its descriptor's or view's MTLTextureSwizzleChannels, red .. alpha a byte each; 0: none (pvdraw.hpp viewSel)
	__weak id<MTLCommandBuffer> _lastUser;   // (usedBy:, on the root)
	BOOL _shadowAhead;   // (drewIntoShadow) the copy holds newer pixels than the surface: on the root texture, not a view
	uint32_t _shadowGeneration;      // (drewIntoShadow) counts the draws into the copy
	RDNA4MTLBuffer *_surfaceImport;  // (writeBackOnCard) the surface's own memory in the GPU
	RDNA4MTLDevice *_device;
	RDNA4MTLBuffer *_memory;
	NSUInteger _width, _height;
	MTLPixelFormat _format;
	BOOL _managed;          // the descriptor's Metal storage mode, independent of its backing
	uint64_t _largeMipBytes;
	MTLTextureUsage _usage;
	IOSurfaceRef _surface;
	NSUInteger _plane, _offset;   // an IOSurface plane's, from the surface's base
	const TextureFormat *_fm;
	MTLTextureType _type;   // 2D, or 1D (one row), or a 1D array (a row a layer), or 3D
	NSUInteger _layers, _depth, _slicePitch;   // a 1D array's layers; a 3D texture's slices and the bytes from one to the next
	NSUInteger _slices;   // a 2D array's, a cube's (6) or a cube array's 2D images, laid out as a 3D texture's slices (_slicePitch)
	// a mipmapped texture's levels, each an image of its own in _memory (an array's or cube's: its slices, _levelSlice apart, with the
	// hardware's pitches for the level's size)
	NSUInteger _levels, _levelOffset[16], _levelRow[16], _levelSlice[16];
	rdna4_buffer_t _mipTail;   // root-owned VRAM storage for either the tail or the entire native mip chain
	BOOL _nativeMipChain;
	NSUInteger _firstNativeMip, _nativeMipOffset[16];   // physical offsets on the root; views retain their first level
	NSUInteger _mipTailStart; // root layout offset of level 1; copied into views
	const uint8_t *_surfaceRows;   // shadowed: the IOSurface's own pixels, _surfaceRowBytes apart; _memory is the GPU's copy
	NSUInteger _surfaceRowBytes;
	uint32_t _shadowSeed;   // a planar surface's seed when last refreshed (_shadowSeeded)
	BOOL _shadowSeeded;
	RDNA4SharedShadow *_sharedShadow;   // (WindowServer, a surface it only samples) the copy all its textures of the surface use
	RDNA4MTLTexture *_parent;   // a view's
	NSUInteger _parentLevel, _parentSlice;    // a view's: the level and slice of _parent it starts at
	NSHashTable<RDNA4MTLTexture *> *_views;   // its views, while they live (viewMade:): they follow it into the card's memory (moveToVram:)
	RDNA4Held *_held;
	BOOL _readsHeld;        // (an app) only reads a surface: its held copy once another texture made one (held)
	RDNA4Shared *_shared;   // (WindowServer) an app's surface: the app's VRAM copy, while it shares one
	uint64_t _handle;       // (gpuResourceID) its T#'s slot
	rdna4_buffer_t _vram;   // a depth or multisampled texture's, or a private render target's (_vramTarget)
	BOOL _vramTarget;       // a MTLStorageModePrivate render target in the card's memory, laid out as one in host memory would be
	BOOL _tiled2D;          // a 1x 2D render target in SW_64KB_2D tiles (_tiledBytes whole tiles)
	uint64_t _tiledBytes;
	BOOL _dcc;              // its VRAM mapped with AMDGPU_PTE_DCC (gfx12 inline compression)
	uint64_t _depthBytes, _stencilBytes;
	rdna4_buffer_t _hizVram;   // its GFX12 HiZ surface (64 KiB blocks, SW_64KB_2D), uncompressed
	uint32_t _hizWidth, _hizHeight;
	BOOL _hizValid;
	// A depth (and stencil) cube or array or one with mip levels: its images other than level 0 of slice 0 (that one is itself), each a
	// depth texture of its own made at first use (depthLevel:slice:). ponytail: as attachments only (EnvironmentMapping's cube passes); a
	// shader sampling it reads level 0 of slice 0.
	NSUInteger _depthLevels, _depthSlices;
	NSMutableDictionary<NSNumber *, RDNA4MTLTexture *> *_depthImages;
	uint32_t _samples;
}

// What WindowServer asks of a texture every frame, answered without the forwarding (missingCall): no heap, nothing protected or
// accounted to another process
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)protectionOptions { return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (void)didModifyData {}

@synthesize label;

- (instancetype)initDepthWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLTextureDescriptor *)d
{
	if (!(self = [super init]) || !device.gpu)
		return nil;
	// whole 256x256-pixel blocks, as the PV host's (src/pvgpu.cpp stencilFor): the depth block's 64KB_2D layout fits in them; the stencil
	// after the depth (a multiple of 64 KiB from it)
	_samples = (uint32_t)MAX(d.sampleCount, (NSUInteger)1);
	const uint64_t pixels = (uint64_t)((d.width + 255) & ~(NSUInteger)255) * ((d.height + 255) & ~(NSUInteger)255) * _samples;
	_depthBytes = d.pixelFormat == MTLPixelFormatStencil8 ? 0 : pixels * 4;
	// Depth16Unorm (Dawn's, Chrome's compositor) stored as Depth32Float: the same values in [0, 1], finer; ponytail: a CPU or blit copy would see
	// 4 bytes a pixel, none so far (depth textures have no CPU copy)
	_stencilBytes = d.pixelFormat == MTLPixelFormatDepth32Float || d.pixelFormat == MTLPixelFormatDepth16Unorm ? 0 : pixels;
	// DCC (AMDGPU_PTE_DCC): depth/stencil is always 64 KiB-blocked; fall back to uncompressed if the kext predates AllocFlags.
	const uint64_t dsBytes = _depthBytes + _stencilBytes;
	kern_return_t kr = kIOReturnError;
	if (dccOn() && !(dsBytes & 0xffffull) && !allocVram(device, dsBytes, &_vram, YES, YES, YES)) {
		_dcc = YES;
		kr = KERN_SUCCESS;
	} else
		kr = allocVram(device, dsBytes, &_vram, YES);
	if (kr) {
		rdna4Error([NSString stringWithFormat:@"a %lux%lu depth texture", (unsigned long)d.width, (unsigned long)d.height], kr);
		return nil;
	}
	// GFX12 HiZ (PA_SC_HIZ_*): 8x8-tile metadata (32 bits a tile) in SW_64KB_2D blocks, separate from the DCC-mapped depth VRAM.
	if (hizOn() && _depthBytes && _samples == 1 && d.width <= 16384 && d.height <= 16384) {
		const uint32_t hizW = (uint32_t)((((d.width + 7) >> 3) + 1) & ~1ull);
		const uint32_t hizH = (uint32_t)((((d.height + 7) >> 3) + 1) & ~1ull);
		const uint64_t hizBytes = (uint64_t)((hizW + 127) & ~127u) * ((hizH + 127) & ~127u) * 4ull;
		if (!allocVram(device, hizBytes, &_hizVram, YES, YES, NO))
			_hizWidth = hizW, _hizHeight = hizH;
	}
	RTRACE(24, @"%s 64KB_2D depth: format %lu %lux%lu (%llu bytes), dcc=%d hiz=%llu", isWindowServer() ? "WindowServer" : getprogname(), (unsigned long)d.pixelFormat,
	       (unsigned long)d.width, (unsigned long)d.height, dsBytes, (int)_dcc, _hizVram.bytes);
	_isDepth = YES;
	_type = d.textureType;
	_depthLevels = d.mipmapLevelCount;
	_depthSlices = d.textureType == MTLTextureTypeCube ? 6 : d.textureType == MTLTextureType2DArray ? d.arrayLength : 0;
	_layers = d.textureType == MTLTextureType2DArray ? d.arrayLength : 0;   // (arrayLength)
	_device = device;
	_width = d.width;
	_height = d.height;
	_format = d.pixelFormat;
	_usage = d.usage;
	_swizzle = packSwizzle(d.swizzle);
	return self;
}

// A 2D array's or a cube's level as a T# (a cube's typed CUBE, 11): the hardware's own pitches as a 3D image's
- (void)arrayDescriptor:(uint32_t[8])t level:(NSUInteger)level
{
	const uint32_t w = (uint32_t)MAX(_width >> level, (NSUInteger)1), h = (uint32_t)MAX(_height >> level, (NSUInteger)1);
	linearArray2d(t, self.gpuBase + _levelOffset[level], _fm->gfx, viewSel(_fm->sel, _swizzle), w, h, (uint32_t)_slices);
	if (_type == MTLTextureTypeCube || _type == MTLTextureTypeCubeArray)
		t[3] = (t[3] & 0x0fffffffu) | 11u << 28;
}

- (void)descriptor:(uint32_t[8])t level:(NSUInteger)level
{
	level = MIN(level, MAX(_levels, (NSUInteger)1) - 1);
	if ((!level && !_nativeMipChain) || !self.gpuBase) {   // (no memory: descriptor: gives the spare texel)
		[self descriptor:t];
		return;
	}
	if (_slices) {
		[self arrayDescriptor:t level:level];
		return;
	}
	const uint32_t w = (uint32_t)MAX(_width >> level, (NSUInteger)1), h = (uint32_t)MAX(_height >> level, (NSUInteger)1);
	linearImage(t, [self gpuAddressOfLevel:level], _fm->gfx, viewSel(_fm->sel, _swizzle), w, h, (uint32_t)(_levelRow[level] / _fm->bpp));
}

- (BOOL)shadowed { return _surfaceRows != NULL; }
- (BOOL)onSurface { return self.root->_surface != NULL; }

- (NSString *)origin
{
	return [NSString stringWithFormat:@"%@%@%@ rows %lu%@", _surface ? [NSString stringWithFormat:@"iosurface %u plane %lu", IOSurfaceGetID(_surface), (unsigned long)_plane]
	                                                       : _parent ? @"view" : (_overBuffer || _memory.imported) ? @"buffer" : @"own",
	                                 _surfaceRows ? @" shadowed" : @"", _memory.readOnly ? @" read-only" : @"", (unsigned long)(_surfaceRows ? _surfaceRowBytes : _rowBytes),
	                                 (self.root->_vram.handle || self.root->_memory.vram) ? @" in VRAM" : self.root->_held ? @" held in VRAM" : @" in host memory"];
}

- (uint32_t)sampleOr
{
	uint32_t v = 0;
	if (!_memory || [self mipInVram:0])
		return 0;   // (the card's memory only)
	for (NSUInteger y = 0; !_isDepth && y < _height; y += MAX(_height / 37, (NSUInteger)1))
		for (NSUInteger x = 0; x < _width; x += MAX(_width / 41, (NSUInteger)1)) {
			uint32_t w;
			memcpy(&w, self.bytes + y * _rowBytes + x * self.bpp, MIN(self.bpp, 4u));
			v |= w;
		}
	return v;
}

static char gCopyKey;
// The texture a draw reading its own target samples instead (the card copies the target into it, gpuCopyFrom:): over a buffer of the
// target's own row pitch, so that the copy is one span.
- (RDNA4ReadCopy *)readCopy
{
	if (!_fm || !_width || !_height || !_rowBytes || !_device.gpu)
		return nil;
	const BOOL cacheable = _surface && !_surfaceRows && _type == MTLTextureType2D && !_slices && !_isDepth && _samples <= 1 &&
	                       !_parentLevel && !_parentSlice;
	const uint64_t ident = self.identity;
	NSNumber *key = cacheable ? @(ident) : nil;
	static CFAbsoluteTime swept;
	const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
	NSMutableArray<RDNA4ReadCopy *> *evicted = nil;
	RDNA4ReadCopy *found = nil;
	@synchronized([RDNA4MTLTexture class]) {
		if (cacheable) {
			gReadCopyKept = gReadCopyKept ?: [NSMutableDictionary dictionary];
			if (now - swept > 1.0) {
				swept = now;
				evicted = [NSMutableArray array];
				readCopyTrimLocked(now, key, evicted);
			}
			NSArray *entry = gReadCopyKept[key];
			RDNA4ReadCopy *cand = entry ? entry[0] : nil;
			if (cand && cand->_device == _device && cand->_width == _width && cand->_height == _height &&
			    cand->_rowBytes == _rowBytes && cand->_bpp == self.bpp && cand->_format == _format) {
				gReadCopyKept[key] = @[ cand, @(now), entry[2] ];
				const uint32_t seed = IOSurfaceGetSeed(_surface);
				if (seed != cand->_seed) {
					cand->_seed = seed;
					[cand markAll];
				}
				found = cand;
			}
		} else {
			RDNA4ReadCopy *cand = objc_getAssociatedObject(self, &gCopyKey);
			if (cand && cand->_identity == ident && cand->_width == _width && cand->_height == _height &&
			    cand->_rowBytes == _rowBytes && cand->_bpp == self.bpp)
				found = cand;
		}
	}
	if (evicted.count) {
		readCopyEvict(evicted, NO);
		[evicted removeAllObjects];
	}
	if (found)
		return found;

	RDNA4MTLTexture *copy = [[RDNA4MTLTexture alloc] init];
	const uint64_t bytes = _tiled2D ? _tiledBytes : (uint64_t)_rowBytes * _height;
	if (allocVram(_device, bytes, &copy->_vram, NO, YES, _dcc) && allocVram(_device, bytes, &copy->_vram, NO))
		return nil;
	copy->_device = _device;
	copy->_fm = _fm;
	copy->_format = _format;
	copy->_width = _width;
	copy->_height = _height;
	copy->_rowBytes = _rowBytes;
	copy->_tiled2D = _tiled2D;
	copy->_tiledBytes = _tiledBytes;
	copy->_dcc = copy->_vram.handle ? _dcc : NO;
	copy->_type = MTLTextureType2D;
	const uint32_t seed = _surface ? IOSurfaceGetSeed(_surface) : 0;
	RDNA4ReadCopy *made = [[RDNA4ReadCopy alloc] initWithTexture:copy device:_device identity:ident spanBytes:self.spanBytes
	                                                    rowBytes:_rowBytes width:(uint32_t)_width height:(uint32_t)_height
	                                                         bpp:self.bpp format:_format seed:seed];
	@synchronized([RDNA4MTLTexture class]) {
		gActiveReadCopies = gActiveReadCopies ?: [NSHashTable weakObjectsHashTable];
		if (cacheable) {
			gReadCopyKept = gReadCopyKept ?: [NSMutableDictionary dictionary];
			NSArray *race = gReadCopyKept[key];
			RDNA4ReadCopy *cand = race ? race[0] : nil;
			if (cand && cand->_device == _device && cand->_width == _width && cand->_height == _height &&
			    cand->_rowBytes == _rowBytes && cand->_bpp == self.bpp && cand->_format == _format) {
				found = cand;
			} else {
				if (race) {
					const uint64_t oldBytes = [race[2] unsignedLongLongValue];
					gReadCopyKeptBytes = gReadCopyKeptBytes >= oldBytes ? gReadCopyKeptBytes - oldBytes : 0;
					evicted = evicted ?: [NSMutableArray array];
					[evicted addObject:race[0]];
				}
				gReadCopyKept[key] = @[ made, @(now), @(bytes) ];
				gReadCopyKeptBytes += bytes;
				evicted = evicted ?: [NSMutableArray array];
				readCopyTrimLocked(now, key, evicted);
				[gActiveReadCopies addObject:made];
				gHasReadCopies.store(YES, std::memory_order_relaxed);
				found = made;
			}
		} else {
			objc_setAssociatedObject(self, &gCopyKey, made, OBJC_ASSOCIATION_RETAIN);
			[gActiveReadCopies addObject:made];
			gHasReadCopies.store(YES, std::memory_order_relaxed);
			found = made;
		}
	}
	if (evicted.count)
		readCopyEvict(evicted, NO);
	return found;
}
- (uint64_t)spanBytes { return _tiled2D ? _tiledBytes : _rowBytes * (_height - 1) + _width * self.bpp; }
- (uint64_t)identity { return _surface && !_surfaceRows ? (1ull << 63 | (uint64_t)IOSurfaceGetID(_surface) << 32) + _offset : self.gpuBase; }
- (void)wroteAll
{
	if (_mipTailStart || _nativeMipChain) {
		wrote(self.gpuBase, self.gpuBase + self.spanBytes);
		return;
	}
	wrote(self.identity - _offset, self.identity - _offset + (_memory ? _memory.length : _vram.bytes));
}
- (void)written:(uint64_t)lo to:(uint64_t)hi
{
	wrote(lo, hi);
}
- (uint32_t)takeWritten:(uint64_t[kWrittenRanges][2])out from:(uint64_t)lo to:(uint64_t)hi
{
	return 0;
}

- (RDNA4MTLTexture *)root
{
	__unsafe_unretained RDNA4MTLTexture *t = self;   // (a view keeps its parent; no retain a step, from two threads)
	while (t->_parent)
		t = t->_parent;
	return t;
}

- (void)usedBy:(id<MTLCommandBuffer>)commandBuffer
{
	self.root->_lastUser = commandBuffer;
	if ([(id)_overBuffer isKindOfClass:[RDNA4MTLBuffer class]])
		[(RDNA4MTLBuffer *)_overBuffer usedBy:commandBuffer];
}
- (void)drewIntoShadow
{
	if (_surfaceRows) {
		self.root->_shadowAhead = YES;
		self.root->_shadowGeneration++;
	}
}
- (BOOL)writeBackOnCard:(RDNA4MTLDevice *)device generation:(uint32_t *)generation error:(NSError **)why
{
	enum { kRows = 512 };
	RDNA4MTLTexture *r = self.root;
	const uint64_t rowBytes = r->_width * r.bpp;

	*generation = r->_shadowGeneration;

	if (!r->_shadowAhead || !r->_surfaceRows)
		return YES;

	if (!r->_surface || r->_height > kRows || !r.gpuBase || ((r.gpuBase | r->_rowBytes | r->_surfaceRowBytes | rowBytes) & 3))
		return NO;

	void *base = IOSurfaceGetBaseAddress(r->_surface);

	if (!r->_surfaceImport)
		r->_surfaceImport = importedSurface(device, r->_surface, base, IOSurfaceGetAllocSize(r->_surface));

	if (!r->_surfaceImport || r->_surfaceImport.readOnly || r->_surfaceImport.contents != base)
		return NO;

	const uint64_t to = r->_surfaceImport.gpuAddress + (uint64_t)(r->_surfaceRows - (const uint8_t *)base);
	if (to & 3)
		return NO;

	*why = copyRowsOnCard(device, r.gpuBase, r->_rowBytes, to, r->_surfaceRowBytes, rowBytes, r->_height);

	return !*why;
}
static void bumpPlanarSurfaceSeed(IOSurfaceRef surface)
{
	if (surface && IOSurfaceGetPlaneCount(surface) > 0) {
		IOSurfaceLock(surface, 0, NULL);
		IOSurfaceUnlock(surface, 0, NULL);
	}
}
- (void)wroteBackOnCard:(uint32_t)generation
{
	RDNA4MTLTexture *r = self.root;

	if (r->_shadowGeneration == generation) {
		r->_shadowAhead = NO;
		bumpPlanarSurfaceSeed(r->_surface);
	}
}
- (void)writeBack
{
	RDNA4MTLTexture *r = self.root;
	if (!r->_shadowAhead || !r->_surfaceRows || !r->_memory)
		return;
	for (NSUInteger y = 0; y < r->_height; y++)
		memcpy((uint8_t *)r->_surfaceRows + y * r->_surfaceRowBytes, r.bytes + y * r->_rowBytes, r->_width * r.bpp);
	r->_shadowAhead = NO;
	bumpPlanarSurfaceSeed(r->_surface);
}

// A CPU write into a shadowed surface's copy (replaceRegion, and the blits through it) put into the surface at once. Left to the next draw's
// write-back, it never reached the surface without one, and a blit read a copy no draw had refreshed: Core Animation's partial repaints
// of Safari's tiles (2543 pixels wide, 10176 bytes a row) blitted the old tile as zeros, the page black but for what changed (2026-11-22).
// _shadowAhead stays as it was: draws later in the command buffer are still written back.
- (void)shadowToSurface
{
	RDNA4MTLTexture *r = self.root;
	for (NSUInteger y = 0; r->_surfaceRows && r->_memory && y < r->_height; y++)
		memcpy((uint8_t *)r->_surfaceRows + y * r->_surfaceRowBytes, r.bytes + y * r->_rowBytes, r->_width * r.bpp);
	bumpPlanarSurfaceSeed(r->_surface);
}

- (BOOL)refresh
{
	if (!_surfaceRows || self.root->_shadowAhead)
		return NO;
	if (!_memory) {   // a video plane's copy in VRAM, the card's refresh not possible for it: the rows through the kext
		if (_sharedShadow && _sharedShadow.stale) {
			static int logged;
			if (logged++ < 4)
				RLOG(@"RDNA4MTL: IOSurface %u plane %lu: its VRAM copy filled by the CPU (the card's refresh was not possible)",
				     IOSurfaceGetID(_surface), (unsigned long)_plane);
			if ([_sharedShadow writeRows:_surfaceRows pitch:_surfaceRowBytes count:_height bytes:_width * self.bpp to:_rowBytes]) {
				[_sharedShadow refreshed];
				return YES;
			}
		}
		return NO;
	}
	// A planar surface (video: the wallpaper's 4K 10-bit frame, 25 MB, copied for every command buffer while nothing changed it,
	// 2026-11-20) again only when its seed moved: its writers are decoders, through the CPU (lock and unlock move the seed).
	// ponytail: planar only; a surface drawn by the GPU (an app's, through the paravirtual GPU) need not move its seed.
	static const BOOL windowServer = !strcmp(getprogname(), "WindowServer");
	if (windowServer && _surface && IOSurfaceGetPlaneCount(_surface) > 0) {
		const uint32_t seed = IOSurfaceGetSeed(_surface);
		if (_shadowSeeded && seed == _shadowSeed)
			return NO;
		_shadowSeed = seed, _shadowSeeded = YES;
	}
	if (_sharedShadow && !_sharedShadow.stale)
		return NO;
	const uint64_t t0 = nowUs();
	for (NSUInteger y = 0; y < _height; y++)
		memcpy(self.bytes + y * _rowBytes, _surfaceRows + y * _surfaceRowBytes, _width * self.bpp);
	[_sharedShadow refreshed];
	statAdd(kStatShadowBytes, _height * _width * self.bpp);
	statAdd(kStatShadowUs, nowUs() - t0);
	return YES;
}

// An IOSurface's rows copied into its copy by the card, on the gfx ring before the draw that samples it: by the CPU it was 1 to 1.3 s of
// WindowServer's work queue in 5 s while a window was dragged (5 to 7 GB, the window's surface copied for each display it was on), ahead of
// the frame's draws, and Mixxx's frames came late (2026-12-01). Video planes too (their surfaces' planes start 32 bytes in, off the 256
// the card's images need): VideoToolbox's pixel transfer of each 3840x2160 picture spent three quarters of the work queue in the CPU's
// copy, and the wallpapers' 240 frames/s video decoded at about 80 (2026-12-02). As the CPU's refresh, a plane only when its seed moved.
// RDNA4_REFRESHONCARD=0: by the CPU as before.
- (BOOL)refreshOnCard:(RDNA4MTLDevice *)device
{
	static const BOOL on = !getenv("RDNA4_REFRESHONCARD") || atoi(getenv("RDNA4_REFRESHONCARD"));
	RDNA4MTLTexture *r = self.root;
	const uint64_t rowBytes = _width * self.bpp;

	if (!on || !_surfaceRows || r->_shadowAhead || !_surface || (rowBytes & 3) || !self.gpuBase)
		return NO;

	if (_sharedShadow && !_sharedShadow.stale)
		return NO;   // (current, as the surface's seed was when it was copied: refresh finds it so too)

	const BOOL planar = IOSurfaceGetPlaneCount(_surface) > 0;
	const uint32_t seed = planar ? IOSurfaceGetSeed(_surface) : 0;

	if (planar && _shadowSeeded && seed == _shadowSeed)
		return NO;

	void *base = IOSurfaceGetBaseAddress(_surface);

	if (!r->_surfaceImport)
		r->_surfaceImport = importedSurface(device, _surface, base, IOSurfaceGetAllocSize(_surface));

	if (!r->_surfaceImport || r->_surfaceImport.contents != base)
		return NO;

	const uint64_t from = r->_surfaceImport.gpuAddress + (uint64_t)(_surfaceRows - (const uint8_t *)base);

	statAdd(kStatShadowBytes, _height * rowBytes);

	const BOOL copied = !copyRowsOnCard(device, from, _surfaceRowBytes, self.gpuBase, _rowBytes, rowBytes, _height);

	if (copied)
		[_sharedShadow refreshed];

	if (copied && planar)
		_shadowSeed = seed, _shadowSeeded = YES;

	return copied;
}

- (BOOL)sampleable { return !_isDepth || _depthBytes; }

- (void)descriptor:(uint32_t[8])t
{
	if (!self.gpuBase) {   // no memory: an unbound slot's spare texel, never a T# at address 0 (a shader's read there faults and hangs its draw)
		[_device spareImage:t];
		return;
	}
	if (_isDepth) {   // its depth as the depth block wrote it: 32_FLOAT, 64KB_2D (Depth16Unorm is stored so too), read as (d, 0, 0, 1)
		msaaImage(t, self.gpuBase, 22, 4 | 1u << 9, (uint32_t)_width, (uint32_t)_height, _samples == 4 ? 2 : _samples == 2 ? 1 : 0, _dcc);
		return;
	}
	if (_samples > 1) {   // its samples (64KB_2D, as the resolve's source)
		msaaImage(t, self.gpuBase, _fm->gfx, viewSel(_fm->sel, _swizzle), (uint32_t)_width, (uint32_t)_height, _samples == 4 ? 2 : 1, _dcc);
		return;
	}
	if (_tiled2D) {   // 1x colour render target in 64KB_2D tiles (SW_MODE 3, TYPE 2D)
		msaaImage(t, self.gpuBase, _fm->gfx, viewSel(_fm->sel, _swizzle), (uint32_t)_width, (uint32_t)_height, 0, _dcc, (_usage & MTLTextureUsageShaderWrite) != 0);
		return;
	}
	if (_slices) {
		[self arrayDescriptor:t level:0];
		return;
	}
	if (_type == MTLTextureType3D) {   // the hardware's own pitches (pvdraw.hpp linearVolume; the memory laid out so in the init)
		linearVolume(t, self.gpuBase, _fm->gfx, viewSel(_fm->sel, _swizzle), (uint32_t)_width, (uint32_t)_height, (uint32_t)_depth);
		return;
	}
	if (_height == 1 && _width > 16384) {   // a texture buffer's wide row (initWithBuffer:): rows of 16384 texels
		linearImage(t, self.gpuBase, _fm->gfx, viewSel(_fm->sel, _swizzle), 16384, (uint32_t)((_width + 16383) / 16384), 16384);
		return;
	}
	if (_nativeMipChain && _levels > 1 && self.textureType == MTLTextureType2D) {
		RDNA4MTLTexture *root = self.root;
		linearImage(t, root->_mipTail.gpu, _fm->gfx, viewSel(_fm->sel, _swizzle), (uint32_t)root.width, (uint32_t)root.height, 1);
		t[1] |= (uint32_t)(root->_levels - 1) << 12 | (uint32_t)_firstNativeMip << 25;
		t[3] |= (uint32_t)(_firstNativeMip + _levels - 1) << 15;
		return;
	}
	linearImage(t, self.gpuBase, _fm->gfx, viewSel(_fm->sel, _swizzle), (uint32_t)_width, (uint32_t)_height, (uint32_t)(_rowBytes / _fm->bpp));
	if (_type == MTLTextureType1D)
		t[3] = (t[3] & 0x0fffffffu) | 8u << 28;   // TYPE 1D
	else if (_type == MTLTextureType1DArray)
		linearArray1d(t, self.gpuBase, _fm->gfx, viewSel(_fm->sel, _swizzle), (uint32_t)_width, (uint32_t)_layers);
}

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	if (!(self = [super init]))
		return nil;
	const BOOL planar = IOSurfaceGetPlaneCount(surface) > 0;
	const size_t bpr = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface), bytes = IOSurfaceGetAllocSize(surface);
	const size_t width = planar ? IOSurfaceGetWidthOfPlane(surface, plane) : IOSurfaceGetWidth(surface);
	const size_t height = planar ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface);
	void *base = IOSurfaceGetBaseAddress(surface);
	const NSUInteger offset = planar ? (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surface, plane) - (uint8_t *)base : 0;
	_fm = textureFormat((uint32_t)d.pixelFormat);
	// AppleGVAHEVCEncoder views 1080p NV12 plane 0 (1920x1080) as macroblock-aligned 480x1088 RGBA8Uint:
	// allow padded height when the rows fit inside the IOSurface allocation.
	const BOOL fitsAlloc = offset <= bytes && bpr && d.height <= (bytes - offset) / bpr;
	if ((plane && plane >= IOSurfaceGetPlaneCount(surface)) || !_fm || !d.width || !d.height || d.width > width ||
	    (d.height > height && !fitsAlloc) || d.width * _fm->bpp > bpr) {
		rdna4Error([NSString stringWithFormat:@"an IOSurface texture of format %lu, %lux%lu, %zu bytes a row (plane %lu at %lu): only the formats "
		                                      @"of pvdraw.hpp textureFormat, so far",
		                                      (unsigned long)d.pixelFormat, (unsigned long)d.width, (unsigned long)d.height, bpr,
		                                      (unsigned long)plane, (unsigned long)offset], 0);
		return nil;
	}
	_plane = plane;
	_offset = offset;
	_type = MTLTextureType2D;   // (0 is MTLTextureType1D: its T# read row 0 only, the wallpaper came out flat)
	RTRACE(40, @"IOSurface texture %u: format %lu %lux%lu of %zux%zu, plane %lu at %lu, %zu bytes a row, usage 0x%lx", IOSurfaceGetID(surface),
	       (unsigned long)d.pixelFormat, (unsigned long)d.width, (unsigned long)d.height, width, height, (unsigned long)plane,
	       (unsigned long)offset, bpr, (unsigned long)d.usage);
	CFRetain(surface);
	_surface = surface;
	if ((bpr & 127) || (offset & 255)) {   // rows the hardware cannot walk in place (WindowServer's small surfaces, 704 bytes a row): a copy
		_surfaceRows = (const uint8_t *)base + offset;
		_surfaceRowBytes = bpr;
		_offset = 0;
		_rowBytes = (d.width * _fm->bpp + 255) & ~(NSUInteger)255;
		// A video plane's copy (its planes start 32 bytes in) in VRAM, shared by the textures WindowServer makes of the surface every frame
		// and filled by the card only (refreshOnCard): in host memory each composed frame sampled the 4K wallpaper's 25 MB over PCIe, and the
		// command buffers took 13 to 17 ms on the card while it played (2026-12-02). Not a plane WindowServer draws into: the write-back
		// copies from host memory only, and a cropped screen recording's 420v planes (WindowServer's capture of a window or a rectangle)
		// never reached the surface: the video came out green (issue #123).
		const BOOL drawnPlane = planar && (d.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite));
		if (isWindowServer() && !drawnPlane)
			_sharedShadow = sharedShadow(device, surface, plane, _rowBytes, d.height, planar);
		_memory = _sharedShadow ? _sharedShadow.memory
		                        : [[RDNA4MTLBuffer alloc] initWithDevice:device length:_rowBytes * d.height options:MTLResourceStorageModeShared];
		if (!_memory && !_sharedShadow.vramGpu) {
			CFRelease(surface);
			return nil;
		}
		if (_sharedShadow) {
			CFRelease(surface);   // (the shared copy holds it)
		} else {
			[_memory keepOwner:^{ CFRelease(surface); }];
			[_memory countAsShadow];
		}
	} else {
		_memory = importedSurface(device, surface, base, bytes);
		CFRelease(surface);   // the import holds it
		_rowBytes = bpr;
		// a target of WindowServer's (its displays' frames, the menu bars: made as render targets; the apps' windows it only reads)
		if (_memory && !planar && _fm->bpp == 4 && (d.usage & MTLTextureUsageRenderTarget) && bytes >= (1u << 20))
			_held = heldFor(surface, YES, device, _memory);
		else if (_memory && !planar && _fm->bpp == 4 && bytes >= (1u << 20) && heldOn() && !heldFor(surface, NO, nil, nil))
			_shared = sharedFor(surface, device, bytes);   // (not one of WindowServer's own frames: an app's, maybe in its VRAM)
		else if (_memory && !planar && _fm->bpp == 4 && bytes >= (1u << 20) && appHeld())
			_readsHeld = YES;
	}
	if (!_memory && !_sharedShadow.vramGpu)   // (a video plane's copy may be in VRAM only)
		return nil;
	_device = device;
	_width = d.width;
	_height = d.height;
	_format = d.pixelFormat;
	_usage = d.usage;
	_swizzle = packSwizzle(d.swizzle);
	return self;
}

- (instancetype)initViewOf:(RDNA4MTLTexture *)t format:(MTLPixelFormat)format type:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
{
	if (!(self = [super init]))
		return nil;
	const NSUInteger l = levels.location, have = MAX(t->_levels, (NSUInteger)1);
	_parentLevel = l, _parentSlice = slices.location;
	// A depth texture's depth viewed as a depth format (Apple's GL-on-Metal renderer views the depth it samples: OpenMW's water and soft
	// particles read the scene's depth through 2300 refused views, 2026-11-22): its VRAM, level 0, slice 0. ponytail: no stencil views.
	if (t->_isDepth) {
		const BOOL depthFormat = format == MTLPixelFormatDepth32Float || format == MTLPixelFormatDepth32Float_Stencil8 ||
		                         format == MTLPixelFormatDepth16Unorm;
		const BOOL stencilFormat = format == MTLPixelFormatStencil8 || format == MTLPixelFormatX32_Stencil8;
		const BOOL validDepth = depthFormat && t->_depthBytes && (format != MTLPixelFormatDepth32Float_Stencil8 || t->_stencilBytes);
		const BOOL validStencil = stencilFormat && t->_stencilBytes;
		const NSUInteger maxLevels = MAX(t->_depthLevels, (NSUInteger)1);
		const NSUInteger maxSlices = MAX(t->_depthSlices, (NSUInteger)1);
		if ((!validDepth && !validStencil) || l >= maxLevels || slices.location >= maxSlices) {
			rdna4Error([NSString stringWithFormat:@"a view of format %lu, levels %lu+%lu, slices %lu+%lu of a depth texture of format %lu",
			                                      (unsigned long)format, (unsigned long)l, (unsigned long)levels.length,
			                                      (unsigned long)slices.location, (unsigned long)slices.length,
			                                      (unsigned long)t->_format], 0);
			return nil;
		}
		RDNA4MTLTexture *src = (l || slices.location) ? [t depthLevel:l slice:slices.location] : t;
		if ((l || slices.location) && src == t) {
			rdna4Error([NSString stringWithFormat:@"a view of depth level %lu slice %lu of format %lu",
			                                      (unsigned long)l, (unsigned long)slices.location, (unsigned long)t->_format], 0);
			return nil;
		}
		_isDepth = YES;
		_vram = src->_vram;
		_dcc = src->_dcc;
		if (src == t) {
			_hizVram = src->_hizVram;
			_hizWidth = src->_hizWidth;
			_hizHeight = src->_hizHeight;
		}
		if (validStencil) {
			_offset = src->_offset + src->_depthBytes;
			_depthBytes = 0;
			_stencilBytes = src->_stencilBytes;
		} else {
			_offset = src->_offset;
			_depthBytes = src->_depthBytes;
			_stencilBytes = (format == MTLPixelFormatDepth32Float_Stencil8) ? src->_stencilBytes : 0;
		}
		_samples = src->_samples;
		_device = src->_device;
		_width = src->_width;
		_height = src->_height;
		_format = format;
		_usage = t->_usage;
		_type = (type == MTLTextureType2D || type == MTLTextureType2DMultisample ||
		         type == MTLTextureType2DArray || type == MTLTextureTypeCube) ? type : src->_type;
		_depthLevels = MIN(levels.length ?: 1, maxLevels - l);
		_depthSlices = (_type == MTLTextureTypeCube || _type == MTLTextureType2DArray)
		               ? MIN(slices.length ?: maxSlices, maxSlices - slices.location) : 0;
		_layers = _type == MTLTextureType2DArray ? _depthSlices : 0;
		_parent = t;
		return self;
	}
	// a BC format as its texture keeps it, RGBA8 (sRGB for the sRGB ones): Apple's GL-on-Metal renderer views every texture it binds,
	// and with none for BC it sampled zeros ("formats are not castable"): OpenMW's world black (2026-11-22)
	_fm = textureFormat(bcBlockBytes(format) ? (format & 1 ? 71u : 70u) : (uint32_t)format);
	// Of an array or a cube: as one (its slices from slices.location), a 2D image of one slice, or a 3D identity/format-reinterpretation view.
	const NSUInteger s = slices.location;
	const BOOL threeD = t->_type == MTLTextureType3D && type == MTLTextureType3D && !l && !s;
	const BOOL layered = t->_slices && (type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray || type == MTLTextureType2DArray);
	if (t->_isDepth || !t->_fm || !_fm || _fm->bpp != t->_fm->bpp || l >= have || (s && (t->_slices ? s >= t->_slices : YES)) ||
	    (t->_type == MTLTextureType3D && !threeD)) {
		rdna4Error([NSString stringWithFormat:@"a view of format %lu, type %lu, levels %lu+%lu, slices %lu+%lu of a texture of format %lu: only colour "
		                                      @"textures, the same size a pixel, an array's slices or 3D identity view, so far",
		                                      (unsigned long)format, (unsigned long)type, (unsigned long)l, (unsigned long)levels.length,
		                                      (unsigned long)s, (unsigned long)slices.length, (unsigned long)t->_format], 0);
		return nil;
	}
	_device = t->_device;
	_memory = t->_memory;
	_managed = t->_managed;
	_mipTailStart = t->_mipTailStart;
	_nativeMipChain = t->_nativeMipChain;
	_firstNativeMip = t->_firstNativeMip + l;
	_vramTarget = t->_vramTarget;
	_tiled2D = t->_tiled2D;
	_tiledBytes = t->_tiledBytes;
	_dcc = t->_dcc;
	_vram = t->_vram;         // a multisampled texture's samples (its only memory) and how many: without them a view of one had address 0 and
	_samples = t->_samples;   // one sample, and Chess's (SceneKit's) read of its 4x MSAA image through a view faulted and hung the draw (issue 23)
	_held = t.held;
	_readsHeld = t->_readsHeld;
	_surface = t->_surface;
	_plane = t->_plane;
	_surfaceRows = l ? NULL : t->_surfaceRows;   // a level of a shadowed texture: ponytail, level 0 only is kept current
	_surfaceRowBytes = t->_surfaceRowBytes;
	const NSUInteger base = t->_levelOffset[l] + s * t->_levelSlice[l];   // (_levelSlice is 0 but for arrays and cubes)
	_offset = t->_offset + base;
	_rowBytes = t->_levelRow[l] ?: t->_rowBytes;
	_width = MAX(t->_width >> l, (NSUInteger)1);
	_height = MAX(t->_height >> l, (NSUInteger)1);
	_format = format;
	_usage = t->_usage;
	_type = threeD ? MTLTextureType3D : layered ? type : t->_samples > 1 ? t->_type : type == MTLTextureType1DArray || type == MTLTextureType1D ? type : MTLTextureType2D;
	_slices = layered ? MIN(slices.length ?: (t->_slices - s), t->_slices - s) : 0;
	_layers = layered ? (_type == MTLTextureTypeCube || _type == MTLTextureTypeCubeArray ? MAX(_slices / 6, (NSUInteger)1) : _slices)
	                  : (t->_type == MTLTextureType1DArray ? t->_layers : 1);
	_slicePitch = threeD ? t->_slicePitch : layered ? t->_levelSlice[l] : 0;
	_depth = threeD ? t->_depth : 1;
	_levels = MIN(levels.length ?: 1, have - l);
	for (NSUInteger k = 0; k < _levels; k++) {
		_levelOffset[k] = t->_levelOffset[l + k] + s * t->_levelSlice[l + k] - base;
		_levelRow[k] = t->_levelRow[l + k] ?: t->_rowBytes;
		_levelSlice[k] = layered ? t->_levelSlice[l + k] : 0;
	}
	_parent = t;
	[t.root viewMade:self];
	return self;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
{
	return [[RDNA4MTLTexture alloc] initViewOf:self format:format type:type levels:levels slices:slices];
}

// Textures over one shadowed surface (rows the card cannot walk in place) share its copy: a later one is a view of the first that lives.
// Each with a copy of its own, a draw through one was not seen by a sample through another in the same command buffer (the iOS Simulator's
// GPU host, issue 51). ponytail: same size and bytes a pixel, 2D, one sample; others get a copy of their own as before. Not a video plane in
// WindowServer: its textures of it share one copy in VRAM already (_sharedShadow), which a view does not carry.
+ (instancetype)textureWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	static NSMapTable<NSString *, RDNA4MTLTexture *> *shadowed;   // surface:plane -> its first texture, while it lives
	NSString *key = surface ? [NSString stringWithFormat:@"%u:%lu", IOSurfaceGetID(surface), (unsigned long)plane] : nil;
	const TextureFormat *fm = textureFormat((uint32_t)d.pixelFormat);
	const BOOL plain = key && fm && d.textureType == MTLTextureType2D && d.sampleCount <= 1 && d.mipmapLevelCount <= 1 &&
	                   !(isWindowServer() && IOSurfaceGetPlaneCount(surface) > 0);
	@synchronized([RDNA4MTLTexture class]) {
		shadowed = shadowed ?: [NSMapTable strongToWeakObjectsMapTable];
		const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
		auto keep = [&](RDNA4MTLTexture *root) {   // (WindowServer) kept past this frame: gShadowKept
			if (!heldOn())
				return;
			gShadowKept = gShadowKept ?: [NSMutableDictionary dictionary];
			NSArray *was = gShadowKept[key];
			if (was && was[0] == root) {
				gShadowKept[key] = @[ root, @(now), was[2] ];
			} else {
				if (was) {
					const uint64_t old = [was[2] unsignedLongLongValue];
					gShadowKeptBytes = gShadowKeptBytes >= old ? gShadowKeptBytes - old : 0;
				}
				const uint64_t bytes = root.allocatedSize;
				gShadowKept[key] = @[ root, @(now), @(bytes) ];
				gShadowKeptBytes += bytes;
				shadowTrimLocked(now, key);
			}
			static CFAbsoluteTime swept;
			if (now - swept > 1.0) {
				swept = now;
				shadowTrimLocked(now, key);
			}
		};
		RDNA4MTLTexture *first = plain ? [shadowed objectForKey:key] : nil;
		if (first && first->_surface == surface && first->_width == d.width && first->_height == d.height && first->_fm->bpp == fm->bpp) {
			keep(first);
			RDNA4MTLTexture *v = [[RDNA4MTLTexture alloc] initViewOf:first format:d.pixelFormat type:MTLTextureType2D levels:NSMakeRange(0, 1)
			                                                  slices:NSMakeRange(0, 1)];
			if (v)
				v->_usage = d.usage;
			return v;
		}
		RDNA4MTLTexture *t = [[RDNA4MTLTexture alloc] initWithDevice:device descriptor:d iosurface:surface plane:plane];
		if (t && t->_surfaceRows && plain) {
			[shadowed setObject:t forKey:key];
			keep(t);
		}
		return t;
	}
}

// A swizzled view (Apple's GL-on-Metal renderer makes one for each texture it binds; without swizzles it bound none, 2026-11-21)
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
                                        swizzle:(MTLTextureSwizzleChannels)swizzle
{
	RDNA4MTLTexture *v = [[RDNA4MTLTexture alloc] initViewOf:self format:format type:type levels:levels slices:slices];
	if (v)
		v->_swizzle = packSwizzle(swizzle);
	return v;
}

- (id<MTLTexture>)newTextureViewWithDescriptor:(MTLTextureViewDescriptor *)d API_AVAILABLE(macos(26.0))
{
	return [self newTextureViewWithPixelFormat:d.pixelFormat textureType:d.textureType levels:d.levelRange slices:d.sliceRange swizzle:d.swizzle];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format
{
	return [self newTextureViewWithPixelFormat:format textureType:self.textureType levels:NSMakeRange(0, self.mipmapLevelCount)
	                                    slices:NSMakeRange(0, self.arrayLength)];
}

- (id<MTLTexture>)parentTexture { return _parent; }
- (NSUInteger)parentRelativeLevel { return _parentLevel; }   // (unanswered, every view claimed level 0 of slice 0)
- (NSUInteger)parentRelativeSlice { return _parentSlice; }

- (RDNA4MTLTexture *)level:(NSUInteger)level { return [self level:level slice:0]; }

- (RDNA4MTLTexture *)depthLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	if (!_isDepth || (!level && !slice) || level >= MAX(_depthLevels, (NSUInteger)1) || slice >= MAX(_depthSlices, (NSUInteger)1))
		return self;
	@synchronized(self) {
		NSNumber *key = @(level | slice << 8);
		RDNA4MTLTexture *t = _depthImages[key];
		if (!t) {
			MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:_format width:MAX(_width >> level, (NSUInteger)1)
			                                                                            height:MAX(_height >> level, (NSUInteger)1) mipmapped:NO];
			d.usage = _usage;
			d.storageMode = MTLStorageModePrivate;
			if ((t = [[RDNA4MTLTexture alloc] initDepthWithDevice:_device descriptor:d]))
				(_depthImages = _depthImages ?: [NSMutableDictionary dictionary])[key] = t;
		}
		return t ?: self;
	}
}

// A level of it, or of an array's or a cube's slice, as a 2D texture of its own (itself for level 0 of slice 0)
- (RDNA4MTLTexture *)level:(NSUInteger)level slice:(NSUInteger)slice
{
	if (!level && !slice)
		return self;
	static char key;
	@synchronized(self) {
		// held weakly: a view keeps its parent (_parent), so a strong cache here kept both forever (every texture with mip levels Core
		// Animation drew into, its blurs': WindowServer passed 7000 textures and 3 GB and aborted, 2026-11-20)
		NSMapTable *views = objc_getAssociatedObject(self, &key);
		if (!views)
			objc_setAssociatedObject(self, &key, views = [NSMapTable strongToWeakObjectsMapTable], OBJC_ASSOCIATION_RETAIN);
		NSNumber *key = @(level | slice << 8);
		RDNA4MTLTexture *v = [views objectForKey:key];
		if (!v && (v = [[RDNA4MTLTexture alloc] initViewOf:self format:_format type:MTLTextureType2D levels:NSMakeRange(level, 1)
		                                            slices:NSMakeRange(slice, 1)]))
			[views setObject:v forKey:key];
		return v;
	}
}

- (IOSurfaceRef)iosurface { return _surface; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (uint32_t)bpp { return _fm ? _fm->bpp : 4; }
- (uint32_t)gfxFormat { return _fm ? _fm->gfx : 0; }   // the image format of its T#s
- (MTLTextureSwizzleChannels)swizzle
{
	return _swizzle ? MTLTextureSwizzleChannelsMake((MTLTextureSwizzle)(_swizzle & 0xff), (MTLTextureSwizzle)(_swizzle >> 8 & 0xff),
	                                                (MTLTextureSwizzle)(_swizzle >> 16 & 0xff), (MTLTextureSwizzle)(_swizzle >> 24))
	                : MTLTextureSwizzleChannelsDefault;
}
- (uint32_t)swizzleKey
{
	return _swizzle ?: MTLTextureSwizzleRed | MTLTextureSwizzleGreen << 8 | MTLTextureSwizzleBlue << 16 | (uint32_t)MTLTextureSwizzleAlpha << 24;
}
- (BOOL)isWriteComplete { return resourceIdle(_device, self.root->_lastUser, self.onSurface, NO); }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }   // (as buffers: never purged)
- (id<MTLBuffer>)buffer { return _overBuffer; }   // (MoltenVK asks)
- (NSUInteger)bufferOffset { return _overOffset; }
- (NSUInteger)bufferBytesPerRow { return _overRowBytes; }
- (void)waitUntilComplete { resourceIdle(_device, self.root->_lastUser, self.onSurface, YES); }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (BOOL)allowGPUOptimizedContents { return NO; }
// ponytail: the T# as it is when asked (MoltenVK: when it writes the descriptor), not refreshed if the texture's memory moves later.
- (MTLResourceID)gpuResourceID
{
	uint32_t t[8];
	if (!self.sampleable || !self.gpuBase)   // as an unbound slot (the draw's and dispatch's tables): a stencil one or one at 0 could stall the unit
		[_device spareImage:t];
	else
		[self descriptor:t];
	_handle = [_device handle:_handle words:t count:8];
	return (MTLResourceID){ ._impl = _handle };
}

- (instancetype)initWithBuffer:(RDNA4MTLBuffer *)buffer descriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr
{
	if (!(self = [super init]))
		return nil;
	_fm = textureFormat((uint32_t)d.pixelFormat);
	// 2D, or a texture buffer (GL's buffer textures through Apple's GL-on-Metal renderer: Sublime Text's) as a 2D row; a row wider than a
	// T# holds (16384 texels, Sublime's 24576 RGBA32Float) as rows of 16384, as the translator reads it (air2amdgpu read_texture_buffer_1d)
	const BOOL row = d.textureType == MTLTextureTypeTextureBuffer && d.height == 1;
	if ((d.textureType != MTLTextureType2D && !row) || !_fm || !d.width || !d.height || bpr < d.width * _fm->bpp ||
	    (row && d.width > 16384u * 16384u) || offset + bpr * (d.height - 1) + d.width * _fm->bpp > buffer.length) {
		rdna4Error([NSString stringWithFormat:@"a texture of type %lu, format %lu, %lux%lu over a buffer at %lu, %lu bytes a row: only 2D and "
		                                      @"texture buffers of pvdraw.hpp's formats inside the buffer, so far", (unsigned long)d.textureType,
		                                      (unsigned long)d.pixelFormat, (unsigned long)d.width, (unsigned long)d.height, (unsigned long)offset,
		                                      (unsigned long)bpr], 0);
		return nil;
	}
	_type = MTLTextureType2D;
	_overBuffer = buffer, _overOffset = offset, _overRowBytes = bpr;
	if ((offset & 255) || (bpr & 127) || bpr % _fm->bpp) {   // where the hardware cannot read it in place (Core Animation's at offset 32): a copy
		_surfaceRows = (const uint8_t *)buffer.contents + offset;
		_surfaceRowBytes = bpr;
		_rowBytes = (d.width * _fm->bpp + 255) & ~(NSUInteger)255;
		_memory = [[RDNA4MTLBuffer alloc] initWithDevice:(RDNA4MTLDevice *)buffer.device length:_rowBytes * d.height options:MTLResourceStorageModeShared];
		RDNA4MTLBuffer *source = buffer;
		[_memory keepOwner:^{ (void)source; }];   // the memory the copy is of stays while the texture does
		[_memory countAsShadow];
	} else {
		_memory = buffer;
		_offset = offset;
		_rowBytes = bpr;
	}
	_device = (RDNA4MTLDevice *)buffer.device;
	_managed = buffer.storageMode == MTLStorageModeManaged;
	_width = d.width;
	_height = d.height;
	_format = d.pixelFormat;
	_usage = d.usage;
	_swizzle = packSwizzle(d.swizzle);
	return self;
}

// GFX12 AddrLib GetMipOffset, linear 2D: padded extents use ceil shifts. The
// visible extent of each Metal level still uses floor shifts. The data pitch
// is 128-byte aligned; the space reserved per row is 256-byte aligned.
- (BOOL)allocateNativeVideoMips:(MTLTextureDescriptor *)d
{
	NSUInteger total = 0, pitch[16];
	for (NSUInteger i = _levels; i-- > 0;) {
		const NSUInteger scale = (NSUInteger)1 << i;
		const NSUInteger row = ((d.width + scale - 1) / scale) * _fm->bpp;
		const NSUInteger height = (d.height + scale - 1) / scale;
		_nativeMipOffset[i] = total;
		pitch[i] = (row + 127) & ~(NSUInteger)127;
		total += ((row + 255) & ~(NSUInteger)255) * height;
	}
	if (allocVram(_device, total, &_mipTail, YES))
		return NO;
	for (NSUInteger i = 0; i < _levels; ++i)
		_levelRow[i] = pitch[i];
	_rowBytes = pitch[0];
	_nativeMipChain = YES;
	return YES;
}

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLTextureDescriptor *)d
{
	if (!(self = [super init]))
		return nil;
	_fm = textureFormat(bcBlockBytes(d.pixelFormat) ? (d.pixelFormat & 1 ? 71u : 70u) : (uint32_t)d.pixelFormat);   // (BC: as RGBA8)
	// rows: a 1D texture's one, a 1D array's one a layer (CoreDisplay's combined gamma LUT: R32Float, 8192 wide), their T#s typed so
	const BOOL oneD = (d.textureType == MTLTextureType1D || (d.textureType == MTLTextureType1DArray && d.arrayLength >= 1 && d.arrayLength <= 2048)) &&
	                  d.height == 1;
	const BOOL threeD = d.textureType == MTLTextureType3D && d.mipmapLevelCount == 1 && d.depth >= 1 && d.depth <= 2048;
	const BOOL twoD = d.textureType == MTLTextureType2D && d.mipmapLevelCount >= 1 && d.mipmapLevelCount <= 15;
	// 2D arrays and cubes (VectorKit's: Maps aborted on a nil 8x8 cube, 2026-11-20), one level: their images as a 3D texture's slices
	const BOOL cube = d.textureType == MTLTextureTypeCube || d.textureType == MTLTextureTypeCubeArray;
	NSUInteger slices = 0;
	// With mip levels (Daggerfall Unity's world textures: a 64x64 array of 56 layers, 7 levels; MetalGraphicsPlayground's prefiltered
	// environment cubes): each level its slices after the level before. ponytail: sampled at an implicit LOD, level 0 (aliasing far away).
	if (d.mipmapLevelCount <= 15 && cube)
		slices = 6 * MAX(d.arrayLength, (NSUInteger)1);
	else if (d.mipmapLevelCount <= 15 && d.textureType == MTLTextureType2DArray)
		slices = d.arrayLength;
	// 2x and 4x (Maps' 600x600 BGRA8 sRGB, 2026-11-20), 1, 2, 4 or 8 bytes a pixel (vkQuake's R8 through MoltenVK, 2026-11-21): the samples
	// in the card's memory, as the PV host's msaaSurface
	const BOOL msaa = d.textureType == MTLTextureType2DMultisample && (d.sampleCount == 2 || d.sampleCount == 4) && d.mipmapLevelCount == 1 &&
	                  _fm && (_fm->bpp == 1 || _fm->bpp == 2 || _fm->bpp == 4 || _fm->bpp == 8) && device.gpu;
	if ((!twoD && !threeD && !msaa && !(oneD && d.mipmapLevelCount == 1) && !(slices && slices <= 2048)) || (d.sampleCount != 1 && !msaa) || !_fm || !d.width || !d.height ||
	    d.width > 16384 || d.height > 16384) {
		rdna4Error([NSString stringWithFormat:@"a texture of type %lu, format %lu, %lux%lu, %lu layers, %lu levels, %lu samples: only 2D and 1D of "
		                                      @"pvdraw.hpp's formats with one level and one sample so far (arrays and cubes too)", (unsigned long)d.textureType,
		                                      (unsigned long)d.pixelFormat, (unsigned long)d.width, (unsigned long)d.height,
		                                      (unsigned long)d.arrayLength, (unsigned long)d.mipmapLevelCount, (unsigned long)d.sampleCount], 0);
		return nil;
	}
	_type = d.textureType;
	_layers = _type == MTLTextureType1DArray || slices ? MAX(d.arrayLength, (NSUInteger)1) : 1;
	_slices = slices;
	_depth = threeD ? d.depth : 1;
	_rowBytes = (d.width * _fm->bpp + 255) & ~(NSUInteger)255;   // the colour block's pitch in whole 256-byte rows (the PV host: a multiple of 128)
	NSUInteger bytes = _rowBytes * d.height * _layers;
	if (threeD || slices) {   // the hardware's pitches for a linear 3D image (pvdraw.hpp linearVolume): rows at 128 bytes, slices at 256
		_rowBytes = (d.width * _fm->bpp + 127) & ~(NSUInteger)127;
		// a slice `height` rows of the row's bytes aligned to 256, the rows in it 128 apart (docs/m0-pvgpu.md, rdna4-mtltex3d): aligning the
		// slice's whole size instead, a kernel's image_load / image_store on an 8x8x8 RGBA32Float texture ran past its memory (a page
		// fault 8 KiB in), Unity's colour grading table (Daggerfall Unity, 2026-11-22)
		_slicePitch = ((d.width * _fm->bpp + 255) & ~(NSUInteger)255) * d.height;
		bytes = _slicePitch * (slices ?: _depth);
	}
	_levels = twoD || slices ? d.mipmapLevelCount : 1;
	_levelRow[0] = _rowBytes;
	_levelSlice[0] = _slicePitch;
	for (NSUInteger l = 1; l < _levels; l++) {   // each level an image (or slices) of its own after the level before, 256-byte aligned
		const NSUInteger w = MAX(d.width >> l, (NSUInteger)1), h = MAX(d.height >> l, (NSUInteger)1);
		_levelOffset[l] = (bytes + 255) & ~(NSUInteger)255;
		if (slices) {   // the pitches the hardware takes for an array of this size (as level 0's above)
			_levelRow[l] = (w * _fm->bpp + 127) & ~(NSUInteger)127;
			_levelSlice[l] = ((w * _fm->bpp + 255) & ~(NSUInteger)255) * h;
			bytes = _levelOffset[l] + _levelSlice[l] * slices;
		} else {
			_levelRow[l] = (w * _fm->bpp + 255) & ~(NSUInteger)255;
			bytes = _levelOffset[l] + _levelRow[l] * h;
		}
	}
	if (msaa) {   // 64KB_2D in whole 128x128 blocks (msaaSurface's), the colour block's pitch its width; drawn, cleared and resolved on the card
		_samples = (uint32_t)d.sampleCount;
		_rowBytes = d.width * _fm->bpp;
		// (fragments of under 4 bytes: a 64 KiB block is wider than 128 pixels, up to 256)
		const NSUInteger align = _fm->bpp * _samples < 4 ? 255 : 127;
		const uint64_t msaaBytes = (uint64_t)((d.width + align) & ~align) * ((d.height + align) & ~align) * _fm->bpp * _samples;
		kern_return_t kr = kIOReturnError;
		if (dccOn() && !(msaaBytes & 0xffffull) && !allocVram(device, msaaBytes, &_vram, YES, YES, YES)) {
			_dcc = YES;
			kr = KERN_SUCCESS;
		} else
			kr = allocVram(device, msaaBytes, &_vram, YES);
		if (kr) {
			rdna4Error([NSString stringWithFormat:@"a %lux%lu %ux MSAA texture (%llu bytes)", (unsigned long)d.width, (unsigned long)d.height, _samples, msaaBytes], kr);
			return nil;
		}
	} else if (tiledRtOn() && twoD && d.mipmapLevelCount == 1 && !bcBlockBytes(d.pixelFormat) && d.storageMode == MTLStorageModePrivate &&
	           device.gpu && vramTargets() && (d.usage & MTLTextureUsageRenderTarget) != 0 && tiledRtRawFormat(d.pixelFormat) != MTLPixelFormatInvalid &&
	           bytes >= 32768) {
		// A 1x private 2D render target in SW_64KB_2D tiles: the colour block and texture unit read and write tiled surfaces natively, and
		// the tiled grid gives the cache a 2D block to keep (linear rows spread a 128-pixel-tall target over the whole cache).
		const uint64_t tBytes = tiled64KBytes(d.width, d.height, _fm->bpp);
		BOOL allocated = NO;
		if (dccOn() && !allocVram(device, tBytes, &_vram, YES, YES, YES)) {
			_dcc = YES;
			allocated = !(_vram.gpu & 0xffff);
			if (!allocated) {
				rdna4_free(device.gpu, &_vram);
				_vram = {};
				_dcc = NO;
			}
		}
		if (!allocated)
			allocated = !allocVram(device, tBytes, &_vram, YES);
		if (!allocated) {
			// fall through to the linear VRAM/host paths below
		} else if (!(_vram.gpu & 0xffff)) {
			_vramTarget = YES;
			_tiled2D = YES;
			_tiledBytes = tBytes;
			_rowBytes = d.width * _fm->bpp;
			_levelRow[0] = _rowBytes;
			RTRACE(24, @"tiled 64KB_2D RT: format %lu %lux%lu (%llu bytes), dcc=%d", (unsigned long)d.pixelFormat, (unsigned long)d.width,
			       (unsigned long)d.height, tBytes, (int)_dcc);
		} else {
			rdna4_free(device.gpu, &_vram);
			_vram = {};
			_dcc = NO;
		}
	}
	if (!msaa && !_tiled2D) {
		if (vramTexArraysOn() && (twoD || (!isWindowServer() && !bcBlockBytes(d.pixelFormat) && (slices > 0 || threeD))) &&
		    d.storageMode == MTLStorageModePrivate && device.gpu && vramTargets() &&
		    (d.mipmapLevelCount == 1
		         ? ((d.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0 ||
		            (!isWindowServer() && !bcBlockBytes(d.pixelFormat) &&
		             (d.usage == MTLTextureUsageUnknown || (d.usage & MTLTextureUsageShaderRead) != 0)))
		         : ((d.usage & MTLTextureUsageShaderWrite) && !(d.usage & MTLTextureUsageRenderTarget) && !msaa) ||
		           (!isWindowServer() && !bcBlockBytes(d.pixelFormat) && slices > 0 && !(d.usage & MTLTextureUsageRenderTarget))) &&
		    !allocVram(device, bytes, &_vram, YES)) {
			// A private render target in the card's memory: drawn over PCIe in host memory, MetalQuake's 4K RGBA16Float targets made a
			// full-screen pass about 5 ms (2026-11-24). The CPU cannot reach it: its clears are fills or draws, its blits row copies on the card.
			// (A large managed one moves there when a pass first draws into it: moveToVram.) One kernels write too, with its mip levels (a storage
			// image: vkQuake's depth pyramid, all levels in one dispatch, took 34 ms a frame at 5120x2880 with its levels in host memory, 2026-12-03).
			// Arrays, cubes and 3D images too: MetalPerformanceShaders' feature maps are 2D arrays (each channel a slice), and over PCIe they
			// held every convolution of Geekbench 7's Face Tracking and Background Blur there instead of in the card's memory (2026-12-12).
			_vramTarget = YES;
		} else {
			const NSUInteger fullBytes = bytes;
			_device = device;
			const BOOL video = twoD && _levels > 1 && fullBytes >= (8ull << 20) && d.storageMode == MTLStorageModeManaged &&
			                   (d.pixelFormat == MTLPixelFormatR16Unorm || d.pixelFormat == MTLPixelFormatRG16Unorm) && [device mipPlanesKernel];
			const BOOL sampleOnly = (d.usage & ~MTLTextureUsagePixelFormatView) == MTLTextureUsageShaderRead;
			if (!(video && sampleOnly && [self allocateNativeVideoMips:d])) {
				if (video && !allocVram(device, fullBytes - _levelOffset[1], &_mipTail, YES)) {
					_mipTailStart = _levelOffset[1];
					bytes = _mipTailStart;
				}
				// (arrays, cubes and 3D images too: MetalPerformanceShaders' feature maps are 2D arrays, each channel a slice, and a 3D LUT of a
				// filter a 3D image; over PCIe every convolution of Geekbench 7's Face Tracking held its maps in host memory, 2026-12-12)
				const BOOL wantVramManaged = vramTexArraysOn() && (twoD || threeD || slices || oneD) && d.storageMode == MTLStorageModeManaged &&
				                             !isWindowServer() && !video && !bcBlockBytes(d.pixelFormat) && bytes >= 2048 && vramManagedOn() &&
				                             !(twoD && (d.usage & MTLTextureUsageRenderTarget) && _levels == 1 && bytes >= kManagedTargetBytes);
				const MTLResourceOptions memOpts = wantVramManaged ? MTLResourceStorageModeManaged : MTLResourceStorageModeShared;
				if (!(_memory = [[RDNA4MTLBuffer alloc] initWithDevice:device length:bytes options:memOpts]))
					return nil;
			}
			if (_mipTail.handle)
				RTRACE(12, @"mip VRAM: format %lu %lux%lu, %lu host bytes + %llu VRAM bytes",
				       (unsigned long)d.pixelFormat, (unsigned long)d.width, (unsigned long)d.height, (unsigned long)_memory.allocatedSize, _mipTail.bytes);
		}
	}
	// Core Animation pools Managed textures by their reported storage mode.
	_managed = d.storageMode == MTLStorageModeManaged;
	if (_memory && _levels > 1 && (bytes >= (8ull << 20) || _mipTailStart)) {
		_largeMipBytes = _memory.allocatedSize;
		const uint64_t total = (gLargeMipBytes += _largeMipBytes);
		statMax(gLargeMipHostPeak, total);
		gLargeMipCount++;
	}
	if (_mipTail.handle) {
		gMipTailBytes += (_mipTail.bytes + 4095) & ~4095ull;
		gMipTailCount++;
	}
	_device = device;
	_width = d.width;
	_height = d.height;
	_format = d.pixelFormat;
	_usage = d.usage;
	_swizzle = packSwizzle(d.swizzle);
	return self;
}

- (id<MTLDevice>)device { return _device; }
- (MTLTextureType)textureType { return _type == MTLTextureType1D || _type == MTLTextureType1DArray || _type == MTLTextureType3D || _slices || _depthSlices || _samples > 1 ? _type : MTLTextureType2D; }
- (MTLPixelFormat)pixelFormat { return _format; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return _depth ?: 1; }
- (NSUInteger)mipmapLevelCount { return _levels ?: _depthLevels ?: 1; }
- (NSUInteger)sampleCount { return MAX(_samples, 1u); }
- (uint32_t)samples { return MAX(_samples, 1u); }
- (NSUInteger)arrayLength { return _layers ?: 1; }
- (MTLTextureUsage)usage { return _usage; }
- (MTLStorageMode)storageMode
{
	if (_managed)
		return MTLStorageModeManaged;
	return (_vramTarget || _isDepth || _samples > 1) ? MTLStorageModePrivate : MTLStorageModeShared;
}
- (MTLResourceOptions)resourceOptions { return (MTLResourceOptions)self.storageMode << MTLResourceStorageModeShift; }
- (NSUInteger)allocatedSize
{
	return (_memory || _nativeMipChain) ? _memory.allocatedSize + self.root->_mipTail.bytes : (NSUInteger)_vram.bytes;
}
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)vramTarget { return _vramTarget && !_isDepth && _samples <= 1 && !_memory && _vram.handle; }
- (BOOL)tiled2D { return _tiled2D; }
- (uint64_t)tiledBytes { return _tiledBytes; }
- (BOOL)dcc { return _dcc; }
- (uint64_t)hizGpu { return _hizVram.handle ? _hizVram.gpu : 0; }
- (uint32_t)hizWidth { return _hizWidth; }
- (uint32_t)hizHeight { return _hizHeight; }
- (BOOL)hizValid { return _parent && _parent->_hizVram.handle ? _parent.hizValid : _hizValid; }
- (void)setHizValid:(BOOL)v { if (_parent && _parent->_hizVram.handle) _parent.hizValid = v; else _hizValid = v; }
- (BOOL)managedInVram { return _managed && [self vramTarget]; }
- (BOOL)mipInVram:(NSUInteger)level
{
	return _nativeMipChain || (_mipTailStart && _offset + _levelOffset[level] >= _mipTailStart);
}
- (uint64_t)gpuAddressOfLevel:(NSUInteger)level
{
	if (_nativeMipChain) {
		RDNA4MTLTexture *root = self.root;
		return root->_mipTail.gpu + root->_nativeMipOffset[_firstNativeMip + level];
	}
	const NSUInteger offset = _offset + _levelOffset[level];
	if ([self mipInVram:level])
		return self.root->_mipTail.gpu + offset - _mipTailStart;
	if (!_held && _shared && level == 0)
		if (const uint64_t shared = _shared.gpu)
			return shared + offset;
	if (RDNA4Held *held = self.held)
		return held.gpu + offset;
	return (_sharedShadow.vramGpu ?: (_vram.handle ? _vram.gpu : _memory.gpuAddress)) + offset;
}
- (uint64_t)gpuBase { return [self gpuAddressOfLevel:0]; }
- (uint8_t *)bytes
{
	if ([self mipInVram:0])
		return NULL;
	[_held cpuTouched];
	if (_surface && !_surfaceRows && gHasReadCopies.load(std::memory_order_relaxed))
		readCopyInvalidate(self.identity);
	return (uint8_t *)_memory.contents + _offset;
}
// A texture that only reads a surface uses the copy in VRAM that another texture draws into: read from the surface's memory (written back
// about each second) it was stale, and Safari's tiles, copied from the front buffer into the back one, kept black or old regions
// (GitHub's dashboard, 2026-12-06).
- (RDNA4Held *)held
{
	if (!_held && _readsHeld)
		@synchronized(self) {
			if (!_held)
				_held = heldFor(_surface, NO, nil, nil);
		}
	return _held;
}
- (BOOL)hasCustomSwizzle
{
	static constexpr uint32_t kIdentity = MTLTextureSwizzleRed | (MTLTextureSwizzleGreen << 8) |
	                                      (MTLTextureSwizzleBlue << 16) | ((uint32_t)MTLTextureSwizzleAlpha << 24);
	return _swizzle != 0 && _swizzle != kIdentity;
}
- (void)holdAsDrawable
{
	if (_held || !appHeld() || !_surface || _surfaceRows || !_memory || _fm->bpp != 4 || _memory.length < (1u << 20))
		return;
	_held = heldFor(_surface, YES, _device, _memory);
}
- (void)heldRows:(uint32_t)y0 to:(uint32_t)y1 width:(uint32_t)x1
{
	if (_held && y0 < y1)
		[_held dirty:_offset + (uint64_t)y0 * _rowBytes to:_offset + (uint64_t)(y1 - 1) * _rowBytes + (uint64_t)x1 * self.bpp];
}

+ (instancetype)allocWithZone:(NSZone *)zone
{
	gTexturesLive++;
	return [super allocWithZone:zone];
}
- (void)dealloc
{
	gTexturesLive--;
	if (_largeMipBytes) {
		gLargeMipBytes -= _largeMipBytes;
		gLargeMipCount--;
	}
	[_device freeHandle:_handle];
	const uint64_t retireFence = (_vram.handle && !_parent) || _mipTail.handle ? [_device vramRetireFence] : 0;
	if (_vram.handle && !_parent) {   // (a view's is its parent's)
		const uint64_t bytes = ((_vram.bytes ?: 1) + 4095) & ~4095ull;
		vramPoolPut(_device.gpu, bytes, _vram, retireFence, nullptr, 0, {}, _dcc);
		_vram.handle = 0;
	}
	if (_hizVram.handle && !_parent) {
		const uint64_t bytes = ((_hizVram.bytes ?: 1) + 4095) & ~4095ull;
		vramPoolPut(_device.gpu, bytes, _hizVram, retireFence);
		_hizVram.handle = 0;
	}
	if (_mipTail.handle) {
		if (_largeMipBytes || _nativeMipChain) {
			gMipTailBytes -= (_mipTail.bytes + 4095) & ~4095ull;
			gMipTailCount--;
		}
		const uint64_t bytes = ((_mipTail.bytes ?: 1) + 4095) & ~4095ull;
		vramPoolPut(_device.gpu, bytes, _mipTail, retireFence);
		_mipTail.handle = 0;
	}
}

- (BOOL)fits:(MTLRegion)r level:(NSUInteger)level
{
	const NSUInteger levels = MAX(_levels, (NSUInteger)1);
	return level < levels && r.origin.x + r.size.width <= MAX(_width >> level, (NSUInteger)1) &&
	       r.origin.y + r.size.height <= MAX(_height >> level, (NSUInteger)1) && r.origin.z + MAX(r.size.depth, (NSUInteger)1) <= MAX(_depth, (NSUInteger)1);
}

// Where pixel (x, y, z) of `level` is for the CPU.
- (uint8_t *)at:(NSUInteger)level x:(NSUInteger)x y:(NSUInteger)y z:(NSUInteger)z
{
	return self.bytes + _levelOffset[level] + z * (level ? _levelSlice[level] : _slicePitch) + y * (level ? _levelRow[level] : _rowBytes) + x * self.bpp;
}

// In VRAM only (depth, multisample): no CPU copy, CPU reads and writes are ignored. ponytail: ANGLE's zero fill of a new renderbuffer, which
// its passes clear anyway; a GPU blit if contents matter.
- (BOOL)vramOnly
{
	if (_nativeMipChain || _memory.contents)
		return NO;
	RTRACE(8, @"CPU access to a %lux%lu texture of format %lu, %u samples, in VRAM only: ignored", (unsigned long)_width, (unsigned long)_height,
	       (unsigned long)_format, _samples);
	return YES;
}

- (void)viewMade:(RDNA4MTLTexture *)view
{
	@synchronized(self) {
		_views = _views ?: [NSHashTable weakObjectsHashTable];
		[_views addObject:view];
	}
}

// A large managed texture into the card's memory when a render pass first draws into it. Apple's GL renderer makes every texture
// managed and a render target; one that a framebuffer object really draws into was drawn over PCIe in host memory: Mixxx's high-detail
// waveforms go into one of 14056x1312, 74 MB, and clearing it alone took the card 6.7 ms of every frame, its draws 365 us each
// (2026-11-30). Moved once, with nothing of the device's in flight; `keep`: its pixels go along (not when the pass clears it). Its views
// follow; the CPU's reads and writes of it then go through the kext (transferTarget).
- (void)moveToVram:(BOOL)keep
{
	RDNA4MTLTexture *r = self.root;

	@synchronized(r) {
		if (r->_vram.handle || !r->_managed || !r->_memory || r->_memory.vram || r->_memory.length < kManagedTargetBytes || r->_surface || r->_held ||
		    r->_type != MTLTextureType2D || r->_levels > 1 || r->_slices || r->_isDepth || r->_samples > 1 || r->_mipTailStart ||
		    r->_nativeMipChain || bcBlockBytes(r->_format) || !vramTargets())
			return;

		rdna4_buffer_t vram;

		deviceIdle(r->_device);

		if (allocVram(r->_device, r->_memory.length, &vram, NO))
			return;

		if (keep && rdna4_write(r->_device.gpu, &vram, 0, r->_memory.contents, r->_memory.length)) {
			rdna4_free(r->_device.gpu, &vram);

			return;
		}

		r->_vram = vram;
		r->_vramTarget = YES;
		r->_memory = nil;

		for (RDNA4MTLTexture *view in r->_views) {
			view->_vram = vram;
			view->_vramTarget = YES;
			view->_memory = nil;
		}
	}
}

// The CPU's read or write of a render target in the card's memory (a managed one: replaceRegion, getBytes, and the blits that end in
// them): rows through the kext. A read waits for the draws before it, unless it is a step on the work queue (a blit): those are
// drained before it runs, and the work queue cannot wait for itself.
- (NSError *)transferTarget:(MTLRegion)r bytes:(void *)bytes rowBytes:(NSUInteger)bpr upload:(BOOL)upload
{
	return [self transferTarget:r bytes:bytes rowBytes:bpr bytesPerImage:0 upload:upload];
}

// `bpi`: the caller's bytes from one image to the next of a 3D region (0: one image, or rows whose bpr already says how they are laid out)
- (NSError *)transferTarget:(MTLRegion)r bytes:(void *)bytes rowBytes:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi upload:(BOOL)upload
{
	RDNA4MTLTexture *root = self.root;
	const NSUInteger row = r.size.width * self.bpp;
	const NSUInteger depth = _type == MTLTextureType3D ? MAX(r.size.depth, (NSUInteger)1) : 1;

	if (r.origin.x + r.size.width > _width || r.origin.y + r.size.height > _height ||
	    (_type == MTLTextureType3D && r.origin.z + depth > _depth) || !root->_vram.handle)
		return rdna4Error(@"a CPU copy past the end of a render target in the card's memory", 0);

	if (!row || !r.size.height)
		return nil;

	// its images bpi apart in the caller's memory (each one's, when it gives no bpi: rows bpr apart and height of them)
	const NSUInteger imageStride = bpi ?: bpr * r.size.height;
	const rdna4_buffer_t vram = root->_vram;
	const uint64_t base = self.gpuBase - vram.gpu + r.origin.y * _rowBytes + r.origin.x * self.bpp;
	rdna4_t *gpu = _device.gpu;
	kern_return_t kr = KERN_SUCCESS;

	if (!upload && !dispatch_get_specific(&kWorkQueueKey))
		deviceIdle(_device);

	enum { kMaxStageBytes = 64u << 20 };
	const uint64_t span = (uint64_t)(r.size.height - 1) * _rowBytes + row;
	const BOOL fullWidth = r.origin.x == 0 && r.size.width == _width;
	BOOL drained = NO;

	for (NSUInteger z = 0; z < depth && !kr; z++) {
		const uint64_t offset = base + (_type == MTLTextureType3D ? (r.origin.z + z) * _slicePitch : 0);
		uint8_t *image = (uint8_t *)bytes + z * imageStride;

		if (r.size.height == 1 || (row == _rowBytes && bpr == _rowBytes)) {
			kr = upload ? rdna4_write(gpu, &vram, offset, image, r.size.height * row)
			            : rdna4_read(gpu, &vram, offset, image, r.size.height * row);
		} else if (!upload && span <= kMaxStageBytes) {
			std::vector<uint8_t> stage((size_t)span);
			kr = rdna4_read(gpu, &vram, offset, stage.data(), (uint32_t)span);
			if (!kr)
				for (NSUInteger y = 0; y < r.size.height; y++)
					memcpy(image + y * bpr, stage.data() + y * _rowBytes, row);
		} else if (upload && fullWidth && span <= kMaxStageBytes) {
			std::vector<uint8_t> stage((size_t)span, 0);
			for (NSUInteger y = 0; y < r.size.height; y++)
				memcpy(stage.data() + y * _rowBytes, image + y * bpr, row);
			kr = rdna4_write(gpu, &vram, offset, stage.data(), (uint32_t)span);
		} else if (upload && r.size.height > 4 && span <= kMaxStageBytes) {
			if (!drained && !dispatch_get_specific(&kWorkQueueKey)) {
				deviceIdle(_device);
				drained = YES;
			}
			std::vector<uint8_t> stage((size_t)span);
			kr = rdna4_read(gpu, &vram, offset, stage.data(), (uint32_t)span);
			if (!kr) {
				for (NSUInteger y = 0; y < r.size.height; y++)
					memcpy(stage.data() + y * _rowBytes, image + y * bpr, row);
				kr = rdna4_write(gpu, &vram, offset, stage.data(), (uint32_t)span);
			}
		} else {
			for (NSUInteger y = 0; y < r.size.height && !kr; y++)
				kr = upload ? rdna4_write(gpu, &vram, offset + y * _rowBytes, image + y * bpr, row)
			            : rdna4_read(gpu, &vram, offset + y * _rowBytes, image + y * bpr, row);
		}
	}

	if (!kr && upload) {
		const uint64_t zFirst = _type == MTLTextureType3D ? r.origin.z * _slicePitch : 0;
		const uint64_t zLast = _type == MTLTextureType3D ? (r.origin.z + depth - 1) * _slicePitch : 0;
		wrote(vram.gpu + base + zFirst, vram.gpu + base + zLast + (r.size.height - 1) * _rowBytes + row);
	}

	return kr ? rdna4Error(@"CPU access to a render target in the card's memory", kr) : nil;
}

// Explicit CPU access uses the tail only for the duration of the transfer.
- (NSError *)transferMip:(MTLRegion)r level:(NSUInteger)level bytes:(void *)bytes
                rowBytes:(NSUInteger)bpr upload:(BOOL)upload
{
	if (![self fits:r level:level])
		return rdna4Error(@"a CPU copy past the end of a VRAM mip", 0);
	if (!r.size.width || !r.size.height)
		return nil;
	const NSUInteger pitch = _levelRow[level], row = r.size.width * self.bpp;
	const NSUInteger offset = [self gpuAddressOfLevel:level] - self.root->_mipTail.gpu + r.origin.y * pitch + r.origin.x * self.bpp;
	const NSUInteger length = (r.size.height - 1) * pitch + row;
	const rdna4_buffer_t tail = self.root->_mipTail;
	rdna4_t *gpu = _device.gpu;
	kern_return_t kr;
	if (r.size.height == 1 || (row == pitch && bpr == pitch)) {
		kr = upload ? rdna4_write(gpu, &tail, offset, bytes, length) : rdna4_read(gpu, &tail, offset, bytes, length);
	} else if (upload) {
		enum { kMaxStageBytes = 64u << 20 };
		const NSUInteger levelW = MAX(_width >> level, (NSUInteger)1);
		if (r.origin.x == 0 && r.size.width == levelW && length <= kMaxStageBytes) {
			std::vector<uint8_t> stage(length, 0);
			for (NSUInteger y = 0; y < r.size.height; y++)
				memcpy(stage.data() + y * pitch, (const uint8_t *)bytes + y * bpr, row);
			kr = rdna4_write(gpu, &tail, offset, stage.data(), length);
		} else if (r.size.height > 4 && length <= kMaxStageBytes) {
			if (!dispatch_get_specific(&kWorkQueueKey))
				deviceIdle(_device);
			std::vector<uint8_t> stage(length);
			kr = rdna4_read(gpu, &tail, offset, stage.data(), length);
			if (!kr) {
				for (NSUInteger y = 0; y < r.size.height; y++)
					memcpy(stage.data() + y * pitch, (const uint8_t *)bytes + y * bpr, row);
				kr = rdna4_write(gpu, &tail, offset, stage.data(), length);
			}
		} else {
			// Update only this rectangle, including when another writer owns adjacent texels.
			for (NSUInteger y = 0; y < r.size.height; y++) {
				kr = rdna4_write(gpu, &tail, offset + y * pitch, (uint8_t *)bytes + y * bpr, row);
				if (kr)
					break;
			}
		}
	} else {
		NSMutableData *data = [NSMutableData dataWithLength:length];
		if (!data)
			return rdna4Error(@"staging a VRAM mip read", kIOReturnNoMemory);
		kr = rdna4_read(gpu, &tail, offset, data.mutableBytes, length);
		if (!kr)
			for (NSUInteger y = 0; y < r.size.height; y++)
				memcpy((uint8_t *)bytes + y * bpr, (const uint8_t *)data.bytes + y * pitch, row);
	}
	if (!kr && upload) {
		const uint64_t address = tail.gpu + offset;
		wrote(address, address + length);
	}
	return kr ? rdna4Error(@"CPU access to a VRAM mip", kr) : nil;
}

- (void)syncVramFrom:(const uint8_t *)first to:(const uint8_t *)last
{
	if (!_memory.vram || !_memory.contents || first >= last)
		return;
	const uint8_t *base = (const uint8_t *)_memory.contents;
	if (first < base || (uint64_t)(last - base) > _memory.length)
		return;
	const uint64_t off = (uint64_t)(first - base), len = (uint64_t)(last - first);
	[_memory didModifyRange:NSMakeRange(off, len)];
	wrote(_memory.gpuAddress + off, _memory.gpuAddress + off + len);
}

- (void)loadVramFrom:(uint8_t *)first to:(uint8_t *)last
{
	if (!_memory.vram || !_memory.contents || first >= last)
		return;
	uint8_t *base = (uint8_t *)_memory.contents;
	if (first < base || (uint64_t)(last - base) > _memory.length)
		return;
	[_memory readVramAt:(uint64_t)(first - base) into:first length:(uint64_t)(last - first)];
}

- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr
{
	if (level < _levels && [self mipInVram:level]) {
		[self transferMip:r level:level bytes:(void *)bytes rowBytes:bpr upload:YES];
		return;
	}
	if (_vramTarget && _managed && !level) {
		[self transferTarget:r bytes:(void *)bytes rowBytes:bpr upload:YES];
		return;
	}
	if (self.vramOnly)
		return;
	[self refresh];   // (a shadowed surface's copy current: all of it goes back below)
	[self wroteAll];
	if (const uint32_t bc = bcBlockBytes(_format)) {   // 4x4 blocks from r.origin (a multiple of 4), texels past the level's edge left out
		const NSUInteger lw = MAX(_width >> level, (NSUInteger)1), lh = MAX(_height >> level, (NSUInteger)1);
		for (NSUInteger by = 0; by < (r.size.height + 3) / 4; by++)
			for (NSUInteger bx = 0; bx < (r.size.width + 3) / 4; bx++) {
				uint8_t texels[16][4];
				bcBlock((const uint8_t *)bytes + by * bpr + bx * bc, bc, _format == 132 || _format == 133, texels);
				for (NSUInteger i = 0; i < 16; i++) {
					const NSUInteger x = r.origin.x + bx * 4 + i % 4, y = r.origin.y + by * 4 + i / 4;
					if (x < lw && y < lh)
						memcpy([self at:level x:x y:y z:r.origin.z], texels[i], 4);
				}
			}
		const NSUInteger xMax = MIN(r.origin.x + ((r.size.width + 3) & ~(NSUInteger)3), lw);
		const NSUInteger yMax = MIN(r.origin.y + ((r.size.height + 3) & ~(NSUInteger)3), lh);
		if (r.origin.x < xMax && r.origin.y < yMax && r.size.width && r.size.height)
			[self syncVramFrom:[self at:level x:r.origin.x y:r.origin.y z:r.origin.z]
			                to:[self at:level x:0 y:yMax - 1 z:r.origin.z] + xMax * self.bpp];
		return;
	}
	// (a 3D region's images, one after the other `bpr * size.height` apart: Metal's 4-arg copy says only rows)
	if (_type == MTLTextureType3D && [self fits:r level:level]) {
		const NSUInteger depth = MAX(r.size.depth, (NSUInteger)1), imageStride = bpr * r.size.height;
		for (NSUInteger z = 0; z < depth; z++) {
			uint8_t *image = (uint8_t *)bytes + z * imageStride;
			for (NSUInteger y = 0; y < r.size.height; y++)
				memcpy([self at:level x:r.origin.x y:r.origin.y + y z:r.origin.z + z], image + y * bpr, r.size.width * self.bpp);
			if (r.size.width && r.size.height)
				[self syncVramFrom:[self at:level x:r.origin.x y:r.origin.y z:r.origin.z + z]
				                to:[self at:level x:r.origin.x y:r.origin.y + r.size.height - 1 z:r.origin.z + z] + r.size.width * self.bpp];
		}
		return;
	}
	for (NSUInteger y = 0; [self fits:r level:level] && y < r.size.height; y++)
		memcpy([self at:level x:r.origin.x y:r.origin.y + y z:r.origin.z], (const uint8_t *)bytes + y * bpr, r.size.width * self.bpp);
	if ([self fits:r level:level] && r.size.width && r.size.height)
		[self syncVramFrom:[self at:level x:r.origin.x y:r.origin.y z:r.origin.z]
		                to:[self at:level x:r.origin.x y:r.origin.y + r.size.height - 1 z:r.origin.z] + r.size.width * self.bpp];
	[self shadowToSurface];
}

// A full video plane blitted to an independently allocated mip chain can go straight
// to level zero. A subsequent GPU read of the source still refreshes its shadow normally.
- (BOOL)copyVideoPlaneToMipBase:(RDNA4MTLTexture *)dst size:(MTLSize)size error:(NSError * __autoreleasing *)error
{
	if (!_surfaceRows || !_surface || _parent || _shadowAhead || !IOSurfaceGetPlaneCount(_surface) ||
	    !dst->_mipTail.handle || dst->_device != _device || dst->_parent || dst->_format != _format ||
	    size.depth != 1 || size.width != _width || size.height != _height ||
	    dst->_width != _width || dst->_height != _height)
		return NO;
	// Import the original IOSurface, since the GPU shadow may still hold the previous frame.
	const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(_surface);
	if (!base || !_surfaceRowBytes)
		return NO;
	const NSUInteger bytes = IOSurfaceGetAllocSize(_surface), offset = _surfaceRows - base;
	const NSUInteger row = _width * self.bpp;
	if (!((offset | row | _surfaceRowBytes | dst.rowBytes) & 15) && offset <= bytes &&
	    row <= bytes - offset && _height - 1 <= (bytes - offset - row) / _surfaceRowBytes) {
		const rdna4_program_t *kernel = [_device copyPlaneKernel];
		__attribute__((objc_precise_lifetime)) RDNA4MTLBuffer *mapped = kernel ? importedSurface(_device, _surface, (void *)base, bytes) : nil;
		const uint32_t layout[] = { (uint32_t)(row / 16), (uint32_t)_height, (uint32_t)(_surfaceRowBytes / 16), (uint32_t)(dst.rowBytes / 16) };
		__attribute__((objc_precise_lifetime)) id<MTLBuffer> params = mapped.device == _device ? [_device newBufferWithBytes:layout length:sizeof layout options:MTLResourceStorageModeShared] : nil;
		if (params) {
			const uint32_t threads[] = { 64, 1, 1 }, groups[] = { (layout[0] + 63) / 64, layout[1], 1 };
			const struct { uint64_t buffers[3]; uint32_t dims[6]; uint64_t textures; } args =
			    { { mapped.gpuAddress + offset, dst.gpuBase, params.gpuAddress }, { 64, 1, 1, layout[0], layout[1], 1 }, 0 };
			const kern_return_t kr = rdna4_dispatch(_device.gpu, kernel, groups, threads, &args, sizeof args, 1000, NULL);
			if (kr)
				*error = rdna4Error(@"copying a video plane to mip level zero", kr);
			else
				[dst wroteAll];
			return YES;
		}
	}
	return NO;   // Use the existing blit if the plane cannot be imported or copied as uint4 rows.
}

- (NSError *)generateMipmapsInVram
{
	const rdna4_program_t *kernel = [_device mipPlanesKernel];
	id<MTLBuffer> layout = [_device newBufferWithLength:7 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
	if (!kernel || !layout)
		return rdna4Error(@"preparing the VRAM mip dispatch", 0);
	const uint32_t threads[3] = { 16, 8, 1 }, bpp = self.bpp;
	for (NSUInteger l = 1; l < _levels; l++) {
		const uint32_t w = (uint32_t)MAX(_width >> l, (NSUInteger)1);
		const uint32_t h = (uint32_t)MAX(_height >> l, (NSUInteger)1);
		const uint32_t parameters[7] = { w, h, (uint32_t)MAX(_height >> (l - 1), (NSUInteger)1),
		                                (uint32_t)MAX(_width >> (l - 1), (NSUInteger)1),
		                                (uint32_t)(_levelRow[l - 1] / 4), (uint32_t)(_levelRow[l] / 4), bpp };
		memcpy(layout.contents, parameters, sizeof parameters);
		const uint32_t gridWidth = bpp == 2 ? (w + 1) / 2 : w;
		const uint32_t groups[3] = { (gridWidth + threads[0] - 1) / threads[0], (h + threads[1] - 1) / threads[1], 1 };
		const struct {
			uint64_t buffers[3];
			uint32_t dims[6];
			uint64_t textures;
		} args = { { [self gpuAddressOfLevel:l - 1], [self gpuAddressOfLevel:l], layout.gpuAddress },
		           { threads[0], threads[1], 1, gridWidth, h, 1 }, 0 };
		const kern_return_t kr = rdna4_dispatch(_device.gpu, kernel, groups, threads, &args, sizeof args, 1000, NULL);
		if (kr)
			return rdna4Error(@"generating a VRAM mip", kr);
		const uint64_t address = [self gpuAddressOfLevel:l];
		wrote(address, address + _levelRow[l] * h);
	}
	return nil;
}

static void downsampleMipRow(uint8_t *out, const uint8_t *top, const uint8_t *bottom, NSUInteger w, NSUInteger pw, uint32_t bpp)
{
	const NSUInteger right = pw > 1 ? bpp : 0;
	if (bpp != 4) {   // nearest for formats of other than four 8-bit channels
		for (NSUInteger x = 0; x < w; x++)
			memcpy(out + x * bpp, top + 2 * x * bpp, bpp);
		return;
	}
	for (NSUInteger x = 0; x < w; x++) {
		const uint8_t *a = top + 8 * x;
		const uint8_t *b = bottom + 8 * x;
		uint8_t *pixel = out + 4 * x;
		for (NSUInteger c = 0; c < 4; c++) {
			const unsigned sum = a[c] + a[right + c] + b[c] + b[right + c];
			pixel[c] = (uint8_t)((sum + 2) / 4);
		}
	}
}

- (BOOL)mipLevel:(NSUInteger)l from:(uint64_t *)src to:(uint64_t *)dst layout:(uint32_t *)layout
{
	if (l < 1 || l >= _levels || _parent || _slices || _type != MTLTextureType2D || _surface || _isDepth || _samples > 1 ||
	    bcBlockBytes(_format) || self.bpp != 4 || _mipTailStart || _nativeMipChain)
		return NO;

	const NSUInteger srcRow = l == 1 ? _rowBytes : _levelRow[l - 1], dstRow = _levelRow[l];

	*src = [self gpuAddressOfLevel:l - 1];
	*dst = [self gpuAddressOfLevel:l];
	layout[0] = (uint32_t)MAX(_width >> l, (NSUInteger)1), layout[1] = (uint32_t)MAX(_height >> l, (NSUInteger)1);
	layout[2] = (uint32_t)MAX(_height >> (l - 1), (NSUInteger)1), layout[3] = (uint32_t)MAX(_width >> (l - 1), (NSUInteger)1);
	layout[4] = (uint32_t)(srcRow / 4), layout[5] = (uint32_t)(dstRow / 4), layout[6] = 4;

	return *src && *dst && !((srcRow | dstRow) & 3);
}

- (NSError *)generateMipmaps
{
	if (_levels < 2)
		return nil;
	if (_mipTailStart || _nativeMipChain)
		return [self generateMipmapsInVram];

	const uint32_t bpp = self.bpp;
	const NSUInteger slices = MAX(_slices, (NSUInteger)1);
	if ([self vramTarget]) {
		for (NSUInteger z = 0; z < slices; z++) {
			for (NSUInteger l = 1; l < _levels; l++) {
				const NSUInteger w = MAX(_width >> l, (NSUInteger)1), h = MAX(_height >> l, (NSUInteger)1);
				const NSUInteger pw = MAX(_width >> (l - 1), (NSUInteger)1), ph = MAX(_height >> (l - 1), (NSUInteger)1);
				const NSUInteger srcRow = pw * bpp, dstRow = w * bpp;
				RDNA4MTLTexture *prev = [self level:l - 1 slice:z], *cur = [self level:l slice:z];
				if (!prev || !cur)
					return rdna4Error(@"a VRAM mipmap level", 0);
				NSMutableData *srcData = [NSMutableData dataWithLength:srcRow * ph];
				NSMutableData *dstData = [NSMutableData dataWithLength:dstRow * h];
				if (!srcData || !dstData)
					return rdna4Error(@"staging a VRAM mipmap generation", kIOReturnNoMemory);
				if (NSError *err = [prev transferTarget:MTLRegionMake2D(0, 0, pw, ph) bytes:srcData.mutableBytes rowBytes:srcRow upload:NO])
					return err;
				const uint8_t *src = (const uint8_t *)srcData.bytes;
				uint8_t *dst = (uint8_t *)dstData.mutableBytes;
				for (NSUInteger y = 0; y < h; y++)
					downsampleMipRow(dst + y * dstRow, src + 2 * y * srcRow, src + MIN(2 * y + 1, ph - 1) * srcRow, w, pw, bpp);
				if (NSError *err = [cur transferTarget:MTLRegionMake2D(0, 0, w, h) bytes:dst rowBytes:dstRow upload:YES])
					return err;
			}
		}
		return nil;
	}

	[self wroteAll];
	uint8_t *const base = self.bytes;
	if (_memory.vram)
		[self loadVramFrom:base to:base + _levelOffset[1]];
	for (NSUInteger l = 1; l < _levels; l++) {
		const NSUInteger w = MAX(_width >> l, (NSUInteger)1), h = MAX(_height >> l, (NSUInteger)1);
		const NSUInteger pw = MAX(_width >> (l - 1), (NSUInteger)1), ph = MAX(_height >> (l - 1), (NSUInteger)1);
		const NSUInteger srcRow = l == 1 ? _rowBytes : _levelRow[l - 1];
		const NSUInteger srcSlice = l == 1 ? _slicePitch : _levelSlice[l - 1];
		const NSUInteger dstRow = _levelRow[l];
		for (NSUInteger z = 0; z < slices; z++) {
			const uint8_t *src = base + _levelOffset[l - 1] + z * srcSlice;
			uint8_t *dst = base + _levelOffset[l] + z * _levelSlice[l];
			for (NSUInteger y = 0; y < h; y++)
				downsampleMipRow(dst + y * dstRow, src + 2 * y * srcRow, src + MIN(2 * y + 1, ph - 1) * srcRow, w, pw, bpp);
		}
	}
	if (_memory.vram && _memory.length > _levelOffset[1]) {
		const kern_return_t kr = [_memory writeVramAt:_levelOffset[1] from:base + _levelOffset[1] length:_memory.length - _levelOffset[1]];
		if (kr)
			return rdna4Error(@"uploading generated mipmaps to VRAM", kr);
		wrote(_memory.gpuAddress + _levelOffset[1], _memory.gpuAddress + _memory.length);
	}
	return nil;
}

- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi
{
	if (_vramTarget && _managed && !level && !slice) {
		[self transferTarget:r bytes:(void *)bytes rowBytes:bpr upload:YES];
		return;
	}
	if (self.vramOnly || (bcBlockBytes(_format) && (_slices || slice)))   // ponytail: BC arrays and cubes not decoded (their rows are blocks)
		return;
	if (_type == MTLTextureType1DArray && slice < _layers && !level && r.origin.x + r.size.width <= _width) {   // a layer is a row
		uint8_t *dst = self.bytes + slice * _rowBytes + r.origin.x * self.bpp;
		memcpy(dst, bytes, r.size.width * self.bpp);
		[self syncVramFrom:dst to:dst + r.size.width * self.bpp];
	} else if (_slices && slice < _slices && [self fits:r level:level]) {   // an array's or cube's image: a slice of the level
		for (NSUInteger y = 0; y < r.size.height; y++)
			memcpy([self at:level x:r.origin.x y:r.origin.y + y z:slice], (const uint8_t *)bytes + y * bpr, r.size.width * self.bpp);
		if (r.size.width && r.size.height)
			[self syncVramFrom:[self at:level x:r.origin.x y:r.origin.y z:slice]
			                to:[self at:level x:r.origin.x y:r.origin.y + r.size.height - 1 z:slice] + r.size.width * self.bpp];
	} else if (_type == MTLTextureType3D && [self fits:r level:level]) {
		const NSUInteger d = MAX(r.size.depth, (NSUInteger)1);
		for (NSUInteger z = 0; z < d; z++)
			for (NSUInteger y = 0; y < r.size.height; y++)
				memcpy([self at:0 x:r.origin.x y:r.origin.y + y z:r.origin.z + z], (const uint8_t *)bytes + z * bpi + y * bpr, r.size.width * self.bpp);
		if (r.size.width && r.size.height)
			[self syncVramFrom:[self at:0 x:r.origin.x y:r.origin.y z:r.origin.z]
			                to:[self at:0 x:r.origin.x y:r.origin.y + r.size.height - 1 z:r.origin.z + d - 1] + r.size.width * self.bpp];
	} else if (!slice)
		[self replaceRegion:r mipmapLevel:level withBytes:bytes bytesPerRow:bpr];
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level
           slice:(NSUInteger)slice
{
	if (_vramTarget && _managed && !level && !slice) {
		[self transferTarget:r bytes:bytes rowBytes:bpr upload:NO];
		return;
	}
	if (self.vramOnly || bcBlockBytes(_format))   // (a BC texture's CPU reads give nothing: see the 2D getBytes)
		return;
	if (_type == MTLTextureType1DArray && slice < _layers && !level && r.origin.x + r.size.width <= _width) {   // a layer is a row
		uint8_t *src = self.bytes + slice * _rowBytes + r.origin.x * self.bpp;
		if (r.size.width)
			[self loadVramFrom:src to:src + r.size.width * self.bpp];
		memcpy(bytes, src, r.size.width * self.bpp);
	} else if (_slices && slice < _slices && [self fits:r level:level]) {
		if (r.size.width && r.size.height)
			[self loadVramFrom:[self at:level x:r.origin.x y:r.origin.y z:slice]
			                to:[self at:level x:r.origin.x y:r.origin.y + r.size.height - 1 z:slice] + r.size.width * self.bpp];
		for (NSUInteger y = 0; y < r.size.height; y++)
			memcpy((uint8_t *)bytes + y * bpr, [self at:level x:r.origin.x y:r.origin.y + y z:slice], r.size.width * self.bpp);
	} else if (_type == MTLTextureType3D && [self fits:r level:level]) {   // every slice of the region, as replaceRegion's (only z 0 before)
		const NSUInteger d = MAX(r.size.depth, (NSUInteger)1);
		if (r.size.width && r.size.height)
			[self loadVramFrom:[self at:0 x:r.origin.x y:r.origin.y z:r.origin.z]
			                to:[self at:0 x:r.origin.x y:r.origin.y + r.size.height - 1 z:r.origin.z + d - 1] + r.size.width * self.bpp];
		for (NSUInteger z = 0; z < d; z++)
			for (NSUInteger y = 0; y < r.size.height; y++)
				memcpy((uint8_t *)bytes + z * bpi + y * bpr, [self at:0 x:r.origin.x y:r.origin.y + y z:r.origin.z + z], r.size.width * self.bpp);
	} else if (!slice)
		[self getBytes:bytes bytesPerRow:bpr fromRegion:r mipmapLevel:level];
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level
{
	if (level < _levels && [self mipInVram:level]) {
		[self transferMip:r level:level bytes:bytes rowBytes:bpr upload:NO];
		return;
	}
	if (_vramTarget && _managed && !level) {
		[self transferTarget:r bytes:bytes rowBytes:bpr upload:NO];
		return;
	}
	if (self.vramOnly)
		return;
	// ponytail: a BC texture's CPU reads give nothing: it is kept as RGBA8, and the caller's rows are blocks (8 or 16 bytes for 4x4
	// texels), 4-8 times smaller than ours; copied, they ran past its buffer (OpenMW's heap corrupted, malloc aborted, 2026-11-22)
	if (bcBlockBytes(_format)) {
		RTRACE(4, @"CPU read of a BC texture (format %lu): not given", (unsigned long)_format);
		return;
	}
	[self refresh];   // (a shadowed surface: its copy current, unless draws not yet written back made it newer)
	// What the card drew into the held copy written back first: otherwise only 100 ms after the last command buffer, and a read right
	// after one completed saw the old pixels (issue 51's selfread test, 2026-12-06)
	if (RDNA4Held *held = self.held)
		heldReadBack(held, _device);
	// (a 3D region's images, `bpr * size.height` apart)
	if (_type == MTLTextureType3D && [self fits:r level:level]) {
		const NSUInteger depth = MAX(r.size.depth, (NSUInteger)1), imageStride = bpr * r.size.height;
		for (NSUInteger z = 0; z < depth; z++) {
			if (r.size.width && r.size.height)
				[self loadVramFrom:[self at:level x:r.origin.x y:r.origin.y z:r.origin.z + z]
				                    to:[self at:level x:r.origin.x y:r.origin.y + r.size.height - 1 z:r.origin.z + z] + r.size.width * self.bpp];
			for (NSUInteger y = 0; y < r.size.height; y++)
				memcpy((uint8_t *)bytes + z * imageStride + y * bpr,
				       [self at:level x:r.origin.x y:r.origin.y + y z:r.origin.z + z], r.size.width * self.bpp);
		}
		return;
	}
	if ([self fits:r level:level] && r.size.width && r.size.height)
		[self loadVramFrom:[self at:level x:r.origin.x y:r.origin.y z:r.origin.z]
		                to:[self at:level x:r.origin.x y:r.origin.y + r.size.height - 1 z:r.origin.z] + r.size.width * self.bpp];
	for (NSUInteger y = 0; [self fits:r level:level] && y < r.size.height; y++)
		memcpy((uint8_t *)bytes + y * bpr, [self at:level x:r.origin.x y:r.origin.y + y z:r.origin.z], r.size.width * self.bpp);
}

// A clear load action by the CPU: the colour packed as the format stores it (pvdraw.hpp clearPattern; RGBA16Float as four halves,
// RGBA16Snorm as four 16-bit values).
// ponytail: a CPU fill; a GPU clear when it shows in a profile.
// A clear colour as the texture's pixel (8 bytes: a 4-byte pixel twice).
- (uint64_t)pixelFor:(MTLClearColor)c
{
	const double ch[4] = { c.red, c.green, c.blue, c.alpha };
	uint64_t bits[4];
	memcpy(bits, ch, sizeof bits);
	uint64_t px = 0;
	if (_format == MTLPixelFormatRGBA16Float)
		px = doubleAsHalf(bits[0]) | doubleAsHalf(bits[1]) << 16 | (uint64_t)doubleAsHalf(bits[2]) << 32 | (uint64_t)doubleAsHalf(bits[3]) << 48;
	else if (_format == MTLPixelFormatRGBA16Snorm)
		px = snormN(bits[0], 16) | (uint64_t)snormN(bits[1], 16) << 16 | (uint64_t)snormN(bits[2], 16) << 32 | (uint64_t)snormN(bits[3], 16) << 48;
	else {
		uint32_t pattern = 0;
		if (!clearPattern((uint32_t)_format, bits, pattern))
			RLOG(@"RDNA4MTL: a clear of a format %lu target to (%g %g %g %g): cleared to zero", (unsigned long)_format, c.red, c.green, c.blue, c.alpha);
		px = pattern | (uint64_t)pattern << 32;
	}
	return px;
}

- (BOOL)fillFor:(MTLClearColor)c pattern:(uint32_t *)pattern bytes:(uint64_t *)bytes
{
	if (_dcc)   // CP DMA (Central Hub) ignores PTE.D: a fill would write uncompressed bytes into a compressed mapping; use a CB draw clear.
		return NO;
	const uint32_t bpp = self.bpp;
	const uint64_t px = [self pixelFor:c];
	// (1- and 2-byte pixels: clearPattern repeats the pixel through the 32 bits)
	if ((_type != MTLTextureType2D && _samples < 2) || !_fm || (bpp != 1 && bpp != 2 && bpp != 4 && bpp != 8) || (uint32_t)px != (uint32_t)(px >> 32) ||
	    (self.gpuBase & 3))
		return NO;
	*pattern = (uint32_t)px;
	*bytes = _samples > 1 ? _vram.bytes : _tiled2D ? _tiledBytes : (_rowBytes * (_height - 1) + _width * bpp + 3) & ~3ull;   // the rows and what lies between them (row padding)
	return YES;
}

- (void)clearTo:(MTLClearColor)c
{
	if (!_memory || [self mipInVram:0]) {   // the card's memory takes fills of one 32-bit pattern (fillFor)
		RLOG(@"RDNA4MTL: a clear of a format %lu texture in the card's memory to (%g %g %g %g): not done", (unsigned long)_format, c.red, c.green,
		     c.blue, c.alpha);
		return;
	}
	[self wroteAll];
	const uint64_t px = [self pixelFor:c];
	const uint32_t bpp = self.bpp;
	uint8_t one[16];
	for (uint32_t i = 0; i < bpp; i++)
		one[i] = (uint8_t)(px >> (8 * (i % 8)));
	for (NSUInteger y = 0; y < _height; y++) {
		uint8_t *row = self.bytes + y * _rowBytes;
		if (bpp == 4)
			memset_pattern4(row, one, _width * 4);
		else if (bpp == 8)
			memset_pattern8(row, one, _width * 8);
		else
			for (NSUInteger x = 0; x < _width; x++)
				memcpy(row + x * bpp, one, bpp);
	}
}

RDNA4_ANSWER_MISSING
@end

static RDNA4MTLTexture *rawView(RDNA4MTLTexture *tex)
{
	const MTLPixelFormat raw = tiledRtRawFormat(tex.pixelFormat);
	if (raw == MTLPixelFormatInvalid || raw == tex.pixelFormat)
		return tex;
	return (RDNA4MTLTexture *)[tex newTextureViewWithPixelFormat:raw];
}

@implementation RDNA4MTLBuffer (Textures)
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr
                                    bytesPerImage:(NSUInteger)bpi
{
	return [[RDNA4MTLTexture alloc] initWithBuffer:self descriptor:d offset:offset bytesPerRow:bpr];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr
{
	return [[RDNA4MTLTexture alloc] initWithBuffer:self descriptor:d offset:offset bytesPerRow:bpr];
}

// Metal's "tiled" textures over memory (Core Animation's, WindowServer): rows `bpr` apart all the same, so linear here.
- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr
{
	return [[RDNA4MTLTexture alloc] initWithBuffer:self descriptor:d offset:offset bytesPerRow:bpr];
}
@end

// ---- acceleration structures (gate 5)

// The device's own format, which tools/metal/m3/rtlib.c traverses: a header {'RAS1', nodes, triangles, 0}, the nodes depth first (32 bytes:
// lo[3], escape, hi[3], tris: 0 for an inner node, else first << 4 | count) and the triangles (48 bytes: v0, e1, e2, primitive id,
// geometry index, 0; e1 = v1 - v0, e2 = v2 - v0). Built by the CPU, as a command buffer's step, from shared vertex (and index) buffers:
// rtTriangles() writes the vertices, rtBuild() splits them by their boxes, and -build: then turns each one into its edges in place.
typedef struct { float lo[3]; uint32_t escape; float hi[3]; uint32_t tris; } RtNode;
typedef struct { float v[9]; uint32_t prim, geom, zero; } RtTri;   // v0, e1, e2 once built (rtlib.c reads them so)
enum { kRtHeader = 16, kRtLeaf = 4 };

static uint64_t rtBytes(uint64_t triangles) { return kRtHeader + sizeof(RtNode) * (2 * triangles + 1) + sizeof(RtTri) * triangles; }

static int gRtAxis;   // ponytail: qsort's axis; builds run one at a time (synchronous commit)
static int rtCompare(const void *a, const void *b)
{
	const RtTri *x = (const RtTri *)a, *y = (const RtTri *)b;
	const float cx = x->v[gRtAxis] + x->v[3 + gRtAxis] + x->v[6 + gRtAxis], cy = y->v[gRtAxis] + y->v[3 + gRtAxis] + y->v[6 + gRtAxis];
	return cx < cy ? -1 : cx > cy;
}

// Half the surface area of a box (the SAH's measure; the factor does not change which split is cheapest).
static float rtArea(const float lo[3], const float hi[3])
{
	const float x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2];
	return x * y + y * z + z * x;
}

// Where tris[first, first + count) split by the surface area heuristic over kBins bins of their centres along each axis: the number that
// goes left (they are moved there), or 0 when no bin boundary separates them. The median split this replaced gave Quake's levels loose
// boxes, and MetalQuake's ray-traced world took 3 ms a draw at 5120x2880 (2026-11-24).
static uint32_t rtSplitSah(RtTri *tris, uint32_t first, uint32_t count, const float clo[3], const float chi[3])
{
	enum { kBins = 16 };
	int bestAxis = -1;
	uint32_t bestBin = 0;
	float bestCost = INFINITY;
	for (int a = 0; a < 3; a++) {
		const float extent = chi[a] - clo[a];
		if (!(extent > 0))
			continue;
		struct { uint32_t n; float lo[3], hi[3]; } bin[kBins];
		for (int b = 0; b < kBins; b++) {
			bin[b].n = 0;
			for (int k = 0; k < 3; k++)
				bin[b].lo[k] = INFINITY, bin[b].hi[k] = -INFINITY;
		}
		for (uint32_t i = first; i < first + count; i++) {
			const float c = tris[i].v[a] + tris[i].v[3 + a] + tris[i].v[6 + a];
			const int b = MIN((int)((c - clo[a]) / extent * kBins), kBins - 1);
			bin[b].n++;
			for (int v = 0; v < 3; v++)
				for (int k = 0; k < 3; k++)
					bin[b].lo[k] = fminf(bin[b].lo[k], tris[i].v[3 * v + k]), bin[b].hi[k] = fmaxf(bin[b].hi[k], tris[i].v[3 * v + k]);
		}
		// the right side's cost for each boundary, swept from the right; then the left side's, swept from the left
		float rightCost[kBins];
		uint32_t n = 0;
		float lo[3] = { INFINITY, INFINITY, INFINITY }, hi[3] = { -INFINITY, -INFINITY, -INFINITY };
		for (int b = kBins - 1; b > 0; b--) {
			n += bin[b].n;
			for (int k = 0; k < 3; k++)
				lo[k] = fminf(lo[k], bin[b].lo[k]), hi[k] = fmaxf(hi[k], bin[b].hi[k]);
			rightCost[b] = n ? n * rtArea(lo, hi) : 0;
		}
		n = 0;
		for (int k = 0; k < 3; k++)
			lo[k] = INFINITY, hi[k] = -INFINITY;
		for (int b = 0; b < kBins - 1; b++) {
			n += bin[b].n;
			for (int k = 0; k < 3; k++)
				lo[k] = fminf(lo[k], bin[b].lo[k]), hi[k] = fmaxf(hi[k], bin[b].hi[k]);
			if (!n || n == count)
				continue;
			const float cost = n * rtArea(lo, hi) + rightCost[b + 1];
			if (cost < bestCost)
				bestCost = cost, bestAxis = a, bestBin = (uint32_t)b;
		}
	}
	if (bestAxis < 0)
		return 0;
	// in place: those in bins 0..bestBin to the front
	const float extent = chi[bestAxis] - clo[bestAxis];
	uint32_t left = first;
	for (uint32_t i = first; i < first + count; i++) {
		const float c = tris[i].v[bestAxis] + tris[i].v[3 + bestAxis] + tris[i].v[6 + bestAxis];
		if ((uint32_t)MIN((int)((c - clo[bestAxis]) / extent * kBins), kBins - 1) <= bestBin) {
			const RtTri t = tris[left];
			tris[left++] = tris[i];
			tris[i] = t;
		}
	}
	return left - first;
}

// The subtree of tris[first, first + count) from nodes[*used] on, depth first; leaves of at most kRtLeaf triangles, split by the surface
// area heuristic (rtSplitSah), or at the median of the widest axis of their centres where no bin boundary separates them or below depth
// 48 (the median keeps the recursion shallow on a secondary thread's stack whatever the geometry).
static void rtBuild(RtTri *tris, uint32_t first, uint32_t count, RtNode *nodes, uint32_t *used, uint32_t depth)
{
	RtNode *n = &nodes[(*used)++];
	float clo[3] = { INFINITY, INFINITY, INFINITY }, chi[3] = { -INFINITY, -INFINITY, -INFINITY };
	for (int a = 0; a < 3; a++) {
		n->lo[a] = INFINITY;
		n->hi[a] = -INFINITY;
	}
	for (uint32_t i = first; i < first + count; i++)
		for (int a = 0; a < 3; a++) {
			const float c = tris[i].v[a] + tris[i].v[3 + a] + tris[i].v[6 + a];
			clo[a] = fminf(clo[a], c);
			chi[a] = fmaxf(chi[a], c);
			for (int k = 0; k < 3; k++) {
				n->lo[a] = fminf(n->lo[a], tris[i].v[3 * k + a]);
				n->hi[a] = fmaxf(n->hi[a], tris[i].v[3 * k + a]);
			}
		}
	if (count <= kRtLeaf) {
		n->tris = first << 4 | count;
		n->escape = *used;
		return;
	}
	uint32_t left = depth < 48 ? rtSplitSah(tris, first, count, clo, chi) : 0;
	if (!left) {
		gRtAxis = chi[1] - clo[1] > chi[0] - clo[0] ? 1 : 0;
		gRtAxis = chi[2] - clo[2] > chi[gRtAxis] - clo[gRtAxis] ? 2 : gRtAxis;
		qsort(tris + first, count, sizeof(RtTri), rtCompare);
		left = count / 2;
	}
	rtBuild(tris, first, left, nodes, used, depth + 1);
	rtBuild(tris, first + left, count - left, nodes, used, depth + 1);
	n->tris = 0;
	n->escape = *used;
}

// The triangles a descriptor describes, or an error: triangle geometry of float3 vertices, with or without 16- or 32-bit indices.
static NSError *rtTriangles(MTLPrimitiveAccelerationStructureDescriptor *d, NSMutableData *out)
{
	uint32_t geom = 0;
	for (MTLAccelerationStructureGeometryDescriptor *g in d.geometryDescriptors) {
		if (![g isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]])
			return rdna4Error(@"only triangle geometry so far", 0);
		MTLAccelerationStructureTriangleGeometryDescriptor *t = (MTLAccelerationStructureTriangleGeometryDescriptor *)g;
		if (t.vertexFormat != MTLAttributeFormatFloat3 || t.transformationMatrixBuffer || ![(id)t.vertexBuffer isKindOfClass:[RDNA4MTLBuffer class]] ||
		    (t.indexBuffer && ![(id)t.indexBuffer isKindOfClass:[RDNA4MTLBuffer class]]))
			return rdna4Error(@"a triangle geometry of other than float3 vertices in buffers of this device, or with a transform: not yet", 0);
		const NSUInteger stride = t.vertexStride ?: 12;
		RDNA4MTLBuffer *vbuf = (RDNA4MTLBuffer *)t.vertexBuffer;
		RDNA4MTLBuffer *ibuf = (RDNA4MTLBuffer *)t.indexBuffer;
		if (t.vertexBufferOffset > vbuf.length || (ibuf && t.indexBufferOffset > ibuf.length))
			return rdna4Error(@"triangle geometry offset past buffer end", 0);
		std::vector<uint8_t> vStaged, iStaged;
		const uint8_t *vb = (const uint8_t *)vbuf.contents + t.vertexBufferOffset;
		if (vbuf.vram) {
			const NSUInteger vNeed = vbuf.length - t.vertexBufferOffset;
			vStaged.resize(vNeed);
			if (vNeed) {
				const kern_return_t kr = [vbuf readVramAt:t.vertexBufferOffset into:vStaged.data() length:vNeed];
				if (kr)
					return rdna4Error(@"reading vertex buffer from VRAM", kr);
			}
			vb = vStaged.data();
		}
		const uint8_t *ib = ibuf ? (const uint8_t *)ibuf.contents + t.indexBufferOffset : NULL;
		if (ibuf && ibuf.vram) {
			const NSUInteger iNeed = ibuf.length - t.indexBufferOffset;
			iStaged.resize(iNeed);
			if (iNeed) {
				const kern_return_t kr = [ibuf readVramAt:t.indexBufferOffset into:iStaged.data() length:iNeed];
				if (kr)
					return rdna4Error(@"reading index buffer from VRAM", kr);
			}
			ib = iStaged.data();
		}
		const BOOL wide = t.indexType == MTLIndexTypeUInt32;
		const NSUInteger vertices = (vbuf.length - t.vertexBufferOffset) / stride;
		for (NSUInteger i = 0; i < t.triangleCount; i++) {
			RtTri tri = { .prim = (uint32_t)i, .geom = geom };
			for (int k = 0; k < 3; k++) {
				const NSUInteger j = 3 * i + k;
				if (ib && (wide ? 4 : 2) * (j + 1) > t.indexBuffer.length - t.indexBufferOffset)
					return rdna4Error([NSString stringWithFormat:@"triangle %lu of geometry %u reads past its index buffer", (unsigned long)i, geom], 0);
				const NSUInteger v = !ib ? j : wide ? ((const uint32_t *)ib)[j] : ((const uint16_t *)ib)[j];
				if (v >= vertices)
					return rdna4Error([NSString stringWithFormat:@"triangle %lu of geometry %u reads past its vertex buffer", (unsigned long)i, geom], 0);
				memcpy(&tri.v[3 * k], vb + v * stride, 12);
			}
			[out appendBytes:&tri length:sizeof tri];
		}
		geom++;
	}
	return nil;
}

@interface RDNA4MTLAccelerationStructure : NSObject <MTLAccelerationStructure>
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device size:(NSUInteger)size;
- (NSError *)build:(MTLAccelerationStructureDescriptor *)descriptor;
@property (readonly) RDNA4MTLBuffer *memory;
@end

// A structure's memory, bound as a buffer (the translator's acceleration structure arguments: their address); nil for another device's
static RDNA4MTLBuffer *structureMemory(id<MTLAccelerationStructure> as);

@implementation RDNA4MTLAccelerationStructure {
	RDNA4MTLDevice *_device;
}
@synthesize label;

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device size:(NSUInteger)size
{
	if (!(self = [super init]))
		return nil;
	const MTLResourceOptions opts = (size >= 65536 && !isWindowServer() && vramManagedOn()) ? MTLResourceStorageModeManaged : MTLResourceStorageModeShared;
	_memory = [[RDNA4MTLBuffer alloc] initWithDevice:device length:MAX(size, (NSUInteger)kRtHeader) options:opts];
	_device = device;
	return _memory ? self : nil;
}

// An instance structure ('RAS2', rtlib.c): per instance its world-to-object transform (3 rows of 4 floats), the address of its primitive
// structure and its mask; the instances' structures are read when a ray reaches them, so they may be built after this one. Instance
// descriptors of the default and the user-ID types (the user ID is not kept: the instance's index stands for it).
- (NSError *)buildInstances:(MTLInstanceAccelerationStructureDescriptor *)d
{
	const MTLAccelerationStructureInstanceDescriptorType type = d.instanceDescriptorType;
	if (type != MTLAccelerationStructureInstanceDescriptorTypeDefault && type != MTLAccelerationStructureInstanceDescriptorTypeUserID)
		return rdna4Error([NSString stringWithFormat:@"instance descriptors of type %lu: the default and user-ID ones only so far", (unsigned long)type], 0);
	const NSUInteger size = type == MTLAccelerationStructureInstanceDescriptorTypeDefault ? sizeof(MTLAccelerationStructureInstanceDescriptor)
	                                                                                      : sizeof(MTLAccelerationStructureUserIDInstanceDescriptor);
	const NSUInteger stride = d.instanceDescriptorStride ?: size, count = d.instanceCount;
	id<MTLBuffer> in = d.instanceDescriptorBuffer;
	if (![(id)in isKindOfClass:[RDNA4MTLBuffer class]] || (count && d.instanceDescriptorBufferOffset + (count - 1) * stride + size > in.length))
		return rdna4Error(@"instance descriptors in a buffer of another device, or past its end", 0);
	if (16 + 64 * count > _memory.length)
		return rdna4Error([NSString stringWithFormat:@"%lu instances do not fit an acceleration structure of %lu bytes", (unsigned long)count,
		                                             (unsigned long)_memory.length], 0);
	std::vector<uint8_t> instStaged;
	const uint8_t *instBase = (const uint8_t *)in.contents + d.instanceDescriptorBufferOffset;
	if (count && ((RDNA4MTLBuffer *)in).vram) {
		const NSUInteger need = (count - 1) * stride + size;
		instStaged.resize(need);
		const kern_return_t kr = [(RDNA4MTLBuffer *)in readVramAt:d.instanceDescriptorBufferOffset into:instStaged.data() length:need];
		if (kr)
			return rdna4Error(@"reading instance descriptors from VRAM", kr);
		instBase = instStaged.data();
	}
	uint32_t *head = (uint32_t *)_memory.contents;
	for (NSUInteger i = 0; i < count; i++) {
		const MTLAccelerationStructureInstanceDescriptor *inst =
			(const MTLAccelerationStructureInstanceDescriptor *)(instBase + i * stride);
		float *rec = (float *)(head + 4 + 16 * i);
		memset(rec, 0, 64);
		id blas = inst->accelerationStructureIndex < d.instancedAccelerationStructures.count ? d.instancedAccelerationStructures[inst->accelerationStructureIndex] : nil;
		// world = A obj + t (A's columns: the matrix's first three); object = A^-1 (world - t)
		const MTLPackedFloat3 *c = inst->transformationMatrix.columns;
		const float a[3][3] = { { c[0].x, c[1].x, c[2].x }, { c[0].y, c[1].y, c[2].y }, { c[0].z, c[1].z, c[2].z } };
		const float det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
		                  a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
		if (![blas isKindOfClass:[RDNA4MTLAccelerationStructure class]] || fabsf(det) < 1e-20f)
			continue;   // no structure, or a degenerate transform: an instance no ray meets (address 0)
		float inv[3][3];
		for (int r = 0; r < 3; r++)
			for (int k = 0; k < 3; k++) {   // the adjugate's (r, k): the cofactor of (k, r)
				const int r1 = (k + 1) % 3, r2 = (k + 2) % 3, c1 = (r + 1) % 3, c2 = (r + 2) % 3;
				inv[r][k] = (a[r1][c1] * a[r2][c2] - a[r1][c2] * a[r2][c1]) / det;
			}
		const float t[3] = { c[3].x, c[3].y, c[3].z };
		for (int r = 0; r < 3; r++) {
			for (int k = 0; k < 3; k++)
				rec[4 * r + k] = inv[r][k];
			rec[4 * r + 3] = -(inv[r][0] * t[0] + inv[r][1] * t[1] + inv[r][2] * t[2]);
		}
		const uint64_t address = ((RDNA4MTLAccelerationStructure *)blas).memory.gpuAddress;
		memcpy(rec + 12, &address, 8);
		((uint32_t *)rec)[14] = inst->mask;
	}
	head[0] = 0x32534152u;   // 'RAS2'
	head[1] = (uint32_t)count;
	head[2] = head[3] = 0;
	if (_memory.vram) {
		const uint64_t writtenBytes = kRtHeader + (uint64_t)count * 64ull;
		const kern_return_t kr = [_memory writeVramAt:0 from:_memory.contents length:writtenBytes];
		if (kr)
			return rdna4Error(@"uploading instance acceleration structure to VRAM", kr);
		wrote(_memory.gpuAddress, _memory.gpuAddress + writtenBytes);
	}
	return nil;
}

- (NSError *)build:(MTLAccelerationStructureDescriptor *)descriptor
{
	if ([descriptor isKindOfClass:[MTLInstanceAccelerationStructureDescriptor class]])
		return [self buildInstances:(MTLInstanceAccelerationStructureDescriptor *)descriptor];
	if (![descriptor isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]])
		return rdna4Error(@"only primitive and instance acceleration structures so far", 0);
	MTLPrimitiveAccelerationStructureDescriptor *d = (MTLPrimitiveAccelerationStructureDescriptor *)descriptor;
	NSMutableData *tris = [NSMutableData data];
	NSError *why = rtTriangles(d, tris);
	const uint32_t count = (uint32_t)(tris.length / sizeof(RtTri));
	if (why)
		return why;
	if (rtBytes(count) > _memory.length || count >= (1u << 27))
		return rdna4Error([NSString stringWithFormat:@"%u triangles do not fit an acceleration structure of %lu bytes", count,
		                                             (unsigned long)_memory.length], 0);
	uint32_t *head = (uint32_t *)_memory.contents;
	RtNode *nodes = (RtNode *)(head + 4);
	uint32_t used = 0;
	if (count) {
		RtTri *rtTris = (RtTri *)tris.mutableBytes;
		rtBuild(rtTris, 0, count, nodes, &used, 0);
		for (uint32_t i = 0; i < count; i++) {
			for (int k = 0; k < 3; k++) {
				rtTris[i].v[3 + k] -= rtTris[i].v[k];
				rtTris[i].v[6 + k] -= rtTris[i].v[k];
			}
		}
	}
	memcpy(nodes + used, tris.bytes, tris.length);
	head[0] = 0x31534152u;   // 'RAS1'
	head[1] = used;
	head[2] = count;
	head[3] = 0;
	if (_memory.vram) {
		const uint64_t writtenBytes = kRtHeader + (uint64_t)used * sizeof(RtNode) + (uint64_t)count * sizeof(RtTri);
		const kern_return_t kr = [_memory writeVramAt:0 from:_memory.contents length:writtenBytes];
		if (kr)
			return rdna4Error(@"uploading primitive acceleration structure to VRAM", kr);
		wrote(_memory.gpuAddress, _memory.gpuAddress + writtenBytes);
	}
	return nil;
}

- (id<MTLDevice>)device { return _device; }
- (NSUInteger)size { return _memory.length; }
- (NSUInteger)allocatedSize { return _memory.allocatedSize; }
- (MTLStorageMode)storageMode { return MTLStorageModeShared; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = _memory.gpuAddress }; }
- (uint64_t)gpuAddress { return _memory.gpuAddress; }

RDNA4_ANSWER_MISSING
@end

static RDNA4MTLBuffer *structureMemory(id<MTLAccelerationStructure> as)
{
	return [(id)as isKindOfClass:[RDNA4MTLAccelerationStructure class]] ? ((RDNA4MTLAccelerationStructure *)as).memory : nil;
}

// ---- libraries and functions

@interface RDNA4MTLLibrary : NSObject <MTLLibrary>
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device path:(NSString *)path;
@property (readonly) NSString *path;   // the metallib
@end

@interface RDNA4MTLFunction : NSObject <MTLFunction>
@property (readonly) RDNA4MTLLibrary *library;
@end

@implementation RDNA4MTLFunction {
	NSString *_name;
}
@synthesize label;

- (instancetype)initWithLibrary:(RDNA4MTLLibrary *)library name:(NSString *)name
{
	if ((self = [super init])) {
		_library = library;
		_name = [name copy];
	}
	return self;
}

- (NSString *)name { return _name; }
- (id<MTLDevice>)device { return _library.device; }
- (MTLFunctionType)functionType { return MTLFunctionTypeKernel; }

RDNA4_ANSWER_MISSING
@end

@implementation RDNA4MTLLibrary {
	RDNA4MTLDevice *_device;
}
@synthesize label, installName;

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device path:(NSString *)path
{
	if ((self = [super init])) {
		_device = device;
		_path = [path copy];
	}
	return self;
}

- (id<MTLDevice>)device { return _device; }

- (id<MTLFunction>)newFunctionWithName:(NSString *)name
{
	return [[RDNA4MTLFunction alloc] initWithLibrary:self name:name];
}

RDNA4_ANSWER_MISSING
@end

// ---- translation

// `function` translated by the translator in file mode ($RDNA4_AIR2AMDGPU, the bundle's Contents/Helpers/air2amdgpu, or /usr/local/libexec/rdna4-air2amdgpu): a kernel's code
// object, or a vertex or fragment function's RGFX blob (tools/metal/m3/air2amdgpu.cpp), and a kernel's count of buffer addresses.
// A process that may not start programs (WindowServer's sandbox): the kext's translator helper does it (rdna4_translate).
static NSError *translateByKext(rdna4_t *gpu, NSData *air, NSString *name, NSData **blob, uint32_t *buffers)
{
	NSMutableData *out = [NSMutableData dataWithLength:RDNA4_MTLC_MAX_ELF];
	uint64_t bytes = 0;
	const kern_return_t kr = air && gpu ? rdna4_translate(gpu, air.bytes, air.length, name.UTF8String, out.mutableBytes, out.length, &bytes, buffers)
	                                    : kIOReturnNotOpen;
	if (kr)
		return rdna4Error([NSString stringWithFormat:@"the kext's helper could not translate %@ (%lu bytes of AIR)", name, (unsigned long)air.length], kr);
	out.length = (NSUInteger)bytes;
	*blob = out;
	return nil;
}

// `function`'s AIR: our library's metallib (the translator picks the function by name), or the bitcode of a function Metal's own compiler
// made; nil without either.
// An OpenGL program (Apple's GL-on-Metal renderer: GL Core IR, bitcodeType not 0, with its GL state as pluginData) as a metallib of AIR.
// Only Metal's compiler service turns GL Core IR into AIR (libGLDPlugin's OGLCodeGenService, with the state), on its way to a device's
// compiler plugin; Apple's paravirtual plugin then packs that AIR as a metallib for its host, so it is asked here: an MTLCompiler with
// that plugin (as -[AppleParavirtDevice setupCompiler] makes it: target {shader version 2, 2}, flags 0x20), one request per function.
// Its frameworkData is the pipeline's serialized stage data (`stage`, glStageData), as Metal's own requests have it: the service reads
// its first words as offsets of dictionaries. The function's GL state there instead (until 2026-11-23) read GL bits as an offset and
// crashed the service (MTLDeserializePluginDataDictionary) where that pointed at unmapped memory: OpenMW's water. One AIR per stage data:
// the plugin may compile a function for its pipeline's attachments. ponytail: the reply is found by its content (the dispatch_data that
// is a metallib, an NSString error) in the struct the completion handler gets: its layout is Tahoe 26.6.2's MTLCompiler private.
static __weak id<MTLDevice> gGlDevice;   // the process's device (initNativeWithAcceleratorPort:): a GL function's own -device is nil
static char kGlAir;                      // associated-object key: a GL function's {stage data: @[metallib, reflection or null]}
static std::atomic<bool> gGlPrograms;    // this process draws through Apple's GL renderer (canDispatchOnRing)
// (gClPrograms declared above RDNA4MTLBuffer)

// A GL program's state (its pluginData); nil for any other function
static NSData *glState(id<MTLFunction> function)
{
	id f = function;
	if (![f respondsToSelector:@selector(pluginData)] || ![f respondsToSelector:@selector(bitcodeType)] ||
	    !((unsigned char (*)(id, SEL))objc_msgSend)(f, @selector(bitcodeType)))
		return nil;
	NSData *state = [f performSelector:@selector(pluginData)];
	return [state isKindOfClass:[NSData class]] ? state : nil;
}

// A GL pipeline's serialized data for stage k (0 vertex, 1 fragment), as Metal sends it with a function's compile request; nil for other
// functions. The vertex stage's without its vertex descriptor (bits 1 and 2 of word 2, and the descriptor after the 12-byte header): with
// it, the service builds Metal's vertex fetch into the program and renames its entry, and this driver fetches vertices itself.
// ponytail: Tahoe 26.6.2's layout.
static NSData *glStageData(MTLRenderPipelineDescriptor *desc, int k)
{
	typedef id (*NewFragment)(id, SEL, unsigned long long, unsigned long long) __attribute__((ns_returns_retained));
	typedef id (*NewVertex)(id, SEL, unsigned long long, unsigned long long, NSError **) __attribute__((ns_returns_retained));
	SEL vertex = sel_registerName("newSerializedVertexDataWithFlags:options:error:"), fragment = sel_registerName("newSerializedFragmentDataWithFlags:options:");
	if (!glState(k ? desc.fragmentFunction : desc.vertexFunction) || ![desc respondsToSelector:vertex] || ![desc respondsToSelector:fragment])
		return nil;
	NSError *e = nil;
	NSData *d = k ? ((NewFragment)objc_msgSend)(desc, fragment, 0, 0) : ((NewVertex)objc_msgSend)(desc, vertex, 0, 0, &e);
	if (![d isKindOfClass:[NSData class]])   // (a dispatch_data: an NSData)
		return nil;
	if (k)
		return d;
	if (d.length < 12)
		return nil;
	const uint32_t header[3] = { 0, 0, ((const uint32_t *)d.bytes)[2] & ~6u };
	return [NSData dataWithBytes:header length:sizeof header];
}

// Metal asks the function's device for this compiler when it initializes a stitchable function's
// arguments and return type. The paravirtual plugin also handles the GL stage data below.
static id paravirtCompiler(id device)
{
	Class c = objc_getClass("MTLCompiler");
	SEL init = sel_registerName("initWithTargetData:cacheUUID:pluginPath:device:compilerFlags:");
	if (![c instancesRespondToSelector:init])
		return nil;
	const uint32_t target[2] = {2, 2};
	dispatch_data_t data = dispatch_data_create(target, sizeof target, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
	uint8_t uuid[32] = "AMDRadeonRDNA4 GL programs";
	NSString *plugin = @"/System/Library/Extensions/AppleParavirtGPUMetal.bundle/Contents/Resources/libAppleParavirtCompilerPlugin.dylib";
	typedef id (*Init)(id __attribute__((ns_consumed)), SEL, id, const void *, id, id, unsigned long long) __attribute__((ns_returns_retained));
	return ((Init)objc_msgSend)([c alloc], init, (id)data, uuid, plugin, device, 0x20ull);
}

// Whether `p` (a malloc block of at least 16 bytes) starts with the isa of an Objective-C object. Only the block's first word is read: no
// message is sent and nothing is retained. The class that word names is looked up in the runtime's class list. The compiler's reply
// (glProgram's `done`) holds plain heap blocks next to its objects. Retaining one of those as an object (ARC does, on `id o = (__bridge id)p`)
// reads a garbage isa and crashes in objc_retain.
static bool isObjcObject(const void *p)
{
	static std::mutex lock;
	static std::unordered_set<uintptr_t> classes;
	static int listed = -1;
	static uintptr_t mask;
	std::lock_guard<std::mutex> guard(lock);
	if (!mask) {
		const uintptr_t *m = (const uintptr_t *)dlsym(RTLD_DEFAULT, "objc_debug_isa_class_mask");
		mask = m ? *m : 0x00007ffffffffff8ull;   // x86_64's non-pointer isa
	}
	const uintptr_t cls = *(const uintptr_t *)p & mask;
	if (!cls)
		return false;
	if (classes.count(cls))
		return true;
	const int now = objc_getClassList(NULL, 0);   // a class registered since the last look: list again
	if (now == listed)
		return false;
	listed = now;
	std::vector<__unsafe_unretained Class> all(now + 64);
	const int got = objc_getClassList(all.data(), (int)all.size());
	classes.clear();
	for (int i = 0; i < got && i < (int)all.size(); i++)
		classes.insert((uintptr_t)(__bridge void *)all[i]);
	return classes.count(cls) != 0;
}

static NSArray *glProgram(id<MTLFunction> function, NSData *stage)
{
	id f = function;
	NSData *state = stage ? glState(function) : nil;
	if (!state)
		return nil;
	if (stage.length)
		gGlPrograms = true;
	else
		gClPrograms = true;
	const unsigned char type = ((unsigned char (*)(id, SEL))objc_msgSend)(f, @selector(bitcodeType));
	NSMutableDictionary *programs;
	@synchronized(f) {
		programs = objc_getAssociatedObject(f, &kGlAir);
		if (!programs)
			objc_setAssociatedObject(f, &kGlAir, programs = [NSMutableDictionary dictionary], OBJC_ASSOCIATION_RETAIN);
		if (NSArray *hit = programs[stage])
			return hit;
	}
	id device = function.device ?: gGlDevice;
	id compiler = nil;
	if ([device isKindOfClass:[RDNA4MTLDevice class]]) {
		compiler = [device compiler];
	} else if (device) {
		// Older GL functions can carry a different device. Keep their original compiler path.
		static id glCompiler;
		static std::once_flag once;
		std::call_once(once, ^{ glCompiler = paravirtCompiler(device); });
		compiler = glCompiler;
	}
	Class requestClass = objc_getClass("MTLCompileFunctionRequestData");
	if (!compiler || !requestClass)
		return nil;
	id request = [requestClass new];
	((void (*)(id, SEL, id))objc_msgSend)(request, sel_registerName("setFunction:"), f);
	((void (*)(id, SEL, signed char))objc_msgSend)(request, sel_registerName("setSync:"), 1);
	// with the argument information in its reflection (what Apple's GL-on-Metal renderer asks its pipelines for, 0x40003: argument info,
	// buffer type info, binding info): without it the reflection named no uniform buffer and GL bound none
	((void (*)(id, SEL, unsigned long long))objc_msgSend)(request, sel_registerName("setPipelineOptions:"), stage.length ? 0x40003ull : 0x3ull);
	if (stage.length)
		((void (*)(id, SEL, id))objc_msgSend)(request, sel_registerName("setFrameworkData:"),
		                                      (id)dispatch_data_create(stage.bytes, stage.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT));
	__block NSData *air = nil, *reflection = nil;
	__block NSString *why = nil;
	void (^done)(const void *, uintptr_t) = ^(const void *reply, uintptr_t) {
		const uintptr_t *w = (const uintptr_t *)reply;
		for (int i = 0; reply && i < 16; i++) {
			void *p = (void *)w[i];
			if ((uintptr_t)p < 0x100000 || !malloc_zone_from_ptr(p) || malloc_size(p) < 16 || !isObjcObject(p))
				continue;
			__unsafe_unretained id o = (__bridge id)p;   // (checked above, and not retained before that: a block that is not an object cannot trip objc_retain)
			if ([o isKindOfClass:[NSData class]] && [(NSData *)o length] >= 4 && !memcmp([(NSData *)o bytes], "MTLB", 4))
				air = [(NSData *)o copy];
			else if (!reflection && [o isKindOfClass:[NSData class]] && [(NSData *)o length])   // the function's reflection, the first data
				reflection = [(NSData *)o copy];                                                  // after the metallib (later: the plugin's output)
			else if ([o isKindOfClass:[NSString class]])
				why = [o copy];
		}
	};
	((void (*)(id, SEL, id, id))objc_msgSend)(compiler, sel_registerName("compileFunctionRequest:completionHandler:"), request, done);
	if (!air) {
		RLOG(@"RDNA4MTL: OpenGL program %@ not compiled: %@ (bitcode type %u, state %lu bytes)", function.name,
		     why ?: @"no metallib in the reply", type, (unsigned long)state.length);
		return nil;
	}
	NSArray *program = @[ air, reflection ?: NSNull.null ];
	@synchronized(f) {
		programs[stage] = program;
	}
	return program;
}

// A GL program's metallib and reflection, as the compiler service gave them for this stage data (glProgram), else nil
static NSData *glProgramAir(id<MTLFunction> function, NSData *stage) { return glProgram(function, stage).firstObject; }
static NSData *glReflection(id<MTLFunction> function, NSData *stage)
{
	id r = glProgram(function, stage).lastObject;   // (compiled already with the pipeline: from the function's cache)
	return [r isKindOfClass:[NSData class]] ? r : nil;
}

// `stage`: the pipeline's stage data (glStageData) for a GL program, else nil
static NSData *functionAir(id<MTLFunction> function, NSData *stage)
{
	if ([(id)function isKindOfClass:[RDNA4MTLFunction class]])
		return [NSData dataWithContentsOfFile:((RDNA4MTLFunction *)function).library.path];
	if (NSData *gl = glProgramAir(function, stage))
		return gl;
	id bitcode = [(id)function respondsToSelector:@selector(bitcodeData)] ? [(id)function performSelector:@selector(bitcodeData)] : nil;
	return [bitcode isKindOfClass:[NSData class]] ? bitcode : nil;
}

// One entry of a container of linked functions (air2amdgpu.cpp linkEntries): {u32 name bytes, name, u32 data bytes, data}
static BOOL appendLinkEntry(NSMutableData *box, NSString *name, NSData *data)
{
	NSData *n = [name dataUsingEncoding:NSUTF8StringEncoding];
	const uint32_t nameBytes = (uint32_t)n.length, dataBytes = (uint32_t)data.length;
	if (!n || !data)
		return NO;
	[box appendBytes:&nameBytes length:4];
	[box appendData:n];
	[box appendBytes:&dataBytes length:4];
	[box appendData:data];
	return YES;
}

// `linked`: the functions `function` calls (a render stage's private linked functions, X.MTL_VISIBLE_FN_REF: RenderBox's custom shaders),
// sent with it in one container that the translator links before translating
static NSError *translateFunctionNow(id<MTLFunction> function, NSArray<id<MTLFunction>> *linked, NSData *stage, NSData **blob, uint32_t *buffers);

// A function's translation, once a process for the same AIR: VideoToolbox makes its transfer pipeline anew for each frame (System Settings'
// Displays pane started the translator 14 times a second, 2026-11-21). ponytail: kept for the process's life, unbounded; by the library's
// path or the bitcode's SHA-256 and the name (linked functions: not kept).
static NSError *translateFunction(id<MTLFunction> function, NSArray<id<MTLFunction>> *linked, NSData *stage, NSData **blob, uint32_t *buffers)
{
	static NSMutableDictionary<NSString *, NSArray *> *done;
	NSString *key = nil;
	if (!linked.count) {
		if ([(id)function isKindOfClass:[RDNA4MTLFunction class]]) {
			key = [NSString stringWithFormat:@"%@\n%@", ((RDNA4MTLFunction *)function).library.path, function.name];
		} else if (NSData *air = functionAir(function, stage)) {
			uint8_t digest[CC_SHA256_DIGEST_LENGTH];
			CC_SHA256(air.bytes, (CC_LONG)air.length, digest);
			key = [NSString stringWithFormat:@"%@\n%@", [[NSData dataWithBytes:digest length:sizeof digest] base64EncodedStringWithOptions:0],
			                                function.name];
		}
	}
	@synchronized([RDNA4MTLFunction class]) {
		if (NSArray *hit = key ? done[key] : nil) {
			*blob = hit[0];
			*buffers = [hit[1] unsignedIntValue];
			return nil;
		}
	}
	NSError *why = translateFunctionNow(function, linked, stage, blob, buffers);
	if (!why && key && *blob)
		@synchronized([RDNA4MTLFunction class]) {
			done = done ?: [NSMutableDictionary dictionary];
			done[key] = @[ *blob, @(*buffers) ];
		}
	return why;
}

// Whether the kext runs kernels that need scratch memory (RDNA4_FLAG_SCRATCH). A kext without it faulted on the first one and the compute
// queues stayed dead until a restart (2026-12-05), so the translator refuses such a kernel unless told (RDNA4_ALLOW_SCRATCH). RDNA4_SCRATCH=0:
// never told.
static bool kextRunsScratch(rdna4_t *gpu)
{
	static std::atomic<int> known { -1 };
	static const char *const off = getenv("RDNA4_SCRATCH");
	if (off && !atoi(off))
		return false;
	int k = known.load();
	if (k < 0) {
		rdna4_info_t info;
		if (!gpu || rdna4_info(gpu, &info))
			return false;
		known = k = (info.flags & RDNA4_FLAG_SCRATCH) ? 1 : 0;
	}
	return k == 1;
}

static NSError *translateFunctionNow(id<MTLFunction> function, NSArray<id<MTLFunction>> *linked, NSData *stage, NSData **blob, uint32_t *buffers)
{
	// the bundle's own (Contents/Helpers: the translator these functions need, ray queries say), else the paravirtual GPU's helper
	static NSString *const helper = [[NSBundle bundleForClass:[RDNA4MTLFunction class]].bundlePath stringByAppendingPathComponent:@"Contents/Helpers/air2amdgpu"];
	NSString *own = [NSFileManager.defaultManager isExecutableFileAtPath:helper] ? helper : nil;
	NSString *tool = NSProcessInfo.processInfo.environment[@"RDNA4_AIR2AMDGPU"] ?: own ?: @"/usr/local/libexec/rdna4-air2amdgpu";
	// (a short stand-in for long names in file names: Core Image's stitched kernels' run to hundreds of characters, past a file name's 255)
	NSString *stem = function.name.length < 100 ? function.name : [NSString stringWithFormat:@"h%lx", (unsigned long)function.name.hash];
	// numbered: threads translating the same function at once removed each other's files (VideoToolbox's transfer kernel in System
	// Settings' Displays pane: "could not translate" each frame, 2026-11-21)
	static std::atomic<unsigned> calls;
	NSString *fileName = [NSString stringWithFormat:@"%@-%u", stem, calls++];
	NSString *out = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"rdna4mtl-%d-%@.bin", getpid(), fileName]];
	// The input: our library's metallib, or the AIR bitcode of a function Metal's own compiler made (newLibraryWithSource: and the other
	// library calls _MTLDevice answers: an _MTLFunctionInternal, its -bitcodeData)
	// A sandbox (WebKit's and Chrome's GPU processes) may refuse the temporary files and the helper: then the AIR goes through the kext.
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)(function.device ?: gGlDevice);
	NSString *input = nil, *scratch = nil;
	NSData *air = nil;
	if ([(id)function isKindOfClass:[RDNA4MTLFunction class]]) {
		input = ((RDNA4MTLFunction *)function).library.path;
	} else if ((air = functionAir(function, stage))) {
		scratch = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"rdna4mtl-%d-%@.bc", getpid(), fileName]];
		if ([air writeToFile:scratch atomically:NO])
			input = scratch;
		else if (!linked.count)
			return translateByKext(device.gpu, air, function.name, blob, buffers);
	}
	if (!input && !air) {
		// (diagnostic) what such a function has instead: Core Image's (2026-11-21, icons without their layers on our accelerator)
		id f = function;
		auto has = ^NSString *(NSString *sel) {
			if (![f respondsToSelector:NSSelectorFromString(sel)])
				return @"-";
			id v = [f valueForKey:sel];
			return !v ? @"nil" : [v isKindOfClass:[NSData class]] ? [NSString stringWithFormat:@"%lu bytes", (unsigned long)[v length]]
			                                                      : [NSString stringWithFormat:@"%@", [v class]];
		};
		RTRACE(24, @"no AIR: %@ (%@): bitcodeDataInternal %@, filePath %@, airScript %@, stitchingAirScript %@, specializationAirScript %@, "
		       "functionConstantsDictionary %@, precompiledOutput %@, pluginData %@", function.name, [f class], has(@"bitcodeDataInternal"),
		       has(@"filePath"), has(@"airScript"), has(@"stitchingAirScript"), has(@"specializationAirScript"),
		       has(@"functionConstantsDictionary"), has(@"precompiledOutput"), has(@"pluginData"));
		return rdna4Error([NSString stringWithFormat:@"%@: a function of class %@ with no AIR to translate", function.name, [(id)function class]], 0);
	}
	if (linked.count) {
		NSMutableData *box = [NSMutableData dataWithBytes:"RDLK" length:4];
		const uint32_t count = (uint32_t)linked.count + 1;
		[box appendBytes:&count length:4];
		BOOL ok = appendLinkEntry(box, function.name, air ?: [NSData dataWithContentsOfFile:input]);
		for (id<MTLFunction> f in linked)
			ok = ok && appendLinkEntry(box, f.name, functionAir(f, nil));
		NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"rdna4mtl-%d-%@.rdlk", getpid(), fileName]];
		if (scratch)
			[NSFileManager.defaultManager removeItemAtPath:scratch error:nil];
		if (!ok)
			return rdna4Error([NSString stringWithFormat:@"%@: a linked function (%@) without AIR", function.name, [linked valueForKey:@"name"]], 0);
		if (![box writeToFile:path atomically:NO])
			return translateByKext(device.gpu, box, function.name, blob, buffers);
		input = scratch = path;
		air = box;
	}
	// posix_spawn and waitpid, not NSTask: -waitUntilExit runs the calling thread's run loop while it waits, and on an app's main thread
	// that ran the app's own sources, which came back into OpenGL under the context's lock (kitty hung for good, 2026-11-21)
	int fds[2];
	pid_t pid = 0;
	posix_spawn_file_actions_t actions;
	const char *argv[] = { tool.fileSystemRepresentation, input.fileSystemRepresentation, function.name.UTF8String, out.fileSystemRepresentation, NULL };
	bool started = !pipe(fds);
	if (started) {
		posix_spawn_file_actions_init(&actions);
		posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
		posix_spawn_file_actions_adddup2(&actions, fds[1], 2);
		posix_spawn_file_actions_addclose(&actions, fds[0]);
		// a kernel may need scratch memory: the translator is told when the kext runs those (it reads this for kernels only; draws have
		// their own scratch ring, gfxScratch). An OpenGL pipeline's shader (`stage`) may export all its colour targets at once
		// (air2amdgpu.cpp, record "MRTS"); RDNA4_MRT=0: none does, each target a draw of its own
		static char together[] = "RDNA4_AIR2AMDGPU_MRT=1", scratchOk[] = "RDNA4_ALLOW_SCRATCH=1";
		static const char *const mrt = getenv("RDNA4_MRT");
		const bool isGlRenderStage = stage.length > 0;
		const bool withMrt = isGlRenderStage && !(mrt && !atoi(mrt)), withScratch = !isGlRenderStage && kextRunsScratch(device.gpu);
		std::vector<char *> environment;
		if (withMrt || withScratch) {
			for (char **e = *_NSGetEnviron(); *e; e++)
				environment.push_back(*e);
			if (withMrt)
				environment.push_back(together);
			if (withScratch)
				environment.push_back(scratchOk);
			environment.push_back(NULL);
		}
		started = !posix_spawn(&pid, argv[0], &actions, NULL, (char *const *)argv, environment.empty() ? *_NSGetEnviron() : environment.data());
		posix_spawn_file_actions_destroy(&actions);
		close(fds[1]);
		if (!started)
			close(fds[0]);
	}
	if (!started) {   // not allowed to (a sandbox): through the kext
		NSError *why = translateByKext(device.gpu, air ?: [NSData dataWithContentsOfFile:input], function.name, blob, buffers);
		if (scratch)
			[NSFileManager.defaultManager removeItemAtPath:scratch error:nil];
		return why;
	}
	NSMutableData *said = [NSMutableData data];
	char chunk[4096];
	for (ssize_t got; (got = read(fds[0], chunk, sizeof chunk)) > 0 || (got < 0 && errno == EINTR);)
		if (got > 0)
			[said appendBytes:chunk length:(NSUInteger)got];
	close(fds[0]);
	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
	static std::atomic<int> kept;
	if (scratch && getenv("RDNA4_KEEP_AIR"))   // (diagnostic: the AIR translated, kept in the app's temporary directory, numbered)
		[NSFileManager.defaultManager moveItemAtPath:scratch toPath:[scratch stringByAppendingFormat:@".%d", kept++] error:nil];
	else if (scratch)
		[NSFileManager.defaultManager removeItemAtPath:scratch error:nil];
	NSString *text = [[NSString alloc] initWithData:said encoding:NSUTF8StringEncoding];
	NSArray *words = [text componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];   // "<name> <buffers> <written>"
	*blob = [NSData dataWithContentsOfFile:out];
	[NSFileManager.defaultManager removeItemAtPath:out error:nil];
	if (!WIFEXITED(status) || WEXITSTATUS(status) || words.count < 2 || !*blob)
		return rdna4Error([NSString stringWithFormat:@"%@ could not translate %@: %@", tool, function.name, text], 0);
	*buffers = (uint32_t)[words[1] intValue];
	return nil;
}

// ---- compute pipelines

enum RDNA4IndexKind { kIndexTriSeq = 1, kIndexQuadSeq = 2, kIndexTri16 = 4, kIndexStripSeq = 8, kIndexFanSeq = 16, kIndexKindLast = kIndexFanSeq };

@interface RDNA4MTLComputePipeline : NSObject <MTLComputePipelineState>
@property (readonly) rdna4_program_t program;
@property (readonly) rdna4_program_t ringProgram;
@property (readonly) BOOL ringLoaded;
@property (readonly) uint32_t buffers;   // the kernargs' buffer addresses: indices 0 .. buffers - 1
@property (readonly) BOOL indicesOnly;   // Apple's GL renderer's fixIndexBuffer: it touches nothing but index memory
@property (readonly) NSString *functionName;   // for the log when a dispatch fails
@property (readonly) uint32_t privateBytes;
@property uint32_t indexKinds, indexChecks;   // which RDNA4IndexKind its results still match, after how many jobs (learnIndices)
- (NSError *)ensureLoaded;
@end

static bool parseComputeElf(const uint8_t *elf, size_t len, const char *symbol, rdna4_program_t *progOut,
                            uint32_t *privateBytesOut, uint64_t *entryVaOut, std::vector<uint8_t> *imageOut)
{
	if (!elf || !symbol || len < 64)
		return false;
	if (elf[0] != 0x7f || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F' || elf[4] != 2 || elf[5] != 1)
		return false;
	auto inside = [&](uint64_t off, uint64_t sz) -> bool {
		return off <= len && sz <= len - off;
	};
	auto u16 = [&](size_t off) -> uint16_t { uint16_t v; memcpy(&v, elf + off, 2); return v; };
	auto u32 = [&](size_t off) -> uint32_t { uint32_t v; memcpy(&v, elf + off, 4); return v; };
	auto u64 = [&](size_t off) -> uint64_t { uint64_t v; memcpy(&v, elf + off, 8); return v; };
	const uint64_t phoff = u64(32), shoff = u64(40);
	const uint16_t phentsize = u16(54), phnum = u16(56);
	const uint16_t shentsize = u16(58), shnum = u16(60);
	if (phentsize < 56 || shentsize < 64 || !shnum || !inside(shoff, (uint64_t)shnum * shentsize))
		return false;
	if (phnum && !inside(phoff, (uint64_t)phnum * phentsize))
		return false;

	struct LoadSeg { uint64_t offset, filesz, vaddr, memsz; };
	std::vector<LoadSeg> segs;
	constexpr uint64_t kMaxImage = 16ull << 20;
	uint64_t imgSize = 0;
	for (uint16_t i = 0; i < phnum; i++) {
		const size_t ph = (size_t)(phoff + (uint64_t)i * phentsize);
		if (u32(ph) != 1)   // PT_LOAD
			continue;
		const uint64_t offset = u64(ph + 8), vaddr = u64(ph + 16);
		const uint64_t filesz = u64(ph + 32), memsz = u64(ph + 40);
		if (filesz > memsz || !inside(offset, filesz) || vaddr > kMaxImage || memsz > kMaxImage - vaddr)
			return false;
		segs.push_back({ offset, filesz, vaddr, memsz });
		imgSize = MAX(imgSize, vaddr + memsz);
	}
	if (segs.empty() || !imgSize)
		return false;

	auto fileOffset = [&](uint64_t va, uint64_t &outOff, uint64_t &outLeft) -> bool {
		for (const LoadSeg &s : segs) {
			if (va >= s.vaddr && va - s.vaddr < s.filesz) {
				const uint64_t delta = va - s.vaddr;
				outOff = s.offset + delta;
				outLeft = s.filesz - delta;
				return true;
			}
		}
		return false;
	};

	for (uint16_t s = 1; s < shnum; s++) {
		const size_t sh = (size_t)(shoff + (uint64_t)s * shentsize);
		const uint32_t type = u32(sh + 4);
		const uint64_t flags = u64(sh + 8), size = u64(sh + 32);
		if ((type == 4 /* SHT_RELA */ || type == 9 /* SHT_REL */) && (flags & 2 /* SHF_ALLOC */) && size)
			return false;
	}

	const std::string funcName(symbol);
	const std::string kdName = funcName + ".kd";
	bool haveCode = false, haveKd = false;
	uint64_t codeVa = 0, kdVa = 0;
	for (uint16_t s = 1; s < shnum && !(haveCode && haveKd); s++) {
		const size_t sh = (size_t)(shoff + (uint64_t)s * shentsize);
		const uint32_t type = u32(sh + 4);
		if (type != 2 /* SHT_SYMTAB */ && type != 11 /* SHT_DYNSYM */)
			continue;
		const uint64_t symOff = u64(sh + 24), symSize = u64(sh + 32), entsize = u64(sh + 56);
		const uint32_t link = u32(sh + 40);
		if (entsize < 24 || link >= shnum || !inside(symOff, symSize))
			continue;
		const size_t strSh = (size_t)(shoff + (uint64_t)link * shentsize);
		const uint64_t strOff = u64(strSh + 24), strSize = u64(strSh + 32);
		if (!inside(strOff, strSize))
			continue;
		const char *strs = reinterpret_cast<const char *>(elf + strOff);
		for (uint64_t p = entsize; p + 24 <= symSize; p += entsize) {
			const size_t sym = (size_t)(symOff + p);
			const uint32_t stName = u32(sym);
			if (stName >= strSize)
				continue;
			const size_t maxName = (size_t)(strSize - stName);
			const size_t nlen = strnlen(strs + stName, maxName);
			if (nlen == maxName)
				continue;
			const uint8_t kind = elf[sym + 4] & 0xf;
			if (kind == 2 /* STT_FUNC */ && nlen == funcName.size() && memcmp(strs + stName, funcName.data(), nlen) == 0) {
				codeVa = u64(sym + 8);
				haveCode = true;
			} else if (kind == 1 /* STT_OBJECT */ && nlen == kdName.size() && memcmp(strs + stName, kdName.data(), nlen) == 0) {
				kdVa = u64(sym + 8);
				haveKd = true;
			}
		}
	}
	if (!haveKd)
		return false;

	uint64_t kdOff = 0, kdLeft = 0;
	if (!fileOffset(kdVa, kdOff, kdLeft) || kdLeft < 64)
		return false;
	const uint32_t groupSeg = u32((size_t)kdOff + 0);
	const uint32_t privateSeg = u32((size_t)kdOff + 4);
	const uint32_t kernargSize = u32((size_t)kdOff + 8);
	const int64_t entryRel = static_cast<int64_t>(u64((size_t)kdOff + 16));
	const uint32_t rsrc3 = u32((size_t)kdOff + 44);
	const uint32_t rsrc1 = u32((size_t)kdOff + 48);
	const uint32_t rsrc2 = u32((size_t)kdOff + 52);
	const uint16_t props = u16((size_t)kdOff + 56);
	const uint64_t entryVa = kdVa + static_cast<uint64_t>(entryRel);
	uint64_t codeOff = 0, codeLeft = 0;
	if ((entryVa & 0xff) || entryVa >= imgSize || (haveCode && codeVa != entryVa) ||
	    !fileOffset(entryVa, codeOff, codeLeft) || codeLeft < 4)
		return false;

	if (progOut) {
		*progOut = {};
		progOut->kernargBytes = kernargSize;
		progOut->imageBytes = imgSize;
		progOut->ldsBytes = groupSeg;
		progOut->rsrc1 = rsrc1;
		progOut->rsrc2 = rsrc2;
		progOut->rsrc3 = rsrc3;
		progOut->properties = props;
	}
	if (privateBytesOut)
		*privateBytesOut = privateSeg;
	if (entryVaOut)
		*entryVaOut = entryVa;
	if (imageOut) {
		const size_t allocSize = (size_t)(((imgSize + 0x100u) + 4095ull) & ~4095ull);   // kCodePad = 0x100
		imageOut->assign(allocSize, 0);
		for (const LoadSeg &s : segs)
			if (s.filesz)
				memcpy(imageOut->data() + s.vaddr, elf + s.offset, (size_t)s.filesz);
	}
	return true;
}

struct RingCodeEntry {
	rdna4_t *gpu;
	NSData *elf;
	std::string symbol;
	rdna4_program_t prog;
	uint32_t priv;
	rdna4_buffer_t codeBuf;
};
constexpr size_t kRingCodeCacheMax = 128;
static std::mutex &gRingCodeLock = *new std::mutex;
static std::vector<RingCodeEntry> &gRingCodeCache = *new std::vector<RingCodeEntry>;

static void ringCodeCachePurge(rdna4_t *gpu)
{
	std::vector<RingCodeEntry> evicted;
	{
		std::lock_guard<std::mutex> hold(gRingCodeLock);
		for (size_t i = 0; i < gRingCodeCache.size();) {
			if (!gpu || gRingCodeCache[i].gpu == gpu) {
				evicted.push_back(std::move(gRingCodeCache[i]));
				gRingCodeCache[i] = std::move(gRingCodeCache.back());
				gRingCodeCache.pop_back();
				continue;
			}
			i++;
		}
	}
	for (RingCodeEntry &e : evicted)
		if (e.codeBuf.handle)
			rdna4_free(e.gpu, &e.codeBuf);
}

static std::mutex &gComputeProgLock = *new std::mutex;
static std::vector<__unsafe_unretained RDNA4MTLComputePipeline *> &gLoadedCompute =
    *new std::vector<__unsafe_unretained RDNA4MTLComputePipeline *>;

@implementation RDNA4MTLComputePipeline {
	RDNA4MTLDevice *_device;
	NSData *_elf;
	NSString *_symbol;
	uint64_t _staticLdsBytes;
	rdna4_buffer_t _codeBuf;
	BOOL _codeCached;
}

// Translate `function`, with the functions linked into it (`linked`: a descriptor's private linked functions, which MPS's depthwise
// convolution calls its steps through), and load its code object; nil and *error on failure.
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device function:(id<MTLFunction>)function linked:(NSArray<id<MTLFunction>> *)linked
                         error:(NSError **)error
{
	if (!(self = [super init]))
		return nil;
	_device = device;
	_indicesOnly = [function.name isEqualToString:@"fixIndexBuffer"];
	_functionName = function.name;
	_indexKinds = kIndexTriSeq | kIndexQuadSeq | kIndexTri16 | kIndexStripSeq | kIndexFanSeq;
	NSError *why = [self loadFunction:function linked:linked];
	if (why && error)
		*error = why;
	return why ? nil : self;
}

- (NSError *)ensureLoaded
{
	std::unique_lock<std::mutex> hold(gComputeProgLock);
	auto touch = [&] {
		gLoadedCompute.erase(std::remove(gLoadedCompute.begin(), gLoadedCompute.end(), self), gLoadedCompute.end());
		gLoadedCompute.push_back(self);
	};
	if (_program.handle) {
		touch();
		return nil;
	}
	kern_return_t kr = rdna4_load(_device.gpu, _elf.bytes, _elf.length, _symbol.UTF8String, &_program);
	if (kr == kIOReturnNoResources) {
		hold.unlock();
		[_device drainForUnload];
		hold.lock();
		if (_program.handle) {
			touch();
			return nil;
		}
		kr = rdna4_load(_device.gpu, _elf.bytes, _elf.length, _symbol.UTF8String, &_program);
		while (kr == kIOReturnNoResources) {
			RDNA4MTLComputePipeline *victim = nil;
			for (RDNA4MTLComputePipeline *p : gLoadedCompute) {
				if (p != self && p->_device == _device && p->_program.handle) {
					victim = p;
					break;
				}
			}
			if (!victim)
				break;
			gLoadedCompute.erase(std::remove(gLoadedCompute.begin(), gLoadedCompute.end(), victim), gLoadedCompute.end());
			rdna4_unload(_device.gpu, &victim->_program);
			victim->_program.handle = 0;
			kr = rdna4_load(_device.gpu, _elf.bytes, _elf.length, _symbol.UTF8String, &_program);
		}
	}
	if (kr == KERN_SUCCESS) {
		_staticLdsBytes = _program.ldsBytes;
		touch();
		return nil;
	}
	return rdna4Error([NSString stringWithFormat:@"loading %@", _functionName], kr);
}

- (NSError *)loadFunction:(id<MTLFunction>)function linked:(NSArray<id<MTLFunction>> *)linked
{
	if (!_device.gpu)
		return rdna4Error(@"the kext's runtime client is not open (root only)", 0);
	NSData *elf = nil;
	NSError *why = translateFunction(function, linked, glState(function) ? [NSData data] : nil, &elf, &_buffers);
	if (why)
		return why;
	// the kernel's symbol: its name cut at 63 bytes (air2amdgpu.cpp; RDNA4_MAX_NAME)
	_elf = elf;
	_symbol = function.name.length > 63 ? [function.name substringToIndex:63] : function.name;
	const char *sym = _symbol.UTF8String;
	{
		std::lock_guard<std::mutex> hold(gRingCodeLock);
		for (const RingCodeEntry &e : gRingCodeCache) {
			if (e.gpu == _device.gpu && e.elf.bytes == elf.bytes && e.elf.length == elf.length && e.symbol == sym) {
				_ringProgram = e.prog;
				_privateBytes = e.priv;
				_ringLoaded = YES;
				_staticLdsBytes = e.prog.ldsBytes;
				_codeCached = YES;
				return nil;
			}
		}
	}
	rdna4_program_t parsed = {};
	uint32_t priv = UINT32_MAX;
	uint64_t entryVa = 0;
	std::vector<uint8_t> image;
	const bool parsedOk = parseComputeElf((const uint8_t *)elf.bytes, elf.length, sym,
	                                      &parsed, &priv, &entryVa, &image);
	_privateBytes = parsedOk ? priv : UINT32_MAX;
	if (parsedOk && [_device canDispatchOnRing:&parsed privateBytes:priv]) {
		const uint64_t aligned = ((image.size() ?: 1) + 4095) & ~4095ull;
		kern_return_t kr = rdna4_alloc(_device.gpu, aligned, &_codeBuf);
		if (outOfMemory(kr) && dropKept(_device.gpu))
			kr = rdna4_alloc(_device.gpu, aligned, &_codeBuf);
		if (kr == KERN_SUCCESS) {
			kr = rdna4_write(_device.gpu, &_codeBuf, 0, image.data(), image.size());
			if (kr == KERN_SUCCESS) {
				parsed.gpu = _codeBuf.gpu + entryVa;
				_ringProgram = parsed;
				_ringLoaded = YES;
				_staticLdsBytes = parsed.ldsBytes;
				std::lock_guard<std::mutex> hold(gRingCodeLock);
				for (const RingCodeEntry &e : gRingCodeCache) {
					if (e.gpu == _device.gpu && e.elf.bytes == elf.bytes && e.elf.length == elf.length && e.symbol == sym) {
						rdna4_free(_device.gpu, &_codeBuf);
						_codeBuf = {};
						_ringProgram = e.prog;
						_staticLdsBytes = e.prog.ldsBytes;
						_codeCached = YES;
						return nil;
					}
				}
				if (gRingCodeCache.size() < kRingCodeCacheMax) {
					gRingCodeCache.push_back({ _device.gpu, elf, sym, parsed, priv, _codeBuf });
					_codeCached = YES;
				}
				return nil;
			}
			rdna4_free(_device.gpu, &_codeBuf);
			_codeBuf = {};
		}
	}
	return [self ensureLoaded];
}

- (void)dealloc
{
	if (_codeBuf.handle) {
		if (!_codeCached)
			rdna4_free(_device.gpu, &_codeBuf);
		_codeBuf.handle = 0;
	}
	std::lock_guard<std::mutex> hold(gComputeProgLock);
	gLoadedCompute.erase(std::remove(gLoadedCompute.begin(), gLoadedCompute.end(), self), gLoadedCompute.end());
	if (_program.handle) {
		rdna4_unload(_device.gpu, &_program);
		_program.handle = 0;
	}
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return nil; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 32; }   // a wave of 32
- (NSUInteger)staticThreadgroupMemoryLength { return (NSUInteger)_staticLdsBytes; }
- (BOOL)supportIndirectCommandBuffers { return NO; }

RDNA4_ANSWER_MISSING
@end

// ---- render pipelines

enum { kMaxBufferIndex = 31, kTableBuffers = 31 };   // a stage's table holds buffers 0-30 (28-30 at RDNA4_MTLC_HIGH_BUFFERS)

// The RGFX header (air2amdgpu.cpp): {"RGFX", stage, code bytes, RSRC1, RSRC2, SPI_PS_INPUT_ENA, SPI_PS_INPUT_ADDR, attributes}, the code,
// then per value between the stages {u32 name hash, u32 flags: bit 0 flat, bit 1 the point's coordinate}, then {"TXRD", u32 bit n: texture n
// is used} (older translations have none: all used), and {"POSM", u32 attribute, u32 buffer} for a vertex shader whose position is that buffer's
// float4x4 times that attribute, {"MRTS", u32 attachment bits} for a fragment shader that exports each to its own target, and last
// {"SCRT", u32 its bytes of scratch a lane} for a shader that uses scratch (older translations have none: drawn as if it fits the ring).
enum { kRgfxMagic = 0x58464752u, kHead = 8, kTxrd = 0x44525854u, kTxwr = 0x52575854u, kPosm = 0x4d534f50u, kScrt = 0x54524353u,
       kMrts = 0x5354524du, kNkil = 0x4c494b4eu };

@interface RDNA4MTLRenderPipeline : NSObject <MTLRenderPipelineState>
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error;
@property (readonly) const uint32_t *vs, *ps;   // the RGFX blobs
@property (readonly) BOOL broken;                // a shader did not translate: draws with it are left out
@property (readonly) uint32_t scratchBytes;      // the most scratch a lane of either stage uses (its blob's SCRT record), 0: none or not said
@property (readonly) const uint32_t *fragmentWrites;   // TXWR slot masks in the retained fragment blob, NULL when absent
- (uint32_t)texturesOf:(int)stage;               // bit n: the stage's shader uses texture n (its blob's TXRD record)
// its vertex shader's position is the float4x4 in vertex buffer `buffer` times attribute `attribute` (its blob's POSM record)
- (BOOL)positionFrom:(uint32_t *)attribute matrix:(uint32_t *)buffer;
@property (readonly) NSString *names;            // "vertex / fragment" (the trace)
@property BOOL described;                         // its first draw was logged
@property (readonly) uint32_t outs, ins;        // values the vertex function writes, the fragment function reads
@property (readonly) const uint32_t *inputCntl; // SPI_PS_INPUT_CNTL_0 .. ins - 1
@property (readonly) BOOL sprite;               // a fragment input is the point's coordinate
@property (readonly) BOOL openGLClip;           // openGLModeEnabled (Apple's OpenGL renderer): clip space depth -w..w, not Metal's 0..w
@property (readonly) BOOL exportsNothing;       // the fragment code has no export instruction (drawn as a shader without a colour)
// the colour attachments (0..n-1, as bits) the fragment code exports to their own targets (its blob's MRTS record); 0: to target 0 only
@property (readonly) uint32_t mrtExports;
@property (readonly) BOOL alphaToCoverage;      // alphaToCoverageEnabled: fragments of alpha below 0.5 discarded (RDNA4_MTLC_TABLE_ALPHA_TO_COVERAGE)
@property (readonly) BOOL noKill;               // fragment shader never discards (NKIL trailer record): Early-Z safe when !alphaToCoverage
@property (readonly) uint64_t code;             // GPU address: VS at +0, PS at +RDNA4_TRI_PS_OFFSET
@property (readonly) MTLPixelFormat format;     // colour attachment 0's
- (const uint32_t *)blendOf:(NSUInteger)attachment;   // its blend state as the PV host reads it (pvdraw.hpp readBlendStates): [2] on,
                                                    // [3-5] colour's source, destination factor, operation, [6-8] alpha's, [9] write mask
- (MTLPixelFormat)formatOf:(NSUInteger)attachment;
@property (readonly) uint32_t dynamicAttributes;   // by attribute location, not buffer index
@property (readonly) const uint32_t *attributes;    // the vertex descriptor as the vertex stage's records (RDNA4_MTLC_TABLE_ATTRIBUTES), 16 x 4
@end

// One draw as recorded: everything the device needs to run it.
enum { kStageTextures = 16 };   // a stage's table holds samplers 0-15 and the textures that have levels (include/rdna4mtlc.h)
enum { kTextures = RDNA4_MTLC_TEXTURES };   // and textures 0-30 as T#s
enum { kMaxTextures = RDNA4_MTLC_MAX_TEXTURES, kHandleTextures = kMaxTextures - kTextures };   // 31-127 through handles (include/rdna4mtlc.h)

typedef struct {
	uint32_t dynamicAttributes, strides[16];   // resolved at record time, before a later binding can change them
	uint64_t table[2][kTableBuffers];   // per stage, its buffers' GPU addresses by index (0: unbound)
	uint32_t textures[2][kTextures][8], samplers[2][kStageTextures][4];   // per stage, T#s and S#s (0: unbound)
	uint32_t type, start, count, instances, baseInstance;
	float viewport[4];                  // x, y, width, height in pixels
	float depthRange[2];                // the viewport's znear and zfar (Quake II's view weapon: 0 to 0.3)
	uint32_t openGLClip;                // the pipeline's: OpenGL's clip space depth, -w..w
	uint32_t faceCull;                  // an OpenGL draw's PA_SU_SC_MODE_CNTL bits: CULL_FRONT 1, CULL_BACK 2, FACE 4 (clockwise is the front)
	uint32_t scissor[4];                // x, y, width, height in pixels (the whole target when none was set)
	uint32_t covered[4];                // what of it the draw can write: its vertices' bounds where those are known (bound:), else the scissor
	uint32_t attachment;                // the colour attachment the draw goes into (RDNA4_MTLC_TABLE_ATTACHMENT)
	uint32_t layer;                     // the layer + 1 of a layered pass the draw runs for, 0 all (RDNA4_MTLC_TABLE_LAYER)
	const uint32_t *levelT;             // for shaders that sample explicit levels: 7 T#s (levels 1-7) for each texture of levelMask, stage 0's
	uint16_t levelMask[2];              // textures then stage 1's, each in ascending order (levelT NULL: none recorded)
	const uint64_t *handles;            // for shaders that use texture handles: per stage, textures 31-127's T# slots (else NULL)
	float blendColour[4];
	uint64_t indexGpu;                  // an indexed draw's indices (0: not indexed), 16- or 32-bit
	uint32_t indexBytes;
	uint64_t depthGpu;                  // the pass's Depth32Float attachment (0: none), its size, the state's test and write
	uint32_t depthWidth, depthHeight, depthCompare, depthWrite;
	uint64_t hizGpu;                    // the pass's GFX12 HiZ surface (0: HiZ off), in 8x8 tiles
	uint32_t hizWidth, hizHeight;
	uint64_t stencilGpu;                // the pass's Stencil8 attachment (0: none; the size the depth's), the state's words, the references
	uint32_t stencilDepthControl, stencilControl, stencilReadMask, stencilWriteMask, stencilRef;
	uint32_t depthOnly;                 // the pass has no colour attachment: drawn into a stand-in (standInFor:), colour not written
	uint32_t provokingLast;             // flat inputs from a primitive's last vertex, not its first (setProvokingVertexMode:)
} RDNA4Draw;

// The other targets of a draw into several colour attachments at once (a pipeline with mrtExports), by attachment 1-7; nil: none there.
typedef struct {
	__unsafe_unretained RDNA4MTLTexture *at[8];
} RDNA4Beside;

typedef struct {
	uint64_t in, inBytes, out, outBytes;   // what a fixIndexBuffer dispatch reads and writes (outBytes 0: not one)
	const uint8_t *inCpu;                  // the same memory for the CPU (outCpu NULL: the job stays on the card)
	uint8_t *outCpu;
	const uint32_t *count;
	uint64_t threads, inRoom, outRoom;     // primitives; the bytes left in the buffers from in and out
} RDNA4IndexJob;

// The forms of fixIndexBuffer seen in OpenMW (their LLVM read 2026-11-24). A pipeline runs on the CPU only once its results on the card
// matched exactly one of them; any other form stays on the card. RDNA4_CPUINDEX=0 off, 2 keeps every job on the card and compares each.

static int cpuIndexMode(void)
{
	static const char *const env = getenv("RDNA4_CPUINDEX");
	static const int mode = env ? atoi(env) : 1;
	return mode;
}

static void indexBytes(uint32_t kind, const RDNA4IndexJob &j, uint64_t *in, uint64_t *out)
{
	*in = kind == kIndexTri16 ? 2 * MIN(3 * j.threads, (uint64_t)*j.count) : 0;
	*out = (kind == kIndexQuadSeq ? 24 : kind == kIndexTri16 ? 6 : 12) * j.threads;
}

// Whether the form writes every primitive of the job: its vertices are all below the count. A job of another shape is not that form's:
// a strip's kernel (Sequoia's renderer: 2 primitives of 4 vertices) writes its second triangle where a list's leaves the memory alone,
// which compared equal to anything, and "learned" as a list its triangles after the first kept stale indices: Mixxx's level meters
// showed half of their quads and its waveforms jumped (2026-11-29).
static BOOL indexFormCovers(uint32_t kind, const RDNA4IndexJob &j)
{
	if (kind == kIndexStripSeq || kind == kIndexFanSeq)
		return j.threads + 2 <= (uint64_t)*j.count;

	return (kind == kIndexQuadSeq ? 4 : 3) * j.threads <= (uint64_t)*j.count;
}

// As the kernel: a primitive whose vertices are not all below the count is left alone. Writes to `to`; NO when the job does not fit its buffers.
static BOOL fixIndices(uint32_t kind, const RDNA4IndexJob &j, uint8_t *to)
{
	uint64_t inBytes, outBytes;
	indexBytes(kind, j, &inBytes, &outBytes);
	if (outBytes > j.outRoom || inBytes > j.inRoom || (kind == kIndexTri16 && !j.inCpu))
		return NO;
	const uint64_t count = *j.count;
	if (kind == kIndexTriSeq) {
		uint32_t *o = (uint32_t *)to;
		for (uint64_t i = 0; i < 3 * j.threads && i + 2 < count; i += 3)
			o[i] = (uint32_t)i + 2, o[i + 1] = (uint32_t)i, o[i + 2] = (uint32_t)i + 1;
	} else if (kind == kIndexStripSeq) {
		// a strip's triangles as a list's, the last vertex first and the winding kept: 2 0 1, 3 2 1, 4 2 3, ... (Sequoia's renderer
		// draws its quads as strips of 4: Mixxx's waveforms, a job and a draw each; left on the card, each cost two barriers)
		uint32_t *o = (uint32_t *)to;
		for (uint64_t p = 0; p < j.threads && p + 2 < count; p++) {
			const uint32_t v = (uint32_t)p, odd = v & 1;
			o[3 * p] = v + 2, o[3 * p + 1] = v + odd, o[3 * p + 2] = v + 1 - odd;
		}
	} else if (kind == kIndexFanSeq) {
		// a fan's triangles: 2 0 1, 3 0 2, 4 0 3, ... (kitty's quads)
		uint32_t *o = (uint32_t *)to;
		for (uint64_t p = 0; p < j.threads && p + 2 < count; p++)
			o[3 * p] = (uint32_t)p + 2, o[3 * p + 1] = 0, o[3 * p + 2] = (uint32_t)p + 1;
	} else if (kind == kIndexQuadSeq) {
		uint32_t *o = (uint32_t *)to;
		for (uint64_t p = 0, i = 0; p < j.threads && i + 3 < count; p++, i += 4) {
			const uint32_t v = (uint32_t)i, q[6] = { v + 3, v, v + 1, v + 3, v + 1, v + 2 };
			memcpy(o + 6 * p, q, sizeof q);
		}
	} else {
		uint16_t *o = (uint16_t *)to;
		const uint16_t *from = (const uint16_t *)j.inCpu;
		for (uint64_t i = 0; i < 3 * j.threads && i + 2 < count; i += 3)
			o[i] = from[i + 2], o[i + 1] = from[i], o[i + 2] = from[i + 1];
	}
	return YES;
}
typedef struct { uint64_t src, dst, bytes; uint32_t pattern; } RDNA4Copy;   // GPU addresses; src 0: a fill with the pattern

// A drawable of a layer upscaled (Super Resolution, at the end of this file): the app draws into `small`, of the size it asked the
// layer for; presented, `small` is upscaled into the layer's `real` drawable of the layer's own size, which is presented.
@interface RDNA4UpscaledDrawable : NSObject <CAMetalDrawable>
- (instancetype)initWithReal:(id<CAMetalDrawable>)real small:(RDNA4MTLTexture *)small;
@property (readonly) id<CAMetalDrawable> real;
@property (readonly) RDNA4MTLTexture *small;
@end

static BOOL readCopyDrawOn(void)
{
	static const char *const env = getenv("RDNA4_READCOPY_DRAW");
	return !env || atoi(env) != 0;
}

static uint32_t readCopyMargin(void)
{
	static const uint32_t margin = [] {
		const char *env = getenv("RDNA4_READCOPY_MARGIN");
		int v = env ? atoi(env) : 64;
		return (uint32_t)MAX(16, MIN(v, 512));
	}();
	return margin;
}

@interface RDNA4MTLDevice ()
- (BOOL)gfx;   // the client may submit gfx IBs and the device's gfx buffers exist
- (uint64_t)gfxRings;
- (NSError *)draw:(const RDNA4Draw *)draw pipeline:(RDNA4MTLRenderPipeline *)pipeline target:(RDNA4MTLTexture *)target
           beside:(const RDNA4Beside *)beside;   // (nil: one colour target)
- (NSError *)draw:(const RDNA4Draw *)draw pipeline:(RDNA4MTLRenderPipeline *)pipeline target:(RDNA4MTLTexture *)target
           beside:(const RDNA4Beside *)beside finishBarrier:(BOOL)finishBarrier;
- (NSError *)draw:(const RDNA4Draw *)draw pipeline:(RDNA4MTLRenderPipeline *)pipeline target:(RDNA4MTLTexture *)target
           beside:(const RDNA4Beside *)beside leadingBarrier:(BOOL)leadingBarrier finishBarrier:(BOOL)finishBarrier;
- (RDNA4MTLTexture *)standInFor:(RDNA4MTLTexture *)depth;   // a BGRA8 target of the depth's size and samples, kept, never written
- (NSError *)drainGfx;
- (NSError *)flushBatch;   // the draws and barriers written so far onto the gfx ring (one submit)
- (NSError *)waitPendingSdma;
- (BOOL)trySdmaCopy:(const RDNA4Copy *)copies count:(uint32_t)count flushAfter:(BOOL)flushAfter error:(NSError **)errOut;
- (void)finishAfterDraws:(void (^)(NSError *))finish canOverlap:(BOOL)canOverlap;   // (work queue) `finish` once the draws so far are done
@property (readonly) dispatch_queue_t finishing;   // where a GL app's command buffers end, in order (nil until the first)
- (dispatch_queue_t)work;
- (const rdna4_program_t *)resolveKernel:(BOOL)srgb;   // rdna4_resolve or rdna4_resolve_srgb, loaded on first use (NULL: not loaded)
// (work queue) FSR 1 (src/shaders/fsr1.cl): EASU of src's top left sw x sh into an image of dst's size, then RCAS into dst; colour in
// HDR (linear, above white) through AMD's reversible tonemap
- (NSError *)upscale:(RDNA4MTLTexture *)src width:(uint32_t)sw height:(uint32_t)sh into:(RDNA4MTLTexture *)dst hdr:(BOOL)hdr;
- (uint64_t)spareBuffer;             // what an unbound buffer slot points at: the zeroed spare buffer
- (uint64_t)defaultComputeTable;     // shared 1 KiB table of unbound spareImage T#s for buffer-only compute kernels
- (BOOL)drawnInFlight:(RDNA4MTLTexture *)t;   // a draw not yet waited for draws into it, a view of it or the texture it views
- (void)trackDrawWrite:(RDNA4MTLTexture *)t;      // (work queue) a draw wrote this texture: later consumers need the same barrier as for colour
- (id)copyPipelineForFormat:(MTLPixelFormat)format;
- (id)blitPipelineForFormat:(MTLPixelFormat)format;
- (id)depthClearPipelineForDepth:(MTLPixelFormat)depthFormat stencil:(MTLPixelFormat)stencilFormat samples:(NSUInteger)samples;
- (id)depthCopyPipelineForFormat:(MTLPixelFormat)format;
// A clear of colour 0 and of the depth and stencil by one draw: the depth clear's vertex (its z in buffer 0) with the colour clear's fragment.
- (id)fusedClearPipelineForColor:(MTLPixelFormat)colorFormat depth:(MTLPixelFormat)depthFormat stencil:(MTLPixelFormat)stencilFormat
                         samples:(NSUInteger)samples;
// On the card, before the next draw: a wait for the draws in flight, then the copies (none: the wait alone)
- (NSError *)gpuBarrier:(const RDNA4Copy *)copies count:(uint32_t)count;
- (NSError *)gpuBarrier:(const RDNA4Copy *)copies count:(uint32_t)count fresh:(BOOL)fresh;   // fresh: the caches invalidated before the copies
- (NSError *)gpuBarrier:(const RDNA4Copy *)copies count:(uint32_t)count fresh:(BOOL)fresh flushAfter:(BOOL)flushAfter;
// The same, every copy's source in memory of the CPU's (an upload): its DMA reads the source past the L2, so no L2 line of what the CPU
// wrote can be stale, and the L2's lines of the destinations stay.
- (NSError *)gpuBarrier:(const RDNA4Copy *)copies count:(uint32_t)count fresh:(BOOL)fresh flushAfter:(BOOL)flushAfter uploads:(BOOL)uploads;
// A kernel on the gfx ring behind the draws before it, not waited for (GL apps, or RDNA4_RINGDISPATCH=1)
- (BOOL)canDispatchOnRing:(const rdna4_program_t *)k;
- (BOOL)canDispatchOnRing:(const rdna4_program_t *)k privateBytes:(uint32_t)privateBytes;
// Rows copied by the bundle's rdna4_copy_plane on the gfx ring (16-byte aligned addresses and pitches); NO when that is not possible
- (BOOL)copyRowsByKernel:(uint64_t)from pitch:(uint64_t)fromPitch to:(uint64_t)to pitch:(uint64_t)toPitch rowBytes:(uint64_t)rowBytes
                    rows:(NSUInteger)rows error:(NSError **)why;
- (NSError *)dispatchOnRing:(const rdna4_program_t *)k groups:(const uint32_t[3])groups size:(const uint32_t[3])size args:(const uint8_t *)args length:(uint32_t)argsLength
                     indices:(RDNA4IndexJob)job;
- (NSError *)dispatchOnRing:(const rdna4_program_t *)k groups:(const uint32_t[3])groups size:(const uint32_t[3])size args:(const uint8_t *)args length:(uint32_t)argsLength
                     indices:(RDNA4IndexJob)job privateBytes:(uint32_t)privateBytes;
- (NSError *)dispatchOnRing:(const rdna4_program_t *)k groups:(const uint32_t[3])groups size:(const uint32_t[3])size args:(const uint8_t *)args length:(uint32_t)argsLength
                     indices:(RDNA4IndexJob)job privateBytes:(uint32_t)privateBytes concurrent:(BOOL)concurrent vramOnly:(BOOL)vramOnly;
- (NSError *)flushConcurrentCompute;
- (BOOL)indicesOnCpu:(RDNA4MTLComputePipeline *)k job:(const RDNA4IndexJob &)j;
- (NSError *)learnIndices:(RDNA4MTLComputePipeline *)k job:(const RDNA4IndexJob &)j;
@end

static NSError *submitVramUploadCopies(RDNA4MTLDevice *device, const std::vector<RDNA4Copy> &copies)
{
	if (copies.empty())
		return nil;
	size_t idx = 0;
	while (idx < copies.size()) {
		uint32_t batchCount = 0;
		uint64_t batchBytes = 0;
		uint32_t batchPackets = 0;
		while (idx + batchCount < copies.size() && batchCount < 32) {
			const uint64_t cBytes = copies[idx + batchCount].bytes;
			const uint32_t cPackets = (uint32_t)((cBytes + (1ull << 25) - 1) >> 25) ?: 1;
			if (batchCount && (batchBytes + cBytes > (512ull << 20) || batchPackets + cPackets > 96))
				break;
			batchBytes += cBytes;
			batchPackets += cPackets;
			batchCount++;
		}
		NSError *why = [device gpuBarrier:&copies[idx] count:batchCount fresh:YES flushAfter:NO uploads:YES];
		if (why)
			return why;
		idx += batchCount;
	}
	return nil;
}

static NSError *copyRowsOnCard(RDNA4MTLDevice *device, uint64_t from, uint64_t fromPitch, uint64_t to, uint64_t toPitch, uint64_t rowBytes,
                               NSUInteger rows)
{
	enum { kBatch = (RDNA4_TRIRUN_PAGE / 4 - 64) / 7 };   // (what a barrier's IB page holds: 7 dwords a copy, room for its idle barrier)
	RDNA4Copy copies[kBatch];
	NSError *why = nil;

	// By a kernel where it can: the CP's DMA read a video plane from host memory at 1 to 3.5 GB/s, a 4K 10-bit wallpaper's 17 MB luma plane
	// in 5 to 17 ms of the card's time for every frame, half of what WindowServer had of the card while it played (2026-12-02).
	if ([device copyRowsByKernel:from pitch:fromPitch to:to pitch:toPitch rowBytes:rowBytes rows:rows error:&why])
		return why;

	// Rows as far apart on both sides (a video plane and its copy): one span, the gaps between rows with it. A copy a row of a 3840x2160
	// picture's 3240 rows held VideoToolbox's pixel transfer behind the gfx ring (2026-12-02).
	if (fromPitch == toPitch && rows) {
		const RDNA4Copy span = { from, to, (rows - 1) * fromPitch + rowBytes };

		return [device gpuBarrier:&span count:1];
	}

	for (NSUInteger y = 0; y < rows && !why; y += kBatch) {
		const uint32_t n = (uint32_t)MIN((NSUInteger)kBatch, rows - y);

		for (uint32_t i = 0; i < n; i++)
			copies[i] = (RDNA4Copy){ from + (y + i) * fromPitch, to + (y + i) * toPitch, rowBytes };

		why = [device gpuBarrier:copies count:n];
	}

	return why;
}

// Whether the card is done with a resource, as Apple's GL-on-Metal renderer asks (-isComplete, -isWriteComplete, -waitUntilComplete,
// 2026-11-21): command buffers run in order on the device's work queue, each until its work is done, so the work queue drained is every
// earlier use done. ponytail: waits for all of the device's work, not this resource's.
static void deviceIdle(RDNA4MTLDevice *device)
{
	if (dispatch_queue_t work = [device work]) {
		dispatch_sync(work, ^{});
		if (dispatch_queue_t finishing = [device finishing])   // (a GL app's command buffers end there: finishAfterDraws)
			dispatch_sync(finishing, ^{});
	}
}


@implementation RDNA4Held {
	RDNA4MTLDevice *_device;
	RDNA4MTLBuffer *_host;   // the surface's import (its GPU address: what is copied from and into)
	IOSurfaceRef _surface;   // (the import holds it)
	rdna4_buffer_t _vram;
	uint64_t _bytes, _dirty[kWrittenRanges][2];   // bytes drawn in VRAM since the last write-back
	uint32_t _dirtyCount;
	uint64_t _owed[kWrittenRanges][2];   // of them, those owed (owe) and not written back yet
	uint32_t _owedCount;
	uint32_t _seed;
	std::atomic<bool> _valid;
	BOOL _presented;   // the kext presents the surface's frames from _vram (rdna4_present_source; an app's: shares them, rdna4_share_source)
	uint32_t _presentedSeed;
	BOOL _scanoutName; // IOSurfaceName == "CoreDisplay Scanout" (staging scanout buffers not registered as kext scanout sources)
}

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device surface:(IOSurfaceRef)surface host:(RDNA4MTLBuffer *)host
{
	if (!(self = [super init]))
		return nil;
	_bytes = (host.length + 255) & ~255ull;
	const kern_return_t kr = allocVram(device, _bytes, &_vram, NO);
	if (kr) {
		rdna4Error([NSString stringWithFormat:@"%llu bytes of VRAM for IOSurface %u", _bytes, IOSurfaceGetID(surface)], kr);
		return nil;
	}
	_device = device, _host = host, _surface = surface;
	id name = CFBridgingRelease(IOSurfaceCopyValue(surface, CFSTR("IOSurfaceName")));
	_scanoutName = [name isKindOfClass:[NSString class]] && [(NSString *)name isEqualToString:@"CoreDisplay Scanout"];
	return self;
}

- (void)dealloc
{
	if (!_device)   // (its VRAM was refused: init gave up; freed with no device, WindowServer crashed, 2026-12-06)
		return;
	[self present:NO];
	rdna4_free(_device.gpu, &_vram);
}

- (RDNA4MTLDevice *)device { return _device; }
- (uint64_t)bytes { return _bytes; }
- (uint64_t)gpu { return _vram.gpu; }
- (uint32_t)surfaceID { return IOSurfaceGetID(_surface); }
- (IOSurfaceRef)surface { return _surface; }
- (BOOL)presented { return _presented; }
- (BOOL)scanoutName { return _scanoutName; }

// The kext presents the surface's frames from the VRAM copy, or from the surface's memory again.
- (void)present:(BOOL)on
{
	@synchronized(self) {
		if (on == _presented && (!on || _presentedSeed == _seed))
			return;
		// an app's drawable: shared for WindowServer to read, at the seed it was filled at (heldOn: WindowServer's own frames, shown by the kext)
		const kern_return_t kr = heldOn() ? rdna4_present_source(_device.gpu, IOSurfaceGetID(_surface), on ? &_vram : NULL)
		                                  : rdna4_share_source(_device.gpu, IOSurfaceGetID(_surface), on ? &_vram : NULL, _host.runtimeBuffer, _seed);
		_presented = on && !kr;
		_presentedSeed = _seed;
		if (!heldOn())
			RTRACE(16, @"IOSurface %u %s for WindowServer at seed %u: 0x%x", IOSurfaceGetID(_surface), on ? "shared" : "no longer shared",
			       _seed, kr);
		if (kr && on)
			RTRACE(4, @"IOSurface %u not presented from VRAM (0x%x)", IOSurfaceGetID(_surface), kr);
	}
}

// ponytail: what the card drew and is not written back yet is lost when the CPU writes the surface outside a step of the device's
// (a step writes it back first); WindowServer does not write its frames with the CPU.
- (void)cpuTouched
{
	_valid = false;
	[self present:NO];
	readCopyInvalidateSurface(IOSurfaceGetID(_surface));
}

- (NSError *)sync
{
	const uint32_t seed = IOSurfaceGetSeed(_surface);
	if (_valid && seed == _seed)
		return nil;
	_dirtyCount = 0;   // (the surface is what counts now)
	const RDNA4Copy in = { _host.gpuAddress, _vram.gpu, _host.length & ~3ull };
	NSError *why = [_device gpuBarrier:&in count:1];
	if (!why) {
		_valid = true, _seed = seed;
		statAdd(kStatHeldIn, in.bytes);
		readCopyInvalidateSurface(IOSurfaceGetID(_surface));
		[self present:YES];
	}
	return why;
}

- (void)dirty:(uint64_t)lo to:(uint64_t)hi
{
	hi = MIN((hi + 3) & ~3ull, _host.length & ~3ull);
	if ((lo & ~3ull) < hi)
		rangesAdd(_dirty, &_dirtyCount, lo & ~3ull, hi);
}

- (BOOL)drawn { return _valid && (_dirtyCount || _owedCount); }

- (void)owe
{
	for (uint32_t i = 0; _valid && i < _dirtyCount; i++)
		rangesAdd(_owed, &_owedCount, _dirty[i][0], _dirty[i][1]);

	_dirtyCount = 0;
}

- (uint64_t)writeBackOwed:(uint64_t)budget error:(NSError **)why
{
	RDNA4Copy out[kWrittenRanges];
	uint64_t bytes = 0;
	uint32_t n = 0;

	if (!_valid)   // the CPU wrote the surface since: it counts
		_owedCount = 0;

	while (_owedCount && bytes < budget) {
		const uint64_t lo = _owed[0][0], hi = MIN(_owed[0][1], lo + ((budget - bytes + 3) & ~3ull));

		out[n++] = (RDNA4Copy){ _vram.gpu + lo, _host.gpuAddress + lo, hi - lo };
		bytes += hi - lo;
		statAdd(kStatHeldOut, hi - lo);

		if (hi < _owed[0][1]) {
			_owed[0][0] = hi;
			break;
		}

		memmove(_owed[0], _owed[1], (--_owedCount) * sizeof _owed[0]);
	}

	if (n)
		*why = [_device gpuBarrier:out count:n];

	return bytes;
}

- (BOOL)writeBack:(NSError **)why
{
	[self owe];

	const uint32_t n = _valid ? _owedCount : 0;   // nothing drawn, or the CPU wrote the surface since: it counts
	_owedCount = 0;
	if (!n)
		return NO;
	RDNA4Copy out[kWrittenRanges];
	for (uint32_t i = 0; i < n; i++) {
		out[i] = (RDNA4Copy){ _vram.gpu + _owed[i][0], _host.gpuAddress + _owed[i][0], _owed[i][1] - _owed[i][0] };
		statAdd(kStatHeldOut, out[i].bytes);
	}
	*why = [_device gpuBarrier:out count:n];
	return YES;
}
@end

// An app's IOSurfaces drawn by the card, their seeds moved (a lock and an unlock) once the draws are on the ring, before the command buffer
// is scheduled and the app hands them to WindowServer: as a CPU writer's do. WindowServer copies a surface it cannot sample in place only
// when its seed moved (sharedShadow): a dragged window's 11.5 MB were copied for each display at every frame, 2.5 ms of the card's
// (2026-12-01). Not in WindowServer: its held surfaces would be filled again from their memory (RDNA4Held sync).
static void surfacesWritten(NSSet *surfaces)
{
	if (isWindowServer())
		return;

	for (id s in surfaces) {
		IOSurfaceLock((__bridge IOSurfaceRef)s, 0, NULL);
		IOSurfaceUnlock((__bridge IOSurfaceRef)s, 0, NULL);
	}

	if (const char *size = diagEnv("RDNA4_SURFSEQ"))   // (diagnostic) when an app hands over a surface of that height (bench/phase.sh)
		for (id s in surfaces)
			if (!atoi(size) || IOSurfaceGetHeight((__bridge IOSurfaceRef)s) == (size_t)atoi(size))   // (0: every one)
				RLOG(@"RDNA4MTL surfflush: %llu %u %zux%zu", nowUs(), IOSurfaceGetID((__bridge IOSurfaceRef)s),
				     IOSurfaceGetWidth((__bridge IOSurfaceRef)s), IOSurfaceGetHeight((__bridge IOSurfaceRef)s));
}

@implementation RDNA4Shared {
	RDNA4MTLDevice *_device;
	IOSurfaceRef _surface;
	uint32_t _sid, _seed;
	uint64_t _bytes, _token, _checkedUs;
	rdna4_buffer_t _map;
	os_unfair_lock _lock;
}

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device surface:(IOSurfaceRef)surface bytes:(uint64_t)bytes
{
	if (!(self = [super init]))
		return nil;
	_device = device, _surface = surface, _sid = IOSurfaceGetID(surface), _bytes = bytes;
	CFRetain(surface);
	_lock = OS_UNFAIR_LOCK_INIT;
	return self;
}

// The mapping freed once whatever was recorded with its address has run (a command buffer lasts far less than 2 s).
- (void)drop
{
	if (!_map.handle)
		return;
	const rdna4_buffer_t old = _map;
	RDNA4MTLDevice *device = _device;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		rdna4_free(device.gpu, &old);
	});
	_map = (rdna4_buffer_t){};
	_token = 0;
}

- (void)dealloc
{
	[self drop];
	CFRelease(_surface);
}

- (uint64_t)gpu
{
	const uint32_t seed = IOSurfaceGetSeed(_surface);
	const uint64_t now = nowUs();
	os_unfair_lock_lock(&_lock);
	if (seed == _seed && now - _checkedUs < 50000) {
		const uint64_t gpu = _map.gpu;
		os_unfair_lock_unlock(&_lock);
		return gpu;
	}
	_checkedUs = now;
	if (_map.handle && (seed != _seed || rdna4_source_token(_device.gpu, _sid, seed) != _token))
		[self drop];   // no longer the app's current copy: the surface's memory, or the copy it shares now
	if (!_map.handle) {
		rdna4_buffer_t m = {};
		uint64_t token = 0;
		const kern_return_t kr = _device.gpu ? rdna4_map_source(_device.gpu, _sid, seed, &m, &token) : kIOReturnNotOpen;
		if (!kr) {
			if (m.bytes >= _bytes)
				_map = m, _token = token;
			else
				rdna4_free(_device.gpu, &m);
		}
		if (!kr || kr != kIOReturnNotFound)
			RTRACE(32, @"IOSurface %u (seed %u): an app's VRAM copy %s (0x%x, %llu bytes for %llu)", _sid, seed, _map.handle ? "mapped" : "NOT mapped",
			       kr, m.bytes, _bytes);
	}
	_seed = seed;
	const uint64_t gpu = _map.gpu;
	os_unfair_lock_unlock(&_lock);
	return gpu;
}
@end

// One a surface (weak: while a texture holds it).
static RDNA4Shared *sharedFor(IOSurfaceRef surface, RDNA4MTLDevice *device, uint64_t bytes)
{
	static NSMapTable<NSNumber *, RDNA4Shared *> *alive;
	NSNumber *key = @(IOSurfaceGetID(surface));
	@synchronized([RDNA4Shared class]) {
		alive = alive ?: [NSMapTable strongToWeakObjectsMapTable];
		RDNA4Shared *s = [alive objectForKey:key];
		if (!s && (s = [[RDNA4Shared alloc] initWithDevice:device surface:surface bytes:bytes]))
			[alive setObject:s forKey:key];
		return s;
	}
}

// The kext's answer to the info call (RDNA4_FLAG_HELD, RDNA4_FLAG_APPHELD, RDNA4_FLAG_NATIVEHELD), 0 until the device has asked and from a
// kext that gives none.
static uint64_t gKextHeld;

// A held setting (`flag`: its bit): as the kext says if it gave an answer, a sandboxed app (an Electron app's GPU process) cannot read
// kern.bootargs. Else on unless the boot arguments have `off` ("rdna4-appheld=0"); if they cannot be read either, `unreadable`.
static BOOL heldSetting(uint64_t flag, const char *off, BOOL unreadable)
{
	if (gKextHeld & RDNA4_FLAG_HELD)
		return (gKextHeld & flag) != 0;
	char args[1024] = {};
	size_t n = sizeof args - 1;
	return sysctlbyname("kern.bootargs", args, &n, NULL, 0) ? unreadable : strstr(args, off) == NULL;
}

// rdna4-nativeheld: on unless the boot arguments say rdna4-nativeheld=0 (the driver's default since 2026-11-21, src/trial.cpp), and in
// WindowServer only: the kext presents its frames from VRAM, while an app's drawables are read by WindowServer from the surfaces'
// memory. Held in iTerm2, its frames reached the surface only at the idle or once-a-second write-back: the end of the text vanished
// and came back as it typed (2026-11-21).
static BOOL heldOn(void)
{
	static int on = -1;
	if (on < 0)
		on = !strcmp(getprogname(), "WindowServer") && heldSetting(RDNA4_FLAG_NATIVEHELD, "rdna4-nativeheld=0", YES);
	return on;
}

// The surface's held copy (`make`: made if there is none). Kept with LRU/TTL bounds in gHeldKept, and
// as long as a texture uses it: one copy a surface.
static NSMapTable<NSNumber *, RDNA4Held *> *gHeldAlive;   // weak: while a texture or `gHeldKept` holds it (@synchronized RDNA4Held)
static NSMutableDictionary<NSNumber *, NSArray *> *gHeldKept;   // (@synchronized RDNA4Held) ID -> {held, last asked for (s)}
static uint64_t gHeldKeptBytes;                                 // (@synchronized RDNA4Held) sum of h.bytes in gHeldKept

// An app's CAMetalLayer drawables kept in VRAM (holdAsDrawable): drawn there and read there by WindowServer (RDNA4Shared), written back into
// the surfaces' memory at the idle write-back and each second for anyone reading that. On unless the boot arguments say rdna4-appheld=0
// or rdna4-nativeheld=0 (WindowServer then reads only the surfaces' memory, which the write-back reaches late: flicker, late text), or
// the environment RDNA4_APPHELD=0. Not in WindowServer (heldOn: its own frames). If neither the kext nor the boot arguments can be had
// (an older kext in a sandboxed app), off: a wrong "on" shows as flicker, a wrong "off" only costs the faster path.
static BOOL appHeld(void)
{
	static int on = -1;
	if (on < 0) {
		const char *env = getenv("RDNA4_APPHELD");
		on = strcmp(getprogname(), "WindowServer") && !(env && !strcmp(env, "0")) &&
		     heldSetting(RDNA4_FLAG_APPHELD, "rdna4-appheld=0", NO) && heldSetting(RDNA4_FLAG_NATIVEHELD, "rdna4-nativeheld=0", NO);
	}
	return on;
}

// (@synchronized RDNA4Held) Evict expired/over-cap entries from gHeldKept into `evicted`, without running write-backs under lock.
static void heldTrimLocked(CFAbsoluteTime now, NSMutableArray<RDNA4Held *> *evicted, NSNumber *keepKey)
{
	if (!gHeldKept.count)
		return;
	const BOOL ws = heldOn();
	const uint64_t maxBytes = ws ? (768ull << 20) : (512ull << 20);
	const NSUInteger maxCount = ws ? 64 : 48;
	const double ttl = ws ? 8.0 : 5.0;

	for (NSNumber *k in gHeldKept.allKeys) {
		if (keepKey && [k isEqualToNumber:keepKey])
			continue;
		NSArray *entry = gHeldKept[k];
		if (now - [entry[1] doubleValue] > ttl) {
			RDNA4Held *h = entry[0];
			gHeldKeptBytes = gHeldKeptBytes >= h.bytes ? gHeldKeptBytes - h.bytes : 0;
			[evicted addObject:h];
			[gHeldKept removeObjectForKey:k];
		}
	}

	while (gHeldKept.count > maxCount || gHeldKeptBytes > maxBytes) {
		NSNumber *oldestKey = nil;
		double oldestTime = HUGE_VAL;
		for (NSNumber *k in gHeldKept) {
			if (keepKey && [k isEqualToNumber:keepKey])
				continue;
			const double t = [gHeldKept[k][1] doubleValue];
			if (t < oldestTime) {
				oldestTime = t;
				oldestKey = k;
			}
		}
		if (!oldestKey)
			break;
		RDNA4Held *h = gHeldKept[oldestKey][0];
		gHeldKeptBytes = gHeldKeptBytes >= h.bytes ? gHeldKeptBytes - h.bytes : 0;
		[evicted addObject:h];
		[gHeldKept removeObjectForKey:oldestKey];
	}
}

static NSArray<RDNA4Held *> *heldDrainKept(void)
{
	NSMutableArray<RDNA4Held *> *evicted = [NSMutableArray array];
	@synchronized([RDNA4Held class]) {
		for (NSNumber *k in gHeldKept)
			[evicted addObject:gHeldKept[k][0]];
		[gHeldKept removeAllObjects];
		gHeldKeptBytes = 0;
	}
	return evicted;
}

// MUST always be called OUTSIDE @synchronized([RDNA4Held class]).
static void heldEvict(NSArray<RDNA4Held *> *evicted, BOOL sync)
{
	for (RDNA4Held *h in evicted) {
		if (!h.drawn)
			continue;
		RDNA4MTLDevice *device = h.device;
		if (sync || dispatch_get_specific(&kWorkQueueKey)) {
			heldReadBack(h, device);
		} else if (dispatch_queue_t work = device.work) {
			dispatch_async(work, ^{
				NSError *why = nil;
				if ([h writeBack:&why] && !why)
					(void)([device gpuBarrier:NULL count:0] ?: [device drainGfx]);
			});
		}
	}
}

static RDNA4Held *heldFor(IOSurfaceRef surface, BOOL make, RDNA4MTLDevice *device, RDNA4MTLBuffer *host)
{
	if (!heldOn() && !appHeld())
		return nil;
	static CFAbsoluteTime swept;
	const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
	NSNumber *key = @(IOSurfaceGetID(surface));
	NSMutableArray<RDNA4Held *> *evicted = [NSMutableArray array];
	RDNA4Held *h = nil;
	@synchronized([RDNA4Held class]) {
		gHeldAlive = gHeldAlive ?: [NSMapTable strongToWeakObjectsMapTable];
		gHeldKept = gHeldKept ?: [NSMutableDictionary dictionary];
		if (now - swept > 1) {
			swept = now;
			heldTrimLocked(now, evicted, key);
		}
		h = [gHeldAlive objectForKey:key];
		if (h) {
			if (!gHeldKept[key])
				gHeldKeptBytes += h.bytes;
			gHeldKept[key] = @[ h, @(now) ];
			heldTrimLocked(now, evicted, key);
		}
	}
	if (evicted.count) {
		heldEvict(evicted, NO);
		[evicted removeAllObjects];
	}
	if (h || !make || !host)
		return h;

	RDNA4Held *made = [[RDNA4Held alloc] initWithDevice:device surface:surface host:host];
	if (!made)
		return nil;

	@synchronized([RDNA4Held class]) {
		gHeldAlive = gHeldAlive ?: [NSMapTable strongToWeakObjectsMapTable];
		gHeldKept = gHeldKept ?: [NSMutableDictionary dictionary];
		h = [gHeldAlive objectForKey:key];
		if (!h) {
			h = made;
			[gHeldAlive setObject:h forKey:key];
		}
		if (!gHeldKept[key])
			gHeldKeptBytes += h.bytes;
		gHeldKept[key] = @[ h, @(now) ];
		heldTrimLocked(now, evicted, key);
	}
	if (evicted.count)
		heldEvict(evicted, NO);
	return h;
}

// (work queue) What the card drew into every held surface written back into it, waited for: the frames are presented from VRAM, and the
// surfaces' memory (what other processes and the CPU read) kept current when WindowServer goes idle and at least each second.
// `shownToo` NO: only those another process may read at once (heldReadElsewhere: a screenshot's surface).
// The held surfaces another process may read as soon as a command buffer ends: those no display shows from VRAM
// (debug.rdna4_pvscanoutsids). Those WindowServer samples itself count too: a screenshot reads the menu bar's, the Dock's and the
// windows' surfaces, and left out as a frame's intermediates they came out empty or black (Tahoe, 2026-12-02).
// On Tahoe, WindowServer also keeps 3840x2160 staging surfaces named "CoreDisplay Scanout" that are not in pvscanoutsids; writing
// them back after every command buffer moved up to 30 GB / 5 s over PCIe and stalled commitAndWaitUntilSubmitted ~2.1 s / 5 s while
// dragging windows (2026-12-08). Capture targets ("SL.<pid>:CaptureSurface") and window/layer backing surfaces ("flattened-surface")
// have distinct names and are still written back before scheduledNow. Leave RDNA4_SCANOUT_HELD=0 to include them again.
// Only WindowServer's surfaces are shown from VRAM: an app does not ask the kext (two sysctls a command buffer, a quarter of Mixxx's
// work queue, 2026-12-01).
static NSArray<RDNA4Held *> *heldReadElsewhere(void)
{
	static const BOOL skipScanoutName = !(getenv("RDNA4_SCANOUT_HELD") && !strcmp(getenv("RDNA4_SCANOUT_HELD"), "0"));
	NSArray<RDNA4Held *> *all;
	@synchronized([RDNA4Held class]) {
		all = gHeldAlive.objectEnumerator.allObjects;
	}
	uint32_t shown[256];   // (as many as the kext keeps: kPresentSources)
	size_t len = 0;
	BOOL checked = NO;
	NSMutableArray<RDNA4Held *> *out = [NSMutableArray array];
	for (RDNA4Held *h in all) {
		if (heldOn() && skipScanoutName && h.scanoutName)
			continue;
		if (!checked) {
			checked = YES;
			len = sizeof shown;
			if (!isWindowServer() || sysctlbyname("debug.rdna4_pvscanoutsids", shown, &len, NULL, 0))
				len = 0;   // (none shown, or an older kext: none known shown)
		}
		BOOL skip = NO;
		for (size_t i = 0; !skip && i < len / 4; i++)
			skip = shown[i] == h.surfaceID;
		if (!skip)
			[out addObject:h];
	}
	return out;
}

// (work queue) Whether a command buffer's end has a held surface to write back (heldWriteBackAll, `shownToo` NO). The kext is asked only
// when one is drawn that may be read elsewhere: the end of every command buffer asks.
static BOOL heldDrawnElsewhere(void)
{
	BOOL drawn = NO;

	@synchronized([RDNA4Held class]) {
		for (RDNA4Held *h in gHeldAlive.objectEnumerator)
			drawn |= h.drawn;
	}

	if (!drawn)
		return NO;

	for (RDNA4Held *h in heldReadElsewhere())
		if (h.drawn)
			return YES;
	return NO;
}

static NSError *heldWriteBackAll(RDNA4MTLDevice *device, BOOL shownToo = YES)
{
	NSArray<RDNA4Held *> *all;
	if (shownToo) {
		@synchronized([RDNA4Held class]) {
			all = gHeldAlive.objectEnumerator.allObjects;
		}
	} else {
		all = heldReadElsewhere();
	}
	NSError *why = nil;
	NSMutableArray<RDNA4Held *> *wroteBack = nil;
	for (RDNA4Held *h in all)
		if (!why && [h writeBack:&why])
			[wroteBack ?: (wroteBack = [NSMutableArray array]) addObject:h];
	if (wroteBack.count && !why)
		why = [device gpuBarrier:NULL count:0];   // the L2 written back (RELEASE_MEM) after the copies
	NSError *err = why ?: wroteBack.count ? [device drainGfx] : nil;
	if (!err)
		for (RDNA4Held *h in wroteBack)
			bumpPlanarSurfaceSeed(h.surface);
	return err;
}

// What the card drew into `held` written back into its surface, waited for (a CPU read of it next).
static void heldReadBack(RDNA4Held *held, RDNA4MTLDevice *device)
{
	void (^back)(void) = ^{
		NSError *why = nil;
		if ([held writeBack:&why] && !why)
			(void)([device gpuBarrier:NULL count:0] ?: [device drainGfx]);
	};
	if (dispatch_get_specific(&kWorkQueueKey))   // (a step on the work queue: run there already)
		back();
	else if (dispatch_queue_t work = device.work)
		dispatch_sync(work, back);
}

static NSArray<RDNA4ReadCopy *> *readCopyDrainKept(void)
{
	NSMutableArray<RDNA4ReadCopy *> *evicted = [NSMutableArray array];
	@synchronized([RDNA4MTLTexture class]) {
		for (NSNumber *k in gReadCopyKept)
			[evicted addObject:gReadCopyKept[k][0]];
		[gReadCopyKept removeAllObjects];
		gReadCopyKeptBytes = 0;
	}
	return evicted;
}

// Drain GPU work before releasing evicted readCopy VRAM so in-flight draws cannot read freed backing.
static void readCopyEvict(NSArray<RDNA4ReadCopy *> *evicted, BOOL sync)
{
	if (!evicted.count)
		return;
	NSMutableSet<RDNA4MTLDevice *> *devices = [NSMutableSet set];
	for (RDNA4ReadCopy *rc in evicted)
		if (RDNA4MTLDevice *device = rc->_device)
			[devices addObject:device];
	for (RDNA4MTLDevice *device in devices) {
		if (sync || dispatch_get_specific(&kWorkQueueKey)) {
			(void)[device drainGfx];
		} else if (dispatch_queue_t work = device.work) {
			NSArray<RDNA4ReadCopy *> *keep = evicted;
			dispatch_async(work, ^{
				(void)[device drainGfx];
				(void)keep.count;
			});
		}
	}
}

// (work queue) What the held surfaces owe written back, up to `budget` bytes, not waited for.
static void heldWriteBackOwed(RDNA4MTLDevice *device, uint64_t budget)
{
	NSArray<RDNA4Held *> *all;
	@synchronized([RDNA4Held class]) {
		all = gHeldAlive.objectEnumerator.allObjects;
	}
	NSError *why = nil;
	uint64_t done = 0;

	for (RDNA4Held *h in all)
		if (!why && done < budget)
			done += [h writeBackOwed:budget - done error:&why];

	if (done && !why)
		(void)[device gpuBarrier:NULL count:0];   // the L2 written back (RELEASE_MEM) after the copies
}

// (work queue, after each command buffer) The held surfaces written back 100 ms after the last command buffer. In an animation that never
// stops, what they were drawn by each second is owed and written back 2 MB a command buffer (0.2 ms on the card): at once, a 4K display's
// frames were 100 MB, a 9.6 ms copy each second that the frame behind waited for (Mixxx's waveforms jumped, 2026-12-01).
static void heldIdle(RDNA4MTLDevice *device)
{
	static constexpr uint64_t kOwedPerCommandBuffer = 2ull << 20;
	static uint64_t generation, lastBack;
	if (!heldOn() && !appHeld())
		return;
	const uint64_t now = nowUs(), mine = ++generation;
	// In WindowServer, each second only what another process may read is owed (heldReadElsewhere): a display's frames are shown from VRAM
	// and an intermediate is WindowServer's own. Owing them too, WindowServer wrote back about 100 MB a second while Mixxx played, 1.4 ms
	// on the card for each 2 MB, three quarters of its card time, ahead of every app's draws on the ring (2026-12-01). They are still
	// written back once WindowServer is idle. /var/tmp/RDNA4_OWEALL=1 owes them all (diagnostic). An app's drawables are read by
	// WindowServer in VRAM: written back once the app is idle.
	if (heldOn() && now - lastBack > 1000000) {
		static const BOOL oweAll = diagEnv("RDNA4_OWEALL") && atoi(diagEnv("RDNA4_OWEALL")) == 1;

		lastBack = now;

		for (RDNA4Held *h in oweAll ? nil : heldReadElsewhere())
			[h owe];

		@synchronized([RDNA4Held class]) {
			for (RDNA4Held *h in oweAll ? gHeldAlive.objectEnumerator : nil)
				[h owe];
		}
	}
	heldWriteBackOwed(device, kOwedPerCommandBuffer);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), device.work, ^{
		if (generation != mine)
			return;
		lastBack = nowUs();
		(void)heldWriteBackAll(device);
	});
}

@implementation RDNA4MTLRenderPipeline {
	RDNA4MTLDevice *_device;
	NSData *_blob[2];
	const uint32_t *_words[2];   // their bytes (vs, ps): NSData's -bytes retains and autoreleases the data, a draw on two threads
	uint32_t _cntl[16];
	rdna4_buffer_t _codeBuffer;
	uint32_t _blends[8][10], _attributeRecords[16][4];
	BOOL _broken;   // a shader did not translate: its draws are left out
	MTLPixelFormat _formats[8];
	uint32_t _textures[2], _posm[2];   // _posm: 0 or 1 + the attribute, the buffer
	uint32_t _scratchBytes;
}

- (uint32_t)texturesOf:(int)stage { return _textures[stage & 1]; }
- (BOOL)positionFrom:(uint32_t *)attribute matrix:(uint32_t *)buffer
{
	*attribute = _posm[0] - 1, *buffer = _posm[1];
	return _posm[0] != 0;
}

- (const uint32_t *)blendOf:(NSUInteger)k { return _blends[k & 7]; }
- (MTLPixelFormat)formatOf:(NSUInteger)k { return _formats[k & 7]; }
- (const uint32_t *)attributes { return &_attributeRecords[0][0]; }

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	if (!(self = [super init]))
		return nil;
	_device = device;
	NSError *why = [self build:descriptor];
	if (why && error)
		*error = why;
	return why ? nil : self;
}

// The bundle's own functions (rdna4.metal), loaded once a process.
static id<MTLLibrary> bundleLibrary(RDNA4MTLDevice *device)
{
	static id<MTLLibrary> library;
	static std::once_flag once;
	std::call_once(once, ^{
		NSString *path = [[NSBundle bundleForClass:[RDNA4MTLFunction class]] pathForResource:@"rdna4" ofType:@"metallib"];
		library = path ? [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:nil] : nil;
	});
	return library;
}

// The bundle's rdna4_no_fragment (rdna4.metal), once a process.
static id<MTLFunction> noFragmentFunction(RDNA4MTLDevice *device)
{
	static id<MTLFunction> function;
	static std::once_flag once;
	std::call_once(once, ^{
		function = [bundleLibrary(device) newFunctionWithName:@"rdna4_no_fragment"];
	});
	return function;
}

enum { kDrawClearBytes = 1 << 20 };   // a colour target from this size on is cleared by a draw even where the CP's fill could

// The pipeline of a clear by a draw (rdna4_clear_vertex, rdna4_clear_fragment<attachment>) into colour attachment `attachment` (0-3) of a
// target of `format` and `samples`, made once and kept; nil if it cannot be.
static id<MTLRenderPipelineState> clearPipeline(RDNA4MTLDevice *device, MTLPixelFormat format, NSUInteger samples, NSUInteger attachment)
{
	static NSMutableDictionary<NSString *, id<MTLRenderPipelineState>> *made;
	static std::mutex lock;
	if (attachment > 3)
		return nil;
	NSString *key = [NSString stringWithFormat:@"%lu %lu %lu", (unsigned long)format, (unsigned long)samples, (unsigned long)attachment];
	std::lock_guard<std::mutex> g(lock);
	if (!made)
		made = [NSMutableDictionary dictionary];
	if (id<MTLRenderPipelineState> p = made[key])
		return p;
	id<MTLLibrary> library = bundleLibrary(device);
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.vertexFunction = [library newFunctionWithName:@"rdna4_clear_vertex"];
	d.fragmentFunction = [library newFunctionWithName:[NSString stringWithFormat:@"rdna4_clear_fragment%lu", (unsigned long)attachment]];
	d.colorAttachments[attachment].pixelFormat = format;
	d.rasterSampleCount = MAX(samples, (NSUInteger)1);
	NSError *error = nil;
	id<MTLRenderPipelineState> p = d.vertexFunction && d.fragmentFunction ? [device newRenderPipelineStateWithDescriptor:d error:&error] : nil;
	if (!p)
		RLOG(@"RDNA4MTL: the clear pipeline for format %lu, %lu samples, attachment %lu: %@", (unsigned long)format, (unsigned long)samples,
		     (unsigned long)attachment, error.localizedDescription ?: @"no functions");
	else
		made[key] = p;
	return p;
}

// Integer colour formats (a float4 fragment output does not clear them): R8, R16, RG8, R32, RG16, RGBA8, RGB10A2, RG32, RGBA16, RGBA32 Uint/Sint.
static BOOL integerFormat(MTLPixelFormat f)
{
	switch (f) {
	case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint:
	case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint: case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint:
	case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGBA8Sint:
	case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA16Uint:
	case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint:
		return YES;
	default:
		return NO;
	}
}

- (NSError *)build:(MTLRenderPipelineDescriptor *)desc
{
	if (!_device.gfx)
		return rdna4Error(@"no gfx IBs: the kext's runtime client is not open (root only), or the boot has no client gfx IBs (rdna4-gfx=2)", 0);
	// no fragment function (a depth-only pass; MoltenVK's in vkQuake, refused before: the game stopped): one that writes nothing
	id<MTLFunction> fn[2] = { desc.vertexFunction, desc.fragmentFunction ?: noFragmentFunction(_device) };
	if (!fn[0] || !fn[1] || fn[0].device != _device || fn[1].device != _device)
		return rdna4Error([NSString stringWithFormat:@"a render pipeline needs a vertex and a fragment function of this device so far: %@ (%@, device %@) / %@ (%@, "
		                                             @"device %@)", fn[0].name, [(id)fn[0] class], [(id)fn[0].device class], fn[1].name,
		                                             [(id)fn[1] class], [(id)fn[1].device class]], 0);
	MTLRenderPipelineColorAttachmentDescriptor *a = desc.colorAttachments[0];
	_format = a.pixelFormat;
	_alphaToCoverage = desc.alphaToCoverageEnabled;
	if (!desc.fragmentFunction)
		_noKill = YES;
	_openGLClip = [desc respondsToSelector:@selector(openGLModeEnabled)] && ((BOOL (*)(id, SEL))objc_msgSend)(desc, @selector(openGLModeEnabled));
	const MTLPixelFormat zf = desc.depthAttachmentPixelFormat, sf = desc.stencilAttachmentPixelFormat;
	if ((zf != MTLPixelFormatInvalid && zf != MTLPixelFormatDepth32Float && zf != MTLPixelFormatDepth16Unorm && zf != MTLPixelFormatDepth32Float_Stencil8) ||
	    (sf != MTLPixelFormatInvalid && sf != MTLPixelFormatStencil8 && sf != MTLPixelFormatDepth32Float_Stencil8))
		return rdna4Error([NSString stringWithFormat:@"depth format %lu, stencil format %lu: Depth32Float, Depth16Unorm, Stencil8 and "
		                                             @"Depth32Float_Stencil8 only so far", (unsigned long)zf, (unsigned long)sf], 0);
	for (NSUInteger i = 0; i < 8; i++) {   // each attachment's format and blend state (a draw goes into one of them: the PV host's choice)
		MTLRenderPipelineColorAttachmentDescriptor *c = desc.colorAttachments[i];
		_formats[i] = c.pixelFormat;
		if (c.pixelFormat != MTLPixelFormatInvalid && !isTargetFormat(c.pixelFormat))
			return rdna4Error([NSString stringWithFormat:@"colour attachment %lu of format %lu: not a target format yet", (unsigned long)i,
			                                             (unsigned long)c.pixelFormat], 0);
		const uint32_t blend[10] = { (uint32_t)i, 0, (uint32_t)c.blendingEnabled, (uint32_t)c.sourceRGBBlendFactor,
			                         (uint32_t)c.destinationRGBBlendFactor, (uint32_t)c.rgbBlendOperation, (uint32_t)c.sourceAlphaBlendFactor,
			                         (uint32_t)c.destinationAlphaBlendFactor, (uint32_t)c.alphaBlendOperation, (uint32_t)c.writeMask };
		memcpy(_blends[i], blend, sizeof blend);
	}
	if (desc.rasterSampleCount != 1 && desc.rasterSampleCount != 2 && desc.rasterSampleCount != 4)
		return rdna4Error([NSString stringWithFormat:@"%lu samples: 1, 2 and 4 only so far", (unsigned long)desc.rasterSampleCount], 0);
	// the vertex descriptor as pvdraw.hpp readVertexDescriptor makes it from the PV wire: {offset, stride, buffer | kind << 8 | components << 12
	// | BGRA << 15 | step function << 16, step rate}; an attribute of a format not handled stays zero (the shader reads (0, 0, 0, 1))
	MTLVertexDescriptor *vd = desc.vertexDescriptor;
	for (NSUInteger i = 0; vd && i < 16; i++) {
		MTLVertexAttributeDescriptor *at = vd.attributes[i];
		if (at.format == MTLVertexFormatInvalid)
			continue;
		const uint32_t f = vertexFormat((uint32_t)at.format), buffer = (uint32_t)at.bufferIndex;
		if (!f || buffer >= 31) {
			RLOG(@"RDNA4MTL: vertex attribute %lu: format %lu of buffer %u not supported: read as 0", (unsigned long)i, (unsigned long)at.format, buffer);
			continue;
		}
		MTLVertexBufferLayoutDescriptor *l = vd.layouts[buffer];
		// as Metal has them: step function constant (0: every vertex reads the first element; GL-on-Metal's constant attributes, a
		// colour of one float4 that was read per vertex past its end and shaded kitty's window to black in one corner, 2026-11-21),
		// per vertex (1, the default) or per instance (2, rate 0: always the first)
		const uint32_t step = (uint32_t)l.stepFunction, rate = (uint32_t)l.stepRate;
		const uint32_t rec[4] = { (uint32_t)at.offset, (uint32_t)l.stride, buffer | (f & 15) << 8 | (f >> 4 & 7) << 12 | (f >> 7 & 1) << 15 | step << 16, rate };
		if (l.stride == NSUIntegerMax)   // MTLBufferLayoutStrideDynamic on macOS 14+
			_dynamicAttributes |= 1u << i;
		memcpy(_attributeRecords[i], rec, sizeof rec);
	}
	for (int k = 0; k < 2; k++) {
		uint32_t unused;
		NSData *blob = nil;
		_names = [NSString stringWithFormat:@"%@ / %@", fn[0].name, fn[1].name];
		NSArray *linked = (k ? desc.fragmentLinkedFunctions : desc.vertexLinkedFunctions).privateFunctions;
		NSData *stage = glStageData(desc, k);
		NSError *why = translateFunction(fn[k], linked, stage, &blob, &unused);
		if (why)   // once more: the helper may have been out of memory or busy
			why = translateFunction(fn[k], linked, stage, &blob, &unused);
		if (why) {
			// A pipeline whose draws are left out, not none: Core Animation aborts WindowServer when one fails to build (the session
			// logged out when TkfhBvcmXc_Iclr did not translate, 2026-11-20). Stand-in shaders (s_endpgm) keep the rest of the setup whole.
			RLOG(@"RDNA4MTL: %@: its draws are left out", _names);
			_broken = YES;
			const uint32_t stub[9] = { kRgfxMagic, (uint32_t)k + 1, 4, 0, 0, 0, 0, k ? 0x80000000u : 0, 0xbfb00000u };
			blob = [NSData dataWithBytes:stub length:sizeof stub];
		}
		_blob[k] = blob;
		_words[k] = (const uint32_t *)blob.bytes;
	}
	const uint32_t room[2] = { RDNA4_TRI_PS_OFFSET - 4 * RDNA4_TRI_SHADER_PAD, RDNA4_TRI_CODE_BYTES - RDNA4_TRI_PS_OFFSET - 4 * RDNA4_TRI_SHADER_PAD };
	for (int k = 0; k < 2; k++) {
		const uint32_t *h = (const uint32_t *)_blob[k].bytes;
		// Code too long for its slot: left out like a shader that did not translate, not an error, as Core Animation aborts WindowServer
		// when a pipeline fails to build (its Xgc fragment shader, 546520 bytes of code, 2026-12-06).
		if (_blob[k].length >= 4 * kHead && h[0] == kRgfxMagic && h[1] == (uint32_t)k + 1 && h[2] > room[k]) {
			RLOG(@"RDNA4MTL: %@: its draws are left out: the %s shader's %u bytes do not fit its slot of %u", _names, k ? "fragment" : "vertex",
			     h[2], room[k]);
			_broken = YES;
			const uint32_t stub[9] = { kRgfxMagic, (uint32_t)k + 1, 4, 0, 0, 0, 0, k ? 0x80000000u : 0, 0xbfb00000u };
			_blob[k] = [NSData dataWithBytes:stub length:sizeof stub];
			_words[k] = (const uint32_t *)_blob[k].bytes;
			h = _words[k];
		}
		if (_blob[k].length < 4 * kHead || h[0] != kRgfxMagic || h[1] != (uint32_t)k + 1 || h[2] > room[k] || (h[7] & 0xffff) > 16 ||
		    4ull * kHead + h[2] + 8ull * (h[7] & 0xffff) > _blob[k].length)
			return rdna4Error([NSString stringWithFormat:@"%@: not a %s shader that fits its slot", fn[k].name, k ? "fragment" : "vertex"], 0);
		// (several attachments: the PV host's choice; bit 17 writes memory, 18 dual source (vertex: picks its layer), 19 depth)
		if (h[7] & 0x7fff0000u & ~(k ? 0x7fff0000u : 0x00070000u))
			return rdna4Error([NSString stringWithFormat:@"%@: attributes 0x%x not supported yet", fn[k].name, h[7]], 0);
	}
	const uint32_t *vs = (const uint32_t *)_blob[0].bytes, *ps = (const uint32_t *)_blob[1].bytes;
	for (int k = 0; k < 2; k++) {   // the records after the values (TXRD, POSM)
		const uint32_t *h = (const uint32_t *)_blob[k].bytes, *rec = h + kHead + h[2] / 4 + 2 * (h[7] & 0xffff);
		const uint8_t *end = (const uint8_t *)h + _blob[k].length;
		const BOOL txrd = (const uint8_t *)(rec + 2) <= end && rec[0] == kTxrd;
		_textures[k] = txrd ? rec[1] : 0xffff;
		if (k && txrd && (size_t)(end - (const uint8_t *)rec) >= (3 + kMaxTextures / 32) * sizeof(*rec) && rec[2] == kTxwr)
			_fragmentWrites = rec + 3;
		if (!k && txrd && (const uint8_t *)(rec + 5) <= end && rec[2] == kPosm && rec[3] < 16 && rec[4] < kTableBuffers)
			_posm[0] = rec[3] + 1, _posm[1] = rec[4];
		// (a fragment shader's MRTS comes after its TXWR, when it has one)
		const uint32_t *mrts = rec + 2;
		if (k && txrd && (const uint8_t *)(mrts + 1) <= end && mrts[0] == kTxwr)
			mrts += 1 + kMaxTextures / 32;
		if (k && txrd && (const uint8_t *)(mrts + 2) <= end && mrts[0] == kMrts && mrts[1] > 1 && mrts[1] < 256 && !(mrts[1] & (mrts[1] + 1)))
			_mrtExports = mrts[1];
		const uint32_t *nkil = mrts;
		if (k && txrd && (const uint8_t *)(nkil + 2) <= end && nkil[0] == kMrts)
			nkil += 2;
		if (k && txrd && (const uint8_t *)(nkil + 2) <= end && nkil[0] == kNkil && nkil[1])
			_noKill = YES;

		const uint32_t *scrt = (const uint32_t *)end - 2;   // (the last record)

		if (txrd && scrt >= rec + 2 && scrt[0] == kScrt)
			_scratchBytes = MAX(_scratchBytes, scrt[1]);
	}
	// A fragment function whose colour LLVM left out entirely (Core Animation's TkfhBvcmA2Xh_IsrcM1 is s_endpgm alone) has no export, while its
	// header says it has a colour: drawn with a colour format the hardware waits for an export forever (WindowServer's gfx ring hung,
	// 2026-11-20). An export is a dword with bits 31-26 111110 (gfx12 VEXPORT); none in the code: drawn as a shader without a colour.
	_exportsNothing = YES;
	for (uint32_t i = 0; i < ps[2] / 4 && _exportsNothing; i++)
		_exportsNothing = (ps[kHead + i] >> 26) != 0x3e;
	_outs = vs[7] & 0xffff;
	_ins = ps[7] & 0xffff;
	// input k reads the vertex output with its name (SPI_PS_INPUT_CNTL_k OFFSET, FLAT_SHADE), as the PV host's runDraw
	const uint32_t *outTable = vs + kHead + vs[2] / 4, *inTable = ps + kHead + ps[2] / 4;
	for (uint32_t k = 0; k < _ins; k++) {
		const uint32_t *in = inTable + 2 * k;
		uint32_t slot = 0;
		if (in[1] & 2) {
			_cntl[k] = 1u << 17;   // PT_SPRITE_TEX
			_sprite = YES;
			continue;
		}
		while (slot < _outs && outTable[2 * slot] != in[0])
			slot++;

		// One the vertex function does not write reads (0, 0, 0, 0), as RADV and radeonsi give it (OFFSET 0x20, DEFAULT_VAL 0), not a
		// refused pipeline: SDL3's SDL_Solid_fragment declares a position its vertex function never writes and never reads it, and Steam's
		// GPU process, left without the pipeline, restarted in a loop (2026-12-15).
		if (slot == _outs) {
			RLOG(@"RDNA4MTL: fragment input %u is not written by %@: it reads zeros", k, fn[0].name);
			_cntl[k] = 0x20;
			continue;
		}

		_cntl[k] = slot | (in[1] & 1) << 10;
	}
	// The code: VS at +0, PS at +RDNA4_TRI_PS_OFFSET, s_code_end around them (the SQ's prefetch); the VS's attribute ring literals patched
	// (nggcol.s: ring VA low, VA high | swizzle | stride 16 bytes a value, ring bytes), as the PV host's ringLiteral.
	NSMutableData *image = [NSMutableData dataWithLength:RDNA4_TRI_CODE_BYTES];
	uint32_t *code = (uint32_t *)image.mutableBytes;
	for (uint32_t i = 0; i < RDNA4_TRI_CODE_BYTES / 4; i++)
		code[i] = 0xbf9f0000u;
	memcpy(code, vs + kHead, vs[2]);
	memcpy((uint8_t *)code + RDNA4_TRI_PS_OFFSET, ps + kHead, ps[2]);
	const uint64_t rings = _device.gfxRings;
	for (uint32_t i = 0; _outs && i < RDNA4_TRI_PS_OFFSET / 4; i++)
		code[i] = code[i] == 0xc01a0001u ? (uint32_t)rings
		        : code[i] == 0xc01a0002u ? (uint32_t)((rings >> 32) & 0xffff) | 0xc0000000u | 16u * _outs << 16
		        : code[i] == 0xc01a0003u ? (uint32_t)RDNA4_TRICOL(kColAttrRingBytes)
		                                 : code[i];
	kern_return_t kr = allocVram(_device, RDNA4_TRI_CODE_BYTES, &_codeBuffer, YES, NO);
	if (!kr)
		kr = rdna4_write(_device.gpu, &_codeBuffer, 0, code, RDNA4_TRI_CODE_BYTES);
	return kr ? rdna4Error(@"the shaders' code buffer", kr) : nil;
}

- (void)dealloc
{
	if (_codeBuffer.handle)
		rdna4_free(_device.gpu, &_codeBuffer);
}

- (BOOL)broken { return _broken; }
- (uint32_t)scratchBytes { return _scratchBytes; }
- (const uint32_t *)vs { return _words[0]; }
- (const uint32_t *)ps { return _words[1]; }
- (const uint32_t *)inputCntl { return _cntl; }
- (uint64_t)code { return _codeBuffer.gpu; }
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return nil; }

RDNA4_ANSWER_MISSING
@end

// ---- sampler and depth-stencil states

@interface RDNA4MTLSamplerState : NSObject <MTLSamplerState>
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLSamplerDescriptor *)d;
@property (readonly) const uint32_t *words;   // its S# (SQ_IMG_SAMP_WORD0-3)
@end

@implementation RDNA4MTLSamplerState {
	RDNA4MTLDevice *_device;
	uint32_t _s[4];
	uint64_t _handle;   // (gpuResourceID) its S#'s slot
}
@synthesize label;

// As the PV host's (src/pvgpu.cpp stageTextures): Metal's address modes as the hardware's CLAMP_*, the filters, unnormalised coordinates.
// ponytail: no anisotropy, LOD unclamped, border transparent black.
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLSamplerDescriptor *)d
{
	if (!(self = [super init]))
		return nil;
	static const uint32_t clamp[8] = { 2, 3, 0, 1, 6, 6, 2, 2 };   // edge, mirror-clamp-to-edge, repeat, mirror, zero, border
	_device = device;
	_s[0] = clamp[d.sAddressMode & 7] | clamp[d.tAddressMode & 7] << 3 | clamp[d.rAddressMode & 7] << 6 | (d.normalizedCoordinates ? 0 : 1u << 15) |
	        ((uint32_t)d.compareFunction & 7) << 12;   // DEPTH_COMPARE_FUNC: SQ_TEX_DEPTH_COMPARE has MTLCompareFunction's order (sample_compare)
	_s[1] = 0xfffu << 13;
	_s[2] = (uint32_t)(d.magFilter & 3) << 20 | (uint32_t)(d.minFilter & 3) << 22 | (uint32_t)(d.mipFilter & 3) << 26;
	_s[3] = 0;
	return self;
}

- (const uint32_t *)words { return _s; }
- (id<MTLDevice>)device { return _device; }
- (MTLResourceID)gpuResourceID
{
	@synchronized(self) {
		if (!_handle)
			_handle = [_device handle:0 words:_s count:4];
	}
	return (MTLResourceID){ ._impl = _handle };
}
- (void)dealloc { [_device freeHandle:_handle]; }

RDNA4_ANSWER_MISSING
@end

// An argument buffer's encoder (MoltenVK's descriptor sets: it makes them whatever tier we answer). Its layout is the shader's struct as Apple's
// compiler lays it out: the arguments in index order, a buffer, texture or sampler an 8-byte handle (gpuAddress, gpuResourceID: air2amdgpu reads
// them as such), constant data at its own size and alignment, arrays element after element.
@interface RDNA4MTLArgumentEncoder : NSObject <MTLArgumentEncoder>
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device arguments:(NSArray<MTLArgumentDescriptor *> *)arguments;
@end

@implementation RDNA4MTLArgumentEncoder {
	RDNA4MTLDevice *_device;
	std::vector<std::array<NSUInteger, 4>> _slots;   // index, count, offset, element size
	NSUInteger _length, _alignment;
	uint8_t *_at;   // the argument buffer's bytes at the encoded offset; nil: none set
}
@synthesize label;

static NSUInteger argumentSize(MTLDataType t)
{
	switch (t) {
	case MTLDataTypeChar: case MTLDataTypeUChar: case MTLDataTypeBool: return 1;
	case MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf: case MTLDataTypeChar2: case MTLDataTypeUChar2: return 2;
	case MTLDataTypeFloat: case MTLDataTypeInt: case MTLDataTypeUInt: case MTLDataTypeShort2: case MTLDataTypeUShort2: case MTLDataTypeHalf2:
	case MTLDataTypeChar4: case MTLDataTypeUChar4: return 4;
	case MTLDataTypeFloat2: case MTLDataTypeInt2: case MTLDataTypeUInt2: case MTLDataTypeShort4: case MTLDataTypeUShort4: case MTLDataTypeHalf4: return 8;
	case MTLDataTypeFloat3: case MTLDataTypeFloat4: case MTLDataTypeInt3: case MTLDataTypeInt4: case MTLDataTypeUInt3: case MTLDataTypeUInt4: return 16;
	default: return 8;   // a buffer, texture, sampler or other object: its handle
	}
}

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device arguments:(NSArray<MTLArgumentDescriptor *> *)arguments
{
	if (!(self = [super init]))
		return nil;
	_device = device;
	_alignment = 8;
	NSArray *sorted = [arguments sortedArrayUsingComparator:^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
		return [@(a.index) compare:@(b.index)];
	}];
	for (MTLArgumentDescriptor *a in sorted) {
		const NSUInteger size = argumentSize(a.dataType), align = MAX(size, a.constantBlockAlignment ?: 1), count = MAX(a.arrayLength, (NSUInteger)1);
		_length = (_length + align - 1) / align * align;
		_slots.push_back({ a.index, count, _length, size });
		_length += size * count;
		_alignment = MAX(_alignment, align);
	}
	_length = (_length + _alignment - 1) / _alignment * _alignment;
	return self;
}

- (id<MTLDevice>)device { return _device; }
- (NSUInteger)encodedLength { return _length; }
- (NSUInteger)alignment { return _alignment; }
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset { _at = buffer ? (uint8_t *)buffer.contents + offset : nil; }
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer startOffset:(NSUInteger)start arrayElement:(NSUInteger)element
{
	[self setArgumentBuffer:buffer offset:start + element * _length];
}

// Where argument `index` is in the buffer (an array's element by its own index), or nil.
- (uint8_t *)at:(NSUInteger)index
{
	for (const auto &s : _slots)
		if (_at && index >= s[0] && index < s[0] + s[1])
			return _at + s[2] + (index - s[0]) * s[3];
	return nil;
}
- (void)put:(uint64_t)handle at:(NSUInteger)index
{
	if (uint8_t *p = [self at:index])
		memcpy(p, &handle, 8);
}
- (void *)constantDataAtIndex:(NSUInteger)index { return [self at:index]; }
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { [self put:buffer ? buffer.gpuAddress + offset : 0 at:index]; }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++)
		[self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { [self put:texture ? texture.gpuResourceID._impl : 0 at:index]; }
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained[])textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++)
		[self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { [self put:sampler ? sampler.gpuResourceID._impl : 0 at:index]; }
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++)
		[self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index { return nil; }   // nested argument buffers: none so far

RDNA4_ANSWER_MISSING
@end

@interface RDNA4MTLDepthStencilState : NSObject <MTLDepthStencilState>
- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLDepthStencilDescriptor *)d;
@property (readonly) uint32_t compare;   // Metal's compare function: the hardware's ZFUNC
@property (readonly) BOOL write;
// The stencil test as the PV host's runDraw: DB_DEPTH_CONTROL's stencil part (STENCIL_ENABLE, BACKFACE_ENABLE, the front and back
// functions), DB_STENCIL_CONTROL (the operations), the read and write masks (front in 0-7, back in 8-15)
@property (readonly) uint32_t stencilDepthControl, stencilControl, readMask, writeMask;
@end

@implementation RDNA4MTLDepthStencilState {
	RDNA4MTLDevice *_device;
	BOOL _stencil;   // a face has a stencil descriptor
}
@synthesize label;
// (Apple's GL-on-Metal renderer asks these, 2026-11-21)
- (BOOL)readsDepth { return _compare != MTLCompareFunctionAlways || _write; }
- (BOOL)writesDepth { return _write; }
- (BOOL)readsStencil { return _stencil; }
- (BOOL)writesStencil { return _stencil && (_writeMask & 0xffff) != 0; }

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLDepthStencilDescriptor *)d
{
	if ((self = [super init])) {
		_device = device;
		_compare = (uint32_t)d.depthCompareFunction & 7;
		_write = d.depthWriteEnabled;
		// Metal's keep, zero, replace, increment clamp, decrement clamp, invert, increment wrap, decrement wrap: STENCIL_KEEP, ZERO,
		// REPLACE_TEST, ADD_CLAMP, SUB_CLAMP, INVERT, ADD_WRAP, SUB_WRAP; its compare functions the hardware's. A face without a
		// descriptor: always passes, keeps.
		static const uint8_t kOp[8] = { 0, 1, 3, 5, 6, 7, 8, 9 };
		MTLStencilDescriptor *face[2] = { d.frontFaceStencil, d.backFaceStencil };
		_stencil = face[0] || face[1];
		uint32_t fn[2], ops[2], rm[2], wm[2];
		for (int i = 0; i < 2; i++) {
			fn[i] = face[i] ? (uint32_t)face[i].stencilCompareFunction & 7 : 7;
			ops[i] = face[i] ? kOp[face[i].stencilFailureOperation & 7] | kOp[face[i].depthStencilPassOperation & 7] << 4 |
			                       kOp[face[i].depthFailureOperation & 7] << 8 : 0;   // FAIL, ZPASS, ZFAIL
			rm[i] = face[i] ? face[i].readMask & 0xff : 0xff;
			wm[i] = face[i] ? face[i].writeMask & 0xff : 0xff;
		}
		_stencilDepthControl = 1 | 1u << 7 | fn[0] << 8 | fn[1] << 20;
		_stencilControl = ops[0] | ops[1] << 12;
		_readMask = rm[0] | rm[1] << 8;
		_writeMask = wm[0] | wm[1] << 8;
	}
	return self;
}

- (id<MTLDevice>)device { return _device; }

RDNA4_ANSWER_MISSING
@end

// ---- command queues, buffers and encoders

typedef NSError * (^RDNA4Op)(void);   // a recorded step: the work queue runs them in order and stops at the first error

@interface RDNA4MTLCommandQueue : NSObject <MTLCommandQueue>
@property (readonly) dispatch_queue_t handlers;   // where its command buffers' handlers run: the app's (setCompletionQueue:) or its own
@property (readonly) dispatch_queue_t gate;       // its command buffers on their way to the work queue, in order (events waited for there)
- (void)reserve:(id)commandBuffer;     // enqueue: its place in the queue's order
- (void)releaseSlot;                   // a command buffer that had one of the queue's limited places completed, or went uncommitted
- (void)committed:(id)commandBuffer;   // commit: it and the committed ones after it go to the work queue, in enqueue order
@end

// A recorded dispatch's kernargs (a buffer address per index, then the sizes and the texture table's address) and grid, as DrawStep.
struct DispatchStep {
	uint8_t args[8 * kMaxBufferIndex + 32]; uint32_t argsLength; uint32_t groups[3], size[3]; uint32_t dynamicLdsBytes; RDNA4IndexJob job;
};
@interface RDNA4MTLCommandBuffer : NSObject <MTLCommandBuffer>
- (instancetype)initWithQueue:(RDNA4MTLCommandQueue *)queue;
- (void)submit;                   // its steps onto the device's work queue
- (void)record:(RDNA4Op)op;       // runs once the draws before it have finished
// set*Bytes data: copied into a 256 KiB chunk of the command buffer's (256-byte aligned), so that thousands of them are not a buffer each
// (WindowServer ran the kext's runtime out of buffers); returns the chunk, the data at *offset in it
- (void)stage:(const void *)bytes length:(NSUInteger)length into:(id<MTLBuffer> __unsafe_unretained *)buffer offset:(NSUInteger *)offset;
- (void)recordDraw:(RDNA4Op)op;   // a draw: submitted behind the draws before it, not waited for
@property (nonatomic) BOOL leavesOutFailures;   // (encoding) a step recorded now that fails is traced and left undone
- (void)hold:(__unsafe_unretained id)object;        // `object` kept until the command buffer has run (a draw's buffers and textures)
- (void)keepSlot;                 // it holds one of its queue's places for uncompleted command buffers
// Shadowed textures over buffers made current now, once a command buffer (a window's many draws: one copy): Core Animation unmaps that
// memory once the frame is committed (the GPU's wired pages stay; a CPU copy read from the unmapped range afterwards crashed WindowServer,
// 2026-11-20). Returns those over IOSurfaces, to be made current when the step runs, as before: the surface is retained, and refreshed at
// encoding, a client's pixels came out transparent (Safari's page showed the desktop through, 2026-11-20).
- (NSArray<RDNA4MTLTexture *> *)refreshShadows:(NSArray<RDNA4MTLTexture *> *)shadowed;
- (BOOL)refreshLate:(NSArray<RDNA4MTLTexture *> *)late;   // those, when the step runs (work queue), once a command buffer each; YES if any copied
- (void)uses:(id<MTLResource>)resource;   // (encoding) a texture or buffer of this device it reads or writes (resourceIdle)
- (void)writesTo:(id<MTLTexture>)texture;   // (encoding) it may write `texture`: commitAndWaitUntilSubmitted waits if an IOSurface's
- (void)drewInto:(RDNA4MTLTexture *)target;   // (work queue) a shadowed IOSurface's copy drawn: written back to it at the end
- (void)addStagedVramCopy:(RDNA4Copy)copy;
- (void)recordStagedVramError:(NSError *)error;
- (NSError *)flushStagedVramCopies:(RDNA4MTLDevice *)device;
@end

@interface RDNA4MTLComputeEncoder : NSObject <MTLComputeCommandEncoder>
- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer;
- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer dispatchType:(MTLDispatchType)type;
@end

// An indirect dispatch's group counts (MTLDispatchThreadgroupsIndirectArguments), read when it runs, once what the card was given before it
// (what wrote them) has run; its grid in the kernargs, at gridAt, made from them. *none: a count of 0, nothing to run.
static NSError *indirectGroups(RDNA4MTLDevice *device, id<MTLBuffer> b, NSUInteger offset, DispatchStep *step, uint32_t gridAt, BOOL *none)
{
	uint32_t g[3];
	if (offset + sizeof g > b.length)
		return rdna4Error(@"an indirect dispatch's arguments outside its buffer", 0);
	if (NSError *drained = [device drainGfx])
		return drained;
	if ([(id)b isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)b).vram) {
		if (const kern_return_t kr = [(RDNA4MTLBuffer *)b readVramAt:offset into:g length:sizeof g])
			return rdna4Error(@"reading an indirect dispatch's arguments from VRAM", kr);
	} else if (b.contents) {
		memcpy(g, (const uint8_t *)b.contents + offset, sizeof g);
	} else {
		return rdna4Error(@"an indirect dispatch's arguments outside its buffer", 0);
	}
	*none = !g[0] || !g[1] || !g[2];
	memcpy(step->groups, g, sizeof g);
	const uint32_t grid[3] = { g[0] * step->size[0], g[1] * step->size[1], g[2] * step->size[2] };
	memcpy(step->args + gridAt, grid, sizeof grid);
	return nil;
}

@implementation RDNA4MTLComputeEncoder {
	RDNA4MTLCommandBuffer *_commandBuffer;
	RDNA4MTLComputePipeline *_pipeline;
	MTLDispatchType _dispatchType;
	BOOL _concurrentActive;
	uint64_t _addresses[kMaxBufferIndex];
	__unsafe_unretained id<MTLBuffer> _bound[kMaxBufferIndex];   // (these and the textures kept by the command buffer: hold:)
	__unsafe_unretained id<MTLTexture> _textures[16];
	id<MTLSamplerState> _samplers[16];
	NSMutableArray<RDNA4MTLTexture *> *_used;   // textures in argument buffers (useResource:usage:): kept and written back as bound ones
	uint32_t _groupLengths[16];
	uint32_t _groupMask;
	BOOL _tableDirty;
	uint64_t _cachedTableAddr;
	__unsafe_unretained id<MTLBuffer> _cachedTableBuf;
	uint32_t _cachedStaticLds;
	NSMutableArray<RDNA4MTLTexture *> *_cachedKernelTextures;
	NSMutableArray<RDNA4MTLTexture *> *_cachedShadowed;
	__unsafe_unretained id<MTLBuffer> _indirect;   // (record:, while an indirect dispatch is recorded; held) its group counts, at _indirectOffset
	NSUInteger _indirectOffset;
}

- (uint64_t)globalTraceObjectID { return 0; }   // (WindowServer's, every frame: answered without the forwarding)

@synthesize label;

- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)usage
{
	[_commandBuffer uses:r];

	if (usage & MTLResourceUsageWrite)
		markVramBufferGpuDirty(r);
	if (![(id)r isKindOfClass:[RDNA4MTLTexture class]] || ((RDNA4MTLTexture *)r).isDepth || [_used containsObject:(RDNA4MTLTexture *)r])
		return;
	if (!_used)
		_used = [NSMutableArray array];
	[_used addObject:(RDNA4MTLTexture *)r];
	_tableDirty = YES;
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained[])r count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
	for (NSUInteger i = 0; i < count; i++)
		[self useResource:r[i] usage:usage];
}
- (void)useHeap:(id<MTLHeap>)heap { }   // (its buffers are memory of the process, as any)
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained[])heaps count:(NSUInteger)count { }

- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i
{
	if (i < 16) {
		_textures[i] = t;
		[_commandBuffer hold:t];
		[_commandBuffer uses:t];
		_tableDirty = YES;
	}
}
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i
{
	if (i < 16) {
		_samplers[i] = s;
		_tableDirty = YES;
	}
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained[])t withRange:(NSRange)r
{
	for (NSUInteger i = 0; i < r.length; i++)
		[self setTexture:t[i] atIndex:r.location + i];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])s withRange:(NSRange)r
{
	for (NSUInteger i = 0; i < r.length; i++)
		[self setSamplerState:s[i] atIndex:r.location + i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	if (index < 16) {
		_groupLengths[index] = (uint32_t)length;
		if (length)
			_groupMask |= 1u << index;
		else
			_groupMask &= ~(1u << index);
		_tableDirty = YES;
	}
}
- (void)flushConcurrentBarrier
{
	if (_dispatchType != MTLDispatchTypeConcurrent || !_concurrentActive)
		return;
	_concurrentActive = NO;
	__unsafe_unretained RDNA4MTLDevice *device = (RDNA4MTLDevice *)self.device;
	[_commandBuffer recordDraw:^NSError * { return [device flushConcurrentCompute]; }];
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained[])resources count:(NSUInteger)count
{
	[self flushConcurrentBarrier];
}

- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer
{
	return [self initWithCommandBuffer:commandBuffer dispatchType:MTLDispatchTypeSerial];
}

- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer dispatchType:(MTLDispatchType)type
{
	if ((self = [super init])) {
		_commandBuffer = commandBuffer;
		_dispatchType = type;
		_tableDirty = YES;
	}
	return self;
}

- (id<MTLDevice>)device { return _commandBuffer.device; }
- (MTLDispatchType)dispatchType { return _dispatchType; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state
{
	if (_pipeline != state)
		[_commandBuffer hold:state];   // (the dispatches capture it unretained)
	_pipeline = (RDNA4MTLComputePipeline *)state;
}

- (void)setBuffer:(__unsafe_unretained id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= kMaxBufferIndex)
		return;
	if (_bound[index] != buffer)
		[_commandBuffer hold:buffer];   // (kept by the command buffer, as a draw's: hold:)
	_bound[index] = buffer;
	_addresses[index] = buffer ? buffer.gpuAddress + offset : 0;
	[_commandBuffer uses:buffer];
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index < kMaxBufferIndex && _bound[index])
		_addresses[index] = _bound[index].gpuAddress + offset;
}

- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++)
		[self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger at = 0;
	__unsafe_unretained id<MTLBuffer> chunk = nil;   // (kept by the command buffer)
	[_commandBuffer stage:bytes length:length into:&chunk offset:&at];
	[self setBuffer:chunk offset:at atIndex:index];
}

// ponytail: a stride is for [[stage_in]], which kernels here do not take: bound as without one
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i { [self setBuffer:b offset:o atIndex:i]; }
- (void)setBufferOffset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i { [self setBufferOffset:o atIndex:i]; }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained[])b offsets:(const NSUInteger[])o attributeStrides:(const NSUInteger[])strides
         withRange:(NSRange)r
{
	[self setBuffers:b offsets:o withRange:r];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i
{
	[self setBytes:bytes length:length atIndex:i];
}
- (void)updateFence:(id<MTLFence>)fence { }   // (see RDNA4MTLFence)
- (void)waitForFence:(id<MTLFence>)fence { }
- (void)pushDebugGroup:(NSString *)name { }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(NSString *)name { }

- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)index
{
	[self setBuffer:structureMemory(as) offset:0 atIndex:index];
}

- (void)record:(MTLSize)groups groupSize:(MTLSize)groupSize grid:(MTLSize)grid
{
	static const BOOL noEncode = getenv("RDNA4_NOENCODE") != nullptr;   // (see the draw's)
	if (noEncode)
		return;
	// what it autoreleases freed here: OpenSceneGraph draws on a thread that never drains a pool, and the draws' kept buffers
	// (staging chunks, kernel tables) piled up in it until the client's host quota ran out (OpenMW, 2026-11-22)
	@autoreleasepool {
		if (!_pipeline) {
			RLOG(@"RDNA4MTL: a dispatch without a compute pipeline, left out");
			return;
		}
		// The translator's kernargs: a buffer address per index, u32 threads per group x y z, u32 threads in the grid x y z, the texture table.
		const uint32_t n = _pipeline.buffers;
		if (n > kMaxBufferIndex) {
			RLOG(@"RDNA4MTL: a dispatch of a kernel with %u buffer arguments, left out", n);
			return;
		}
		BOOL vramOnly = YES;
		for (uint32_t i = 0; i < n; i++) {
			markVramBufferGpuDirty(_bound[i]);
			if (_bound[i]) {
				RDNA4MTLBuffer *b = [(id)_bound[i] isKindOfClass:[RDNA4MTLBuffer class]] ? (RDNA4MTLBuffer *)_bound[i] : nil;
				if (!b || (!b.vram && !b.stageChunk))
					vramOnly = NO;
			}
		}
		const std::shared_ptr<DispatchStep> step = std::make_shared<DispatchStep>();   // (zeroed; shared with the step that runs it)
		step->argsLength = 8 * n + 24 + 8;
		uint8_t *p = step->args;
		memcpy(p, _addresses, 8 * n);
		// unbound buffer slots: the zeroed spare buffer, as a draw's (a kernel's read through address 0 faulted: Core Animation's
		// calculate_average_luma, 2026-11-20)
		const uint64_t spare = [(RDNA4MTLDevice *)self.device spareBuffer];
		for (uint32_t i = 0; i < n; i++)
			if (!((uint64_t *)p)[i])
				((uint64_t *)p)[i] = spare;
		const uint32_t sizes[6] = { (uint32_t)groupSize.width, (uint32_t)groupSize.height, (uint32_t)groupSize.depth,
			                        (uint32_t)grid.width,      (uint32_t)grid.height,      (uint32_t)grid.depth };
		memcpy(p + 8 * n, sizes, sizeof sizes);
		step->groups[0] = (uint32_t)groups.width, step->groups[1] = (uint32_t)groups.height, step->groups[2] = (uint32_t)groups.depth;
		step->size[0] = (uint32_t)groupSize.width, step->size[1] = (uint32_t)groupSize.height, step->size[2] = (uint32_t)groupSize.depth;
		__unsafe_unretained id<MTLBuffer> indirect = _indirect;   // (held: dispatchThreadgroupsWithIndirectBuffer:)
		const NSUInteger indirectOffset = _indirectOffset;
		const uint32_t gridAt = 8 * n + 12;
		// Captured unretained, here and in the draw's: kept by the command buffer (hold:) or its queue, and a captured object's retain and
		// release, an atomic on a count the submitting thread touches too, were the largest cost of recording a draw (OpenMW, 2026-12-02).
		__unsafe_unretained RDNA4MTLComputePipeline *pipeline = _pipeline;
		// the textures and samplers: a table of their own (T# n at RDNA4_MTLC_TABLE_TEXTURES + 32 n, S# n at RDNA4_MTLC_TABLE_SAMPLERS + 16 n), its
		// address after the sizes in the kernargs (air2amdgpu.cpp); shadowed IOSurfaces copied in before the dispatch
		const uint32_t staticLds = _groupMask ? (uint32_t)pipeline.staticThreadgroupMemoryLength : 0;
		uint32_t dynamicLds = 0;
		if (_groupMask) {
			uint32_t off = (staticLds + 15u) & ~15u;
			for (int i = 0; i < 16; i++)
				if (_groupMask & (1u << i))
					off = (off + _groupLengths[i] + 15u) & ~15u;
			dynamicLds = off > staticLds ? off - staticLds : 0;
		}
		step->dynamicLdsBytes = dynamicLds;
		if (_tableDirty || (_groupMask && _cachedStaticLds != staticLds)) {
			NSMutableArray<RDNA4MTLTexture *> *shadowed = nil, *kernelTextures = nil;
			uint8_t table[0x400] = {};
			if (_groupMask) {
				uint32_t off = (staticLds + 15u) & ~15u;
				for (int i = 0; i < 16; i++) {
					if (_groupMask & (1u << i)) {
						memcpy(table + 4 * i, &off, 4);
						off = (off + _groupLengths[i] + 15u) & ~15u;
					}
				}
			}
			BOOL anyTexture = NO;
			for (int i = 0; i < 16; i++) {
				// a depth texture as its depth (descriptor:; Quake II's ray-traced effects read the G-buffer's)
				if ([(id)_textures[i] isKindOfClass:[RDNA4MTLTexture class]] && ((RDNA4MTLTexture *)_textures[i]).sampleable) {
					RDNA4MTLTexture *t = (RDNA4MTLTexture *)_textures[i];
					[t descriptor:(uint32_t *)(table + RDNA4_MTLC_TABLE_TEXTURES + 32 * i)];
					[kernelTextures ?: (kernelTextures = [NSMutableArray array]) addObject:t];
					if (t.shadowed)
						[shadowed ?: (shadowed = [NSMutableArray array]) addObject:t];
					anyTexture = YES;
				}
				if ([(id)_samplers[i] isKindOfClass:[RDNA4MTLSamplerState class]]) {
					memcpy(table + RDNA4_MTLC_TABLE_SAMPLERS + 16 * i, ((RDNA4MTLSamplerState *)_samplers[i]).words, 16);
					anyTexture = YES;
				}
			}
			for (RDNA4MTLTexture *t in _used) {
				if ([kernelTextures containsObject:t])
					continue;
				[_commandBuffer hold:t];
				[kernelTextures ?: (kernelTextures = [NSMutableArray array]) addObject:t];
				if (t.shadowed)
					[shadowed ?: (shadowed = [NSMutableArray array]) addObject:t];
			}
			_cachedKernelTextures = kernelTextures;
			_cachedShadowed = shadowed;
			_cachedStaticLds = staticLds;
			_cachedTableBuf = nil;
			if (!anyTexture && !_groupMask) {
				_cachedTableAddr = [(RDNA4MTLDevice *)self.device defaultComputeTable];
			} else {
				uint32_t spareImg[8];
				[(RDNA4MTLDevice *)self.device spareImage:spareImg];
				for (int i = 0; i < 16; i++)   // unbound slots: the spare texel (an all-zero T# can stall the texture unit)
					if (![(id)_textures[i] isKindOfClass:[RDNA4MTLTexture class]] || !((RDNA4MTLTexture *)_textures[i]).sampleable)
						memcpy(table + RDNA4_MTLC_TABLE_TEXTURES + 32 * i, spareImg, 32);
				__unsafe_unretained id<MTLBuffer> t = nil;
				NSUInteger off = 0;
				[_commandBuffer stage:table length:sizeof table into:&t offset:&off];
				_cachedTableAddr = t ? t.gpuAddress + off : [(RDNA4MTLDevice *)self.device defaultComputeTable];
				_cachedTableBuf = t;
				if (t)
					[_commandBuffer hold:t];
			}
			_tableDirty = NO;
		}
		NSMutableArray<RDNA4MTLTexture *> *shadowed = _cachedShadowed, *kernelTextures = _cachedKernelTextures;
		for (RDNA4MTLTexture *t in kernelTextures) {   // (any it can reach: which it writes is not known here)
			[_commandBuffer writesTo:t];
			if (!t.vramTarget && !t.memory.vram)
				vramOnly = NO;
		}
		// fixIndexBuffer has no textures: the zeroed spare, not a new buffer for each job (a tenth of OpenMW's render thread, 2026-11-24)
		if (pipeline.indicesOnly)
			memcpy(p + 8 * n + 24, &spare, 8);
		else
			memcpy(p + 8 * n + 24, &_cachedTableAddr, 8);
		__unsafe_unretained RDNA4MTLDevice *device = (RDNA4MTLDevice *)self.device;
		NSArray<RDNA4MTLTexture *> *late = [_commandBuffer refreshShadows:shadowed];   // (see the draw's)
		__unsafe_unretained RDNA4MTLCommandBuffer *cb = _commandBuffer;
		BOOL plain = !shadowed.count && !late.count;   // no surface copies or held surfaces to bring in first: on the gfx ring when the kernel can
		for (RDNA4MTLTexture *t in kernelTextures)
			plain &= !t.held;
		rdna4_program_t ringProg = pipeline.ringLoaded ? pipeline.ringProgram : pipeline.program;
		const uint32_t privBytes = pipeline.privateBytes;
		if (plain && [device canDispatchOnRing:&ringProg privateBytes:privBytes]) {
			const BOOL concurrent = _dispatchType == MTLDispatchTypeConcurrent;
			if (concurrent)
				_concurrentActive = YES;
			// fixIndexBuffer's memory: buffer 0 the indices in (if any), 1 those out, buffer 2's first word how many go in. Each thread is one
			// primitive and writes at most 6 indices of at most 4 bytes (a quad's two triangles). A triangle list writes 3; 2 threads over
			// 6 indices could also be a quad strip, so they count as 6 each.
			auto isVramBuf = [](id<MTLBuffer> b) {
				return [(id)b isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)b).vram;
			};
			RDNA4IndexJob &job = step->job;
			if (pipeline.indicesOnly && _bound[1] && !isVramBuf(_bound[2]) && _bound[2].contents &&
			    _addresses[2] + 4 <= _bound[2].gpuAddress + _bound[2].length) {
				const uint64_t in = *(const uint32_t *)((const uint8_t *)_bound[2].contents + (_addresses[2] - _bound[2].gpuAddress));
				const uint64_t threads = grid.width * grid.height * grid.depth, out = (in == 3 * threads && threads != 2 ? 3 : 6) * threads;
				job = { _bound[0] ? _addresses[0] : 0, _bound[0] ? 4 * in : 0, _addresses[1], 4 * out };
				auto room = [&](int b) {
					const uint64_t at = _addresses[b] - _bound[b].gpuAddress;
					return at < _bound[b].length ? _bound[b].length - at : 0;
				};
				if (cpuIndexMode() && !isVramBuf(_bound[1]) && _bound[1].contents && room(1) &&
				    (!_bound[0] || (!isVramBuf(_bound[0]) && _bound[0].contents && room(0))) && !kernelTextures.count) {
					job.inCpu = _bound[0] ? (const uint8_t *)_bound[0].contents + (_addresses[0] - _bound[0].gpuAddress) : NULL;
					job.outCpu = (uint8_t *)_bound[1].contents + (_addresses[1] - _bound[1].gpuAddress);
					job.count = (const uint32_t *)((const uint8_t *)_bound[2].contents + (_addresses[2] - _bound[2].gpuAddress));
					job.threads = threads, job.inRoom = _bound[0] ? room(0) : 0, job.outRoom = room(1);
				}
			}
			[_commandBuffer recordDraw:^NSError * {
				const uint64_t t0 = nowUs();
				const RDNA4IndexJob &job = step->job;
				if ([device indicesOnCpu:pipeline job:job]) {
					statAdd(kStatIndexCpu, 1);
					statAdd(kStatIndexCpuUs, nowUs() - t0);
					return nil;
				}
				BOOL none = NO;
				if (NSError *why = indirect ? indirectGroups(device, indirect, indirectOffset, step.get(), gridAt, &none) : nil)
					return why;
				if (none)
					return nil;
				if (!pipeline.ringLoaded) {
					NSError *loaded = [pipeline ensureLoaded];
					if (loaded)
						return loaded;
				}
				rdna4_program_t prog = pipeline.ringLoaded ? pipeline.ringProgram : pipeline.program;
				prog.ldsBytes += step->dynamicLdsBytes;
				NSError *why = [device dispatchOnRing:&prog groups:step->groups size:step->size args:step->args length:step->argsLength indices:job privateBytes:privBytes concurrent:concurrent vramOnly:vramOnly];
				if (!why)
					why = [device learnIndices:pipeline job:job];
				for (RDNA4MTLTexture *t in kernelTextures) {   // what the kernel may have written (as below)
					[t wroteAll];
					[t heldRows:0 to:(uint32_t)t.height width:(uint32_t)t.width];
					if (t.usage & MTLTextureUsageShaderWrite)
						[cb drewInto:t];
				}
				statAdd(kStatDispatches, 1);
				statAdd(kStatDispatchUs, nowUs() - t0);
				return why;
			}];
			return;
		}
		[_commandBuffer record:^NSError * {
			NSError *loaded = [pipeline ensureLoaded];
			if (loaded)
				return loaded;
			rdna4_program_t prog = pipeline.program;
			BOOL none = NO;
			if (NSError *why = indirect ? indirectGroups(device, indirect, indirectOffset, step.get(), gridAt, &none) : nil)
				return why;
			if (none)
				return nil;
			const uint32_t *g = step->groups, *s = step->size;
			// Shadows refreshed by the card are copied on the gfx ring, and the dispatch goes to a compute queue: not drained, the copy of
			// the surface ran after the kernel and put the surface's old pixels over what it wrote (VideoToolbox's 420v -> BGRA into HEIC
			// thumbnails, 356 pixels at 1440 bytes a row: the Wallpaper settings' previews black, 2026-12-01)
			BOOL synced = [cb refreshLate:late];
			for (RDNA4MTLTexture *t in kernelTextures) {
				NSError *why = t.held ? [t.held sync] : nil;
				if (why)
					return why;
				synced |= t.held != nil;
			}
			NSError *drained = synced ? [device drainGfx] : nil;   // (the fills went to the gfx ring, the dispatch to a compute queue)
			if (drained)
				return drained;
			const uint64_t t0 = nowUs();
			const kern_return_t kr = device.gpu ? rdna4_dispatch_lds(device.gpu, &prog, g, s, step->args, step->argsLength, step->dynamicLdsBytes, 1000, NULL) : kIOReturnNotOpen;
			[device invalidateComputeL2];
			for (RDNA4MTLTexture *t in kernelTextures) {   // what the kernel may have written
				[t wroteAll];
				[t heldRows:0 to:(uint32_t)t.height width:(uint32_t)t.width];
				// a shadowed IOSurface it may write: its copy into the surface at the end, as a draw's (VideoToolbox's 420v -> BGRA into
				// System Settings' display thumbnails, 2752 bytes a row: written in the copy only, they stayed black, 2026-11-21)
				if (t.usage & MTLTextureUsageShaderWrite)
					[cb drewInto:t];
			}
			statAdd(kStatDispatches, 1);
			statAdd(kStatDispatchUs, nowUs() - t0);
			if (!kr && nowUs() - t0 > 5000) {   // (a slow kernel: which, over what, the textures' memory)
				NSMutableString *what = [NSMutableString string];
				for (RDNA4MTLTexture *t in kernelTextures)
					[what appendFormat:@" %lux%lu fmt %lu usage 0x%lx %@;", (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.pixelFormat,
					                   (unsigned long)t.usage, t.origin];
				RTRACE(24, @"slow dispatch of %@: %.2f ms, %u x %u x %u groups of %u x %u x %u, %u bytes of arguments; textures:%@", pipeline.functionName,
				       (nowUs() - t0) / 1e3, g[0], g[1], g[2], s[0], s[1], s[2], (unsigned)step->argsLength, what);
			}
			if (kr && kr != kIOReturnNotResponding) {   // which kernel did not finish, over what (once a queue is wedged, every later one fails)
				NSMutableString *what = [NSMutableString string];
				for (RDNA4MTLTexture *t in kernelTextures)
				{
					char fourcc[5] = {};
					if (t.iosurface) {
						const uint32_t f = CFSwapInt32HostToBig(IOSurfaceGetPixelFormat(t.iosurface));
						memcpy(fourcc, &f, 4);
					}
					[what appendFormat:@" %lux%lu fmt %lu", (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.pixelFormat];
					if (t.iosurface)
						[what appendFormat:@" (IOSurface %s plane %lu, %zu bytes a row)", fourcc, (unsigned long)t.iosurfacePlane,
						                   IOSurfaceGetBytesPerRowOfPlane(t.iosurface, t.iosurfacePlane)];
				}
				RLOG(@"RDNA4MTL: dispatch of %@ failed after %.0f ms (0x%x): %u x %u x %u groups of %u x %u x %u; textures:%@", pipeline.functionName,
				     (nowUs() - t0) / 1000.0, kr, g[0], g[1], g[2], s[0], s[1], s[2], what);
			}
			return kr ? rdna4Error(@"a dispatch", kr) : nil;
		}];
	}
}

- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)size
{
	[self record:groups groupSize:size
	        grid:MTLSizeMake(groups.width * size.width, groups.height * size.height, groups.depth * size.depth)];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset threadsPerThreadgroup:(MTLSize)size
{
	[_commandBuffer hold:indirect];
	[_commandBuffer uses:indirect];
	_indirect = indirect, _indirectOffset = offset;
	[self record:MTLSizeMake(1, 1, 1) groupSize:size grid:size];   // (the counts are read when it runs)
	_indirect = nil;
}

- (void)dispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)size
{
	MTLSize groups = MTLSizeMake((grid.width + size.width - 1) / size.width, (grid.height + size.height - 1) / size.height,
	                             (grid.depth + size.depth - 1) / size.depth);
	[self record:groups groupSize:size grid:grid];
}

- (void)endEncoding { [self flushConcurrentBarrier]; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { [self flushConcurrentBarrier]; }

RDNA4_ANSWER_MISSING
@end

@interface RDNA4MTLRenderEncoder : NSObject <MTLRenderCommandEncoder>
- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer pass:(MTLRenderPassDescriptor *)pass;
@end

// A recorded draw, made once and shared with the step that runs it: the draw, and the textures it samples (kept by the command buffer).
struct DrawRead { uint32_t stage, slot; __unsafe_unretained RDNA4MTLTexture *texture; };
struct DrawReads {   // inline for most draws (a vector's growth was up to three allocations a draw)
	enum { kInline = 16 };
	DrawRead inl[kInline];
	uint32_t n;
	std::vector<DrawRead> more;
	void push_back(const DrawRead &r) { if (n < kInline) inl[n++] = r; else more.push_back(r); }
	size_t size() const { return n + more.size(); }
	const DrawRead &operator[](size_t i) const { return i < kInline ? inl[i] : more[i - kInline]; }
};
struct DrawStep { RDNA4Draw d; DrawReads reads; std::vector<uint32_t> levels; };   // levels: what d.levelT points at

@implementation RDNA4MTLRenderEncoder {
	RDNA4MTLCommandBuffer *_commandBuffer;
	RDNA4MTLTexture *_targets[8];   // the pass's colour attachments of this device
	// A layered pass (renderTargetArrayLength): each colour attachment's array or cube and level, its layers _layerCount; a pipeline
	// whose vertex shader writes [[render_target_array_index]] draws once into each layer (RDNA4_MTLC_TABLE_LAYER)
	RDNA4MTLTexture *_layered[8];
	NSUInteger _layeredLevel[8], _layerCount;
	RDNA4MTLRenderPipeline *_pipeline;
	uint64_t _addresses[2][kTableBuffers];
	uint32_t _vertexStrides[kTableBuffers];
	id<MTLBuffer> _visibility;   // the pass's visibilityResultBuffer
	__unsafe_unretained id<MTLBuffer> _bound[2][kTableBuffers];   // (these and the textures kept by the command buffer: hold:)
	id<MTLBuffer> _indirect;   // (record:, while an indirect draw is recorded) where its arguments are, at _indirectOffset
	NSUInteger _indirectOffset;
	__unsafe_unretained id<MTLTexture> _textures[2][kMaxTextures];
	id<MTLSamplerState> _samplers[2][kStageTextures];
	RDNA4MTLTexture *_depth, *_stencil;   // the pass's depth and stencil attachments of this device (the same texture for Depth32Float_Stencil8)
	RDNA4MTLDepthStencilState *_depthState;
	uint32_t _stencilRef;   // front in 0-7, back in 8-15
	RDNA4MTLTexture *_resolveTo[8];   // a multisampled colour attachment's resolve texture (its level), resolved at the end if _store says so
	MTLStoreAction _store[8];
	MTLViewport _viewport;
	MTLScissorRect _scissor;
	BOOL _provokingLast;   // (setProvokingVertexMode:)
	MTLCullMode _cull;
	MTLWinding _winding;   // (0: clockwise, Metal's default)
	float _blendColour[4];
	BOOL _skipTargetRefresh;
}
@synthesize label;

// Resources in argument buffers: memory of the process, as any, and kept alive by their owner (MoltenVK's descriptor sets).
// ponytail: a texture a draw writes through one is not written back to a shadowed IOSurface (the compute encoder's are).
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages
{
	[_commandBuffer uses:r];

	if (usage & MTLResourceUsageWrite)
		markVramBufferGpuDirty(r);
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained[])r count:(NSUInteger)count usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages
{
	for (NSUInteger i = 0; i < count; i++)
		[self useResource:r[i] usage:usage stages:stages];
}
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages { }
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)usage
{
	[self useResource:r usage:usage stages:MTLRenderStageVertex | MTLRenderStageFragment];
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained[])r count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
	[self useResources:r count:count usage:usage stages:MTLRenderStageVertex | MTLRenderStageFragment];
}
- (void)useHeap:(id<MTLHeap>)heap { }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained[])heaps count:(NSUInteger)count { }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained[])heaps count:(NSUInteger)count stages:(MTLRenderStages)stages { }

- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer pass:(MTLRenderPassDescriptor *)pass
{
	if (!(self = [super init]))
		return nil;
	_commandBuffer = commandBuffer;
	_visibility = pass.visibilityResultBuffer;
	RDNA4MTLTexture *first = nil;
	NSUInteger clearAt[4], drawClears = 0;   // the colour clears made by draws once the pass is set up
	MTLClearColor clearTo[4];
	NSUInteger clearDrawStart = 0;   // the first colour clear still to do (1: the fused depth/stencil clear wrote attachment 0)
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *a = pass.colorAttachments[i];
		if (!a.texture)
			continue;
		[commandBuffer writesTo:a.texture];
		[commandBuffer writesTo:a.resolveTexture];
		if (![(id)a.texture isKindOfClass:[RDNA4MTLTexture class]] || ((RDNA4MTLTexture *)a.texture).isDepth) {
			RLOG(@"RDNA4MTL: a render pass whose colour attachment %lu is not a colour texture of this device: its draws into it fail",
			      (unsigned long)i);
			continue;
		}
		// a level of it (Core Animation's blurs draw each mip level from the one before): that level as a texture of its own
		if ([(id)a.texture isKindOfClass:[RDNA4MTLTexture class]])
			[(RDNA4MTLTexture *)a.texture moveToVram:a.loadAction != MTLLoadActionClear];
		RDNA4MTLTexture *t = _targets[i] = [(RDNA4MTLTexture *)a.texture level:a.level slice:a.slice];
		if (!t)
			continue;
		[commandBuffer hold:t];   // (the draws capture it unretained)
		NSMutableArray<RDNA4MTLTexture *> *layers = [NSMutableArray arrayWithObject:t];   // what a clear clears: a layered pass's every layer
		if (pass.renderTargetArrayLength > 1 && a.texture.arrayLength * (a.texture.textureType == MTLTextureTypeCube ? 6 : 1) > 1) {
			_layered[i] = (RDNA4MTLTexture *)a.texture, _layeredLevel[i] = a.level, _layerCount = pass.renderTargetArrayLength;
			for (NSUInteger l = 1; l < _layerCount; l++)
				if (RDNA4MTLTexture *layer = [_layered[i] level:a.level slice:l])
					[layers addObject:layer];
		}
		first = first ?: t;
		_store[i] = a.storeAction;
		if (t.samples > 1 && [(id)a.resolveTexture isKindOfClass:[RDNA4MTLTexture class]])
			_resolveTo[i] = [(RDNA4MTLTexture *)a.resolveTexture level:a.resolveLevel slice:a.resolveSlice];
		const MTLClearColor c = a.clearColor;
		// on the card, behind the draws before it (a step of its own drained them all and the CPU filled up to 33 MB: Core Animation clears
		// about 9 targets a frame, 2026-11-20); the CPU's for what a 32-bit pattern cannot fill
		uint32_t pattern = 0;
		uint64_t bytes = 0;
		RDNA4MTLDevice *device = (RDNA4MTLDevice *)commandBuffer.device;
		if (a.loadAction != MTLLoadActionClear)
			continue;
		// A draw too for a large target a fill could clear: the CP's fill (DMA_DATA) writes about 11 GB/s into the card's memory and
		// 3 GB/s into host memory, and Mixxx's high-detail waveforms clear a 74 MB target and two of 5 MB every frame: 10 ms of the
		// card's time a frame, more than the frame's draws (2026-11-30).
		const BOOL fills = [t fillFor:c pattern:&pattern bytes:&bytes];
		const BOOL draws = !integerFormat(t.pixelFormat) && i < 4 && drawClears < 4;

		if (draws && (!fills || ((t.tiled2D || bytes >= kDrawClearBytes) && layers.count == 1))) {
			clearAt[drawClears] = i, clearTo[drawClears++] = c;   // a draw once the pass is set up (below)
			continue;
		}
		for (RDNA4MTLTexture *t in layers) {
			if ([t fillFor:c pattern:&pattern bytes:&bytes])
				[commandBuffer recordDraw:^NSError * {
					NSError *why = [t.held sync];
					if (why)
						return why;
					[t wroteAll];
					[commandBuffer drewInto:t];
					[t heldRows:0 to:(uint32_t)t.height width:(uint32_t)t.width];
					const RDNA4Copy fill = { 0, t.gpuBase, bytes, pattern };
					return [device gpuBarrier:&fill count:1];
				}];
			else
				[commandBuffer record:^NSError * {
					[t clearTo:c];
					[commandBuffer drewInto:t];
					return nil;
				}];
		}
	}
	RTRACE(40, @"render pass: attachment 0 %@ format %lu %lux%lu load %lu, attachment 1 %@, depth %@", pass.colorAttachments[0].texture ? NSStringFromClass([(id)pass.colorAttachments[0].texture class]) : @"-",
	       (unsigned long)pass.colorAttachments[0].texture.pixelFormat, (unsigned long)pass.colorAttachments[0].texture.width,
	       (unsigned long)pass.colorAttachments[0].texture.height, (unsigned long)pass.colorAttachments[0].loadAction,
	       pass.colorAttachments[1].texture ? @"yes" : @"-", pass.depthAttachment.texture ? @"yes" : @"-");
	MTLRenderPassDepthAttachmentDescriptor *z = pass.depthAttachment;
	MTLRenderPassStencilAttachmentDescriptor *sa = pass.stencilAttachment;
	[commandBuffer writesTo:z.texture];
	[commandBuffer writesTo:sa.texture];
	RDNA4MTLTexture *zt = [(id)z.texture isKindOfClass:[RDNA4MTLTexture class]] ? [(RDNA4MTLTexture *)z.texture depthLevel:z.level slice:z.slice] : nil;
	RDNA4MTLTexture *st = [(id)sa.texture isKindOfClass:[RDNA4MTLTexture class]] ? [(RDNA4MTLTexture *)sa.texture depthLevel:sa.level slice:sa.slice] : nil;
	first = first ?: zt ?: st;   // a pass of depth (and stencil) only: its size theirs (empty before: every draw outside the scissor)
	_viewport = (MTLViewport){ 0, 0, (double)first.width, (double)first.height, 0, 1 };
	_scissor = (MTLScissorRect){ 0, 0, first.width, first.height };
	_depth = zt.isDepth && zt.depthBytes ? zt : nil;
	_stencil = st.isDepth && st.stencilBytes ? st : nil;
	[commandBuffer hold:_depth];   // (the draws capture it unretained)
	// their clears on the card behind the draws before them, as the colour's (the depth's was the CPU's, a step that drained the draws)
	const float zf = (float)z.clearDepth;
	uint32_t zbits;
	memcpy(&zbits, &zf, 4);
	const RDNA4Copy zfill = { 0, _depth.gpuBase, _depth && z.loadAction == MTLLoadActionClear ? _depth.depthBytes : 0, zbits };
	const RDNA4Copy sfill = { 0, _stencil.gpuBase + _stencil.depthBytes, _stencil && sa.loadAction == MTLLoadActionClear ? _stencil.stencilBytes : 0,
		                      (sa.clearStencil & 0xff) * 0x01010101u };
	if (zfill.bytes || sfill.bytes) {
		RDNA4MTLDevice *device = (RDNA4MTLDevice *)commandBuffer.device;
		const BOOL clearZ = zfill.bytes != 0;
		const BOOL clearS = sfill.bytes != 0;
		RDNA4MTLTexture *ds = clearZ ? _depth : _stencil;
		RDNA4MTLTexture *dsTarget = nil;
		RDNA4MTLRenderPipeline *dsPipe = nil;
		if ((zfill.bytes + sfill.bytes >= kDrawClearBytes || (_depth.dcc || _stencil.dcc)) &&
		    (!clearZ || (isfinite(zf) && zf >= 0.0f && zf <= 1.0f)) &&
		    ds && ds.width <= 16384 && ds.height <= 16384 &&
		    (!clearZ || !clearS || (_depth.width == _stencil.width && _depth.height == _stencil.height && _depth.samples == _stencil.samples))) {
			dsTarget = (_targets[0] && _targets[0].samples == ds.samples && _targets[0].width == ds.width && _targets[0].height == ds.height &&
			            !(_targets[0].gpuBase & 0xff) && (_targets[0].samples > 1 || _targets[0].tiled2D || !(_targets[0].rowBytes & 0xff)))
			         ? _targets[0]
			         : [device standInFor:ds];
			dsPipe = (RDNA4MTLRenderPipeline *)[device depthClearPipelineForDepth:(clearZ ? _depth.pixelFormat : MTLPixelFormatInvalid)
			                                                               stencil:(clearS ? _stencil.pixelFormat : MTLPixelFormatInvalid)
			                                                               samples:ds.samples];
		}
		const float clearZVal = clearZ ? zf : 0.0f;
		__unsafe_unretained id<MTLBuffer> zBuf = nil;
		NSUInteger zOff = 0;
		if (dsTarget && dsPipe)
			[commandBuffer stage:&clearZVal length:sizeof clearZVal into:&zBuf offset:&zOff];
		// Fused color 0 + depth/stencil clear: when the depth clear's draw targets colour attachment 0 (the depth's size and samples, and
		// attachment 0 is its draw clear), write the colour too in the same draw and skip its own clear draw below.
		BOOL fused = NO;
		__unsafe_unretained id<MTLBuffer> cBuf = nil;
		NSUInteger cOff = 0;
		if (dsTarget && dsPipe && zBuf && zBuf.gpuAddress && _targets[0] && clearDrawStart < drawClears && clearAt[clearDrawStart] == 0 &&
		    fusedClearOn() && dsTarget == _targets[0]) {
			RDNA4MTLRenderPipeline *fp = (RDNA4MTLRenderPipeline *)[device fusedClearPipelineForColor:_targets[0].pixelFormat
			                                                                                       depth:(clearZ ? _depth.pixelFormat : MTLPixelFormatInvalid)
			                                                                                     stencil:(clearS ? _stencil.pixelFormat : MTLPixelFormatInvalid)
			                                                                                     samples:ds.samples];
			const MTLClearColor c = clearTo[clearDrawStart];
			const float colour[4] = { (float)c.red, (float)c.green, (float)c.blue, (float)c.alpha };
			if (fp)
				[commandBuffer stage:colour length:sizeof colour into:&cBuf offset:&cOff];
			if (fp && cBuf && cBuf.gpuAddress) {
				dsPipe = fp;
				fused = YES;
			}
		}
		if (dsTarget && dsPipe && zBuf && zBuf.gpuAddress) {
			[commandBuffer hold:dsTarget];
			if (fused)
				[commandBuffer hold:_targets[0]];
			if (clearS)
				[commandBuffer hold:_stencil];
			const uint64_t zBufGpu = zBuf.gpuAddress + zOff;
			const uint64_t cBufGpu = fused ? cBuf.gpuAddress + cOff : 0;
			const uint32_t sRef = (sa.clearStencil & 0xff) * 0x101u;
			__unsafe_unretained RDNA4MTLDevice *dev = device;
			RDNA4MTLTexture *depthTex = clearZ ? _depth : nil;
			RDNA4MTLTexture *stencilTex = clearS ? _stencil : nil;
			const uint32_t dsW = (uint32_t)ds.width, dsH = (uint32_t)ds.height;
			[commandBuffer recordDraw:^NSError * {
				RDNA4Draw cd = {};
				cd.type = MTLPrimitiveTypeTriangle;
				cd.count = 3;
				cd.instances = 1;
				cd.viewport[2] = (float)dsW;
				cd.viewport[3] = (float)dsH;
				cd.depthRange[0] = 0.0f;
				cd.depthRange[1] = 1.0f;
				cd.scissor[2] = cd.covered[2] = dsW;
				cd.scissor[3] = cd.covered[3] = dsH;
				cd.depthOnly = fused ? 0 : 1;
				cd.table[0][0] = zBufGpu;
				if (fused)
					cd.table[1][0] = cBufGpu;   // the colour clear's [buffer(0)]
				cd.depthWidth = dsW;
				cd.depthHeight = dsH;
				if (depthTex) {
					cd.depthGpu = depthTex.gpuBase;
					cd.depthCompare = MTLCompareFunctionAlways;
					cd.depthWrite = YES;
					if (depthTex.hizGpu && !stencilTex) {
						cd.hizGpu = depthTex.hizGpu;
						cd.hizWidth = depthTex.hizWidth;
						cd.hizHeight = depthTex.hizHeight;
					}
				}
				if (stencilTex) {
					cd.stencilGpu = stencilTex.gpuBase + stencilTex.depthBytes;
					cd.stencilDepthControl = 1u | (1u << 7) | ((uint32_t)MTLCompareFunctionAlways << 8) | ((uint32_t)MTLCompareFunctionAlways << 20);
					cd.stencilControl = 0x00333333u;
					cd.stencilReadMask = 0xffffu;
					cd.stencilWriteMask = 0xffffu;
					cd.stencilRef = sRef;
				}
				if (fused) {
					if (NSError *heldSync = [dsTarget.held sync])
						return heldSync;
				}
				NSError *why = [dev draw:&cd pipeline:dsPipe target:dsTarget beside:NULL];
				if (!why) {
					if (fused)
						[commandBuffer drewInto:dsTarget];
					if (depthTex) {
						depthTex.hizValid = cd.hizGpu != 0;
						[dev trackDrawWrite:depthTex];
					}
					if (stencilTex)
						[dev trackDrawWrite:stencilTex];
				}
				return why;
			}];
			if (fused)
				clearDrawStart = 1;
		} else {
			RDNA4MTLTexture *depthTex = clearZ ? _depth : nil;
			[commandBuffer recordDraw:^NSError * {
				if (depthTex)
					depthTex.hizValid = NO;
				RDNA4Copy fills[2];
				uint32_t n = 0;
				if (zfill.bytes)
					fills[n++] = zfill;
				if (sfill.bytes)
					fills[n++] = sfill;
				return [device gpuBarrier:fills count:n];
			}];
		}
	}
	// The colour clears no 32-bit fill makes, as draws: before, the CPU's (a drain, then 66 MB of a 4K RGBA16Float target every frame of
	// MetalQuake's, 4-7 ms with the card idle) or not done at all for a target in the card's memory only (2026-11-24)
	for (NSUInteger k = clearDrawStart; k < drawClears; k++) {
		RDNA4MTLTexture *t = _targets[clearAt[k]];
		const MTLClearColor c = clearTo[k];
		id<MTLRenderPipelineState> p = clearPipeline((RDNA4MTLDevice *)commandBuffer.device, t.pixelFormat, t.samples, clearAt[k]);
		if (!p) {
			[commandBuffer record:^NSError * {
				[t clearTo:c];
				[commandBuffer drewInto:t];
				return nil;
			}];
			continue;
		}
		const float colour[4] = { (float)c.red, (float)c.green, (float)c.blue, (float)c.alpha };
		[self setRenderPipelineState:p];
		[self setFragmentBytes:colour length:sizeof colour atIndex:0];
		_skipTargetRefresh = YES;
		[self drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
		_skipTargetRefresh = NO;
	}
	if (drawClears > clearDrawStart) {   // as a new pass is: no pipeline, fragment buffer 0 unbound
		_pipeline = nil;
		[self bind:1 buffer:nil offset:0 index:0];
	}
	return self;
}

- (void)setStencilReferenceValue:(uint32_t)ref { _stencilRef = (ref & 0xff) * 0x101u; }
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back { _stencilRef = (front & 0xff) | (back & 0xff) << 8; }
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)i { if (i < 8) _store[i] = action; }

- (void)setDepthStencilState:(id<MTLDepthStencilState>)state
{
	_depthState = [(id)state isKindOfClass:[RDNA4MTLDepthStencilState class]] ? (RDNA4MTLDepthStencilState *)state : nil;
}

- (void)setVertexTexture:(__unsafe_unretained id<MTLTexture>)t atIndex:(NSUInteger)i
{
	if (i >= kMaxTextures)
		return;

	_textures[0][i] = t;
	[_commandBuffer hold:t];
	[_commandBuffer uses:t];
}
- (void)setFragmentTexture:(__unsafe_unretained id<MTLTexture>)t atIndex:(NSUInteger)i
{
	if (i >= kMaxTextures)
		return;

	_textures[1][i] = t;
	[_commandBuffer hold:t];
	[_commandBuffer uses:t];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { if (i < kStageTextures) _samplers[0][i] = s; }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { if (i < kStageTextures) _samplers[1][i] = s; }
// several at once (MetalQuake's status bar: answered as missing, its textures were never bound, 2026-11-21)
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained[])t withRange:(NSRange)r
{
	for (NSUInteger i = 0; i < r.length; i++)
		[self setVertexTexture:t[i] atIndex:r.location + i];
}
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained[])t withRange:(NSRange)r
{
	for (NSUInteger i = 0; i < r.length; i++)
		[self setFragmentTexture:t[i] atIndex:r.location + i];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])s withRange:(NSRange)r
{
	for (NSUInteger i = 0; i < r.length; i++)
		[self setVertexSamplerState:s[i] atIndex:r.location + i];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])s withRange:(NSRange)r
{
	for (NSUInteger i = 0; i < r.length; i++)
		[self setFragmentSamplerState:s[i] atIndex:r.location + i];
}
// ponytail: the LOD clamps are the sampler's own, not these (Apple's GL-on-Metal renderer sets samplers so, 2026-11-21)
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { [self setVertexSamplerState:s atIndex:i]; }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { [self setFragmentSamplerState:s atIndex:i]; }

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
{
	[self record:type start:0 count:count instances:instances baseInstance:0 indices:indexBuffer offset:offset type:indexType];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)offset
{
	[self record:type start:0 count:count instances:1 baseInstance:0 indices:indexBuffer offset:offset type:indexType];
}

// The base vertex as the first vertex: the vertex stage adds it (USER_DATA_GS_2) to the vertex id of indexed draws as of others. Apple's
// GL-on-Metal renderer draws so: answered as a missing selector, every GL draw was dropped (2026-11-21).
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance
{
	[self record:type start:(NSUInteger)(uint32_t)baseVertex count:count instances:instances baseInstance:baseInstance indices:indexBuffer
	      offset:offset type:indexType];
}
// Indirect: the arguments read when the draw runs (record:'s block)
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)offset indirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)indirectOffset
{
	_indirect = indirect, _indirectOffset = indirectOffset;
	[self record:type start:0 count:0 instances:1 baseInstance:0 indices:indexBuffer offset:offset type:indexType];
	_indirect = nil;
}
- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)indirectOffset
{
	_indirect = indirect, _indirectOffset = indirectOffset;
	[self record:type start:0 count:0 instances:1 baseInstance:0 indices:nil offset:0 type:MTLIndexTypeUInt16];
	_indirect = nil;
}
- (void)setDepthStoreAction:(MTLStoreAction)action {}   // ponytail: depth is kept on the card for the texture's life either way
- (void)setStencilStoreAction:(MTLStoreAction)action {}   // (and stencil)
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before { }   // draws in order
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained[])r count:(NSUInteger)count afterStages:(MTLRenderStages)after
                      beforeStages:(MTLRenderStages)before { }   // (as above)
- (void)textureBarrier { }   // (as above)
- (void)pushDebugGroup:(NSString *)name { }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(NSString *)name { }

// ponytail: no occlusion counters: a query answers "visible" (boolean 1, counting the viewport's pixels), so occlusion culling culls nothing
// and nothing vanishes; real counts need the colour block's ZPASS_DONE counters around each query
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{
	__unsafe_unretained id<MTLBuffer> b = _visibility;
	if (mode == MTLVisibilityResultModeDisabled || !b || offset + 8 > b.length)
		return;
	const uint64_t value = mode == MTLVisibilityResultModeBoolean ? 1 : (uint64_t)_viewport.width * (uint64_t)_viewport.height;
	[_commandBuffer hold:b];
	[_commandBuffer recordDraw:^NSError * {
		if ([(id)b isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)b).vram) {
			const kern_return_t kr = [(RDNA4MTLBuffer *)b writeVramAt:offset from:&value length:8];
			return kr ? rdna4Error(@"writing a visibility result", kr) : nil;
		}
		if (b.contents)
			memcpy((uint8_t *)b.contents + offset, &value, 8);
		return nil;
	}];
}
- (void)setLineWidth:(float)width {}                    // ponytail: lines are one pixel wide

- (id<MTLDevice>)device { return _commandBuffer.device; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state
{
	if (_pipeline != state)
		[_commandBuffer hold:state];   // (the draws capture it unretained)
	_pipeline = (RDNA4MTLRenderPipeline *)state;
}

// (parameters unretained, as the setters': the caller owns them for the call, and ARC's retain and release of each, around hold:, were a
// tenth of recording a draw: the staging chunk's count bounced between threads, OpenMW 2026-12-03)
- (void)bind:(unsigned)stage buffer:(__unsafe_unretained id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index
{
	if (index >= kTableBuffers) {
		RLOG(@"RDNA4MTL: buffer index %lu: only 0-%d so far", (unsigned long)index, kTableBuffers - 1);
		return;
	}
	if (_bound[stage][index] != buffer)
		[_commandBuffer hold:buffer];
	_bound[stage][index] = buffer;
	_addresses[stage][index] = buffer ? buffer.gpuAddress + offset : 0;
	[_commandBuffer uses:buffer];
}

// What of the target a draw can write (d->covered): for a vertex shader whose position is a buffer's matrix times an attribute (POSM), its
// vertices so transformed, bounded, a pixel around them, within the scissor. Left the scissor: more than 256 vertices, a vertex at or behind
// the eye (w <= 0), an attribute not of floats or not per vertex, data the CPU does not see. ponytail: read when the draw is encoded, so
// vertices written after it and before the commit are not seen (Core Animation writes them first).
- (void)bound:(RDNA4Draw *)d pipeline:(RDNA4MTLRenderPipeline *)p indices:(id<MTLBuffer>)ib offset:(NSUInteger)io type:(MTLIndexType)it
{
	uint32_t a, m;
	if (![p positionFrom:&a matrix:&m] || !d->count || d->count > 256 || d->instances != 1)
		return;
	const uint32_t *rec = p.attributes + 4 * a, bi = rec[2] & 0xff, kind = rec[2] >> 8 & 15, comps = rec[2] >> 12 & 7;
	if (kind || comps < 2 || comps > 4 || (rec[2] >> 16 & 0xff) != MTLVertexStepFunctionPerVertex || bi >= kTableBuffers)
		return;
	id<MTLBuffer> vb = _bound[0][bi], mb = _bound[0][m];
	auto isVram = [](id<MTLBuffer> b) {
		return [(id)b isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)b).vram;
	};
	if (isVram(vb) || isVram(mb) || isVram(ib))
		return;
	const uint8_t *vp = (const uint8_t *)vb.contents, *mp = (const uint8_t *)mb.contents, *ix = (const uint8_t *)ib.contents;
	const NSUInteger vo = (NSUInteger)(_addresses[0][bi] - vb.gpuAddress), mo = (NSUInteger)(_addresses[0][m] - mb.gpuAddress);
	const NSUInteger ixBytes = it == MTLIndexTypeUInt32 ? 4 : 2;
	if (!vp || !mp || mo + 64 > mb.length || (ib && (!ix || io + d->count * ixBytes > ib.length)))
		return;
	float M[16], lo[2] = { INFINITY, INFINITY }, hi[2] = { -INFINITY, -INFINITY };   // M: column-major
	const uint32_t stride = (d->dynamicAttributes & (1u << a)) ? d->strides[a] : rec[1];
	memcpy(M, mp + mo, sizeof M);
	for (uint32_t i = 0; i < d->count; i++) {
		const uint32_t raw = !ib ? i : ixBytes == 4 ? ((const uint32_t *)(ix + io))[i] : ((const uint16_t *)(ix + io))[i];
		if (ib && raw == (ixBytes == 4 ? 0xffffffffu : 0xffffu))   // a strip's restart
			continue;
		const uint32_t v = d->start + raw;
		const NSUInteger at = vo + (NSUInteger)v * stride + rec[0];
		if (at + 4 * comps > vb.length)
			return;
		float x[4] = { 0, 0, 0, 1 }, c[4];
		memcpy(x, vp + at, 4 * comps);
		for (int r = 0; r < 4; r++)
			c[r] = M[r] * x[0] + M[4 + r] * x[1] + M[8 + r] * x[2] + M[12 + r] * x[3];
		if (!(c[3] > 1e-6f))
			return;
		const float px = d->viewport[0] + (c[0] / c[3] + 1) * 0.5f * d->viewport[2], py = d->viewport[1] + (1 - c[1] / c[3]) * 0.5f * d->viewport[3];
		if (!isfinite(px) || !isfinite(py))
			return;
		lo[0] = fminf(lo[0], px), lo[1] = fminf(lo[1], py), hi[0] = fmaxf(hi[0], px), hi[1] = fmaxf(hi[1], py);
	}
	const int64_t sx = d->scissor[0], sy = d->scissor[1], sx2 = sx + d->scissor[2], sy2 = sy + d->scissor[3];
	const int64_t x0 = MAX((int64_t)floorf(lo[0]) - 1, sx), y0 = MAX((int64_t)floorf(lo[1]) - 1, sy);
	const int64_t x1 = MIN((int64_t)ceilf(hi[0]) + 1, sx2), y1 = MIN((int64_t)ceilf(hi[1]) + 1, sy2);
	if (!(lo[0] <= hi[0]) || x0 >= x1 || y0 >= y1) {   // nothing (every index a restart, or all outside the scissor)
		d->covered[2] = d->covered[3] = 0;
		return;
	}
	d->covered[0] = (uint32_t)x0, d->covered[1] = (uint32_t)y0, d->covered[2] = (uint32_t)(x1 - x0), d->covered[3] = (uint32_t)(y1 - y0);
}

- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bind:0 buffer:b offset:o index:i]; }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i
{
	if (i >= kTableBuffers)
		return;
	[self bind:0 buffer:b offset:o index:i];
	_vertexStrides[i] = b && stride <= UINT32_MAX ? (uint32_t)stride : 0;
}
- (void)setVertexBufferOffset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i API_AVAILABLE(macos(14.0))
{
	if (i < kTableBuffers)
		[self setVertexBuffer:_bound[0][i] offset:o attributeStride:stride atIndex:i];
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained[])b offsets:(const NSUInteger[])o attributeStrides:(const NSUInteger[])strides
               withRange:(NSRange)r
{
	for (NSUInteger i = 0; i < r.length; i++)
		[self setVertexBuffer:b[i] offset:o[i] attributeStride:strides[i] atIndex:r.location + i];
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i
{
	[self setVertexBytes:bytes length:length atIndex:i];
	if (i < kTableBuffers)
		_vertexStrides[i] = stride <= UINT32_MAX ? (uint32_t)stride : 0;
}
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bind:1 buffer:b offset:o index:i]; }
- (void)setVertexAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)i
{
	[self bind:0 buffer:structureMemory(as) offset:0 index:i];
}
- (void)setFragmentAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)i
{
	[self bind:1 buffer:structureMemory(as) offset:0 index:i];
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger at = 0;
	__unsafe_unretained id<MTLBuffer> chunk = nil;   // (kept by the command buffer)
	[_commandBuffer stage:bytes length:length into:&chunk offset:&at];
	[self bind:0 buffer:chunk offset:at index:index];
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger at = 0;
	__unsafe_unretained id<MTLBuffer> chunk = nil;   // (kept by the command buffer)
	[_commandBuffer stage:bytes length:length into:&chunk offset:&at];
	[self bind:1 buffer:chunk offset:at index:index];
}

- (void)setViewport:(MTLViewport)viewport { _viewport = viewport; }
- (void)setScissorRect:(MTLScissorRect)rect { _scissor = rect; }
// ponytail: one viewport and scissor (the first of several: Maps passes one); no depth bias, depth clipped (Metal's default)
- (void)setViewports:(const MTLViewport[])v count:(NSUInteger)n { if (n) _viewport = v[0]; }
- (void)setScissorRects:(const MTLScissorRect[])r count:(NSUInteger)n { if (n) _scissor = r[0]; }
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp { }
- (void)setDepthClipMode:(MTLDepthClipMode)mode { }
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
	_blendColour[0] = r, _blendColour[1] = g, _blendColour[2] = b, _blendColour[3] = a;
}
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (i < kTableBuffers) [self bind:0 buffer:_bound[0][i] offset:o index:i]; }
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { if (i < kTableBuffers) [self bind:1 buffer:_bound[1][i] offset:o index:i]; }
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained[])b offsets:(const NSUInteger[])o withRange:(NSRange)r
{
	for (NSUInteger i = 0; i < r.length; i++)
		[self bind:0 buffer:b[i] offset:o[i] index:r.location + i];
}
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained[])b offsets:(const NSUInteger[])o withRange:(NSRange)r
{
	for (NSUInteger i = 0; i < r.length; i++)
		[self bind:1 buffer:b[i] offset:o[i] index:r.location + i];
}
- (void)setCullMode:(MTLCullMode)mode { _cull = mode; }      // ponytail: of OpenGL's draws only; Metal's cull nothing (CA's quads face the viewer)
- (void)setFrontFacingWinding:(MTLWinding)winding { _winding = winding; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode { }
// AMD's Metal driver's private call, which Apple's GL-on-Metal renderer makes on AMD's device (see the device's className): GL's provoking
// vertex, 1 the last (GL_LAST_VERTEX_CONVENTION, GL's default), 0 the first (Metal's).
- (void)setProvokingVertexMode:(NSUInteger)mode { _provokingLast = mode == 1; }

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
          baseInstance:(NSUInteger)baseInstance
{
	[self record:type start:start count:count instances:instances baseInstance:baseInstance indices:nil offset:0 type:MTLIndexTypeUInt16];
}

// One draw with everything bound now: buffers, textures and samplers (as T#s and S#s), the viewport, the depth attachment and state, indices.
- (void)record:(MTLPrimitiveType)type start:(NSUInteger)start count:(NSUInteger)count instances:(NSUInteger)instances
    baseInstance:(NSUInteger)baseInstance indices:(id<MTLBuffer>)indexBuffer offset:(NSUInteger)indexOffset type:(MTLIndexType)indexType
{
	// what it autoreleases freed here: OpenSceneGraph draws on a thread that never drains a pool, and the draws' kept buffers
	// (staging chunks, kernel tables) piled up in it until the client's host quota ran out (OpenMW, 2026-11-22)
	// (RDNA4_NOENCODE, a measurement) the draw counted and dropped as it is encoded: what the app and Apple's GL layer make of a frame
	// without this driver's per-draw work on their thread
	static const BOOL noEncode = getenv("RDNA4_NOENCODE") != nullptr;
	if (noEncode) {
		statAdd(kStatDraws, 1);
		return;
	}
	@autoreleasepool {
		const StatTime timed { kStatRecordUs };
		id<MTLBuffer> indirect = _indirect;   // an indirect draw's arguments: read when it runs (written on the card by then, below)
		const NSUInteger indirectOffset = _indirectOffset;
		[_commandBuffer uses:indexBuffer];
		[_commandBuffer uses:indirect];

		if (indirect)
			[_commandBuffer hold:indirect];
		// Made once, zeroed, and shared with the step that runs it (not built on the stack and copied into the block, 3 KB twice a draw).
		// One allocation: kept in a command buffer's store of 16-step blocks (53 KB each, outside malloc's small zone) instead, OpenMW ran
		// 8 % slower (2026-12-03).
		const std::shared_ptr<DrawStep> step = std::make_shared<DrawStep>();
		RDNA4Draw &d = step->d;
		const uint32_t *pipelineVs = _pipeline ? _pipeline.vs : nullptr, *pipelinePs = _pipeline ? _pipeline.ps : nullptr;
		d.type = (uint32_t)type, d.start = (uint32_t)start, d.count = (uint32_t)count, d.instances = (uint32_t)instances;
		d.baseInstance = (uint32_t)baseInstance;
		d.provokingLast = _provokingLast;
		d.viewport[0] = (float)_viewport.originX, d.viewport[1] = (float)_viewport.originY;
		d.viewport[2] = (float)_viewport.width, d.viewport[3] = (float)_viewport.height;
		d.depthRange[0] = (float)_viewport.znear, d.depthRange[1] = (float)_viewport.zfar;
		d.openGLClip = _pipeline && _pipeline.openGLClip;
		d.faceCull = (_cull == MTLCullModeFront ? 1 : _cull == MTLCullModeBack ? 2 : 0) | (_winding == MTLWindingClockwise ? 4 : 0);
		d.scissor[0] = (uint32_t)_scissor.x, d.scissor[1] = (uint32_t)_scissor.y;
		d.scissor[2] = (uint32_t)_scissor.width, d.scissor[3] = (uint32_t)_scissor.height;
		memcpy(d.blendColour, _blendColour, sizeof d.blendColour);
		memcpy(d.table, _addresses, sizeof d.table);
		// Several attributes can share a buffer. Keep the pipeline immutable across draws and encoders.
		d.dynamicAttributes = _pipeline.dynamicAttributes;
		for (uint32_t bits = d.dynamicAttributes; bits; bits &= bits - 1) {
			const unsigned a = __builtin_ctz(bits);
			d.strides[a] = _vertexStrides[_pipeline.attributes[4 * a + 2] & 0xff];
		}
		// (what it uses is kept by the command buffer: its buffers and textures when bound, hold:, the rest below)
		NSMutableArray<RDNA4MTLTexture *> *shadowed = nil;   // read through copies made current before the draw
		const BOOL wantsLevels = _pipeline && ((pipelineVs[7] | pipelinePs[7]) >> 16 & 1);
		// (the textures bound only: a buffer for all 2 x 16, 7 KB made and zeroed for each such draw, cost the app's thread)
		if (wantsLevels)
			step->levels.reserve((__builtin_popcount([_pipeline texturesOf:0] & 0xffff) + __builtin_popcount([_pipeline texturesOf:1] & 0xffff)) *
			                     (RDNA4_MTLC_LEVELS - 1) * 8);
		const BOOL wantsHandles = _pipeline && (([_pipeline texturesOf:0] | [_pipeline texturesOf:1]) & RDNA4_MTLC_TXRD_HANDLES);
		NSMutableData *handles = wantsHandles ? [NSMutableData dataWithLength:2 * kHandleTextures * 8] : nil;
		for (int st = 0; st < 2; st++) {
			// the textures its shaders use only: one left bound by an earlier draw is not read, made current, waited for or copied (Core
			// Animation's target, left bound, was a copy of it for every draw of Vfx / Xc, 2026-11-20)
			const uint32_t uses = _pipeline ? [_pipeline texturesOf:st] : 0xffff;
			for (int i = 0; i < kTextures; i++) {
				if ((uses >> i & 1) && [(id)_textures[st][i] isKindOfClass:[RDNA4MTLTexture class]] && ((RDNA4MTLTexture *)_textures[st][i]).sampleable) {
					RDNA4MTLTexture *t = (RDNA4MTLTexture *)_textures[st][i];
					[t descriptor:d.textures[st][i]];
					if (wantsLevels && i < kStageTextures) {   // (the helper refuses levels of textures 16-30)
						const size_t at = step->levels.size();
						step->levels.resize(at + (RDNA4_MTLC_LEVELS - 1) * 8);
						for (NSUInteger l = 1; l < RDNA4_MTLC_LEVELS; l++)
							[t descriptor:&step->levels[at + (l - 1) * 8] level:l];
						d.levelMask[st] |= 1u << i;
					}
					if (t.shadowed)
						[shadowed ?: (shadowed = [NSMutableArray array]) addObject:t];
					step->reads.push_back({ (uint32_t)st, (uint32_t)i, t });
				}
				if (i < kStageTextures && [(id)_samplers[st][i] isKindOfClass:[RDNA4MTLSamplerState class]])
					memcpy(d.samplers[st][i], ((RDNA4MTLSamplerState *)_samplers[st][i]).words, 16);
			}
			// textures 31-127: their T# slots (gpuResourceID writes the T# as it is now), unbound ones the spare texel's
			for (int i = kTextures; handles && (uses & RDNA4_MTLC_TXRD_HANDLES) && i < kMaxTextures; i++) {
				RDNA4MTLTexture *t = [(id)_textures[st][i] isKindOfClass:[RDNA4MTLTexture class]] ? (RDNA4MTLTexture *)_textures[st][i] : nil;
				const uint64_t slot = t ? t.gpuResourceID._impl : 0;
				((uint64_t *)handles.mutableBytes)[st * kHandleTextures + (i - kTextures)] = slot ?: [(RDNA4MTLDevice *)self.device spareHandle];
				if (!t || !t.sampleable)
					continue;
				if (t.shadowed)
					[shadowed ?: (shadowed = [NSMutableArray array]) addObject:t];
				step->reads.push_back({ (uint32_t)st, (uint32_t)i, t });
			}
		}
		// A fragment may store to an IOSurface through a texture argument even with every colour attachment masked off.
		// Record only its writable slots. A read-only texture can also have ShaderWrite usage.
		const uint32_t *fragmentWrites = _pipeline.fragmentWrites;
		NSMutableArray<RDNA4MTLTexture *> *writtenSurfaces = nil;
		for (unsigned word = 0; fragmentWrites && word < kMaxTextures / 32; word++) {
			for (uint32_t bits = fragmentWrites[word]; bits; bits &= bits - 1) {
				id tex = _textures[1][word * 32 + __builtin_ctz(bits)];
				if (![tex isKindOfClass:[RDNA4MTLTexture class]])
					continue;
				RDNA4MTLTexture *t = tex;
				if (t.onSurface && t.sampleable) {
					[_commandBuffer writesTo:t];
					[writtenSurfaces ?: (writtenSurfaces = [NSMutableArray array]) addObject:t];
				}
			}
		}
		if (pipelineVs && ((pipelineVs[7] >> 17) & 1)) {
			for (int i = 0; i < kTableBuffers; i++)
				markVramBufferGpuDirty(_bound[0][i]);
		}
		if (pipelinePs && ((pipelinePs[7] >> 17) & 1)) {
			for (int i = 0; i < kTableBuffers; i++)
				markVramBufferGpuDirty(_bound[1][i]);
		}
		if (indexBuffer) {
			d.indexGpu = indexBuffer.gpuAddress + indexOffset;
			d.indexBytes = indexType == MTLIndexTypeUInt32 ? 4 : 2;
			[_commandBuffer hold:indexBuffer];
		}
		if (_depthState && (_depth || _stencil)) {
			RDNA4MTLTexture *z = _depth ?: _stencil;
			d.depthWidth = (uint32_t)z.width;
			d.depthHeight = (uint32_t)z.height;
			[_commandBuffer hold:z];
		}
		// Z on only when it tests or writes something (the PV host's rule): with Z on, compare always and no write, a 4x pass's stencil writes
		// were lost in a pattern of 8x16-pixel tiles (mtlprobe nativestencil, 2026-11-20)
		if (_depth && _depthState && (_depthState.compare != MTLCompareFunctionAlways || _depthState.write)) {
			d.depthGpu = _depth.gpuBase;
			d.depthCompare = _depthState.compare;
			d.depthWrite = _depthState.write;
		}
		if (_stencil && _depthState) {
			d.stencilGpu = _stencil.gpuBase + _stencil.depthBytes;
			d.stencilDepthControl = _depthState.stencilDepthControl;
			d.stencilControl = _depthState.stencilControl;
			d.stencilReadMask = _depthState.readMask;
			d.stencilWriteMask = _depthState.writeMask;
			d.stencilRef = _stencilRef;
			[_commandBuffer hold:_stencil];
		}
		// The attachment it goes into, as the PV host's runDraw: the one other than 0 the fragment shader writes (its header's bits 28-30), or of
		// several it writes (bits 20-27) the first the pipeline writes (its mask) and the pass has a texture for.
		__unsafe_unretained RDNA4MTLRenderPipeline *pipeline = _pipeline;   // (unretained: see the compute encoder's)
		const uint32_t attr = pipeline ? pipelinePs[7] : 0, writes = attr >> 20 & 0xff;
		d.attachment = attr >> 28 & 7;
		for (uint32_t k = 0; k < 8; k++)
			if ((writes >> k & 1) && [pipeline blendOf:k][9] && _targets[k]) {
				d.attachment = k;
				break;
			}
		__unsafe_unretained RDNA4MTLTexture *target = _targets[d.attachment];   // (the stand-in below kept by the device)
		__unsafe_unretained RDNA4MTLDevice *device = (RDNA4MTLDevice *)self.device;
		__unsafe_unretained RDNA4MTLTexture *depthTarget = _depth;   // (trackDrawWrite: once the draw ran)
	const BOOL stencilActive = _stencil && _depthState && (_depthState.stencilDepthControl & 1u);
	const BOOL depthExport = _pipeline && ((_pipeline.ps[7] >> 19) & 1);
		// The other attachments it writes (Unity's deferred G-buffer: four): drawn with it by the colour block where the shader exports them
		// all (mrtExports, below), else each a draw of its own after it into that attachment (RDNA4_MTLC_TABLE_ATTACHMENT picks the value
		// the shader exports).
		NSMutableArray<NSNumber *> *more = nil;
		NSMutableArray<RDNA4MTLTexture *> *moreTargets = nil;
		// (a layered draw: once a layer, into that layer of each attachment; ponytail: the depth attachment's layer 0 for all)
		const NSUInteger layers = pipeline && (pipelineVs[7] >> 18 & 1) && _layered[d.attachment] ? _layerCount : 0;
		NSMutableArray *layerOf = layers ? [NSMutableArray arrayWithCapacity:8] : nil;   // {texture, level} of each attachment, or NSNull
		for (uint32_t k = 0; layers && k < 8; k++)
			[layerOf addObject:_layered[k] ? @[ _layered[k], @(_layeredLevel[k]) ] : (id)[NSNull null]];
		for (uint32_t k = d.attachment + 1; k < 8; k++)
			if ((writes >> k & 1) && [pipeline blendOf:k][9] && _targets[k]) {
				[more ?: (more = [NSMutableArray array]) addObject:@(k)];
				[moreTargets ?: (moreTargets = [NSMutableArray array]) addObject:_targets[k]];
			}
		// A pass of depth (and stencil) only (Unity's shadow maps): as if into a stand-in of the depth's size, colour not written. Refused
		// before: "a draw without ... a colour attachment", and the command buffer's later work with it (Daggerfall Unity, 2026-11-22).
		if (!target && (_depth || _stencil) && (target = [device standInFor:_depth ?: _stencil])) {
			d.depthOnly = 1;
			[_commandBuffer hold:target];
		}
		memcpy(d.covered, d.scissor, sizeof d.covered);
		if (pipeline)
			[self bound:&d pipeline:pipeline indices:indexBuffer offset:indexOffset type:indexType];
		d.levelT = step->levels.empty() ? NULL : step->levels.data();
		d.handles = (const uint64_t *)handles.bytes;
		if (pipeline && !pipeline.described) {   // what each pipeline's first draw binds: a hang's draw named (drainGfx), this says what it read
			pipeline.described = YES;
			NSMutableString *what = [NSMutableString stringWithFormat:@"pipeline %@: code vs 0x%llx fs 0x%llx, vs 0x%08x ps 0x%08x, vs rsrc %08x %08x, ps rsrc %08x %08x ena %08x addr %08x, blend",
			                                                          pipeline.names, pipeline.code, pipeline.code + RDNA4_TRI_PS_OFFSET, pipeline.vs[7], pipeline.ps[7], pipeline.vs[3], pipeline.vs[4],
			                                                          pipeline.ps[3], pipeline.ps[4], pipeline.ps[5], pipeline.ps[6]];
			for (int k = 2; k < 10; k++)
				[what appendFormat:@" %u", [pipeline blendOf:d.attachment][k]];
			for (int st = 0; st < 2; st++)
				for (int i = 0; i < kStageTextures; i++) {
					id<MTLTexture> t = _textures[st][i];
					if (t)
						[what appendFormat:@"; %s tex %d: %@ type %lu fmt %lu %lux%lux%lu lv %lu%s", st ? "fs" : "vs", i, NSStringFromClass([(id)t class]),
						                   (unsigned long)t.textureType, (unsigned long)t.pixelFormat, (unsigned long)t.width, (unsigned long)t.height,
						                   (unsigned long)t.depth, (unsigned long)t.mipmapLevelCount,
						                   [(id)t isKindOfClass:[RDNA4MTLTexture class]] && ((RDNA4MTLTexture *)t).shadowed ? " shadowed" : ""];
					if (_samplers[st][i]) {
						const uint32_t *w = (const uint32_t *)d.samplers[st][i];
						[what appendFormat:@"; %s smp %d: %08x %08x %08x %08x", st ? "fs" : "vs", i, w[0], w[1], w[2], w[3]];
					}
				}
			for (int i = 0; i < 16; i++)
				if (pipeline.attributes[4 * i + 2])
					[what appendFormat:@"; attr %d: %u %u 0x%x %u", i, pipeline.attributes[4 * i], (d.dynamicAttributes & (1u << i)) ? d.strides[i] : pipeline.attributes[4 * i + 1],
					                   pipeline.attributes[4 * i + 2], pipeline.attributes[4 * i + 3]];
			RLOG(@"RDNA4MTL trace: %@", what);
			// RDNA4MTL_DUMP=1 in the process's environment: both stages' RGFX blobs (header, code, value table) in hex, for disassembling
			// a hung draw's shaders (issue 23's Dawn pipeline in a sandboxed GPU process, which cannot write files)
			static const BOOL dump = getenv("RDNA4MTL_DUMP") != nullptr;
			for (int st = 0; dump && st < 2; st++) {
				const uint32_t *h = st ? pipeline.ps : pipeline.vs;
				const uint32_t words = kHead + h[2] / 4 + 2 * (h[7] & 0xffff);
				for (uint32_t at = 0; at < words; at += 64) {
					NSMutableString *hex = [NSMutableString string];
					for (uint32_t i = at; i < words && i < at + 64; i++)
						[hex appendFormat:@"%08x", h[i]];
					RLOG(@"RDNA4MTL dump: code 0x%llx %s %u/%u %@", pipeline.code, st ? "fs" : "vs", at, words, hex);
				}
			}
		}
		// The target's copy current before it is drawn into, as the textures read: the whole copy goes back into the surface after the command
		// buffer. A texture of a surface another texture or the CPU had drawn, drawn into with load (Core Animation's partial repaints of
		// Safari's tiles), put its old copy, zeros, over the surface around what it drew: black under the menus (2026-11-22).
		if (!_skipTargetRefresh && target.shadowed && target.iosurface && ![shadowed containsObject:target])
			[shadowed ?: (shadowed = [NSMutableArray array]) addObject:target];
		NSArray<RDNA4MTLTexture *> *late = [_commandBuffer refreshShadows:shadowed];
		__unsafe_unretained RDNA4MTLCommandBuffer *cb = _commandBuffer;
		[_commandBuffer recordDraw:^NSError * {
			(void)handles;
			const BOOL refreshedShadow = [cb refreshLate:late];
			// As the PV host: a texture an earlier draw still in flight draws into is read after those draws (a barrier on the card), and the
			// draw's own target, read as a texture (Core Animation's backdrops), is read from a copy the card makes (the PV host's staged copy);
			// read in place while drawn, WindowServer's first native frames hung the gfx ring (2026-11-20).
			RDNA4Draw &dd = step->d;   // (run once: changed in place)
			static const BOOL tinyScissor = getenv("RDNA4_TINYSCISSOR") != nullptr;   // (diagnostic) a pixel a draw: what the card's shading costs
			if (tinyScissor)
				dd.scissor[2] = dd.scissor[3] = dd.covered[2] = dd.covered[3] = 1;
			// An indirect draw's arguments, as the PV host's: what wrote them (MoltenVK's culling kernels in vkQuake) ran before this step,
			// dispatches being waited for. MTLDraw(Indexed)PrimitivesIndirectArguments.
			if (indirect) {
				const NSUInteger argsBytes = dd.indexGpu ? 20 : 16;
				if (indirectOffset + argsBytes > indirect.length)
					return rdna4Error(@"an indirect draw's arguments outside its buffer", 0);
				uint32_t argsBuf[5] = {};
				const uint32_t *a = NULL;
				if ([(id)indirect isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)indirect).vram) {
					if (NSError *drainErr = [device drainGfx])
						return drainErr;
					const kern_return_t kr = [(RDNA4MTLBuffer *)indirect readVramAt:indirectOffset into:argsBuf length:argsBytes];
					if (kr)
						return rdna4Error(@"reading an indirect draw's arguments from VRAM", kr);
					a = argsBuf;
				} else {
					if (!indirect.contents)
						return rdna4Error(@"an indirect draw's arguments outside its buffer", 0);
					a = (const uint32_t *)((const uint8_t *)indirect.contents + indirectOffset);
				}
				dd.count = a[0], dd.instances = a[1];
				if (dd.indexGpu) {
					dd.indexGpu += (uint64_t)a[2] * dd.indexBytes;
					dd.start = a[3], dd.baseInstance = a[4];   // (the base vertex as the first vertex, as drawIndexed...baseVertex:)
				} else {
					dd.start = a[2], dd.baseInstance = a[3];
				}
				if (!dd.count || !dd.instances)
					return nil;
			}
			NSError *why = [target.held sync];
			for (size_t i = 0; i < step->reads.size() && !why; i++) {
				RDNA4Held *read = step->reads[i].texture.held;

				why = [read sync];
			}
			if (why)
				return why;
			BOOL barrier = refreshedShadow;
			RDNA4MTLTexture *fresh = nil;   // the target, copied before this draw
			RDNA4ReadCopy *freshCopy = nil;
			for (size_t i = 0; i < step->reads.size(); i++) {
				const DrawRead &r = step->reads[i];
				RDNA4MTLTexture *t = r.texture;
				// A writable fragment binding must keep its real descriptor, even when it aliases the colour target.
				const bool writesBinding = r.stage == 1 && fragmentWrites && (fragmentWrites[r.slot / 32] & (1u << (r.slot % 32)));
				if ((t != target || writesBinding) && [device drawnInFlight:t])
					barrier = YES;
				if (t == target && !writesBinding) {
					// Brought up to date before each such draw: Core Animation's draws read what the draws just before them drew, with or
					// without a barrier (copied once a pass, its glass and Safari's toolbar showed the desktop under the windows, 2026-11-20).
					// What was written since the last copy only, on the card: copied whole by the CPU (4K, 2000 in 5 s), it took WindowServer's
					// work queue 3.8 s of each 5 while windows moved.
					RDNA4ReadCopy *copy = target.readCopy;
					if (!copy)
						return rdna4Error(@"a draw reading its own target: no copy of it", 0);
					fresh = target;
					freshCopy = copy;
					[copy->_texture descriptor:dd.textures[r.stage][r.slot]];
				}
			}
			const uint32_t margin = readCopyMargin();
			static const BOOL nearOnly = !strcmp(getprogname(), "WindowServer");
			const uint32_t x0 = nearOnly && dd.covered[0] > margin ? dd.covered[0] - margin : 0;
			const uint32_t x1 = nearOnly ? (uint32_t)MIN((uint64_t)dd.covered[0] + dd.covered[2] + margin, (uint64_t)fresh.width) : (uint32_t)fresh.width;
			const uint32_t y0 = nearOnly && dd.covered[1] > margin ? dd.covered[1] - margin : 0;
			const uint32_t y1 = nearOnly ? (uint32_t)MIN((uint64_t)dd.covered[1] + dd.covered[3] + margin, (uint64_t)fresh.height) : (uint32_t)fresh.height;
			RDNA4MTLRenderPipeline *copyPipe = (readCopyDrawOn() && freshCopy && fresh.samples <= 1 && !fresh.isDepth &&
			                                    fresh.textureType == MTLTextureType2D && !fresh.hasCustomSwizzle &&
			                                    fresh.pixelFormat == freshCopy->_texture.pixelFormat)
			                                 ? (RDNA4MTLRenderPipeline *)[device copyPipelineForFormat:fresh.pixelFormat]
			                                 : nil;
			if (copyPipe) {
				RDNA4DirtyRect rects[kWrittenRanges];
				const uint32_t rn = (!nearOnly || (dd.covered[2] && dd.covered[3]))
				                  ? [freshCopy takeWrittenRects:rects x0:x0 y0:y0 x1:x1 y1:y1]
				                  : 0;
				if (rn > 0) {
					RDNA4Draw cd = {};
					cd.type = MTLPrimitiveTypeTriangle;
					cd.count = 3;
					cd.instances = 1;
					cd.viewport[2] = (float)fresh.width;
					cd.viewport[3] = (float)fresh.height;
					cd.depthRange[1] = 1.0f;
					RDNA4MTLTexture *srcView = rawView(fresh), *dstView = rawView(freshCopy->_texture);
					[srcView descriptor:cd.textures[1][0]];
					uint64_t copiedBytes = 0;
					for (uint32_t i = 0; i < rn; i++) {
						const uint32_t rw = rects[i].x1 - rects[i].x0, rh = rects[i].y1 - rects[i].y0;
						cd.scissor[0] = cd.covered[0] = rects[i].x0;
						cd.scissor[1] = cd.covered[1] = rects[i].y0;
						cd.scissor[2] = cd.covered[2] = rw;
						cd.scissor[3] = cd.covered[3] = rh;
						if ((why = [device draw:&cd pipeline:copyPipe target:dstView beside:NULL leadingBarrier:(i == 0) finishBarrier:(i + 1 == rn)]))
							return why;
						copiedBytes += (uint64_t)rw * rh * fresh.bpp;
					}
					statAdd(kStatSelfReads, 1);
					statAdd(kStatSelfReadBytes, copiedBytes);
				} else if (barrier && (why = [device gpuBarrier:NULL count:0])) {
					return why;
				}
			} else {
				if (fresh.tiled2D)
					return rdna4Error(@"a draw reading its own tiled target: no self-read copy pipeline", 0);
				uint64_t ranges[kWrittenRanges][2];
				uint32_t n = 0;
				if (freshCopy && (!nearOnly || (dd.covered[2] && dd.covered[3])))
					n = [freshCopy takeWritten:ranges x0:x0 y0:y0 x1:x1 y1:y1];   // 0: copied (or disjoint)
				RDNA4Copy copies[kWrittenRanges];
				for (uint32_t i = 0; i < n; i++)
					copies[i] = (RDNA4Copy){ fresh.gpuBase + (ranges[i][0] - fresh.identity), freshCopy->_texture.gpuBase + (ranges[i][0] - fresh.identity),
						                     ranges[i][1] - ranges[i][0] };
				if ((barrier || n) && (why = [device gpuBarrier:copies count:n]))
					return why;
			}
			if (!pipeline || !target)
				return rdna4Error(@"a draw without a render pipeline or a colour attachment of this device", 0);
			if (pipeline.broken)
				return nil;
			// Into all of them in one draw where the shader exports each (mrtExports), they are of the first's size and samples and the draw
			// reads none of them; else (layered and depth-only passes too) a draw a target, below. A draw a target ran the shaders once
			// for each and waited between them: an OpenGL shader pack's two to five attachments (Minecraft) took 7 to 10 times one's time.
			RDNA4Beside beside = {};
			bool together = pipeline.mrtExports && dd.attachment == 0 && more.count && !layers && !dd.depthOnly &&
			                [pipeline formatOf:0] == target.pixelFormat;
			for (NSUInteger i = 0; i < more.count && together; i++) {
				const uint32_t k = more[i].unsignedIntValue;
				RDNA4MTLTexture *t = moreTargets[i];
				together = (pipeline.mrtExports >> k & 1) && t.width == target.width && t.height == target.height && t.samples == target.samples &&
				           [pipeline formatOf:k] == t.pixelFormat && t.root != target.root;
				for (size_t j = 0; j < step->reads.size() && together; j++)
					together = step->reads[j].texture.root != t.root;
				beside.at[k] = t;
			}
			for (NSUInteger i = 0; i < more.count && together && !why; i++)
				why = [moreTargets[i].held sync];
			if (why)
				return why;

			const uint64_t t0 = nowUs();
			// attachment k's texture for layer l of a layered draw, else `plain`
			auto layerTarget = [&](uint32_t k, NSUInteger l, RDNA4MTLTexture *plain) -> RDNA4MTLTexture * {
				NSArray *of = layerOf ? layerOf[k] : nil;
				return [of isKindOfClass:[NSArray class]] ? [(RDNA4MTLTexture *)of[0] level:[of[1] unsignedIntegerValue] slice:l] : plain;
			};
			for (NSUInteger l = 0; l < MAX(layers, (NSUInteger)1) && !why; l++) {
				dd.layer = layers ? (uint32_t)l + 1 : 0;
				RDNA4MTLTexture *into = layerTarget(dd.attachment, l, target);
				// (diagnostic, RDNA4_SURFSEQ=<height>) when a draw samples which IOSurface of that height: a window's frames as WindowServer
				// composes them, a frame shown twice where one surface follows itself (bench/surfstat.sh)
				if (const char *size = diagEnv("RDNA4_SURFSEQ")) {
					const uint32_t h = (uint32_t)atoi(size), h2 = strchr(size, ',') ? (uint32_t)atoi(strchr(size, ',') + 1) : h;   // (one or two)
					for (size_t i = 0; i < step->reads.size(); i++) {
						RDNA4MTLTexture *t = step->reads[i].texture;
						if (t.iosurface && (t.height == h || t.height == h2))
							RLOG(@"RDNA4MTL surfseq: %llu %u at %u,%u %ux%u", nowUs(), IOSurfaceGetID(t.iosurface), dd.covered[0], dd.covered[1],
							     dd.covered[2], dd.covered[3]);
					}
				}
				if (dd.depthGpu && depthTarget && depthTarget.hizGpu) {
					if (!stencilActive && !depthExport && depthTarget.hizValid) {
						dd.hizGpu = depthTarget.hizGpu;
						dd.hizWidth = depthTarget.hizWidth;
						dd.hizHeight = depthTarget.hizHeight;
					} else if (dd.depthWrite) {
						depthTarget.hizValid = NO;
					}
				}
				why = into ? [device draw:&dd pipeline:pipeline target:into beside:together ? &beside : NULL] : nil;
				if (!why && into) {
					[cb drewInto:into];
					for (NSUInteger i = 0; i < more.count && together; i++)
						[cb drewInto:moreTargets[i]];
					for (RDNA4MTLTexture *t in writtenSurfaces) {
						[t wroteAll];
						[t heldRows:0 to:(uint32_t)t.height width:(uint32_t)t.width];
						[device trackDrawWrite:t];
						[cb drewInto:t];
					}
				}
				// the others: the same pixels (depth equal to what the first wrote, not written again; or, when it wrote none, the same test
				// against the same depth: Quake II's view weapon, drawn without depth writes, was left out of its motion pass's colour; stencil
				// tested, not written)
				for (NSUInteger i = 0; i < more.count && !why && !together; i++) {
					RDNA4Draw again = dd;
					again.attachment = more[i].unsignedIntValue;
					if (again.depthGpu && again.depthWrite)
						again.depthCompare = MTLCompareFunctionEqual, again.depthWrite = 0;
					again.stencilWriteMask = 0;
					RDNA4MTLTexture *t = layerTarget(again.attachment, l, moreTargets[i]);
					why = t ? [device draw:&again pipeline:pipeline target:t beside:NULL] : nil;
					if (!why)
						[cb drewInto:t];
				}
			}
			if (!why && dd.depthWrite)   // a draw sampling it next waits for it (a shadow map: drawn, then read in the same command buffer)
				[device trackDrawWrite:depthTarget];
			statAdd(kStatDraws, 1);
			statAdd(kStatDrawUs, nowUs() - t0);
			return why;
		}];
	}
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
{
	[self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instances baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
{
	[self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}

// A multisampled attachment's resolve (MultisampleResolve, StoreAndMultisampleResolve), as the PV host's resolveMsaa: rdna4_resolve
// (tools/metal/m3/kernels.metal, in src/mtlkernels.h) averages its samples into the resolve texture once the draws are done; an sRGB
// texture's (RGBA8, BGRA8 sRGB) rdna4_resolve_srgb, in linear light. Both read and write the pixels as stored: 8_8_8_8 or 16_16_16_16
// unorm, 10_10_10_2 for RGB10A2 and BGR10A2.
- (void)endEncoding
{
	RDNA4MTLCommandBuffer *cb = _commandBuffer;
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)cb.device;
	for (NSUInteger i = 0; i < 8; i++) {
		RDNA4MTLTexture *ms = _targets[i], *dst = _resolveTo[i];
		if (!dst || (_store[i] != MTLStoreActionMultisampleResolve && _store[i] != MTLStoreActionStoreAndMultisampleResolve))
			continue;
		if (dst.isDepth || dst.samples > 1 || dst.width != ms.width || dst.height != ms.height || dst.bpp != ms.bpp) {
			RLOG(@"RDNA4MTL: a resolve of a %lux%lu format %lu texture into a %lux%lu format %lu one: not done", (unsigned long)ms.width,
			     (unsigned long)ms.height, (unsigned long)ms.pixelFormat, (unsigned long)dst.width, (unsigned long)dst.height,
			     (unsigned long)dst.pixelFormat);
			continue;
		}
		const MTLPixelFormat f = ms.pixelFormat;
		const BOOL srgb = f == MTLPixelFormatRGBA8Unorm_sRGB || f == MTLPixelFormatBGRA8Unorm_sRGB;
		const uint32_t raw = ms.bpp < 4 ? ms.gfxFormat : f == MTLPixelFormatRGB10A2Unorm || f == MTLPixelFormatBGR10A2Unorm ? 36 : ms.bpp == 8 ? 57 : 42;
		const uint32_t sel = 4 | 5 << 3 | 6 << 6 | 7 << 9, w = (uint32_t)ms.width, h = (uint32_t)ms.height;
		const rdna4_program_t *ringProg = (!dst.held && ms.gpuBase && dst.gpuBase) ? [device resolveKernel:srgb] : NULL;
		if (ringProg && [device canDispatchOnRing:ringProg]) {
			uint32_t table[0x400 / 4] = {};
			msaaImage(table + RDNA4_MTLC_TABLE_TEXTURES / 4, ms.gpuBase, raw, sel, w, h, ms.samples == 4 ? 2 : 1, ms.dcc);
			if (dst.tiled2D)
				msaaImage(table + (RDNA4_MTLC_TABLE_TEXTURES + 32) / 4, dst.gpuBase, raw, sel, w, h, 0, dst.dcc, dst.dcc);
			else
				linearImage(table + (RDNA4_MTLC_TABLE_TEXTURES + 32) / 4, dst.gpuBase, raw, sel, w, h, (uint32_t)(dst.rowBytes / dst.bpp));
			__unsafe_unretained id<MTLBuffer> tb = nil;
			NSUInteger tbOff = 0;
			[cb stage:table length:sizeof table into:&tb offset:&tbOff];
			if (tb && tb.gpuAddress) {
				[cb hold:ms];
				[cb hold:dst];
				[cb hold:tb];
				const uint64_t tableGpu = tb.gpuAddress + tbOff;
				__unsafe_unretained RDNA4MTLCommandBuffer *cbWeak = cb;
				__unsafe_unretained RDNA4MTLDevice *devWeak = device;
				[cb recordDraw:^NSError * {
					struct __attribute__((packed)) { uint32_t dims[6]; uint64_t table; } args = { { 8, 8, 1, w, h, 1 }, tableGpu };
					const uint32_t groups[3] = { (w + 7) / 8, (h + 7) / 8, 1 }, size[3] = { 8, 8, 1 };
					RDNA4IndexJob job = {};
					NSError *why = [devWeak dispatchOnRing:ringProg groups:groups size:size args:(const uint8_t *)&args length:sizeof args indices:job];
					if (why)
						return why;
					[dst wroteAll];
					[dst heldRows:0 to:h width:w];
					[cbWeak drewInto:dst];
					return nil;
				}];
				continue;
			}
		}
		[cb record:^NSError * {
			const rdna4_program_t *prog = [device resolveKernel:srgb];
			if (!prog)
				return rdna4Error(@"the multisample resolve kernel", 0);
			NSError *why = [dst.held sync];
			if (!why && dst.held)
				why = [device drainGfx];   // (the held copy's fill went to the gfx ring, the dispatch to a compute queue)
			if (why)
				return why;
			uint32_t table[0x400 / 4] = {};
			msaaImage(table + RDNA4_MTLC_TABLE_TEXTURES / 4, ms.gpuBase, raw, sel, w, h, ms.samples == 4 ? 2 : 1, ms.dcc);
			if (dst.tiled2D)
				msaaImage(table + (RDNA4_MTLC_TABLE_TEXTURES + 32) / 4, dst.gpuBase, raw, sel, w, h, 0, dst.dcc, dst.dcc);
			else
				linearImage(table + (RDNA4_MTLC_TABLE_TEXTURES + 32) / 4, dst.gpuBase, raw, sel, w, h, (uint32_t)(dst.rowBytes / dst.bpp));
			id<MTLBuffer> tb = [device newBufferWithBytes:table length:sizeof table options:MTLResourceStorageModeShared];
			if (!tb)
				return rdna4Error(@"a multisample resolve's table", 0);
			struct __attribute__((packed)) { uint32_t dims[6]; uint64_t table; } args = { { 8, 8, 1, w, h, 1 }, tb.gpuAddress };
			const uint32_t groups[3] = { (w + 7) / 8, (h + 7) / 8, 1 }, size[3] = { 8, 8, 1 };
			const kern_return_t kr = rdna4_dispatch(device.gpu, prog, groups, size, &args, sizeof args, 1000, NULL);
			[dst wroteAll];
			[dst heldRows:0 to:h width:w];
			[cb drewInto:dst];
			return kr ? rdna4Error(@"a multisample resolve", kr) : nil;
		}];
	}
}

RDNA4_ANSWER_MISSING
@end

@interface RDNA4MTLAccelerationStructureEncoder : NSObject <MTLAccelerationStructureCommandEncoder>
- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer;
@end

@implementation RDNA4MTLAccelerationStructureEncoder {
	RDNA4MTLCommandBuffer *_commandBuffer;
}
@synthesize label;

- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer
{
	if ((self = [super init]))
		_commandBuffer = commandBuffer;
	return self;
}

- (id<MTLDevice>)device { return _commandBuffer.device; }

- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)as descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(id<MTLBuffer>)scratch scratchBufferOffset:(NSUInteger)offset
{
	markVramBufferGpuDirty(scratch);
	if ([(id)as isKindOfClass:[RDNA4MTLAccelerationStructure class]])
		markVramBufferGpuDirty(structureMemory(as));
	MTLAccelerationStructureDescriptor *d = [descriptor copy];   // as it is now: the app may change it before the commit
	[_commandBuffer record:^NSError * {
		if (![(id)as isKindOfClass:[RDNA4MTLAccelerationStructure class]])
			return rdna4Error(@"an acceleration structure of another device", 0);
		return [(RDNA4MTLAccelerationStructure *)as build:d];
	}];
}

// A refit is a build afresh (the build is the CPU's, in order with the GPU work before it: Quake II's lerped models). ponytail: whole
// rebuilds; keep the tree and recompute its boxes when refits show up in a profile.
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination scratchBuffer:(id<MTLBuffer>)scratch
               scratchBufferOffset:(NSUInteger)offset
{
	[self buildAccelerationStructure:destination ?: source descriptor:descriptor scratchBuffer:scratch scratchBufferOffset:offset];
}

- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination scratchBuffer:(id<MTLBuffer>)scratch
               scratchBufferOffset:(NSUInteger)offset options:(MTLAccelerationStructureRefitOptions)options
{
	[self refitAccelerationStructure:source descriptor:descriptor destination:destination scratchBuffer:scratch scratchBufferOffset:offset];
}

- (void)endEncoding { }

RDNA4_ANSWER_MISSING
@end

@interface RDNA4MTLBlitEncoder : NSObject <MTLBlitCommandEncoder>
- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer;
@end

// Blits by the CPU, in order with the rest: every buffer and colour texture of this device is shared memory. Depth textures (VRAM) are not
// blitted. ponytail: CPU copies; a DMA or compute copy when they show up in a profile.
@implementation RDNA4MTLBlitEncoder {
	RDNA4MTLCommandBuffer *_commandBuffer;
	std::vector<RDNA4Copy> _pendingSyncs;
	std::vector<RDNA4Copy> _pendingCopies;
	BOOL _pendingCopiesUploads;
}
@synthesize label;

- (instancetype)initWithCommandBuffer:(RDNA4MTLCommandBuffer *)commandBuffer
{
	if ((self = [super init]))
		_commandBuffer = commandBuffer;
	return self;
}

- (id<MTLDevice>)device { return _commandBuffer.device; }

- (void)flushPendingCopies
{
	if (_pendingCopies.empty())
		return;
	std::vector<RDNA4Copy> batch = std::move(_pendingCopies);
	_pendingCopies.clear();
	const BOOL uploads = _pendingCopiesUploads;
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)_commandBuffer.device;
	[_commandBuffer recordDraw:^NSError * {
		size_t idx = 0;
		while (idx < batch.size()) {
			uint32_t batchCount = 0;
			uint64_t batchBytes = 0;
			uint32_t batchPackets = 0;
			while (idx + batchCount < batch.size() && batchCount < 32) {
				const uint64_t cBytes = batch[idx + batchCount].bytes;
				const uint32_t cPackets = (uint32_t)((cBytes + (1ull << 25) - 1) >> 25) ?: 1;
				if (batchCount && (batchBytes + cBytes > (512ull << 20) || batchPackets + cPackets > 96))
					break;
				batchBytes += cBytes;
				batchPackets += cPackets;
				batchCount++;
			}
			for (uint32_t i = 0; i < batchCount; i++)
				wrote(batch[idx + i].dst, batch[idx + i].dst + batch[idx + i].bytes);
			NSError *why = [device gpuBarrier:&batch[idx] count:batchCount fresh:YES flushAfter:NO uploads:uploads];
			if (why)
				return why;
			idx += batchCount;
		}
		return nil;
	}];
}

- (void)flushSyncsOnly
{
	if (_pendingSyncs.empty())
		return;
	std::vector<RDNA4Copy> batch = std::move(_pendingSyncs);
	_pendingSyncs.clear();
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)_commandBuffer.device;
	[_commandBuffer recordDraw:^NSError * {
		size_t idx = 0;
		while (idx < batch.size()) {
			uint32_t batchCount = 0;
			uint64_t batchBytes = 0;
			uint32_t batchPackets = 0;
			while (idx + batchCount < batch.size() && batchCount < 32) {
				const uint64_t cBytes = batch[idx + batchCount].bytes;
				const uint32_t cPackets = (uint32_t)((cBytes + (1ull << 25) - 1) >> 25) ?: 1;
				if (batchCount && (batchBytes + cBytes > (512ull << 20) || batchPackets + cPackets > 96))
					break;
				batchBytes += cBytes;
				batchPackets += cPackets;
				batchCount++;
			}
			NSError *why = [device gpuBarrier:&batch[idx] count:batchCount fresh:NO flushAfter:YES];
			if (why)
				return why;
			idx += batchCount;
		}
		return nil;
	}];
}

- (void)flushPendingSyncs
{
	[self flushPendingCopies];
	[self flushSyncsOnly];
}

static NSError *colourOnly(id<MTLTexture> t)
{
	// (the CPU's, or in the card's memory via the kext — mipInVram / vramTarget — not depth or multisampled)
	RDNA4MTLTexture *r = [(id)t isKindOfClass:[RDNA4MTLTexture class]] ? (RDNA4MTLTexture *)t : nil;
	return r && !r.isDepth && r.samples <= 1 && (r.memory || [r mipInVram:0] || [r vramTarget]) ? nil
	       : rdna4Error(@"a blit of a texture that is not a colour texture of this device in the CPU's memory", 0);
}

static BOOL cardRowKernelCopyOn()
{
	static const char *const env = diagEnv("RDNA4_CARD_KERNELCOPY");
	return !env || !env[0] || atoi(env) != 0;
}

// A copy of `rows` rows of `rowBytes` from `src` (rows `srcPitch` apart) to `dst` (`dstPitch` apart) on the card, behind the draws before it:
// one copy where both sides' rows are contiguous, else a plane kernel where possible or one copy a row, 120 to a barrier (a 4 KiB IB page).
// For textures the CPU cannot reach (private render targets in the card's memory, _vramTarget): their blits were refused (colourOnly).
static NSError *cardRowCopyNow(RDNA4MTLDevice *device, uint64_t src, NSUInteger srcPitch, uint64_t dst, NSUInteger dstPitch,
                               NSUInteger rowBytes, NSUInteger rows, BOOL srcIsHost = NO)
{
	if (!rows || !rowBytes)
		return nil;
	if ((src | dst | srcPitch | dstPitch | rowBytes) & 3)
		return rdna4Error(@"a texture copy on the card of rows not 4-byte aligned", 0);
	wrote(dst, dst + (rows - 1) * dstPitch + rowBytes);
	if (rows == 1 || (srcPitch == rowBytes && dstPitch == rowBytes)) {
		const RDNA4Copy all = { src, dst, (uint64_t)rows * rowBytes, 0 };
		return [device gpuBarrier:&all count:1 fresh:YES flushAfter:NO uploads:srcIsHost];
	}
	// The plane kernel indexes uint4s with 32-bit offsets and copies rows in parallel.
	if (rows >= 4 && dstPitch >= rowBytes && cardRowKernelCopyOn()) {
		const __uint128_t srcSpan = (__uint128_t)(rows - 1) * srcPitch + rowBytes;
		const __uint128_t dstSpan = (__uint128_t)(rows - 1) * dstPitch + rowBytes;
		const bool indexSafe = srcSpan <= (uint64_t)UINT32_MAX * 16 && dstSpan <= (uint64_t)UINT32_MAX * 16;
		const bool disjoint = (src <= dst) ? (dst - src >= srcSpan) : (src - dst >= dstSpan);
		if (indexSafe && disjoint) {
			NSError *why = nil;
			if ([device copyRowsByKernel:src pitch:srcPitch to:dst pitch:dstPitch rowBytes:rowBytes rows:rows error:&why])
				return why;
		}
	}
	RDNA4Copy batch[120];
	for (NSUInteger y = 0; y < rows;) {
		uint32_t n = 0;
		for (; n < 120 && y < rows; n++, y++)
			batch[n] = (RDNA4Copy){ src + y * srcPitch, dst + y * dstPitch, rowBytes, 0 };
		if (NSError *why = [device gpuBarrier:batch count:n fresh:YES flushAfter:NO uploads:srcIsHost])
			return why;
	}
	return nil;
}

static void cardRowCopy(RDNA4MTLCommandBuffer *cb, uint64_t src, NSUInteger srcPitch, uint64_t dst, NSUInteger dstPitch, NSUInteger rowBytes,
                        NSUInteger rows)
{
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)cb.device;
	[cb recordDraw:^NSError * {
		return cardRowCopyNow(device, src, srcPitch, dst, dstPitch, rowBytes, rows);
	}];
}

// A colour texture of one sample the CPU cannot reach, whose blits go to the card (cardRowCopy).
static RDNA4MTLTexture *cardOnly(id<MTLTexture> t)
{
	if (![(id)t isKindOfClass:[RDNA4MTLTexture class]])
		return nil;
	RDNA4MTLTexture *r = (RDNA4MTLTexture *)t;
	return (!r.memory || r.memory.vram) && ![r mipInVram:0] && !r.isDepth && r.samples == 1 && r.gpuBase ? r : nil;
}

static NSUInteger levelSide(NSUInteger side, NSUInteger level) { return MAX(side >> level, (NSUInteger)1); }

// The images of each level: an array's slices, six faces for each cube.
static NSUInteger imageCount(id<MTLTexture> t)
{
	return t.arrayLength * (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray ? 6 : 1);
}

// A texture whose images the whole-texture and the slice-and-level copies go through one by one: not depth (a pair of those is
// copiesDepth's), multisampled, 3D or block compressed (those are left as they were).
static BOOL copiesImages(id<MTLTexture> t)
{
	if (![(id)t isKindOfClass:[RDNA4MTLTexture class]])
		return NO;
	RDNA4MTLTexture *r = (RDNA4MTLTexture *)t;
	return !r.isDepth && r.samples == 1 && r.textureType != MTLTextureType3D && !bcBlockBytes(r.pixelFormat);
}

// A pair the same two forms copy: depth textures of one format, without stencil, of one sample. The depth block keeps an image
// uncompressed in 64KB_2D tiles (Depth16Unorm as Depth32Float), laid out alike in two images of one size, so the card copies it whole.
static BOOL copiesDepth(id<MTLTexture> from, id<MTLTexture> to)
{
	if (![(id)from isKindOfClass:[RDNA4MTLTexture class]] || ![(id)to isKindOfClass:[RDNA4MTLTexture class]])
		return NO;
	const MTLPixelFormat format = from.pixelFormat;
	return (format == MTLPixelFormatDepth32Float || format == MTLPixelFormatDepth16Unorm) && to.pixelFormat == format &&
	       ((RDNA4MTLTexture *)from).isDepth && ((RDNA4MTLTexture *)to).isDepth && from.sampleCount == 1 && to.sampleCount == 1;
}

// One image of such a pair (each level and slice after the first is a texture of its own, depthLevel:slice:), behind the draws before
// it. NO: nothing copied, the two sizes differ or there is no memory for an image.
static BOOL copyDepthImage(RDNA4MTLCommandBuffer *cb, RDNA4MTLTexture *from, NSUInteger fromSlice, NSUInteger fromLevel, RDNA4MTLTexture *to,
                           NSUInteger toSlice, NSUInteger toLevel)
{
	RDNA4MTLTexture *f = [from depthLevel:fromLevel slice:fromSlice], *t = [to depthLevel:toLevel slice:toSlice];
	// (depthLevel: answers the texture itself for an image it cannot give)
	if ((f == from && (fromLevel || fromSlice)) || (t == to && (toLevel || toSlice)) || f.width != t.width || f.height != t.height)
		return NO;
	if (f == t)
		return YES;
	[cb hold:from];   // (and with them their images)
	[cb hold:to];
	if (!f.dcc && !t.dcc) {
		cardRowCopy(cb, f.gpuBase, f.depthBytes, t.gpuBase, t.depthBytes, t.depthBytes, 1);
		if (t.hizGpu)
			[cb recordDraw:^NSError * { t.hizValid = NO; return nil; }];
		return YES;
	}
	// DCC-compressed depth: CP DMA ignores PTE.D, so copy through the depth block itself (a fullscreen depth-write draw).
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)cb.device;
	RDNA4MTLRenderPipeline *pipe = (RDNA4MTLRenderPipeline *)[device depthCopyPipelineForFormat:t.pixelFormat];
	RDNA4MTLTexture *standIn = pipe ? [device standInFor:t] : nil;
	if (!pipe || !standIn)
		return NO;
	[cb hold:standIn];
	[cb recordDraw:^NSError * {
		RDNA4Draw cd = {};
		cd.type = MTLPrimitiveTypeTriangle;
		cd.count = 3;
		cd.instances = 1;
		cd.viewport[2] = (float)t.width;
		cd.viewport[3] = (float)t.height;
		cd.depthRange[0] = 0.0f;
		cd.depthRange[1] = 1.0f;
		cd.scissor[2] = cd.covered[2] = (uint32_t)t.width;
		cd.scissor[3] = cd.covered[3] = (uint32_t)t.height;
		cd.depthOnly = 1;
		cd.depthWidth = (uint32_t)t.width;
		cd.depthHeight = (uint32_t)t.height;
		cd.depthGpu = t.gpuBase;
		cd.depthCompare = MTLCompareFunctionAlways;
		cd.depthWrite = YES;
		[f descriptor:cd.textures[1][0]];
		NSError *why = [device draw:&cd pipeline:pipe target:standIn beside:NULL leadingBarrier:YES finishBarrier:YES];
		if (!why) {
			if (t.hizGpu)
				t.hizValid = NO;
			[device trackDrawWrite:t];
		}
		return why;
	}];
	return YES;
}

// The bytes the card moves for each row of `width` texels from the left edge of both: it copies whole 4-byte words, so a row of a narrow
// format (R8, RG8, the small mip levels of most) that goes whole into a texture only the card reaches takes the padding after it along.
// 0: not a row the card can copy.
static NSUInteger wholeRowBytes(RDNA4MTLTexture *f, RDNA4MTLTexture *t, NSUInteger width)
{
	const NSUInteger bytes = width * f.bpp, words = (bytes + 3) & ~(NSUInteger)3;
	if ((f.rowBytes | t.rowBytes) & 3)
		return 0;
	if (words != bytes && !(cardOnly(t) && width == f.width && width == t.width && words <= MIN(f.rowBytes, t.rowBytes)))
		return 0;
	return words;
}

// Whether copyFromTexture: below can copy one whole image. The slice-and-level copy leaves out one it cannot, rather than failing the
// command buffer: the iOS Simulator takes any command buffer error as fatal.
static BOOL canCopyImage(id<MTLTexture> from, NSUInteger fromSlice, NSUInteger fromLevel, id<MTLTexture> to, NSUInteger toSlice,
                         NSUInteger toLevel, NSUInteger width)
{
	if (!copiesImages(from) || !copiesImages(to))
		return NO;
	RDNA4MTLTexture *f = [(RDNA4MTLTexture *)from level:fromLevel slice:fromSlice], *t = [(RDNA4MTLTexture *)to level:toLevel slice:toSlice];
	if (!f || !t || f.bpp != t.bpp)
		return NO;
	if (cardOnly(from) || cardOnly(to))
		return f.gpuBase && t.gpuBase && !f.shadowed && !t.shadowed &&
		       (f.tiled2D || t.tiled2D
		            ? tiledRtRawFormat(f.pixelFormat) != MTLPixelFormatInvalid && tiledRtRawFormat(f.pixelFormat) == tiledRtRawFormat(t.pixelFormat)
		            : wholeRowBytes(f, t, width));
	return (((RDNA4MTLTexture *)from).memory || [(RDNA4MTLTexture *)from mipInVram:0] || [(RDNA4MTLTexture *)from vramTarget]) &&   // (the CPU's: colourOnly)
	       (((RDNA4MTLTexture *)to).memory || [(RDNA4MTLTexture *)to mipInVram:0] || [(RDNA4MTLTexture *)to vramTarget]);
}

// The first pair of levels of one size, one of them level 0 (how Metal pairs the levels of a whole-texture copy).
static BOOL pairedLevels(id<MTLTexture> from, id<MTLTexture> to, NSUInteger *fromBase, NSUInteger *toBase)
{
	for (NSUInteger l = 0; l < from.mipmapLevelCount; l++)
		if (levelSide(from.width, l) == to.width && levelSide(from.height, l) == to.height) {
			*fromBase = l, *toBase = 0;
			return YES;
		}
	for (NSUInteger l = 1; l < to.mipmapLevelCount; l++)
		if (levelSide(to.width, l) == from.width && levelSide(to.height, l) == from.height) {
			*fromBase = 0, *toBase = l;
			return YES;
		}
	return NO;
}

// A texture in host memory whose rows the card can copy into too, behind the draws before it on the ring: the CPU's copy was a step,
// and a step first waits for every draw before it. Mixxx uploads an image or two a frame (glTexSubImage2D: a buffer-to-texture blit)
// and its main thread waited there for the card, 15 to 20 % of its time (2026-11-30). Not an IOSurface's (its shadow goes back by the
// CPU), nor block-compressed (the CPU decodes it). RDNA4_UPLOADONCARD=0 copies by the CPU as before.
static RDNA4MTLTexture *hostRowsOnCard(id<MTLTexture> t)
{
	static const BOOL on = !getenv("RDNA4_UPLOADONCARD") || atoi(getenv("RDNA4_UPLOADONCARD"));

	if (!on || ![(id)t isKindOfClass:[RDNA4MTLTexture class]])
		return nil;

	RDNA4MTLTexture *r = (RDNA4MTLTexture *)t;

	return r.memory && !r.onSurface && !r.isDepth && r.samples == 1 && !bcBlockBytes(r.pixelFormat) && r.gpuBase ? r : nil;
}

- (void)copyFromBuffer:(id<MTLBuffer>)from sourceOffset:(NSUInteger)fromOffset toBuffer:(id<MTLBuffer>)to
     destinationOffset:(NSUInteger)toOffset size:(NSUInteger)size
{
	[self flushSyncsOnly];
	[_commandBuffer uses:from];
	[_commandBuffer uses:to];
	// In a GL app on the card, behind the draws before it: on the CPU each one waited for the card to finish them all first (glBufferSubData's
	// copy from GL's staging memory, a thousand a second in OpenMW, 2026-11-24). RDNA4_RINGCOPY=0 or 1 decides for a process.
	static const char *const env = getenv("RDNA4_RINGCOPY");
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)self.device;
	const BOOL nativeFrom = [(id)from isKindOfClass:[RDNA4MTLBuffer class]];
	const BOOL nativeTo = [(id)to isKindOfClass:[RDNA4MTLBuffer class]];
	const BOOL fromVram = nativeFrom && ((RDNA4MTLBuffer *)from).vram;
	const BOOL toVram = nativeTo && ((RDNA4MTLBuffer *)to).vram;
	if (size && toVram)
		[(RDNA4MTLBuffer *)to markGpuDirty];
	// Keep staging uploads in draw order without draining unrelated held surfaces.
	const BOOL ring = (env ? atoi(env) == 1 : (gGlPrograms.load() || (!isWindowServer() && toVram))) &&
	                  device.gfx && nativeFrom && nativeTo && !((RDNA4MTLBuffer *)to).readOnly &&
	                  size && !((fromOffset | toOffset | size) & 3);
	const uint64_t fromGpu = ring ? from.gpuAddress : 0, toGpu = ring ? to.gpuAddress : 0;
	if (fromGpu && toGpu && !((fromGpu | toGpu) & 3)) {
		if (fromOffset > from.length || size > from.length - fromOffset || toOffset > to.length || size > to.length - toOffset) {
			[self flushPendingCopies];
			[_commandBuffer record:^NSError * {
				return rdna4Error(@"a buffer copy past a buffer's end", 0);
			}];
			return;
		}
		const uint64_t srcAddr = fromGpu + fromOffset, dstAddr = toGpu + toOffset;
		const BOOL uploads = !fromVram;
		if (!_pendingCopies.empty()) {
			auto overlaps = [](uint64_t a0, uint64_t aLen, uint64_t b0, uint64_t bLen) {
				return a0 < b0 + bLen && b0 < a0 + aLen;
			};
			BOOL hazard = uploads != _pendingCopiesUploads;
			for (const RDNA4Copy &c : _pendingCopies) {
				if (hazard)
					break;
				if (overlaps(srcAddr, size, c.dst, c.bytes) || overlaps(dstAddr, size, c.src, c.bytes) || overlaps(dstAddr, size, c.dst, c.bytes))
					hazard = YES;
			}
			if (hazard)
				[self flushPendingCopies];
		}
		[_commandBuffer hold:from];
		[_commandBuffer hold:to];
		_pendingCopiesUploads = uploads;
		_pendingCopies.push_back((RDNA4Copy){ srcAddr, dstAddr, size, 0 });
		return;
	}
	[self flushPendingCopies];
	[_commandBuffer record:^NSError * {
		if (fromOffset > from.length || size > from.length - fromOffset || toOffset > to.length || size > to.length - toOffset)
			return rdna4Error(@"a buffer copy past a buffer's end", 0);
		if (!size)
			return nil;
		if (fromVram && toVram) {
			constexpr NSUInteger kChunk = 4u << 20;
			std::vector<uint8_t> tmp(std::min(size, kChunk));
			for (NSUInteger off = 0; off < size;) {
				const NSUInteger n = std::min(size - off, kChunk);
				kern_return_t kr = [(RDNA4MTLBuffer *)from readVramAt:fromOffset + off into:tmp.data() length:n];
				if (!kr)
					kr = [(RDNA4MTLBuffer *)to writeVramAt:toOffset + off from:tmp.data() length:n];
				if (kr)
					return rdna4Error(@"copying a VRAM buffer", kr);
				off += n;
			}
		} else if (fromVram) {
			const kern_return_t kr = [(RDNA4MTLBuffer *)from readVramAt:fromOffset into:(uint8_t *)to.contents + toOffset length:size];
			if (kr)
				return rdna4Error(@"reading a buffer from VRAM", kr);
		} else if (toVram) {
			const kern_return_t kr = [(RDNA4MTLBuffer *)to writeVramAt:toOffset from:(const uint8_t *)from.contents + fromOffset length:size];
			if (kr)
				return rdna4Error(@"writing a buffer to VRAM", kr);
		} else {
			memmove((uint8_t *)to.contents + toOffset, (const uint8_t *)from.contents + fromOffset, size);
		}
		if (!([(id)to isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)to).lazyUnimported))
			wrote(to.gpuAddress + toOffset, to.gpuAddress + toOffset + size);
		return nil;
	}];
}

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value
{
	[self flushPendingSyncs];
	[_commandBuffer uses:buffer];

	if (range.length)
		markVramBufferGpuDirty(buffer);
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)self.device;
	if ([(id)buffer isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)buffer).vram &&
	    device.gfx && range.length && NSMaxRange(range) <= buffer.length &&
	    ((buffer.gpuAddress | range.location | range.length) & 3) == 0) {
		[_commandBuffer hold:buffer];
		const uint64_t dstGpu = buffer.gpuAddress + range.location, len = range.length;
		const uint32_t pat = (uint32_t)value * 0x01010101u;
		[_commandBuffer recordDraw:^NSError * {
			wrote(dstGpu, dstGpu + len);
			const RDNA4Copy fill = { 0, dstGpu, len, pat };
			return [device gpuBarrier:&fill count:1];
		}];
		return;
	}
	[_commandBuffer record:^NSError * {
		if (NSMaxRange(range) > buffer.length)
			return rdna4Error(@"a buffer fill past its end", 0);
		if (!range.length)
			return nil;
		if ([(id)buffer isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)buffer).vram) {
			constexpr NSUInteger kChunk = 256u << 10;
			std::vector<uint8_t> chunk(std::min(range.length, kChunk), value);
			for (NSUInteger off = 0; off < range.length;) {
				const NSUInteger n = std::min(range.length - off, kChunk);
				const kern_return_t kr = [(RDNA4MTLBuffer *)buffer writeVramAt:range.location + off from:chunk.data() length:n];
				if (kr)
					return rdna4Error(@"filling a VRAM buffer", kr);
				off += n;
			}
		} else {
			memset((uint8_t *)buffer.contents + range.location, value, range.length);
		}
		if (!([(id)buffer isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)buffer).lazyUnimported))
			wrote(buffer.gpuAddress + range.location, buffer.gpuAddress + NSMaxRange(range));
		return nil;
	}];
}

- (void)copyFromBuffer:(id<MTLBuffer>)from sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)bpr
   sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)to destinationSlice:(NSUInteger)slice
      destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
{
	[self flushPendingSyncs];
	[_commandBuffer uses:from];
	[_commandBuffer writesTo:to];
	// (a 3D texture: its images, `bpi` apart in the buffer, one `cardRowCopy` a slice; a 2D texture's one, as before)
	RDNA4MTLTexture *toTex = [(id)to isKindOfClass:[RDNA4MTLTexture class]] ? (RDNA4MTLTexture *)to : nil;
	RDNA4MTLTexture *t = nil;
	if (toTex && to.textureType == MTLTextureType3D && !level && !slice)
		t = cardOnly(toTex);
	else if (size.depth <= 1 && toTex) {
		RDNA4MTLTexture *lvl = [toTex level:level slice:slice];
		t = cardOnly(lvl);
		if (!t && lvl && toTex.held && !toTex.shadowed && ![lvl mipInVram:0] && !lvl.isDepth && lvl.samples == 1 && lvl.gpuBase && from.gpuAddress)
			t = lvl;
	}
	if (t) {
		const NSUInteger depth = MAX(size.depth, (NSUInteger)1);
		const NSUInteger rowBytes = size.width * t.bpp;
		const NSUInteger need = size.height ? (depth - 1) * (bpi ?: bpr * size.height) + bpr * (size.height - 1) + rowBytes : 0;
		const BOOL paddedWholeRow = !origin.x && size.width > t.width && rowBytes <= ((t.width * t.bpp + 3) & ~(NSUInteger)3);
		const NSUInteger copyW = paddedWholeRow ? t.width : size.width;
		const BOOL tiledInBounds = size.width && size.height && offset + need <= from.length &&
		                           origin.x + copyW <= t.width && origin.y + size.height <= t.height &&
		                           (to.textureType != MTLTextureType3D || origin.z + depth <= t.depth);
		const BOOL linearInBounds = size.width && size.height && offset + need <= from.length &&
		                            origin.x * t.bpp + rowBytes <= t.rowBytes && origin.y + size.height <= t.height &&
		                            (to.textureType != MTLTextureType3D || origin.z + depth <= t.depth);
		if (t.tiled2D && tiledInBounds && size.depth <= 1 && t.textureType == MTLTextureType2D) {
			// A tiled target: rows via the blit shader (256-byte-aligned buffer rows straight from the source; otherwise staged linear)
			RDNA4MTLDevice *device = (RDNA4MTLDevice *)_commandBuffer.device;
			RDNA4MTLRenderPipeline *blitPipe = (RDNA4MTLRenderPipeline *)[device blitPipelineForFormat:t.pixelFormat];
			const MTLPixelFormat rawFmt = tiledRtRawFormat(t.pixelFormat);
			const TextureFormat *rawFm = textureFormat((uint32_t)rawFmt);
			const uint64_t srcAddr = from.gpuAddress + offset;
			if (blitPipe && rawFm && !t.hasCustomSwizzle && from.gpuAddress && !((srcAddr | bpr) & 0xff) && !(bpr % t.bpp) &&
			    bpr / t.bpp >= copyW && bpr / t.bpp <= 16384) {
				const int32_t delta[2] = { -(int32_t)origin.x, -(int32_t)origin.y };
				__unsafe_unretained id<MTLBuffer> deltaBuf = nil;
				NSUInteger deltaOff = 0;
				[_commandBuffer stage:delta length:sizeof delta into:&deltaBuf offset:&deltaOff];
				if (deltaBuf && deltaBuf.gpuAddress) {
					const uint64_t deltaGpu = deltaBuf.gpuAddress + deltaOff;
					[_commandBuffer hold:from];
					[_commandBuffer hold:to];
					__unsafe_unretained RDNA4MTLCommandBuffer *cb = _commandBuffer;
					RDNA4MTLTexture *rt = rawView(t);
					[cb recordDraw:^NSError * {
						if (NSError *why = [t.held sync])
							return why;
						RDNA4Draw cd = {};
						cd.type = MTLPrimitiveTypeTriangle;
						cd.count = 3;
						cd.instances = 1;
						cd.viewport[2] = (float)t.width;
						cd.viewport[3] = (float)t.height;
						cd.depthRange[1] = 1.0f;
						cd.scissor[0] = cd.covered[0] = (uint32_t)origin.x;
						cd.scissor[1] = cd.covered[1] = (uint32_t)origin.y;
						cd.scissor[2] = cd.covered[2] = (uint32_t)copyW;
						cd.scissor[3] = cd.covered[3] = (uint32_t)size.height;
						cd.table[1][0] = deltaGpu;
						linearImage(cd.textures[1][0], srcAddr, rawFm->gfx, rawFm->sel, (uint32_t)copyW, (uint32_t)size.height,
						            (uint32_t)(bpr / t.bpp));
						NSError *why = [device draw:&cd pipeline:blitPipe target:rt beside:NULL leadingBarrier:YES finishBarrier:YES];
						if (!why)
							[cb drewInto:t];
						return why;
					}];
					return;
				}
			}
			// Staged through a linear shared texture of the copy's size, then blitted into the tiled target
			MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:rawFmt width:copyW height:size.height
			                                                                              mipmapped:NO];
			td.usage = MTLTextureUsageShaderRead;
			td.storageMode = MTLStorageModeShared;
			RDNA4MTLTexture *tmp = (RDNA4MTLTexture *)[device newTextureWithDescriptor:td];
			if (!tmp)
				return;
			const MTLSize copySize = MTLSizeMake(copyW, size.height, 1);
			[self copyFromBuffer:from sourceOffset:offset sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:copySize toTexture:tmp
				destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
			[self copyFromTexture:tmp sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:copySize toTexture:to
				destinationSlice:slice destinationLevel:level destinationOrigin:origin];
			return;
		}
		const uint64_t srcAddr = from.gpuAddress + offset, dstAddr = t.gpuBase + origin.z * t.slicePitch + origin.y * t.rowBytes + origin.x * t.bpp;
		if (!t.tiled2D && linearInBounds && !((srcAddr | dstAddr | bpr | t.rowBytes | rowBytes) & 3) && !(depth > 1 && ((bpi | t.slicePitch) & 3))) {
			[_commandBuffer hold:from];
			[_commandBuffer hold:to];
			__unsafe_unretained RDNA4MTLCommandBuffer *cb = _commandBuffer;
			__unsafe_unretained RDNA4MTLDevice *device = (RDNA4MTLDevice *)cb.device;
			const BOOL srcHost = !([(id)from isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)from).vram);
			[cb recordDraw:^NSError * {
				if (NSError *why = [t.held sync])
					return why;
				const uint64_t liveDst = t.gpuBase + origin.z * t.slicePitch + origin.y * t.rowBytes + origin.x * t.bpp;
				if (depth > 1 && bpr == rowBytes && t.rowBytes == rowBytes && bpi == t.slicePitch && t.slicePitch == size.height * rowBytes) {
					if (NSError *why = cardRowCopyNow(device, srcAddr, bpr, liveDst, t.rowBytes, rowBytes, depth * size.height, srcHost))
						return why;
				} else {
					for (NSUInteger z = 0; z < depth; z++)
						if (NSError *why = cardRowCopyNow(device, srcAddr + z * bpi, bpr, liveDst + z * t.slicePitch, t.rowBytes, rowBytes, size.height, srcHost))
							return why;
				}
				[t heldRows:(uint32_t)origin.y to:(uint32_t)(origin.y + size.height) width:(uint32_t)(origin.x + size.width)];
				if (t.held)
					wroteRect(t.identity, (uint32_t)origin.x, (uint32_t)origin.y, (uint32_t)(origin.x + size.width), (uint32_t)(origin.y + size.height));
				[cb drewInto:t];
				return nil;
			}];
			return;
		}
	}

	RDNA4MTLTexture *host = size.depth <= 1 ? [hostRowsOnCard(to) level:level slice:slice] : nil;
	const uint64_t src = from.gpuAddress + offset, dst = host ? host.gpuBase + origin.y * host.rowBytes + origin.x * host.bpp : 0;

	if (host && from.gpuAddress && offset + bpr * (size.height - 1) + host.bpp * size.width <= from.length &&
	    !((src | bpr | dst | host.rowBytes | size.width * host.bpp) & 3)) {
		[_commandBuffer hold:from];
		[_commandBuffer hold:to];
		__unsafe_unretained RDNA4MTLCommandBuffer *cb = _commandBuffer;
		__unsafe_unretained RDNA4MTLDevice *device = (RDNA4MTLDevice *)cb.device;
		const NSUInteger rowBytes = size.width * host.bpp;
		const BOOL srcHost = !([(id)from isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)from).vram);
		[cb recordDraw:^NSError * {
			const uint64_t liveDst = host.gpuBase + origin.y * host.rowBytes + origin.x * host.bpp;
			return cardRowCopyNow(device, src, bpr, liveDst, host.rowBytes, rowBytes, size.height, srcHost);
		}];
		return;
	}

	[_commandBuffer record:^NSError * {
		NSError *why = colourOnly(to);
		RDNA4MTLTexture *dstTex = [(id)to isKindOfClass:[RDNA4MTLTexture class]] ? (RDNA4MTLTexture *)to : nil;
		const BOOL threeD = dstTex && to.textureType == MTLTextureType3D;
		const NSUInteger depth = threeD ? MAX(size.depth, (NSUInteger)1) : 1;
		// (the image stride a 3D copy's bpi, or rows bpr apart and size.height of them)
		const NSUInteger need = (depth - 1) * (bpi ?: bpr * size.height) + bpr * (size.height - 1) + (dstTex ? dstTex.bpp : 4) * size.width;
		if (!why && size.height && offset + need > from.length)   // (Maps' glyphs: R8)
			why = rdna4Error(@"a buffer-to-texture copy past the buffer's end", 0);
		if (why)
			return why;
		if (!size.width || !size.height)
			return nil;
		std::vector<uint8_t> staged;
		uint8_t *src = (uint8_t *)from.contents + offset;
		if ([(id)from isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)from).vram) {
			staged.resize(need);
			const kern_return_t kr = [(RDNA4MTLBuffer *)from readVramAt:offset into:staged.data() length:need];
			if (kr)
				return rdna4Error(@"reading a buffer from VRAM", kr);
			src = staged.data();
		}
		const MTLRegion region = threeD ? MTLRegionMake3D(origin.x, origin.y, origin.z, size.width, size.height, depth)
		                                : MTLRegionMake2D(origin.x, origin.y, size.width, size.height);
		if (!slice && level < to.mipmapLevelCount && [(RDNA4MTLTexture *)to mipInVram:level])
			return [(RDNA4MTLTexture *)to transferMip:region level:level bytes:src rowBytes:bpr upload:YES];
		if ([(RDNA4MTLTexture *)to vramTarget]) {
			RDNA4MTLTexture *dst = threeD ? dstTex : [dstTex level:level slice:slice];
			if (!dst)
				return rdna4Error(@"the destination level of a buffer-to-texture copy", 0);
			return [dst transferTarget:region bytes:src rowBytes:bpr bytesPerImage:threeD ? bpi : 0 upload:YES];
		}
		[to replaceRegion:region mipmapLevel:level slice:slice withBytes:src bytesPerRow:bpr bytesPerImage:bpi];
		if ([(id)to isKindOfClass:[RDNA4MTLTexture class]] && ((RDNA4MTLTexture *)to).memory.vram)
			[((RDNA4MTLTexture *)to).memory flushDirtyVramSync];
		return nil;
	}];
}

- (void)copyFromBuffer:(id<MTLBuffer>)from sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)bpr
   sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)to destinationSlice:(NSUInteger)slice
      destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin options:(MTLBlitOption)options
{
	[self flushPendingSyncs];
	[_commandBuffer writesTo:to];
	[self copyFromBuffer:from sourceOffset:offset sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:size toTexture:to
	    destinationSlice:slice destinationLevel:level destinationOrigin:origin];
}

- (void)copyFromTexture:(id<MTLTexture>)from sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin
             sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)to destinationOffset:(NSUInteger)offset
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
{
	[self flushPendingSyncs];
	[_commandBuffer uses:from];
	[_commandBuffer uses:to];

	if (size.width && size.height && size.depth)
		markVramBufferGpuDirty(to);
	RDNA4MTLTexture *t = nil;
	if ([(id)from isKindOfClass:[RDNA4MTLTexture class]] && from.textureType == MTLTextureType3D && !level && !slice)
		t = cardOnly((RDNA4MTLTexture *)from);
	else if (size.depth <= 1)
		t = cardOnly([cardOnly(from) level:level slice:slice]);
	if (t && t.tiled2D && size.depth <= 1) {
		// A tiled source: draw-blit it into a temporary linear shared texture of the copy's size, then copy that to the buffer
		if (!size.width || !size.height || origin.x >= t.width || origin.y >= t.height)
			return;
		RDNA4MTLDevice *device = (RDNA4MTLDevice *)_commandBuffer.device;
		const MTLPixelFormat rawFmt = tiledRtRawFormat(t.pixelFormat);
		if (rawFmt == MTLPixelFormatInvalid || t.textureType != MTLTextureType2D || !t.sampleable)
			return;
		const NSUInteger copyW = MIN(size.width, t.width - origin.x);
		const MTLSize copySize = MTLSizeMake(copyW, size.height, 1);
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:rawFmt width:copyW height:size.height
		                                                                              mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		RDNA4MTLTexture *tmp = (RDNA4MTLTexture *)[device newTextureWithDescriptor:td];
		if (!tmp)
			return;
		[self copyFromTexture:from sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:copySize toTexture:tmp
			destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
		[self copyFromTexture:tmp sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:copySize toBuffer:to
			destinationOffset:offset destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
		return;
	}
	if (t) {
		const NSUInteger depth = MAX(size.depth, (NSUInteger)1);
		const uint64_t srcAddr = t.gpuBase + origin.z * t.slicePitch + origin.y * t.rowBytes + origin.x * t.bpp, dstAddr = to.gpuAddress + offset;
		const NSUInteger rowBytes = size.width * t.bpp;
		if (!t.tiled2D && !((srcAddr | dstAddr | t.rowBytes | bpr | rowBytes) & 3) && !(depth > 1 && ((bpi | t.slicePitch) & 3))) {
			[_commandBuffer hold:from];
			[_commandBuffer hold:to];
			if (depth > 1 && bpr == rowBytes && t.rowBytes == rowBytes && bpi == t.slicePitch && t.slicePitch == size.height * rowBytes)
				cardRowCopy(_commandBuffer, srcAddr, t.rowBytes, dstAddr, bpr, rowBytes, depth * size.height);
			else
				for (NSUInteger z = 0; z < depth; z++)
					cardRowCopy(_commandBuffer, srcAddr + z * t.slicePitch, t.rowBytes, dstAddr + z * bpi, bpr, rowBytes, size.height);
			return;
		}
	}
	[_commandBuffer record:^NSError * {
		NSError *why = colourOnly(from);
		RDNA4MTLTexture *srcTex = [(id)from isKindOfClass:[RDNA4MTLTexture class]] ? (RDNA4MTLTexture *)from : nil;
		const BOOL threeD = srcTex && from.textureType == MTLTextureType3D;
		const NSUInteger depth = threeD ? MAX(size.depth, (NSUInteger)1) : 1;
		const NSUInteger need = (depth - 1) * (bpi ?: bpr * size.height) + bpr * (size.height - 1) + (srcTex ? srcTex.bpp : 4) * size.width;
		if (!why && size.height && offset + need > to.length)
			why = rdna4Error(@"a texture-to-buffer copy past the buffer's end", 0);
		if (why)
			return why;
		if (!size.width || !size.height)
			return nil;
		const BOOL toVram = [(id)to isKindOfClass:[RDNA4MTLBuffer class]] && ((RDNA4MTLBuffer *)to).vram;
		std::vector<uint8_t> staged;
		uint8_t *dst = (uint8_t *)to.contents + offset;
		if (toVram) {
			staged.resize(need);
			dst = staged.data();
		}
		const MTLRegion region = threeD ? MTLRegionMake3D(origin.x, origin.y, origin.z, size.width, size.height, depth)
		                                : MTLRegionMake2D(origin.x, origin.y, size.width, size.height);
		if (!slice && level < from.mipmapLevelCount && [(RDNA4MTLTexture *)from mipInVram:level])
			why = [(RDNA4MTLTexture *)from transferMip:region level:level bytes:dst rowBytes:bpr upload:NO];
		else if ([(RDNA4MTLTexture *)from vramTarget]) {
			RDNA4MTLTexture *src = threeD ? srcTex : [srcTex level:level slice:slice];
			why = src ? [src transferTarget:region bytes:dst rowBytes:bpr bytesPerImage:threeD ? bpi : 0 upload:NO]
			          : rdna4Error(@"the source level of a texture-to-buffer copy", 0);
		} else
			[from getBytes:dst bytesPerRow:bpr bytesPerImage:bpi fromRegion:region mipmapLevel:level slice:slice];
		if (why)
			return why;
		if (toVram) {
			const kern_return_t kr = [(RDNA4MTLBuffer *)to writeVramAt:offset from:staged.data() length:need];
			if (kr)
				return rdna4Error(@"writing a buffer to VRAM", kr);
		}
		return nil;
	}];
}

- (void)copyFromTexture:(id<MTLTexture>)from sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin
             sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)to destinationOffset:(NSUInteger)offset
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(MTLBlitOption)options
{
	[self flushPendingSyncs];
	[self copyFromTexture:from sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:to destinationOffset:offset
	    destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
}

- (void)copyFromTexture:(id<MTLTexture>)from sourceSlice:(NSUInteger)fromSlice sourceLevel:(NSUInteger)fromLevel
           sourceOrigin:(MTLOrigin)fromOrigin sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)to
       destinationSlice:(NSUInteger)toSlice destinationLevel:(NSUInteger)toLevel destinationOrigin:(MTLOrigin)toOrigin
{
	[self flushPendingSyncs];
	[_commandBuffer uses:from];
	[_commandBuffer writesTo:to];
	// either side in the card's memory only: rows copied on the card (the other side's memory is the card's to reach too)
	RDNA4MTLTexture *fromTex = [(id)from isKindOfClass:[RDNA4MTLTexture class]] ? (RDNA4MTLTexture *)from : nil;
	RDNA4MTLTexture *toTex = [(id)to isKindOfClass:[RDNA4MTLTexture class]] ? (RDNA4MTLTexture *)to : nil;
	const BOOL with3D = fromTex && toTex && (from.textureType == MTLTextureType3D || to.textureType == MTLTextureType3D);
	if (fromTex && toTex && (cardOnly(from) || cardOnly(to) || fromTex.held || toTex.held) &&
	    (size.depth <= 1 || (from.textureType == MTLTextureType3D && to.textureType == MTLTextureType3D))) {
		RDNA4MTLTexture *f = [fromTex level:fromLevel slice:fromSlice], *t = [toTex level:toLevel slice:toSlice];
		const NSUInteger depth = with3D ? MAX(size.depth, (NSUInteger)1) : 1;
		const BOOL inBounds = f && t && fromOrigin.x + size.width <= f.width && fromOrigin.y + size.height <= f.height &&
		                      toOrigin.x + size.width <= t.width && toOrigin.y + size.height <= t.height &&
		                      (from.textureType != MTLTextureType3D || fromOrigin.z + depth <= f.depth) &&
		                      (to.textureType != MTLTextureType3D || toOrigin.z + depth <= t.depth);
		if (inBounds && (!size.width || !size.height))
			return;
		if (inBounds && f.bpp == t.bpp && f.samples == 1 && t.samples == 1 && !f.isDepth && !t.isDepth &&
		    ![f mipInVram:0] && ![t mipInVram:0] && f.gpuBase && t.gpuBase && !t.shadowed) {
			// Same-texture tiled copies (same layout, overlapping): stage through a temporary linear texture of the copy's size
			if ((f.tiled2D || t.tiled2D) && (f.root == t.root || f.identity == t.identity)) {
				RDNA4MTLDevice *device = (RDNA4MTLDevice *)_commandBuffer.device;
				const MTLPixelFormat rawFmt = tiledRtRawFormat(t.pixelFormat);
				if (rawFmt != MTLPixelFormatInvalid && f.textureType == MTLTextureType2D && t.textureType == MTLTextureType2D) {
					MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:rawFmt width:size.width
					                                                                              height:size.height mipmapped:NO];
					if (t.tiled2D && f.tiled2D && tiledRtRawFormat(t.pixelFormat) == tiledRtRawFormat(f.pixelFormat)) {
						td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
						td.storageMode = MTLStorageModeShared;
						RDNA4MTLTexture *tmp = (RDNA4MTLTexture *)[device newTextureWithDescriptor:td];
						if (tmp) {
							[self copyFromTexture:from sourceSlice:fromSlice sourceLevel:fromLevel sourceOrigin:fromOrigin sourceSize:size
							             toTexture:tmp destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
							[self copyFromTexture:tmp sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size
							             toTexture:to destinationSlice:toSlice destinationLevel:toLevel destinationOrigin:toOrigin];
							return;
						}
					}
				}
			}
			// Same-size tiled copies: whole surfaces copy byte for byte (same layout)
			if (f.tiled2D && t.tiled2D && f.width == t.width && f.height == t.height && !fromOrigin.x && !fromOrigin.y &&
			    !toOrigin.x && !toOrigin.y && size.width == f.width && size.height == f.height && f.root != t.root && f.identity != t.identity &&
			    !f.dcc && !t.dcc) {
				[_commandBuffer hold:from];
				[_commandBuffer hold:to];
				__unsafe_unretained RDNA4MTLCommandBuffer *cb = _commandBuffer;
				__unsafe_unretained RDNA4MTLDevice *device = (RDNA4MTLDevice *)cb.device;
				[cb recordDraw:^NSError * {
					if (NSError *why = [f.held sync])
						return why;
					if (NSError *why = [t.held sync])
						return why;
					if (NSError *why = cardRowCopyNow(device, f.gpuBase, f.tiledBytes, t.gpuBase, t.tiledBytes, t.tiledBytes, 1, NO))
						return why;
					[t heldRows:0 to:(uint32_t)t.height width:(uint32_t)t.width];
					if (t.held)
						wroteRect(t.identity, 0, 0, (uint32_t)t.width, (uint32_t)t.height);
					[cb drewInto:t];
					return nil;
				}];
				return;
			}
			const NSUInteger words = fromOrigin.x || toOrigin.x ? 0 : wholeRowBytes(f, t, size.width);   // (whole narrow rows)
			const NSUInteger fz = from.textureType == MTLTextureType3D ? f.slicePitch : 0;
			const NSUInteger tz = to.textureType == MTLTextureType3D ? t.slicePitch : 0;
			const uint64_t srcAddr = f.gpuBase + fromOrigin.z * fz + fromOrigin.y * f.rowBytes + fromOrigin.x * f.bpp;
			const uint64_t dstAddr = t.gpuBase + toOrigin.z * tz + toOrigin.y * t.rowBytes + toOrigin.x * t.bpp;
			const NSUInteger copyBytes = words ?: size.width * t.bpp;
			if (f.root != t.root && f.identity != t.identity && !f.tiled2D && !t.tiled2D && !((srcAddr | dstAddr | f.rowBytes | t.rowBytes | copyBytes | fz | tz) & 3)) {
				NSArray<RDNA4MTLTexture *> *late = f.shadowed ? [_commandBuffer refreshShadows:@[ f ]] : nil;
				[_commandBuffer hold:from];
				[_commandBuffer hold:to];
				__unsafe_unretained RDNA4MTLCommandBuffer *cb = _commandBuffer;
				__unsafe_unretained RDNA4MTLDevice *device = (RDNA4MTLDevice *)cb.device;
				const BOOL srcHost = (![f vramTarget] && !f.held && !(f.memory && f.memory.vram));
				[cb recordDraw:^NSError * {
					if (late)
						[cb refreshLate:late];
					if (NSError *why = [f.held sync])
						return why;
					if (NSError *why = [t.held sync])
						return why;
					const uint64_t liveSrc = f.gpuBase + fromOrigin.z * fz + fromOrigin.y * f.rowBytes + fromOrigin.x * f.bpp;
					const uint64_t liveDst = t.gpuBase + toOrigin.z * tz + toOrigin.y * t.rowBytes + toOrigin.x * t.bpp;
					for (NSUInteger z = 0; z < depth; z++)
						if (NSError *why = cardRowCopyNow(device, liveSrc + z * fz, f.rowBytes, liveDst + z * tz, t.rowBytes, copyBytes, size.height, srcHost))
							return why;
					[t heldRows:(uint32_t)toOrigin.y to:(uint32_t)(toOrigin.y + size.height) width:(uint32_t)(toOrigin.x + size.width)];
					if (t.held)
						wroteRect(t.identity, (uint32_t)toOrigin.x, (uint32_t)toOrigin.y, (uint32_t)(toOrigin.x + size.width), (uint32_t)(toOrigin.y + size.height));
					[cb drewInto:t];
					return nil;
				}];
				return;
			}
			RDNA4MTLRenderPipeline *blitPipe = nil;
			if (!with3D && size.depth <= 1 && f.textureType == MTLTextureType2D && t.textureType == MTLTextureType2D &&
			    tiledRtRawFormat(f.pixelFormat) != MTLPixelFormatInvalid && tiledRtRawFormat(f.pixelFormat) == tiledRtRawFormat(t.pixelFormat) &&
			    !f.hasCustomSwizzle && !t.hasCustomSwizzle &&
			    f.root != t.root && f.identity != t.identity && f.sampleable &&
			    !(f.gpuBase & 0xff) && (f.tiled2D || !(f.rowBytes & 0xff)) && !(t.gpuBase & 0xff) && (t.tiled2D || !(t.rowBytes & 0xff)) &&
			    f.width <= 16384 && f.height <= 16384 && t.width <= 16384 && t.height <= 16384)
				blitPipe = (RDNA4MTLRenderPipeline *)[(RDNA4MTLDevice *)_commandBuffer.device blitPipelineForFormat:t.pixelFormat];
			if (blitPipe) {
				const int32_t delta[2] = { (int32_t)fromOrigin.x - (int32_t)toOrigin.x, (int32_t)fromOrigin.y - (int32_t)toOrigin.y };
				__unsafe_unretained id<MTLBuffer> deltaBuf = nil;
				NSUInteger deltaOff = 0;
				[_commandBuffer stage:delta length:sizeof delta into:&deltaBuf offset:&deltaOff];
				if (deltaBuf && deltaBuf.gpuAddress) {
					const uint64_t deltaGpu = deltaBuf.gpuAddress + deltaOff;
					NSArray<RDNA4MTLTexture *> *late = f.shadowed ? [_commandBuffer refreshShadows:@[ f ]] : nil;
					[_commandBuffer hold:from];
					[_commandBuffer hold:to];
					__unsafe_unretained RDNA4MTLCommandBuffer *cb = _commandBuffer;
					__unsafe_unretained RDNA4MTLDevice *device = (RDNA4MTLDevice *)cb.device;
					RDNA4MTLTexture *rf = rawView(f), *rt = rawView(t);
					[cb recordDraw:^NSError * {
						if (late)
							[cb refreshLate:late];
						if (NSError *why = [f.held sync])
							return why;
						if (NSError *why = [t.held sync])
							return why;
						if ((f.gpuBase & 0xff) || (t.gpuBase & 0xff))
							return rdna4Error(@"unaligned texture address in GPU blit", 0);
						RDNA4Draw cd = {};
						cd.type = MTLPrimitiveTypeTriangle;
						cd.count = 3;
						cd.instances = 1;
						cd.viewport[2] = (float)t.width;
						cd.viewport[3] = (float)t.height;
						cd.depthRange[1] = 1.0f;
						cd.scissor[0] = cd.covered[0] = (uint32_t)toOrigin.x;
						cd.scissor[1] = cd.covered[1] = (uint32_t)toOrigin.y;
						cd.scissor[2] = cd.covered[2] = (uint32_t)size.width;
						cd.scissor[3] = cd.covered[3] = (uint32_t)size.height;
						cd.table[1][0] = deltaGpu;
						[rf descriptor:cd.textures[1][0]];
						NSError *why = [device draw:&cd pipeline:blitPipe target:rt beside:NULL leadingBarrier:YES finishBarrier:YES];
						if (!why)
							[cb drewInto:t];
						return why;
					}];
					return;
				}
			}
		}
	}
	[_commandBuffer record:^NSError * {
		NSError *why = colourOnly(from) ?: colourOnly(to);
		if (why)
			return why;
		const BOOL from1DArray = from.textureType == MTLTextureType1DArray;
		RDNA4MTLTexture *f = from1DArray ? (!fromLevel && fromSlice < from.arrayLength ? (RDNA4MTLTexture *)from : nil)
		                                 : [(RDNA4MTLTexture *)from level:fromLevel slice:fromSlice];
		const BOOL toTarget = [(RDNA4MTLTexture *)to vramTarget];
		RDNA4MTLTexture *t = toTarget ? [(RDNA4MTLTexture *)to level:toLevel slice:toSlice] : (RDNA4MTLTexture *)to;
		if (!f)
			return rdna4Error(@"the source level of a texture copy", 0);
		if (!t)
			return rdna4Error(@"the destination level of a texture copy", 0);
		if (!fromLevel && !fromSlice && !toLevel && !toSlice &&
		    !fromOrigin.x && !fromOrigin.y && !fromOrigin.z && !toOrigin.x && !toOrigin.y && !toOrigin.z &&
		    [f copyVideoPlaneToMipBase:(RDNA4MTLTexture *)to size:size error:&why])
			return why;
		[f refresh];   // (a shadowed surface's copy current)
		if (RDNA4Held *held = f.held)
			heldReadBack(held, (RDNA4MTLDevice *)f.device);
		// A 3D copy on the CPU: its images through one staging buffer, rows `pitch` apart (each side through the kext when in VRAM)
		if (from.textureType == MTLTextureType3D || to.textureType == MTLTextureType3D) {
			const NSUInteger depth = MAX(size.depth, (NSUInteger)1);
			const NSUInteger pitch = size.width * f.bpp, bpi = pitch * size.height;
			if (!size.width || !size.height)
				return nil;
			if (depth > 1 && (from.textureType != MTLTextureType3D || to.textureType != MTLTextureType3D))
				return rdna4Error(@"a copy of several images between a 3D texture and one that is not", 0);
			__attribute__((objc_precise_lifetime)) NSMutableData *stage = [NSMutableData dataWithLength:bpi * depth];
			if (!stage)
				return rdna4Error(@"staging a 3D texture copy", kIOReturnNoMemory);
			uint8_t *mem = (uint8_t *)stage.mutableBytes;
			if ([f vramTarget]) {
				if (NSError *err = [f transferTarget:MTLRegionMake3D(fromOrigin.x, fromOrigin.y, fromOrigin.z, size.width, size.height, depth)
				                              bytes:mem rowBytes:pitch bytesPerImage:bpi upload:NO])
					return err;
			} else {
				const NSUInteger fz = from.textureType == MTLTextureType3D ? f.slicePitch : 0;
				uint8_t *rows = f.bytes + fromOrigin.z * fz + (from1DArray ? fromSlice * f.rowBytes : fromOrigin.y * f.rowBytes) + fromOrigin.x * f.bpp;
				if (f.memory.vram)
					for (NSUInteger z = 0; z < depth; z++)
						[f loadVramFrom:rows + z * fz to:rows + z * fz + (size.height - 1) * f.rowBytes + size.width * f.bpp];
				for (NSUInteger z = 0; z < depth; z++)
					for (NSUInteger y = 0; y < size.height; y++)
						memcpy(mem + z * bpi + y * pitch, rows + z * fz + y * f.rowBytes, pitch);
			}
			if ([t vramTarget])
				return [t transferTarget:MTLRegionMake3D(toOrigin.x, toOrigin.y, toOrigin.z, size.width, size.height, depth)
				                  bytes:mem rowBytes:pitch bytesPerImage:bpi upload:YES];
			[t replaceRegion:MTLRegionMake3D(toOrigin.x, toOrigin.y, toOrigin.z, size.width, size.height, depth) mipmapLevel:toLevel
			             slice:toSlice withBytes:mem bytesPerRow:pitch bytesPerImage:bpi];
			if (t.memory.vram)
				[t.memory flushDirtyVramSync];
			return nil;
		}
		const MTLRegion dstRegion = MTLRegionMake2D(toOrigin.x, toOrigin.y, size.width, size.height);
		const BOOL fromVram = [f mipInVram:0], fromTarget = [f vramTarget];
		const BOOL toVram = !toSlice && toLevel < to.mipmapLevelCount && [(RDNA4MTLTexture *)to mipInVram:toLevel];
		const MTLRegion srcRegion = MTLRegionMake2D(fromOrigin.x, fromOrigin.y, size.width, size.height);
		if ((fromVram || fromTarget || toVram || toTarget) && (![f fits:srcRegion level:0] || ![t fits:dstRegion level:toTarget ? 0 : toLevel]))
			return rdna4Error(@"a VRAM texture copy past the texture's end", 0);
		if ((fromVram || fromTarget || toVram || toTarget) && f.bpp != t.bpp)
			return rdna4Error(@"a VRAM texture copy with different pixel sizes", 0);
		__attribute__((objc_precise_lifetime)) NSMutableData *sourceData = nil;
		const uint8_t *source;
		NSUInteger pitch;
		if (fromVram || fromTarget) {
			pitch = size.width * f.bpp;
			sourceData = [NSMutableData dataWithLength:pitch * size.height];
			if (!sourceData)
				return rdna4Error(@"staging a VRAM mip copy", kIOReturnNoMemory);
			if (NSError *err = fromVram ? [f transferMip:srcRegion level:0 bytes:sourceData.mutableBytes rowBytes:pitch upload:NO]
			                            : [f transferTarget:srcRegion bytes:sourceData.mutableBytes rowBytes:pitch upload:NO])
				return err;
			source = (const uint8_t *)sourceData.bytes;
		} else {
			pitch = f.rowBytes;
			const NSUInteger rowOff = from1DArray ? fromSlice * pitch : fromOrigin.y * pitch;
			uint8_t *srcPtr = f.bytes + rowOff + f.bpp * fromOrigin.x;
			if (f.memory.vram && size.width && size.height)
				[f loadVramFrom:srcPtr
				             to:srcPtr + (from1DArray ? f.bpp * size.width : (size.height - 1) * pitch + f.bpp * size.width)];
			source = srcPtr;
		}
		if (toVram)
			return [(RDNA4MTLTexture *)to transferMip:dstRegion level:toLevel bytes:(void *)source rowBytes:pitch upload:YES];
		if (toTarget)
			return [t transferTarget:dstRegion bytes:(void *)source rowBytes:pitch upload:YES];
		[to replaceRegion:dstRegion mipmapLevel:toLevel slice:toSlice withBytes:source bytesPerRow:pitch bytesPerImage:0];
		if ([(id)to isKindOfClass:[RDNA4MTLTexture class]] && ((RDNA4MTLTexture *)to).memory.vram)
			[((RDNA4MTLTexture *)to).memory flushDirtyVramSync];
		return nil;
	}];
}

// Whole images of a range of slices and levels (RDNA4_ANSWER_MISSING took this, and nothing was copied). An image that cannot be copied,
// or whose copy fails when it runs, is left out and the command buffer goes on.
- (void)copyFromTexture:(id<MTLTexture>)from sourceSlice:(NSUInteger)fromSlice sourceLevel:(NSUInteger)fromLevel
              toTexture:(id<MTLTexture>)to destinationSlice:(NSUInteger)toSlice destinationLevel:(NSUInteger)toLevel
             sliceCount:(NSUInteger)slices levelCount:(NSUInteger)levels
{
	[self flushPendingSyncs];
	[_commandBuffer writesTo:to];
	_commandBuffer.leavesOutFailures = YES;
	const BOOL depth = copiesDepth(from, to);
	for (NSUInteger l = 0; l < levels && fromLevel + l < from.mipmapLevelCount && toLevel + l < to.mipmapLevelCount; l++) {
		const MTLSize size = MTLSizeMake(MIN(levelSide(from.width, fromLevel + l), levelSide(to.width, toLevel + l)),
		                                 MIN(levelSide(from.height, fromLevel + l), levelSide(to.height, toLevel + l)), 1);
		for (NSUInteger s = 0; s < slices && fromSlice + s < imageCount(from) && toSlice + s < imageCount(to); s++) {
			if (depth && copyDepthImage(_commandBuffer, (RDNA4MTLTexture *)from, fromSlice + s, fromLevel + l, (RDNA4MTLTexture *)to,
			                            toSlice + s, toLevel + l))
				continue;
			if (!canCopyImage(from, fromSlice + s, fromLevel + l, to, toSlice + s, toLevel + l, size.width)) {
				RTRACE(20, @"a texture copy left out: level %lu slice %lu, format %lu type %lu to format %lu type %lu, %lu texels a row",
				       (unsigned long)(fromLevel + l), (unsigned long)(fromSlice + s), (unsigned long)from.pixelFormat,
				       (unsigned long)from.textureType, (unsigned long)to.pixelFormat, (unsigned long)to.textureType,
				       (unsigned long)size.width);
				continue;
			}
			[self copyFromTexture:from sourceSlice:fromSlice + s sourceLevel:fromLevel + l sourceOrigin:MTLOriginMake(0, 0, 0)
			           sourceSize:size toTexture:to destinationSlice:toSlice + s destinationLevel:toLevel + l
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
		}
	}
	_commandBuffer.leavesOutFailures = NO;
}

// Every level and slice the two have in common (level 0 of slice 0 was all that arrived).
- (void)copyFromTexture:(id<MTLTexture>)from toTexture:(id<MTLTexture>)to
{
	[self flushPendingSyncs];
	[_commandBuffer writesTo:to];
	NSUInteger fromBase = 0, toBase = 0;
	if (((copiesImages(from) && copiesImages(to)) || copiesDepth(from, to)) && pairedLevels(from, to, &fromBase, &toBase)) {
		[self copyFromTexture:from sourceSlice:0 sourceLevel:fromBase toTexture:to destinationSlice:0 destinationLevel:toBase
		           sliceCount:MIN(imageCount(from), imageCount(to))
		           levelCount:MIN(from.mipmapLevelCount - fromBase, to.mipmapLevelCount - toBase)];
		return;
	}
	[self copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
	           sourceSize:MTLSizeMake(MIN(from.width, to.width), MIN(from.height, to.height), 1) toTexture:to destinationSlice:0
	     destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
}

// The levels made on the card, behind the draws on the gfx ring, each after the one it is made from (the ring's idle barriers): made by
// the CPU they were a step, which first waited for every draw before it, on the work queue. Mixxx makes an image's levels every frame,
// and its GL flushes waited behind that, 1.6 to 7.5 ms 60 times a second (2026-12-01). RDNA4_RINGMIPS=0: by the CPU as before.
- (BOOL)mipsOnRing:(id<MTLTexture>)texture
{
	static const BOOL on = !getenv("RDNA4_RINGMIPS") || atoi(getenv("RDNA4_RINGMIPS"));
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)_commandBuffer.device;
	const rdna4_program_t *kernel = on && [(id)texture isKindOfClass:[RDNA4MTLTexture class]] ? [device mipPlanesKernel] : NULL;
	RDNA4MTLTexture *t = (RDNA4MTLTexture *)texture;
	uint64_t src = 0, dst = 0;
	uint32_t layout[7];

	if (!kernel || texture.mipmapLevelCount < 2)
		return NO;

	rdna4_program_t prog = *kernel;

	if (![device canDispatchOnRing:&prog])
		return NO;

	for (NSUInteger l = 1; l < texture.mipmapLevelCount; l++)
		if (![t mipLevel:l from:&src to:&dst layout:layout])
			return NO;

	for (NSUInteger l = 1; l < texture.mipmapLevelCount; l++) {
		NSUInteger at = 0;
		__unsafe_unretained id<MTLBuffer> staged = nil;   // (kept by the command buffer)

		[t mipLevel:l from:&src to:&dst layout:layout];
		[_commandBuffer stage:layout length:sizeof layout into:&staged offset:&at];
		const std::array<uint32_t, 3> threads = { 16, 8, 1 }, groups = { (layout[0] + 15) / 16, (layout[1] + 7) / 8, 1 };
		const struct { uint64_t buffers[3]; uint32_t dims[6]; uint64_t textures; } args =
		    { { src, dst, staged.gpuAddress + at }, { 16, 8, 1, layout[0], layout[1], 1 }, 0 };
		NSData *kernargs = [NSData dataWithBytes:&args length:sizeof args];
		const uint64_t end = dst + (uint64_t)layout[5] * 4 * layout[1];

		[_commandBuffer recordDraw:^NSError * {
			(void)staged;
			rdna4_program_t p = prog;
			NSError *why = [device dispatchOnRing:&p groups:groups.data() size:threads.data() args:(const uint8_t *)kernargs.bytes length:(uint32_t)kernargs.length
			                                   indices:RDNA4IndexJob {}];

			if (!why)
				wrote(dst, end);

			return why;
		}];
	}

	return YES;
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)texture
{
	[self flushPendingSyncs];
	[_commandBuffer writesTo:texture];

	if ([self mipsOnRing:texture])
		return;

	[_commandBuffer record:^NSError * {
		return colourOnly(texture) ?: [(RDNA4MTLTexture *)texture generateMipmaps];
	}];
}

- (void)synchronizeResource:(id<MTLResource>)resource
{
	RDNA4MTLBuffer *b = nil;
	if ([(id)resource isKindOfClass:[RDNA4MTLBuffer class]])
		b = (RDNA4MTLBuffer *)resource;
	else if ([(id)resource isKindOfClass:[RDNA4MTLTexture class]])
		b = ((RDNA4MTLTexture *)resource).memory;
	if (b && b.vram && b.contents && b.length) {
		if (![b consumeGpuDirty])
			return;
		RDNA4MTLDevice *device = (RDNA4MTLDevice *)_commandBuffer.device;
		const uint64_t dstGpu = (device.gfx && (b.length & 3) == 0) ? [b syncHostGpu] : 0;
		[_commandBuffer hold:resource];
		if (dstGpu) {
			[self flushPendingCopies];
			const uint64_t srcGpu = b.gpuAddress, len = b.length;
			_pendingSyncs.push_back((RDNA4Copy){ srcGpu, dstGpu, len, 0 });
			return;
		}
		[self flushPendingSyncs];
		[_commandBuffer record:^NSError * {
			const kern_return_t kr = [b readVramAt:0 into:b.contents length:b.length];
			return kr ? rdna4Error(@"reading a buffer from VRAM", kr) : nil;
		}];
	}
}
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	[self synchronizeResource:texture];
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture { }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture { }
- (void)endEncoding { [self flushPendingSyncs]; }

RDNA4_ANSWER_MISSING
@end

static bool gAbortStack;   // WindowServer on our accelerator: kept as SIGABRT's handler (commit puts it back over WindowServer's own)
static void abortStack(int sig);

// An IOSurface an app hands to Core Animation goes to the window server at once, and nothing makes the window server's reads wait for the
// app's own draws into it: set as a layer's contents right after commit, it was composed unfinished (test/layer-contents-probe.m). An app
// need not wait for its command buffer first (Chromium's GPU process was not seen to). So -[CALayer setContents:] and -setContentsChanged
// wait for the committed command buffers that write the surface. Not in WindowServer, not in an OpenGL app. RDNA4_HANDOVERWAIT=0: no wait.
struct RDNA4Handover {
	dispatch_group_t drawn;
	unsigned pending;
};
// By surface id: the command buffers committed and not done writing it. Never destructed: one may still be ending on another thread while
// the process exits.
static std::mutex &gHandoverLock = *new std::mutex;
static std::unordered_map<uint32_t, RDNA4Handover> &gHandovers = *new std::unordered_map<uint32_t, RDNA4Handover>;
static void (*gRealSetContents)(id, SEL, id);
static void (*gRealSetContentsChanged)(id, SEL);

static bool handoverOn(void)
{
	static const bool on = strcmp(getprogname(), "WindowServer") && !(getenv("RDNA4_HANDOVERWAIT") && !atoi(getenv("RDNA4_HANDOVERWAIT")));
	return on && !gGlPrograms.load();
}
static void handoverWait(id contents)
{
	if (!contents || CFGetTypeID((__bridge CFTypeRef)contents) != IOSurfaceGetTypeID())
		return;
	dispatch_group_t drawn = nil;
	{
		std::lock_guard<std::mutex> hold(gHandoverLock);
		auto at = gHandovers.find(IOSurfaceGetID((__bridge IOSurfaceRef)contents));
		if (at != gHandovers.end())
			drawn = at->second.drawn;
	}
	// bounded: the drawing may itself be waiting for something this thread owes it (an event it signals next)
	static std::atomic<bool> said;
	if (drawn && dispatch_group_wait(drawn, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) && !said.exchange(true))
		RLOG(@"RDNA4MTL: a surface went to Core Animation before its drawing was done (not within 250 ms)");
}
static void handoverSetContents(id layer, SEL cmd, id contents)
{
	handoverWait(contents);
	gRealSetContents(layer, cmd, contents);
}
static void handoverSetContentsChanged(id layer, SEL cmd)
{
	handoverWait([(CALayer *)layer contents]);
	gRealSetContentsChanged(layer, cmd);
}
static void handoverInstall(void)
{
	static std::once_flag once;
	std::call_once(once, [] {
		Class layer = objc_getClass("CALayer");
		if (Method set = class_getInstanceMethod(layer, @selector(setContents:))) {
			gRealSetContents = (void (*)(id, SEL, id))method_getImplementation(set);
			method_setImplementation(set, (IMP)handoverSetContents);
		}
		if (Method changed = class_getInstanceMethod(layer, NSSelectorFromString(@"setContentsChanged"))) {
			gRealSetContentsChanged = (void (*)(id, SEL))method_getImplementation(changed);
			method_setImplementation(changed, (IMP)handoverSetContentsChanged);
		}
	});
}
// (commit) the surfaces the command buffer writes, until it is done with them (handoverDrawn)
static void handoverCommitted(NSIndexSet *surfaces)
{
	handoverInstall();
	std::lock_guard<std::mutex> hold(gHandoverLock);
	for (NSUInteger sid = surfaces.firstIndex; sid != NSNotFound; sid = [surfaces indexGreaterThanIndex:sid]) {
		RDNA4Handover &h = gHandovers[(uint32_t)sid];
		if (!h.drawn)
			h.drawn = dispatch_group_create();
		h.pending++;
		dispatch_group_enter(h.drawn);
	}
}
static void handoverDrawn(NSIndexSet *surfaces)
{
	std::lock_guard<std::mutex> hold(gHandoverLock);
	for (NSUInteger sid = surfaces.firstIndex; sid != NSNotFound; sid = [surfaces indexGreaterThanIndex:sid]) {
		auto at = gHandovers.find((uint32_t)sid);
		if (at == gHandovers.end())
			continue;
		dispatch_group_leave(at->second.drawn);
		if (!--at->second.pending)
			gHandovers.erase(at);
	}
}

// An event's value: a shared event's own (signaledValue), else one kept with the event (a plain MTLEvent has none it shows).
static const void *const kEventValue = &kEventValue;
static void eventSignal(id event, uint64_t value)
{
	if ([event respondsToSelector:@selector(setSignaledValue:)])
		[event setSignaledValue:value];
	else
		objc_setAssociatedObject(event, kEventValue, @(value), OBJC_ASSOCIATION_RETAIN);
}
static void eventWait(id event, uint64_t value)
{
	enum { kTimeoutMs = 1000 };   // ponytail: a signal that never comes costs a second, not the queue (another process's, say)
	BOOL reached;
	if ([event respondsToSelector:@selector(waitUntilSignaledValue:timeoutMS:)])
		reached = [event waitUntilSignaledValue:value timeoutMS:kTimeoutMs];
	else {
		uint64_t waited = 0;
		while (!(reached = [objc_getAssociatedObject(event, kEventValue) unsignedLongLongValue] >= value) && waited < kTimeoutMs * 1000)
			usleep(200), waited += 200;
	}
	if (!reached)
		RTRACE(20, @"event %p: value %llu not reached within %d ms: the work after the wait goes on", event, value, kTimeoutMs);
}

// The iOS Simulator's graphics helper (SimMetalHost) hands a frame to the display when its command buffer is scheduled, and the display
// reads it from another process on another queue, which nothing keeps behind the draws: the home screen showed black. In that helper a
// command buffer ends by waiting for its draws (held surfaces written back, as before any CPU step), and so counts as scheduled once its
// frame is in memory. Known by its path: the helper renames itself. RDNA4_DRAWNFIRST=1: every process; 0: none.
static BOOL drawnBeforeScheduled(void)
{
	static const BOOL on = [] {
		if (const char *forced = getenv("RDNA4_DRAWNFIRST"))
			return (BOOL)(atoi(forced) != 0);
		char path[1200];
		uint32_t room = sizeof path;
		return (BOOL)(!_NSGetExecutablePath(path, &room) && strstr(path, "/SimMetalHost.xpc/"));
	}();
	return on;
}

@implementation RDNA4MTLCommandBuffer {
	RDNA4MTLCommandQueue *_queue;
	NSMutableArray<RDNA4Op> *_ops;
	NSMutableIndexSet *_draws;   // which of _ops are draws
	NSMutableArray<MTLCommandBufferHandler> *_completed, *_scheduled;
	NSMutableSet *_refreshed, *_refreshedLate, *_drawnShadows;
	NSMutableArray<id<MTLDrawable>> *_drawables;   // presented once the work has run
	NSMutableArray *_signals, *_waits;   // encodeSignalEvent: {event, value}: signalled once the work has run; encodeWaitForEvent: waited
	                                     // for before it runs (its queue's gate)
	dispatch_group_t _scheduledGroup, _done;
	BOOL _writesSurface;   // a pass, copy or kernel of it may write an IOSurface's texture (writesTo:)
	NSMutableIndexSet *_surfacesWritten;   // their surface ids (handoverCommitted)
	NSIndexSet *_handedOver;               // those it was committed with, until it is done with them (handoverDrawn)
	BOOL _waitsScheduled;  // its commit will wait until it is scheduled (commitAndWaitUntilSubmitted): submit runs it in place
	std::atomic<bool> _hasSlot;   // one of its queue's places (takeSlot), until it completes
	NSMutableSet<RDNA4Held *> *_writtenHeld;   // the held surfaces among them (WindowServer)
	BOOL _writesUnheld;                       // one of them is not held
	NSMutableSet *_writtenSurfaces;           // the IOSurfaces themselves (their seeds moved: surfacesWritten)
	NSMutableDictionary *_userDictionary;
	CFMutableSetRef _holds;   // (hold:) what its encoders bound, kept until it has run (letGo)
	os_unfair_lock _holdsLock;   // (encoders of it on several threads)
	__unsafe_unretained id _holdRecent[64];   // (hold:) what it took last, by pointer: set once taken, so a match is in _holds
	id<MTLBuffer> _chunk;   // set*Bytes data (stage:)
	uint8_t *_chunkCpu;     // its contents (-contents retains and autoreleases the buffer: a set*Bytes call each)
	NSUInteger _chunkUsed;
	NSMutableArray<RDNA4MTLBuffer *> *_stagedChunks;
	_Atomic MTLCommandBufferStatus _status;
	uint64_t _createdUs, _committedUs;   // (the stats)
	uint64_t _startedUs, _doneUs;        // when the work queue began and finished it: GPUStartTime / GPUEndTime
	NSError *_error;
	std::vector<RDNA4Copy> _stagedVramCopies;
	NSError *_stagedVramError;
}

// (WindowServer's, every frame: answered without the forwarding) nothing protected
- (NSUInteger)protectionOptions { return 0; }
- (void)setProtectionOptions:(NSUInteger)options { (void)options; }

+ (instancetype)allocWithZone:(NSZone *)zone
{
	gBuffersLive++;
	return [super allocWithZone:zone];
}
- (void)dealloc
{
	gBuffersLive--;
	[self dropSlot];
	if (_holds)
		CFRelease(_holds);
}
- (void)keepSlot { _hasSlot = true; }
- (void)dropSlot
{
	if (_hasSlot.exchange(false))
		[_queue releaseSlot];
}

// What a draw recorded into it uses, kept until it has run (letGo): once each, by pointer. Each draw kept the
// buffers and textures it bound in arrays of its own, 92000 draws a second in OpenMW: half its render thread's time in our encoder,
// most of that those arrays (2026-12-02).
- (void)hold:(__unsafe_unretained id)object
{
	if (!object)
		return;
	const uintptr_t recent = ((uintptr_t)(__bridge const void *)object >> 4) & 63;
	if (_holdRecent[recent] == object)   // (the same buffers and textures bound draw after draw)
		return;
	os_unfair_lock_lock(&_holdsLock);
	if (!_holds) {
		CFSetCallBacks callbacks = kCFTypeSetCallBacks;
		callbacks.equal = NULL;
		callbacks.hash = NULL;
		_holds = CFSetCreateMutable(kCFAllocatorDefault, 0, &callbacks);
	}
	CFSetAddValue(_holds, (__bridge const void *)object);
	_holdRecent[recent] = object;
	os_unfair_lock_unlock(&_holdsLock);
}

// What its encoders bound and its set*Bytes data, given up once it has run and its handlers have, as Metal's do: kept until the command
// buffer itself went, a loop that kept its command buffers (MPSGraph in Geekbench 7, 401 alive) reached the kext's 4 GiB of host memory
// per process in 15 s, and MPS then retried the refused allocation without end (2026-12-05).
- (void)letGo
{
	os_unfair_lock_lock(&_holdsLock);
	CFMutableSetRef holds = _holds;
	_holds = NULL;
	memset(_holdRecent, 0, sizeof _holdRecent);
	os_unfair_lock_unlock(&_holdsLock);
	if (holds)
		CFRelease(holds);
	_chunk = nil, _chunkCpu = NULL, _chunkUsed = 0;
	_stagedChunks = nil;
	_refreshed = nil, _refreshedLate = nil;
	_stagedVramCopies.clear();
	_stagedVramError = nil;
}
- (void)addStagedVramCopy:(RDNA4Copy)copy { _stagedVramCopies.push_back(copy); }
- (void)recordStagedVramError:(NSError *)error
{
	if (!_stagedVramError && error)
		_stagedVramError = error;
}
- (NSError *)flushStagedVramCopies:(RDNA4MTLDevice *)device
{
	if (_stagedVramError) {
		NSError *err = _stagedVramError;
		_stagedVramError = nil;
		_stagedVramCopies.clear();
		return err;
	}
	if (_stagedVramCopies.empty())
		return nil;
	std::vector<RDNA4Copy> copies;
	copies.swap(_stagedVramCopies);
	return submitVramUploadCopies(device, copies);
}
@synthesize label;

- (instancetype)initWithQueue:(RDNA4MTLCommandQueue *)queue
{
	if ((self = [super init])) {
		_queue = queue;
		_ops = [NSMutableArray array];
		_draws = [NSMutableIndexSet indexSet];
		_completed = [NSMutableArray array];
		_scheduled = [NSMutableArray array];
		_drawables = [NSMutableArray array];
		_signals = [NSMutableArray array];
		_waits = [NSMutableArray array];
		_scheduledGroup = dispatch_group_create();
		_createdUs = nowUs();
		_done = dispatch_group_create();
	}
	return self;
}

- (id<MTLDevice>)device { return _queue.device; }
- (void)presentDrawable:(id<MTLDrawable>)drawable { [self keepDrawable:drawable]; }
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time { [self keepDrawable:drawable]; }
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration { [self keepDrawable:drawable]; }

// A step after the work before it: FSR 1 from src's top left w x h into dst (Super Resolution's drawables, MetalFX's spatial scaler)
- (void)recordUpscale:(RDNA4MTLTexture *)src width:(uint32_t)w height:(uint32_t)h into:(RDNA4MTLTexture *)dst hdr:(BOOL)hdr
{
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)self.device;
	[self writesTo:dst];
	[self record:^NSError * {
		NSError *why = [device upscale:src width:w height:h into:dst hdr:hdr];
		if (!why) {
			[dst wroteAll];
			[dst heldRows:0 to:(uint32_t)dst.height width:(uint32_t)dst.width];
			[self drewInto:dst];
		}
		return why;
	}];
}

// Presented once the work has run; an upscaled layer's drawable (RDNA4UpscaledDrawable) upscaled into its real one first, a step after the
// app's draws, and the real one presented
- (void)keepDrawable:(id<MTLDrawable>)drawable
{
	if ([(id)drawable isKindOfClass:[RDNA4UpscaledDrawable class]]) {
		RDNA4UpscaledDrawable *u = (RDNA4UpscaledDrawable *)drawable;
		[self recordUpscale:u.small width:(uint32_t)u.small.width height:(uint32_t)u.small.height into:(RDNA4MTLTexture *)u.real.texture hdr:NO];
		drawable = u.real;
	}
	[_drawables addObject:drawable];
}
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (MTLCommandBufferStatus)status { return _status; }
- (NSError *)error { return _error; }
- (BOOL)retainedReferences { return YES; }
// Metal's per-command-buffer dictionary (MPS keeps its state in it; nil, it freed what it put there and crashed WindowServer)
- (NSMutableDictionary *)userDictionary
{
	@synchronized(self) {
		return _userDictionary ?: (_userDictionary = [NSMutableDictionary dictionary]);
	}
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
static RDNA4Op leftOutIfFails(RDNA4Op op)
{
	RDNA4Op kept = [op copy];
	return ^NSError * {
		if (NSError *why = kept())
			RTRACE(20, @"a texture copy left undone: %@", why.localizedDescription);
		return nil;
	};
}
- (void)record:(RDNA4Op)op { [_ops addObject:_leavesOutFailures ? leftOutIfFails(op) : op]; }

- (void)stage:(const void *)bytes length:(NSUInteger)length into:(id<MTLBuffer> __unsafe_unretained *)buffer offset:(NSUInteger *)offset
{
	// A command buffer's first chunk small (a slab piece, no kext call), the next ones large; neither zeroed: what it hands out it writes.
	// Each command buffer zeroed a new 256 KiB chunk: OpenMW makes about 4000 a second, 1 GB/s of memset on its render thread (2026-12-02).
	enum { kFirstChunk = 16 << 10, kChunk = 256 << 10, kAlone = 64 << 10 };
	// bytes NULL: zeros (Apple's GL-on-Metal renderer sets a program's uniforms so when it has none to give: OpenMW's first frame
	// crashed in this memcpy, 2026-11-22)
	if (length > kAlone) {
		*offset = 0;
		id<MTLBuffer> alone = bytes ? [self.device newBufferWithBytes:bytes length:length options:MTLResourceStorageModeShared]
		                            : [self.device newBufferWithLength:length options:MTLResourceStorageModeShared];
		if ([(id)alone isKindOfClass:[RDNA4MTLBuffer class]]) {
			RDNA4MTLBuffer *ab = (RDNA4MTLBuffer *)alone;
			ab.stageChunk = YES;
			if (ab.reusedSameL2Gen)
				[(RDNA4MTLDevice *)self.device invalidateComputeL2];
			if (!_stagedChunks)
				_stagedChunks = [NSMutableArray array];
			[_stagedChunks addObject:ab];
		}
		[self hold:alone];
		*buffer = alone;
		return;
	}
	if (!_chunk || _chunkUsed + length > _chunk.length) {
		const NSUInteger size = !_chunk && length <= kFirstChunk ? kFirstChunk : kChunk;
		RDNA4MTLBuffer *nb = [[RDNA4MTLBuffer alloc] initWithDevice:(RDNA4MTLDevice *)self.device length:size options:MTLResourceStorageModeShared zeroed:NO];
		if (nb) {
			nb.stageChunk = YES;
			if (nb.reusedSameL2Gen)
				[(RDNA4MTLDevice *)self.device invalidateComputeL2];
			if (!_stagedChunks)
				_stagedChunks = [NSMutableArray array];
			[_stagedChunks addObject:nb];
		}
		_chunk = nb;
		_chunkCpu = (uint8_t *)_chunk.contents;
		_chunkUsed = 0;
	}
	*offset = _chunkUsed;
	*buffer = nil;
	if (!_chunkCpu)
		return;   // (no memory for it: the draw reads the spare buffer)
	if (length && bytes)
		memcpy(_chunkCpu + _chunkUsed, bytes, length);
	else if (length)
		memset(_chunkCpu + _chunkUsed, 0, length);
	_chunkUsed += (length + 255) & ~(NSUInteger)255;
	*buffer = _chunk;
}
- (void)drewInto:(RDNA4MTLTexture *)target
{
	// a texture of a held surface that is not held itself drew into the surface: the held copy filled again before its next use
	if (heldOn() && !target.held && target.onSurface)
		[heldFor(target.root.iosurface, NO, nil, nil) cpuTouched];
	if (!target.shadowed || !target.iosurface)   // (one over a buffer: Core Animation's memory may be gone by the end)
		return;
	[target drewIntoShadow];
	_drawnShadows = _drawnShadows ?: [NSMutableSet set];
	[_drawnShadows addObject:target];
}
- (BOOL)refreshLate:(NSArray<RDNA4MTLTexture *> *)late
{
	BOOL any = NO;

	for (RDNA4MTLTexture *t in late) {
		if ([_refreshedLate containsObject:t])
			continue;
		_refreshedLate = _refreshedLate ?: [NSMutableSet set];
		[_refreshedLate addObject:t];

		if ([t refreshOnCard:(RDNA4MTLDevice *)self.device])
			any = YES;
		else
			any |= [t refresh];
	}

	return any;
}
- (NSArray<RDNA4MTLTexture *> *)refreshShadows:(NSArray<RDNA4MTLTexture *> *)shadowed
{
	NSMutableArray<RDNA4MTLTexture *> *late = nil;
	for (RDNA4MTLTexture *t in shadowed) {
		if (t.iosurface) {
			[late ?: (late = [NSMutableArray array]) addObject:t];
			continue;
		}
		if (!_refreshed)
			_refreshed = [NSMutableSet set];
		if (![_refreshed containsObject:t]) {
			[_refreshed addObject:t];
			[t refresh];
		}
	}
	return late;
}
- (void)recordDraw:(RDNA4Op)op
{
	[_draws addIndex:_ops.count];
	[_ops addObject:_leavesOutFailures ? leftOutIfFails(op) : op];
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block { [_completed addObject:block]; }
// Events: what Core Animation synchronises WindowServer's frames with its clients' drawing by (IOSurfaceSharedEvent-backed MTLSharedEvents,
// _MTLDevice's own). Answered as no-ops before, no client's signal ever came: WindowServer's "synchronize timed out" on our accelerator,
// then Core Animation's transient surface assert (2026-11-20). A signal after all of the buffer's work (its shadows written back), a wait
// before all of it, on the queue's gate (submit): on the device's one work queue it would hold up the signal another queue of the process
// owes it.
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
	if (event)
		[_signals addObject:@[ event, @(value) ]];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
	if (event)
		[_waits addObject:@[ event, @(value) ]];
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)block { [_scheduled addObject:block]; }
// Metal runs a queue's command buffers in the order they were enqueued (commit enqueues if enqueue was not called): Core Animation enqueues
// one, then another, and may commit the second first. Run in commit order, a frame's draws could land under the ones meant to be below them.
- (void)enqueue
{
	if (_status >= MTLCommandBufferStatusEnqueued)
		return;
	_status = MTLCommandBufferStatusEnqueued;
	[_queue reserve:self];
}
- (void)waitUntilScheduled { if (_status >= MTLCommandBufferStatusCommitted) dispatch_group_wait(_scheduledGroup, DISPATCH_TIME_FOREVER); }
- (void)uses:(id<MTLResource>)resource
{
	if ([(id)resource isKindOfClass:[RDNA4MTLTexture class]])
		[(RDNA4MTLTexture *)resource usedBy:self];
	else if ([(id)resource isKindOfClass:[RDNA4MTLBuffer class]])
		[(RDNA4MTLBuffer *)resource usedBy:self];
}

- (void)writesTo:(id<MTLTexture>)texture
{
	[self uses:texture];

	markVramBufferGpuDirty(texture);
	if ([(id)texture isKindOfClass:[RDNA4MTLTexture class]] && ((RDNA4MTLTexture *)texture).onSurface) {
		_writesSurface = YES;
		if (handoverOn())
			if (IOSurfaceRef surface = ((RDNA4MTLTexture *)texture).root.iosurface) {
				_surfacesWritten = _surfacesWritten ?: [NSMutableIndexSet new];
				[_surfacesWritten addIndex:IOSurfaceGetID(surface)];
			}

		// (a held one's seed stays: its VRAM copy would be taken as stale and filled again from the surface's memory, RDNA4Held sync)
		if (RDNA4Held *held = ((RDNA4MTLTexture *)texture).held) {
			_writtenHeld = _writtenHeld ?: [NSMutableSet set];
			[_writtenHeld addObject:held];
		} else {
			_writesUnheld = YES;
			_writtenSurfaces = _writtenSurfaces ?: [NSMutableSet set];
			[_writtenSurfaces addObject:(__bridge id)((RDNA4MTLTexture *)texture).iosurface];
		}
	}
}
// Whether it writes a surface another process may read as soon as WindowServer answers it (a screenshot's): one that is not held, or
// a held one no display shows from VRAM and WindowServer does not sample itself (heldReadElsewhere).
- (BOOL)writesReadElsewhere
{
	if (_writesUnheld)
		return YES;

	if (!_writtenHeld.count)
		return NO;

	for (RDNA4Held *held in heldReadElsewhere())
		if ([_writtenHeld containsObject:held])
			return YES;

	return NO;
}
// WindowServer's commit (a no-op here before: its frames never ran, the screen stayed black), and Apple's GL renderer's at each flush:
// glBufferSubData and glBlitFramebuffer of a resource in use (OpenMW's render thread waited there for the work queue to build every draw
// of the buffer, 2026-11-24). The work queue keeps the card's order, so in a GL app one that writes no IOSurface and presents nothing does not
// wait: only another process (WindowServer reading the window's surface) needs its draws on the ring first. RDNA4_EARLYSUBMIT=0 or 1 decides
// for a process. ponytail: buffers are not looked at (an IOSurface-backed buffer written and handed to another process would need it).
static std::atomic<int64_t> gUnscheduled;   // command buffers committed and not yet scheduled, in the process
// WindowServer's commits do not wait either, once its presents do (presentWaits): it flushes a display's frame, draws the next
// display's and only then presents them, and its main thread stood in waitUntilScheduled behind the work queue's replay of the first
// frame's draws, a fifth of its time while a window was dragged on one display and Mixxx played on the other (both fell to 45 to 52
// frames a second, 2026-11-29). What a present needs is the frame's draws on the ring before the kext's copy: the present waits for
// that now (IOAccelDisplayPipeTransactionEnd, as IOPresentment imports it). rdna4-earlypresent=0 in the boot arguments turns it off.
static std::mutex gScheduledLock;
static std::condition_variable gAllScheduled;
static std::atomic<int64_t> gUndone;   // command buffers committed and not yet done, in the process
static bool rebindImport(const struct mach_header_64 *image, const char *name, void *to, void **real);
static kern_return_t (*gRealTransactionEnd)(void *, void *, void *, void *, void *, void *);

// Whether MES runs, and with it WindowServer's draws on a queue of their own (debug.rdna4_mes reads 1): asked until it does, as MES starts
// after WindowServer.
static BOOL mesQueues(void)
{
	static std::atomic<bool> up;
	int mes = 0;
	size_t n = sizeof mes;

	if (!up && !sysctlbyname("debug.rdna4_mes", &mes, &n, NULL, 0) && mes)
		up = true;

	return up;
}

// On an MES queue, the frame's draws on the ring are not enough: the kext's copy runs on ring 0, beside them, and showed the frame
// before (a key typed in kitty came, went and came again; the Apple menu closed at once, 2026-12-04). The present waits until they are done.
static kern_return_t presentTransactionEnd(void *a, void *b, void *c, void *d, void *e, void *f)
{
	const BOOL done = mesQueues();

	{
		std::unique_lock<std::mutex> hold(gScheduledLock);

		gAllScheduled.wait_for(hold, std::chrono::milliseconds(250),
		                       [done] { return gUnscheduled.load() <= 0 && (!done || gUndone.load() <= 0); });
	}

	return gRealTransactionEnd(a, b, c, d, e, f);
}
static BOOL beforeTahoe(void)
{
	static const BOOL before = NSProcessInfo.processInfo.operatingSystemVersion.majorVersion < 26;

	return before;
}

// Before Tahoe only: there WindowServer's commits are what waited (Sequoia 15.8.2); on Tahoe it is not needed.
static BOOL presentWaits(void)
{
	static BOOL on;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = {};
		size_t n = sizeof args - 1;

		if (!beforeTahoe() || !heldOn() || (!sysctlbyname("kern.bootargs", args, &n, NULL, 0) && strstr(args, "rdna4-earlypresent=0")))
			return;

		for (uint32_t i = 0; i < _dyld_image_count() && !on; i++) {
			if (strstr(_dyld_get_image_name(i), "/IOPresentment.framework/"))
				on = rebindImport((const struct mach_header_64 *)_dyld_get_image_header(i), "IOAccelDisplayPipeTransactionEnd",
				                  (void *)presentTransactionEnd, (void **)&gRealTransactionEnd);
		}

		RLOG(@"RDNA4MTL: WindowServer's presents %@", on ? @"wait for its command buffers; its commits do not" : @"NOT hooked: its commits wait");
	});

	return on;
}
// How many may wait unscheduled: 32 while the process holds under 3000 host buffers, 4 past that. What runs out is the kext's buffer
// table (16384 slots for all processes, src/compute.hpp kMaxBuffers), not memory: the command buffers in between hold small buffers,
// and with 32 always OpenMW reached ~4600 buffers (428 MB) and Apple's GL crashed on a refused 4.6 KB one during cell loads (2026-11-25).
// RDNA4_EARLYBACKLOG=n: a fixed cap, for measuring.
static int64_t earlyBacklog(void)
{
	static const char *const env = getenv("RDNA4_EARLYBACKLOG");
	if (env)
		return atoll(env);
	return gHostCount.load() < 3000 ? 32 : 4;
}
- (void)commitAndWaitUntilSubmitted
{
	static const char *const env = getenv("RDNA4_EARLYSUBMIT");
	// At most earlyBacklog() not yet scheduled: with none, GL's render thread ran ahead of the work queue while loading a cell, the
	// command buffers in between held their memory until the client's buffers ran out (resource shortage), and Apple's GL renderer crashed
	// on the texture it did not get (GLRTextureResource::getGLViewResource, OpenMW, 2026-11-24); with 16 or 32 always it still did (the kext's
	// buffer table, earlyBacklog). One with scheduled handlers waits as before.
	const BOOL on = env ? atoi(env) == 1 : gGlPrograms.load();
	// A GL app's flush that writes its window's surface does not wait to be scheduled either: the ring keeps the draws in order, and
	// WindowServer composes at the next blank, well after they are on it. Waited for, Mixxx's main thread was busy 86 % of each frame
	// (half of it in its 15 swaps a frame) and its waveform stood still in 40 % of the screen's refreshes; not waited for, 21 %
	// (screen recordings, 2026-12-01). RDNA4_GLASYNC=0 waits as before.
	static const BOOL surfacesEarly = !diagEnv("RDNA4_GLASYNC") || atoi(diagEnv("RDNA4_GLASYNC")) != 0;
	const BOOL early = on && (!_writesSurface || surfacesEarly) && !_drawables.count && !_scheduled.count && gUnscheduled.load() < earlyBacklog();
	// (one with scheduled handlers too: its displays' frames have them; the handlers run when it is scheduled, as ever)
	const BOOL presentLater = !early && presentWaits() && !_drawables.count && gUnscheduled.load() < 8;
	// One that draws a surface another process reads waits until it is done and written back: answered before, screencapture now
	// and then read a surface not drawn yet (one display's screenshot white).
	const BOOL untilDone = presentLater && [self writesReadElsewhere];

	_waitsScheduled = !early && (!presentLater || untilDone);
	[self commit];

	if (early) {
		statAdd(kStatCommitEarly, 1);
		return;
	}

	if (presentLater) {
		if (untilDone)
			dispatch_group_wait(_done, DISPATCH_TIME_FOREVER);

		return;
	}

	if (on)
		statAdd(_writesSurface ? kStatCommitSurface : _drawables.count ? kStatCommitDrawable : _scheduled.count ? kStatCommitHandler : kStatCommitBacklog, 1);
	const StatTime timed { kStatCommitWaitUs };
	[self waitUntilScheduled];
}
- (void)waitUntilCompleted { if (_status >= MTLCommandBufferStatusCommitted) dispatch_group_wait(_done, DISPATCH_TIME_FOREVER); }
// (CACurrentMediaTime's clock, as Metal's. ponytail: the work queue's run, so building the packets counts too: an upper bound of the GPU's)
- (CFTimeInterval)GPUStartTime { return _startedUs / 1e6; }
- (CFTimeInterval)GPUEndTime { return _doneUs / 1e6; }
- (CFTimeInterval)kernelStartTime { return 0; }
- (CFTimeInterval)kernelEndTime { return 0; }

- (id<MTLComputeCommandEncoder>)computeCommandEncoder
{
	return [[RDNA4MTLComputeEncoder alloc] initWithCommandBuffer:self];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type
{
	return [[RDNA4MTLComputeEncoder alloc] initWithCommandBuffer:self dispatchType:type];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)descriptor
{
	return [self computeCommandEncoder];
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)pass
{
	return [[RDNA4MTLRenderEncoder alloc] initWithCommandBuffer:self pass:pass];
}

- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder
{
	return [[RDNA4MTLAccelerationStructureEncoder alloc] initWithCommandBuffer:self];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder
{
	return [[RDNA4MTLBlitEncoder alloc] initWithCommandBuffer:self];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)descriptor
{
	return [self blitCommandEncoder];
}

// The work queue runs the steps in order: a draw is submitted behind the draws before it; anything else (a dispatch, a CPU clear, copy or
// build) first waits for them. The command buffer completes once its last draw has, then presents its drawables.
- (void)commitAndHold { [self commit]; }   // (Apple's GL-on-Metal renderer: committed as any other)
- (void)commit
{
	if (_status >= MTLCommandBufferStatusCommitted)
		return;
	if (drawnBeforeScheduled()) {
		RDNA4MTLDevice *device = (RDNA4MTLDevice *)self.device;
		[self record:^NSError * { return [device drainGfx]; }];
	}
	struct sigaction now;
	if (gAbortStack && !sigaction(SIGABRT, NULL, &now) && now.sa_handler != abortStack)
		signal(SIGABRT, abortStack);
	[self enqueue];
	_committedUs = nowUs();
	statAdd(kStatEncodeUs, _committedUs - _createdUs);
	statMax(gEncodeMaxUs, _committedUs - _createdUs);
	_status = MTLCommandBufferStatusCommitted;
	dispatch_group_enter(_scheduledGroup);
	gUnscheduled++;
	gUndone++;
	dispatch_group_enter(_done);
	if (_surfacesWritten) {
		_handedOver = [_surfacesWritten copy];
		handoverCommitted(_handedOver);
	}
	[_queue committed:self];
	if (_drawables.count)
		antiLagPace(self);
}

// Its steps on the device's work queue (the queue calls it in enqueue order).
- (void)submit
{
	RDNA4MTLDevice *device = (RDNA4MTLDevice *)self.device;
	NSArray *waits = [_waits copy];   // (a command buffer is submitted once)
	// A commit that waits until the buffer is scheduled runs its steps itself, in its turn on the gate and the work queue, and does not
	// hand them to the queue's thread and sleep: two thread switches a flush, about 80 us, 16 times a frame of Mixxx's and a tenth of
	// its main thread (2026-11-30). RDNA4_INPLACE=0 hands them over as before.
	static const BOOL inPlaceOn = !getenv("RDNA4_INPLACE") || atoi(getenv("RDNA4_INPLACE"));
	const BOOL inPlace = inPlaceOn && dispatch_get_specific(&kWorkQueueKey) == NULL &&
	                     (_waitsScheduled || (!isWindowServer() && !_drawables.count && !waits.count && !gClPrograms.load()));
	if (self->_ops.count)
		[device snapshotDirtyVramForCommandBuffer:self inPlace:inPlace];
	dispatch_block_t run = ^{
		const uint64_t started = nowUs();
		self->_startedUs = started;
		statAdd(kStatWaitUs, started - self->_committedUs);
		dispatch_queue_t handlers = self->_queue.handlers;
		NSError *why = nil;
		uint64_t slowest = 0, slowestAt = 0;   // its longest step (a command buffer of 200 ms or more is logged: the pointer stood at times)
		// (RDNA4_DRAWTIME) the work queue's timeline of command buffers 300 to 305: where it waited (MetalQuake, 2026-11-24)
		static std::atomic<uint32_t> traced;
		static const BOOL timing = diagEnv("RDNA4_DRAWTIME") && atoi(diagEnv("RDNA4_DRAWTIME")) == 1;
		const uint32_t cbNumber = timing ? traced++ : 0;
		const BOOL tl = cbNumber >= 300 && cbNumber < 306;
		if (tl)
			RLOG(@"RDNA4MTL timeline: cb %u (%@) starts, %lu ops, %lu draws, %.2f ms after commit", cbNumber, self.label ?: @"-",
			     (unsigned long)self->_ops.count, (unsigned long)self->_draws.count, (started - self->_committedUs) / 1e3);
		if (self->_ops.count)
			why = [self flushStagedVramCopies:device];
		for (NSUInteger i = 0; i < self->_ops.count && !why; i++) {
			const BOOL draw = [self->_draws containsIndex:i];
			const uint64_t t0 = nowUs();
			if (!draw)
				why = [device drainGfx] ?: heldWriteBackAll(device);   // (a CPU step may read a held surface's memory)
			const uint64_t t1 = nowUs();
			if (!why)
				why = self->_ops[i]();
			const uint64_t t2 = nowUs();
			if (tl && (!draw || t2 - t0 > 500)) {
				struct BlockHead { void *isa; int flags, reserved; void *invoke; };
				const BlockHead *block = static_cast<const BlockHead *>((__bridge void *)self->_ops[i]);
				Dl_info where = {};
				dladdr(block->invoke, &where);
				RLOG(@"RDNA4MTL timeline: cb %u op %lu %s at +%.2f ms: drain %.2f ms, run %.2f ms (%s)", cbNumber, (unsigned long)i, draw ? "draw" : "step",
				     (t0 - started) / 1e3, (t1 - t0) / 1e3, (t2 - t1) / 1e3, where.dli_sname ?: "?");
			}
			if (t2 - t0 > slowest)
				slowest = t2 - t0, slowestAt = i;
			if (!draw)
				statAdd(kStatSteps, 1), statAdd(kStatStepUs, t2 - t1), statMax(gStepMaxUs, t2 - t1);
		}
		// Scheduled once every draw is on the gfx ring, before they are waited for: WindowServer hands its frame to the display then
		// (commitAndWaitUntilSubmitted), and the kext's present copies it behind them on the same ring, after an idle barrier. Scheduled
		// when the command buffer only started, the display showed frames half drawn (a moving window torn between two places); scheduled
		// once its draws were done, WindowServer's main thread waited for the card in 23 % of a window drag (spindump, 2026-11-20).
		// A GL app's shadows (window surfaces of a row pitch the card cannot draw in place) written back by the card, behind the draws:
		// waited for and copied by the CPU, each such swap held the work queue until the card was done, and the app's next flush
		// behind it: 5 of Mixxx's about 20 command buffers a frame (2026-11-29).
		const uint64_t stepped = nowUs();
		NSMutableArray<NSArray *> *onCard = [NSMutableArray array];   // {texture, its generation}
		BOOL shadowsOnCard = self->_drawnShadows.count > 0 && gGlPrograms.load();

		for (RDNA4MTLTexture *t in shadowsOnCard ? self->_drawnShadows.allObjects : @[]) {
			uint32_t generation = 0;

			if (why || ![t writeBackOnCard:device generation:&generation error:&why]) {
				shadowsOnCard = NO;
				break;
			}

			[onCard addObject:@[ t, @(generation) ]];
		}

		if (onCard.count && !why)
			why = [device gpuBarrier:NULL count:0];   // (the L2 written back after the copies, as heldWriteBackAll's)

		const uint64_t wroteBack = nowUs();
		NSError *flushed = [device flushBatch];   // (the last batch of draws onto the ring first)
		if (self->_stagedChunks.count) {
			const uint64_t usedGen = [device l2InvGen];
			for (RDNA4MTLBuffer *b in self->_stagedChunks)
				b.l2UsedGen = usedGen;
			self->_stagedChunks = nil;
		}
		why = why ?: flushed;
		// (diagnostic, RDNA4_SLOWRUN=<us>) a run of at least that long: where its time went
		static const uint64_t slowRun = diagEnv("RDNA4_SLOWRUN") ? strtoull(diagEnv("RDNA4_SLOWRUN"), NULL, 10) : 0;
		if (slowRun && nowUs() - started >= slowRun) {
			struct BlockHead { void *isa; int flags, reserved; void *invoke; };
			Dl_info where = {};
			if (slowestAt < self->_ops.count)
				dladdr(static_cast<const BlockHead *>((__bridge void *)self->_ops[slowestAt])->invoke, &where);
			RLOG(@"RDNA4MTL slow run: %@ %s: %.2f ms after commit, %lu steps (%lu draws) %.2f ms, the longest %s %.2f ms (%s); %lu shadows "
			     @"written back %.2f ms; flushed %.2f ms", self.label ?: @"-", inPlace ? "in place" : "queued", (started - self->_committedUs) / 1e3,
			     (unsigned long)self->_ops.count, (unsigned long)self->_draws.count, (stepped - started) / 1e3,
			     [self->_draws containsIndex:slowestAt] ? "draw" : "step", slowest / 1e3, where.dli_sname ?: "?",
			     (unsigned long)self->_drawnShadows.count, (wroteBack - stepped) / 1e3, (nowUs() - wroteBack) / 1e3);
		}
		if (tl)
			RLOG(@"RDNA4MTL timeline: cb %u submitted at +%.2f ms", cbNumber, (nowUs() - started) / 1e3);
		void (^scheduledNow)(void) = ^{
			surfacesWritten(self->_writtenSurfaces);
			self->_status = MTLCommandBufferStatusScheduled;
			if (--gUnscheduled <= 0) {
				std::lock_guard<std::mutex> hold(gScheduledLock);

				gAllScheduled.notify_all();
			}
			dispatch_group_leave(self->_scheduledGroup);
			NSArray<MTLCommandBufferHandler> *scheduled = [self->_scheduled copy];
			// given up once run, as the completed ones: a handler holding its command buffer (iTerm2's) kept it, its set*Bytes buffers and
			// its ops alive for good, 52 small buffers a frame, until the client's buffer quota ran out and iTerm2 crashed (2026-11-21)
			[self->_scheduled removeAllObjects];
			if (scheduled.count)
				dispatch_async(handlers, ^{
					for (MTLCommandBufferHandler h in scheduled)
						h(self);
				});
		};
		// A buffer that drew into shadows (surfaces the card cannot draw in place) or a held surface another process reads
		// right away (e.g. a screenshot IOSurface when WindowServer/capture IPC waits on waitUntilScheduled, or an unshared
		// app drawable) is scheduled only once its pixels are back in the surface's host memory, so readers never race the
		// write-back copy and see blank/partial rows.
		const BOOL shadowsDrawn = self->_drawnShadows.count > 0 && !shadowsOnCard;
		BOOL unsharedDrawn = NO;
		for (RDNA4Held *h in heldOn() ? @[] : self->_writtenHeld.allObjects)
			unsharedDrawn = unsharedDrawn || !h.presented;
		const BOOL heldBack = heldOn() ? heldDrawnElsewhere() : unsharedDrawn;
		static const BOOL windowServer = !strcmp(getprogname(), "WindowServer");
		const BOOL unheldSurface = windowServer && self->_writesUnheld;
		const BOOL delayScheduled = shadowsDrawn || heldBack || unheldSurface || gClPrograms.load();
		if (!delayScheduled)
			scheduledNow();
		// The rest once its draws are done. A GL app's next command buffer need not wait for that: the ring keeps them in order with its
		// barriers, and OpenMW's render thread spent half its time in waitUntilScheduled behind each one's wait for the card (2026-11-24).
		// WindowServer's neither, unless it has a held surface to write back (the copies are made on the work queue): its main thread
		// waited in waitUntilScheduled behind the command buffer before, 30 % of its time while a window was dragged over two displays,
		// and the frames of the display beside came late (2026-11-29).
		// Drawables are presented by `finish` either way, once the fence passed and in order (the finishing queue is serial, and a
		// draining end waits for it): Qt composes a GL app's window through a CAMetalLayer, and its one command buffer a frame drained
		// the card on the work queue, where each of the GL flushes after it waited (Mixxx's main thread 4.6 ms a frame, 2026-11-30).
		// RDNA4_DRAWABLEOVERLAP=0 drains for them as before.
		// An app's too, when it drew into a held surface WindowServer cannot read in VRAM (its share refused: the kext's table of shared
		// sources was full of a Chromium app's window surfaces, each kept 5 s): written back now, not at the idle write-back, or WindowServer
		// composed the surface's old pixels between current frames and the window flickered (2026-12-04).
		static const BOOL drawablesOverlap = !getenv("RDNA4_DRAWABLEOVERLAP") || atoi(getenv("RDNA4_DRAWABLEOVERLAP"));
		const BOOL canOverlap = !shadowsDrawn && (drawablesOverlap || !self->_drawables.count) && !heldBack && !unheldSurface && !gClPrograms.load();
		void (^finish)(NSError *) = ^(NSError *drained) {
			self->_error = why ?: drained;
			for (RDNA4MTLTexture *t in shadowsDrawn ? self->_drawnShadows.allObjects : @[])   // the draws done: their pixels into the surfaces
				[t writeBack];
			for (NSArray *done in shadowsDrawn ? @[] : onCard)
				[(RDNA4MTLTexture *)done[0] wroteBackOnCard:[done[1] unsignedIntValue]];
			[self->_drawnShadows removeAllObjects];
			// held surfaces the kext does not present (a screenshot's, read by screencaptureui/capture IPC as soon as this
			// schedules/completes): their pixels into their memory now, not at the idle write-back (screenshots came out
			// all transparent, 2026-11-22; partial blank top band when capture raced scheduledNow, 2026-12-07)
			if (!self->_error && heldBack)
				self->_error = heldWriteBackAll(device, NO);
			if (delayScheduled)
				scheduledNow();
			if (self->_handedOver) {   // (before the drawables are presented)
				handoverDrawn(self->_handedOver);
				self->_handedOver = nil;
			}
			const uint64_t done = nowUs();
			self->_doneUs = done;
			statAdd(kStatRunUs, done - started);
			uint64_t vblNs = 0;   // the kext's last VBL event on display 0 (the same clock): where in the frame this one was made, committed, done
			size_t vblLen = sizeof vblNs;
			if ((isWindowServer() || self->_drawables.count) && !sysctlbyname("debug.rdna4_pvvblat", &vblNs, &vblLen, NULL, 0) && vblNs / 1000 <= self->_createdUs && done - vblNs / 1000 < 20000) {
				const uint64_t vbl = vblNs / 1000;
				statAdd(kStatFramed, 1), statAdd(kStatVblMade, self->_createdUs - vbl), statAdd(kStatVblCommitted, self->_committedUs - vbl),
					statAdd(kStatVblDone, done - vbl);
				static const uint64_t edges[] = { 1000, 2000, 4000, 6000, 8000 };   // us: the made histogram's buckets
				int bucket = 0;
				while (bucket < 5 && self->_createdUs - vbl >= edges[bucket])
					bucket++;
				statAdd(static_cast<RDNA4Stat>(kStatMade0 + bucket), 1);
			}
			if (done - started >= 200000)
				RLOG(@"RDNA4MTL: a command buffer (%@) ran %.0f ms: %lu steps, %lu draws, the longest step %lu (%s) %.0f ms", self.label ?: @"-",
				     (done - started) / 1e3, (unsigned long)self->_ops.count, (unsigned long)self->_draws.count, (unsigned long)slowestAt,
				     [self->_draws containsIndex:slowestAt] ? "a draw" : "not a draw", slowest / 1e3);
			statMax(gLatencyMaxUs, done - self->_committedUs);
			RTRACE(60, @"command buffer %@: %lu steps, %lu draws, %lu drawables%@%@", self.label ?: @"-", (unsigned long)self->_ops.count,
			       (unsigned long)self->_draws.count, (unsigned long)self->_drawables.count, self->_error ? @": " : @"",
			       self->_error.localizedDescription ?: @"");
			[self->_ops removeAllObjects];
			for (id<MTLDrawable> d in self->_drawables)
				[d present];
			[self->_drawables removeAllObjects];
			for (NSArray *s in self->_signals)
				eventSignal(s[0], [s[1] unsignedLongLongValue]);
			[self->_signals removeAllObjects];
			self->_status = self->_error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;

			if (--gUndone <= 0) {
				std::lock_guard<std::mutex> hold(gScheduledLock);

				gAllScheduled.notify_all();
			}

			statAdd(kStatBuffers, 1);
			statReport();
			// the handlers on the queue's handler queue, in order (one that waits for the app's main thread must not stop the GPU work behind
			// it), then waitUntilCompleted returns, as Metal's does
			NSArray<MTLCommandBufferHandler> *completed = [self->_completed copy];
			[self->_completed removeAllObjects];
			[self dropSlot];   // (before the handlers: one of them may take a new command buffer)
			if (completed.count) {
				dispatch_async(handlers, ^{
					for (MTLCommandBufferHandler h in completed)
						h(self);
					[self letGo];
					dispatch_group_leave(self->_done);
				});
			} else {
				dispatch_group_leave(self->_done);
				[self letGo];
			}
			// (on the work queue: an overlapped command buffer ends on the finishing queue, and the write-back writes the gfx ring)
			if (heldOn() || appHeld())
				dispatch_async(device.work, ^{
					heldIdle(device);
				});
		};
		// (run on the committing thread, commitAndWaitUntilSubmitted: that thread waited until this point only, so an end that waits for
		// the card goes behind this block on the work queue, ahead of every later command buffer)
		if (inPlace && !canOverlap)
			dispatch_async(device.work, ^{
				[device finishAfterDraws:finish canOverlap:NO];
			});
		else
			[device finishAfterDraws:finish canOverlap:canOverlap];
	};
	// through the queue's gate, in order: the events it waits for first, there (its queue's later buffers wait behind it, others do not)
	if (inPlace) {
		dispatch_sync(_queue.gate, ^{
			for (NSArray *w in waits)
				eventWait(w[0], [w[1] unsignedLongLongValue]);
			dispatch_sync(device.work, run);
		});

		return;
	}

	dispatch_async(_queue.gate, ^{
		for (NSArray *w in waits)
			eventWait(w[0], [w[1] unsignedLongLongValue]);
		dispatch_async(device.work, run);
	});
}

RDNA4_ANSWER_MISSING
@end

@implementation RDNA4MTLCommandQueue {
	RDNA4MTLDevice *_device;
	dispatch_queue_t _own, _app, _gate;
	NSMutableArray *_order;   // enqueued, not yet submitted, in enqueue order
	dispatch_semaphore_t _slots;   // Metal's places for uncompleted command buffers (nil: no limit)
	std::atomic<bool> _unlimited;  // a wait for one gave up
}

// Metal limits a queue's uncompleted command buffers, 64 unless asked otherwise: commandBuffer waits for one to complete. Without that a
// loop that never waits (an MPSGraph run without waiting, tile after tile) made them faster than the card ran them, each holding its
// buffers, towards the kext's 4 GiB of host memory per process. RDNA4_CB_LIMIT=0: no limit.
- (BOOL)takeSlot
{
	if (!_slots || _unlimited)
		return NO;
	if (!dispatch_semaphore_wait(_slots, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)))
		return YES;
	// (none completed in 5 s: all of them kept uncommitted, or waiting on something: rather past the limit than hung)
	if (!_unlimited.exchange(true))
		RLOG(@"RDNA4MTL: none of a command queue's command buffers completed in 5 s with all its places taken: its limit is given up");
	return NO;
}
- (void)releaseSlot { dispatch_semaphore_signal(_slots); }

- (void)reserve:(id)commandBuffer
{
	@synchronized(self) {
		if (!_order)
			_order = [NSMutableArray array];
		[_order addObject:commandBuffer];
	}
}

- (void)committed:(id)commandBuffer
{
	@synchronized(self) {
		while (_order.count && [(id<MTLCommandBuffer>)_order[0] status] >= MTLCommandBufferStatusCommitted) {
			[(RDNA4MTLCommandBuffer *)_order[0] submit];
			[_order removeObjectAtIndex:0];
		}
		int64_t held = 0;
		for (id<MTLCommandBuffer> b in _order)
			held += b.status >= MTLCommandBufferStatusCommitted;
		gOrderWaiting = held;
	}
}
@synthesize label;

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device limit:(NSUInteger)limit
{
	if ((self = [super init])) {
		_device = device;
		static const bool limited = !getenv("RDNA4_CB_LIMIT") || atoi(getenv("RDNA4_CB_LIMIT"));
		if (limited)
			_slots = dispatch_semaphore_create((intptr_t)MIN(limit ?: 64, (NSUInteger)65536));
		_own = dispatch_queue_create("RDNA4MTL handlers", DISPATCH_QUEUE_SERIAL);
		_gate = dispatch_queue_create("RDNA4MTL gate", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
	}
	return self;
}

- (dispatch_queue_t)handlers { return _app ?: _own; }
- (dispatch_queue_t)gate { return _gate; }
- (void)setCompletionQueue:(dispatch_queue_t)queue { _app = queue; }
- (void)setSubmissionQueue:(dispatch_queue_t)queue { }
- (void)setGPUPriority:(NSUInteger)priority { }

- (id<MTLDevice>)device { return _device; }
- (id<MTLCommandBuffer>)commandBuffer
{
	const BOOL slot = [self takeSlot];
	RDNA4MTLCommandBuffer *commandBuffer = [[RDNA4MTLCommandBuffer alloc] initWithQueue:self];
	if (slot)
		[commandBuffer keepSlot];
	return commandBuffer;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)d { return [self commandBuffer]; }   // (its options: none apply)

RDNA4_ANSWER_MISSING
@end

// ---- the device

// A PM4 stream's register value: the SET_*_REG packet `opcode` that sets `reg` (the PV host's streamReg), else NULL.
static uint32_t *streamReg(uint32_t *ib, uint32_t n, uint32_t opcode, uint32_t reg)
{
	for (uint32_t i = 0; i + 1 < n;) {
		const uint32_t h = ib[i], count = ((h >> 16) & 0x3fff) + 1;   // PM4 type 3: dwords after the header
		if ((h >> 30) != 3)
			return NULL;
		if (((h >> 8) & 0xff) == opcode && reg >= ib[i + 1] && reg - ib[i + 1] < count - 1 && i + 2 + (reg - ib[i + 1]) < n)
			return &ib[i + 2 + (reg - ib[i + 1])];
		i += 1 + count;
	}
	return NULL;
}

static inline BOOL rdna4EnvOn(const char *name) { const char *v = getenv(name); return !v || atoi(v) != 0; }
static inline BOOL preambleSkipOn() { static const BOOL on = rdna4EnvOn("RDNA4_PREAMBLE_SKIP"); return on; }
static inline BOOL earlyZOn() { static const BOOL on = getenv("RDNA4_EARLY_Z") && atoi(getenv("RDNA4_EARLY_Z")) != 0; return on; }

// A draw's stream for a run of draws that overlap on the card (draw:pipeline:target:):
//   mode 2 (behindFirst): skips cache invalidation, occlusion event, PWS wait, ring writes, and end-of-draw CB/GL2 flush.
//   mode 1 (run first in a batch whose GE rings are already programmed): keeps ACQUIRE_MEM 0xC3B1 (GL2_INV|GL2_WB),
//          skips end-of-draw CB/GL2 flush and NOPs redundant occlusion event, PWS wait, and GE ring writes.
//   mode 0 (batch first): keeps full 0xC3B1, event, PWS wait, and ring setup (skips end-of-draw CB/GL2 flush).
// False: not the layout expected, and the stream is unchanged.
static bool overlapStream(uint32_t *ib, uint32_t n, int mode)
{
	uint32_t acquire[2], release[2], rings[2], event = 0, acquires = 0, releases = 0, ringWrites = 0, events = 0;
	for (uint32_t i = 0; i + 1 < n;) {
		const uint32_t h = ib[i], opcode = (h >> 8) & 0xff;
		if ((h >> 30) != 3)
			return false;
		if (opcode == 0x58 && acquires < 2)                                                  // ACQUIRE_MEM
			acquire[acquires++] = i;
		else if (opcode == 0x49 && releases < 2)                                             // RELEASE_MEM
			release[releases++] = i;
		else if (opcode == 0x46 && !events++)                                                // EVENT_WRITE: the occlusion counters' control
			event = i;
		else if (opcode == 0x79 && (ib[i + 1] == 0x444 || ib[i + 1] == 0x268) && ringWrites < 2)   // the attribute, position and primitive rings
			rings[ringWrites++] = i;
		i += 2 + ((h >> 16) & 0x3fff);
	}
	if (acquires != 2 || releases != 2 || ringWrites != 2 || events != 1)
		return false;
	uint32_t &end = ib[release[1] + 1];
	end = (end & ~(0x3fu | Pm4::kReleaseGcrGl2Wb | Pm4::kReleaseGcrSeq)) | 0x28;           // BOTTOM_OF_PIPE_TS: its fence word, no cache flush
	if (mode == 1) {
		for (uint32_t at : { event, acquire[1], release[0], rings[0], rings[1] })
			ib[at] = 0xc0001000u | (ib[at] & 0x3fff0000u);                                   // keep acquire[0] 0xC3B1; skip PWS/ring setup
	} else if (mode >= 2) {
		for (uint32_t at : { acquire[0], event, acquire[1], release[0], rings[0], rings[1] })
			ib[at] = 0xc0001000u | (ib[at] & 0x3fff0000u);                                   // a NOP over the packet
	}
	return true;
}

// When the batch's first draw has already executed the static Phase-1 preamble and Phase-2 ring setup (_batchPreambleSet),
// strip the byte-identical static preamble [46..244] (199 dwords: Phase-1 regs + NOPped Phase-2 rings), plus the NOPped
// ACQUIRE_MEM [3..10] (8 dwords) when overlapMode >= 2. Keeps CONTEXT_CONTROL [0..2] and all per-draw/reloc registers untouched.
static uint32_t stripBatchPreamble(uint32_t *ib, uint32_t total, int overlapMode)
{
	if (total <= 247 || ib[46] != 0xc0017600u || ib[47] != 0x000000aeu || ib[245] != 0xc0017900u || ib[246] != 0x00000266u)
		return total;
	memmove(ib + 46, ib + 245, (size_t)(total - 245) * 4);
	total -= 199;
	if (overlapMode >= 2 && total > 11 && ib[3] == 0xc0061000u) {
		memmove(ib + 3, ib + 11, (size_t)(total - 11) * 4);
		total -= 8;
	}
	return total;
}

// Same layout as stripBatchPreamble: run-first keeps the initial acquire, in-run drops it too.
// Only the draw sequence between the prefix and the final RELEASE_MEM varies in length.
struct DeltaDrawState {
	uint8_t kind;
	uint32_t staticLen;
	uint64_t code, target, rings;
	uint32_t patchValues[64];
	uint32_t staticSeq[112];
};
static_assert(sizeof(DeltaDrawState::patchValues) / sizeof(uint32_t) >= 40, "delta draw patch cache capacity");

struct FastDrawTemplate {
	bool valid;
	uint32_t rawLen, drawAt, prefixLen[2], prefix[2][320], tail[8];
	struct FastReloc { uint16_t dword; uint8_t sym, shift; uint32_t mask; };
	FastReloc relocs[2][16];
	uint32_t relocCount[2];
	uint8_t fenceLo, fenceHi;
};

static const FastDrawTemplate &fastDrawTemplate(int kind)
{
	static FastDrawTemplate tmpl[2];   // like the register positions, initialised on the draw work queue
	static bool inited[2];
	FastDrawTemplate &t = tmpl[kind];
	if (inited[kind])
		return t;
	inited[kind] = true;   // any unexpected layout leaves valid false: use the full builder
	const uint32_t *raw = kind ? Gfx12DrawCol::kColStream : Gfx12Draw::kStream;
	t.rawLen = kind ? rdna4_tricol_ib_dwords() : rdna4_tri_ib_dwords();
	if (t.rawLen != (kind ? 492u : 489u) || raw[3] != 0xc0065800u || raw[46] != 0xc0017600u || raw[47] != 0xaeu ||
	    raw[245] != 0xc0017900u || raw[246] != 0x266u)
		return t;
	t.drawAt = t.rawLen - 11;
	if (raw[t.drawAt] != 0xc0012d00u || raw[t.drawAt + 3] != 0xc0064900u)
		return t;
	uint32_t tmp[492];
	memcpy(tmp, raw, t.rawLen * 4);
	if (!overlapStream(tmp, t.rawLen, 2) || tmp[3] != 0xc0061000u ||
	    memcmp(tmp + 11, raw + 11, (46 - 11) * 4) || memcmp(tmp + 245, raw + 245, (t.drawAt - 245) * 4))
		return t;
	memcpy(t.tail, tmp + t.drawAt + 3, sizeof t.tail);
	for (unsigned mi = 0; mi < 2; mi++) {
		const uint32_t skip = mi ? 8 : 0;
		t.prefixLen[mi] = t.drawAt - 199 - skip;
		if (t.prefixLen[mi] > sizeof t.prefix[mi] / 4)
			return t;
		memcpy(t.prefix[mi], raw, 3 * 4);
		memcpy(t.prefix[mi] + 3, raw + 3 + skip, (46 - 3 - skip) * 4);
		memcpy(t.prefix[mi] + 46 - skip, raw + 245, (t.drawAt - 245) * 4);
	}
	// Map each generated symbol by name. Only VS, PS and CB survive in the compact prefixes.
	static const uint8_t symbols[2][7] = {
		{ Gfx12Draw::kVs, Gfx12Draw::kPs, Gfx12Draw::kCb, Gfx12Draw::kAttrRing, Gfx12Draw::kPosRing, Gfx12Draw::kPrimRing, Gfx12Draw::kFence },
		{ Gfx12DrawCol::kColVs, Gfx12DrawCol::kColPs, Gfx12DrawCol::kColCb, Gfx12DrawCol::kColAttrRing,
		  Gfx12DrawCol::kColPosRing, Gfx12DrawCol::kColPrimRing, Gfx12DrawCol::kColFence }
	};
	auto indexRelocs = [&](const auto &relocs) {
		for (const auto &r : relocs) {
			const uint32_t d = r.dword;
			uint8_t sym = 0;
			while (sym < 7 && symbols[kind][sym] != r.sym)
				sym++;
			if (d >= t.rawLen || (d >= 3 && d < 11) || r.shift >= 64)
				return false;
			if (d >= 46 && d < 245) {
				if (sym < 3 || sym > 5)
					return false;
				continue;   // GE rings already set by this batch
			}
			if (sym == 6) {
				if (r.mask != 0xffffffffu || d < t.drawAt + 3)
					return false;
				const uint32_t off = d - (t.drawAt + 3);
				if (off == 3 && !r.shift && !t.fenceLo)
					t.fenceLo = off;
				else if (off == 4 && r.shift == 32 && !t.fenceHi)
					t.fenceHi = off;
				else
					return false;
				continue;
			}
			if (sym >= 3 || d >= t.drawAt)
				return false;
			for (unsigned mi = 0; mi < 2; mi++) {
				const uint32_t at = d - (d >= 245 ? 199 : 0) - (mi && d >= 11 ? 8 : 0);
				uint32_t &count = t.relocCount[mi];
				if (at >= t.prefixLen[mi] || count >= sizeof t.relocs[mi] / sizeof t.relocs[mi][0])
					return false;
				t.relocs[mi][count++] = { (uint16_t)at, sym, r.shift, r.mask };
			}
		}
		return t.fenceLo == 3 && t.fenceHi == 4 && t.relocCount[0] == 8 && t.relocCount[1] == 8;
	};
	t.valid = kind ? indexRelocs(Gfx12DrawCol::kColRelocs) : indexRelocs(Gfx12Draw::kRelocs);
	return t;
}

static uint32_t floatBits(float f)
{
	uint32_t u;
	memcpy(&u, &f, 4);
	return u;
}

// the state page: the stream's fence at +0, the vertex stage's table at +0x400, the fragment stage's at +0x800, the levels' T#s from +0x1000
// (RDNA4_MTLC_LEVEL_FIRST, written only for a stage that samples at explicit LODs)
enum { kMiscBytes = 0x5800, kMiscTables = 0x1000 };   // (0x5800: the fragment stage's texture handles end at 0x5800)
// draws in flight: each has its own IB page and state page until its fence has come. 16 kept the submit loop waiting for the card for
// most of a frame of 80 draws, and WindowServer's main thread with it (commitAndWaitUntilSubmitted: 25 % of a window drag, 2026-11-20)
// A batch is submitted at kBatchSlots: up to kSlots - kBatchSlots slots in flight while the next is written. (128 slots before:
// WindowServer's work queue waited in takeSlot for the card a tenth of the time while a window was dragged, its main thread behind it in
// waitUntilScheduled, and the apps that ask it about their surfaces at each swap behind that: Mixxx drew 41 frames a second, not 60,
// 2026-11-29.)
enum { kSlots = 512, kBatchSlots = 128 };

// A fence: nothing to wait for, a command buffer's steps run in order on the device's one work queue (VectorKit makes one: Maps,
// 2026-11-20). Encoders' updateFence: / waitForFence: are answered by RDNA4_ANSWER_MISSING (nothing).
@interface RDNA4MTLFence : NSObject <MTLFence>
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

@implementation RDNA4MTLFence {
	id<MTLDevice> __weak _device;
}
@synthesize label;
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
	if ((self = [super init]))
		_device = device;
	return self;
}
- (id<MTLDevice>)device { return _device; }
@end

// GL windows without the kernel's accelerator surfaces (2026-11-21). On Tahoe a GL window's surface lives in the app's own SkyLight
// (CAWindowContent): SLSBindSurface makes an accelerator surface for it (IOAccelCreateSurface, client type 0 on our accelerator), sets its
// shape, and each flush asks it for the buffer to show (IOAccelSurfaceControl -> an IOSurface's mach port), which becomes the window's
// content; Apple's GL drawable (client type 9, never run on our accelerator) fills those buffers in the kernel. Here, in a process with
// Apple's GL-on-Metal renderer only: SkyLight's surface calls are redirected (its import pointers) to surfaces of this file, and our
// drawable gives GL their IOSurfaces. Other surfaces (another accelerator's) go to the real calls.
struct GLSurface {
	uint32_t id, options, width = 0, height = 0;
	IOSurfaceRef buffers[2] = {};
};
static std::mutex gGLSurfacesLock;
static std::unordered_map<uint64_t, GLSurface> gGLSurfaces;   // by our connect (kGLConnect + n)
static constexpr uint64_t kGLConnect = 0x7d000000;
static kern_return_t (*gRealCreateSurface)(io_service_t, uint32_t, uint32_t, uint64_t *);
static kern_return_t (*gRealDestroySurface)(uint64_t);
static kern_return_t (*gRealSurfaceControl)(uint64_t, uint32_t, uint32_t, uint32_t *);
static kern_return_t (*gRealSetShape)(uint64_t, const void *, uint32_t, uint32_t);
static kern_return_t (*gRealSetScale)(uint64_t, uint32_t, const void *);
static kern_return_t (*gRealWaitForSurface)(uint64_t);
static bool glConnect(uint64_t c) { return (c & ~0xffffffull) == kGLConnect; }
// (the caller holds gGLSurfacesLock) the surface with SkyLight's id, or null
static GLSurface *glSurfaceWithId(uint32_t sid)
{
	for (auto &g : gGLSurfaces)
		if (g.second.id == sid)
			return &g.second;
	return nullptr;
}

// (the caller holds gGLSurfacesLock) the surface's buffers at its size, BGRA8. Rows of a multiple of 256 bytes: the card draws into
// them in place. At IOSurface's own pitch (a multiple of 64) every other width got a shadow, written back by the CPU before the swap's
// command buffer counted as scheduled: 5 of Mixxx's swaps a frame (its VU meters and spinnies), 2026-11-29.
static void glSurfaceBuffers(GLSurface &g)
{
	for (IOSurfaceRef &b : g.buffers) {
		if (b && IOSurfaceGetWidth(b) == g.width && IOSurfaceGetHeight(b) == g.height)
			continue;
		if (b)
			CFRelease(b);
		b = g.width && g.height ? IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth : @(g.width), (id)kIOSurfaceHeight : @(g.height),
		                                                                         (id)kIOSurfaceBytesPerElement : @4, (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
		                                                                         (id)kIOSurfaceBytesPerRow : @((g.width * 4 + 255) & ~255u) })
		                        : nullptr;
	}
}

static kern_return_t glCreateSurface(io_service_t accel, uint32_t sid, uint32_t options, uint64_t *out)
{
	io_name_t cls = "";
	IOObjectGetClass(accel, cls);
	if (strcmp(cls, "RDNA4Accelerator"))
		return gRealCreateSurface(accel, sid, options, out);
	static uint32_t next;
	std::lock_guard<std::mutex> hold(gGLSurfacesLock);
	*out = kGLConnect + (++next & 0xffffff);
	gGLSurfaces[*out] = GLSurface{ sid, options };
	RTRACE(40, @"GL surface 0x%x (options 0x%x): connect 0x%llx", sid, options, *out);
	return KERN_SUCCESS;
}
static kern_return_t glDestroySurface(uint64_t c)
{
	if (!glConnect(c))
		return gRealDestroySurface(c);
	std::lock_guard<std::mutex> hold(gGLSurfacesLock);
	auto it = gGLSurfaces.find(c);
	if (it != gGLSurfaces.end()) {
		for (IOSurfaceRef b : it->second.buffers)
			if (b)
				CFRelease(b);
		gGLSurfaces.erase(it);
	}
	return KERN_SUCCESS;
}
// IOAccelDeviceRegion {u32 rects, IOAccelBounds bounds, IOAccelBounds rect[]}, IOAccelBounds {s16 x, y, w, h}: the bounds' size
static kern_return_t glSetShape(uint64_t c, const void *region, uint32_t options, uint32_t index)
{
	if (!glConnect(c))
		return gRealSetShape(c, region, options, index);
	const int16_t *bounds = (const int16_t *)((const uint8_t *)region + 4);
	std::lock_guard<std::mutex> hold(gGLSurfacesLock);
	auto it = gGLSurfaces.find(c);
	if (it != gGLSurfaces.end() && region && bounds[2] > 0 && bounds[3] > 0) {
		it->second.width = (uint32_t)bounds[2], it->second.height = (uint32_t)bounds[3];
		RTRACE(40, @"GL surface 0x%x: shape %d,%d %dx%d (options 0x%x, index %u)", it->second.id, bounds[0], bounds[1], bounds[2], bounds[3], options, index);
	}
	return KERN_SUCCESS;
}
static kern_return_t glSurfaceControl(uint64_t c, uint32_t cmd, uint32_t arg, uint32_t *out)
{
	if (!glConnect(c))
		return gRealSurfaceControl(c, cmd, arg, out);
	if (out)
		*out = 0;
	if (cmd == 0x14) {   // the buffer to show (SLSFlushSurfaceWithOptionsAndIndex): a send right for its IOSurface, which SkyLight gives up
		std::lock_guard<std::mutex> hold(gGLSurfacesLock);
		auto it = gGLSurfaces.find(c);
		IOSurfaceRef b = it != gGLSurfaces.end() && arg < 2 ? it->second.buffers[arg] : nullptr;
		if (b && out)
			*out = IOSurfaceCreateMachPort(b);
		RTRACE(40, @"GL surface 0x%x: buffer %u shown (%@)", it != gGLSurfaces.end() ? it->second.id : 0, arg, b ? @"ours" : @"none");
		return KERN_SUCCESS;
	}
	RTRACE(80, @"GL surface control 0x%llx: command 0x%x, argument 0x%x", c, cmd, arg);
	return KERN_SUCCESS;
}
static kern_return_t glSetScale(uint64_t c, uint32_t options, const void *scale)
{
	return glConnect(c) ? KERN_SUCCESS : gRealSetScale(c, options, scale);
}
static kern_return_t glWaitForSurface(uint64_t c) { return glConnect(c) ? KERN_SUCCESS : gRealWaitForSurface(c); }

// `image`'s import of `name` (its stub's pointer: jmpq *slot(%rip)) to `to`, the real one into *real. ponytail: x86_64 stubs only.
static bool rebindImport(const struct mach_header_64 *image, const char *name, void *to, void **real)
{
	void *target = dlsym(RTLD_DEFAULT, name);
	unsigned long size = 0;
	uint8_t *stubs = getsectiondata(image, "__TEXT", "__stubs", &size);
	bool done = false;
	for (unsigned long i = 0; target && stubs && i + 6 <= size; i += 6) {
		if (stubs[i] != 0xff || stubs[i + 1] != 0x25)
			continue;
		int32_t disp;
		memcpy(&disp, stubs + i + 2, 4);
		void **slot = (void **)(stubs + i + 6 + disp);
		if (*slot != target)
			continue;
		const vm_address_t page = (vm_address_t)slot & ~(vm_address_t)(vm_page_size - 1);
		if (vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS)
			continue;
		*real = target;
		*slot = to;
		vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
		done = true;
	}
	return done;
}

// SkyLight's surface calls to ours, once, in a GL process (never WindowServer)
static void superResolutionInstall(void);   // (at the end of the file)
extern "C" void rdna4RegisterVideoDecoders(io_service_t accelerator);   // (RDNA4VA.mm)
static void metalFXInstall(void);           // (at the end of the file)

// Before Tahoe a GL window's surface is WindowServer's: SkyLight there makes the accelerator surface when OpenGL.framework binds the
// window's surface (CGSBindSurface), and none of the calls above is made in the GL process (Sequoia 15.8.2: the drawable had no size, its
// 0x1 textures failed and kitty's window stayed empty). There the drawable's buffers are this process's own, at the size the window
// system has for the surface (CGSGetSurfaceBounds, in pixels), asked by the connection and window the surface was bound with.
// One surface an id, whichever drawable asks: two GL contexts on one window (Qt's, in Mixxx) each make a drawable for its surface, and
// with buffers of its own each drew where the other's frames were not: the waveforms jumped between the two (2026-11-29).
struct GLBinding { int cid, wid; };
static std::unordered_map<uint32_t, GLBinding> gGLBindings;   // by surface id (gGLSurfacesLock)
static std::unordered_map<uint32_t, GLSurface> gGLServerSurfaces;   // WindowServer's surfaces we draw for, by id (gGLSurfacesLock)
static int (*gRealRemoveSurface)(int, int, int);
static int glRemoveSurface(int cid, int wid, int sid)
{
	{
		std::lock_guard<std::mutex> hold(gGLSurfacesLock);
		auto it = gGLServerSurfaces.find((uint32_t)sid);
		if (it != gGLServerSurfaces.end()) {
			for (IOSurfaceRef b : it->second.buffers)
				if (b)
					CFRelease(b);
			gGLServerSurfaces.erase(it);
		}
		gGLBindings.erase((uint32_t)sid);
	}
	return gRealRemoveSurface(cid, wid, sid);
}
static int (*gRealBindSurface)(int, int, int, int, int, int);

// A GL window's swap (-[NSCGLSurface synchronize]) with an image WindowServer has not consumed yet sleeps until the queue's next VBL time,
// which WindowServer composes just after: the swap returned at the worst moment for the next frame. Mixxx's waveform clock follows its
// swaps (Qt's frameSwapped), so once one of them slept, its frames kept landing a millisecond or two before WindowServer's composite,
// one in three missed it and the next swap slept again: a launch in five stuck there, 10 to 38 % of the refreshes without a new
// waveform (2026-12-03). Waited for here until WindowServer has consumed it (up to a refresh), the swap returns just after the
// composite and the clock settles where the frames are early: 0 to 1 % in 14 launches. RDNA4_SWAPCONSUMED=0 sleeps as AppKit does.
static size_t (*gRealUnconsumed)(void *, uint64_t, uint64_t);
static size_t glUnconsumed(void *queue, uint64_t a, uint64_t b)
{
	size_t n = gRealUnconsumed(queue, a, b);

	for (const uint64_t until = nowUs() + 17000; n && nowUs() < until; n = gRealUnconsumed(queue, a, b))
		usleep(250);

	return n;
}

// What AppKit asks WindowServer about a GL window's surface at every swap (-[NSCGLSurface flushRect:]: CGSGetSurfaceBinding,
// CGSGetSurfaceOpacity), kept for 250 ms a surface. Each is a call that waits for WindowServer's main thread, a few milliseconds when
// that is drawing a frame: with the flush itself three a swap, and Mixxx swaps ten surfaces a frame: 42 % of its main thread stood in
// the three, 16 % in these two (2026-11-30). Neither answer changes from frame to frame. RDNA4_SURFACEASK=0 asks every time.
struct SurfaceAnswers { uint64_t bindingAt, opacityAt; int binding[3]; bool opaque; };
static std::mutex gSurfaceAnswersLock;
static std::map<uint64_t, SurfaceAnswers> gSurfaceAnswers;   // by window and surface
static int (*gRealSurfaceBinding)(int, int, int, int *, int *, int *);
static int (*gRealSurfaceOpacity)(int, int, int, bool *);
enum { kSurfaceAnswerUs = 250000 };

static BOOL surfaceAnswersKept(void)
{
	static const BOOL on = !getenv("RDNA4_SURFACEASK") || atoi(getenv("RDNA4_SURFACEASK"));

	return on;
}

static int glSurfaceBinding(int cid, int wid, int sid, int *a, int *b, int *c)
{
	const uint64_t key = (uint64_t)(uint32_t)wid << 32 | (uint32_t)sid, now = nowUs();
	{
		std::lock_guard<std::mutex> hold(gSurfaceAnswersLock);
		auto it = gSurfaceAnswers.find(key);

		if (it != gSurfaceAnswers.end() && it->second.bindingAt && now - it->second.bindingAt < kSurfaceAnswerUs) {
			*a = it->second.binding[0], *b = it->second.binding[1], *c = it->second.binding[2];

			return 0;
		}
	}

	const int r = gRealSurfaceBinding(cid, wid, sid, a, b, c);

	if (!r) {
		std::lock_guard<std::mutex> hold(gSurfaceAnswersLock);
		SurfaceAnswers &kept = gSurfaceAnswers[key];

		kept.bindingAt = now, kept.binding[0] = *a, kept.binding[1] = *b, kept.binding[2] = *c;
	}

	return r;
}

static int glSurfaceOpacity(int cid, int wid, int sid, bool *opaque)
{
	const uint64_t key = (uint64_t)(uint32_t)wid << 32 | (uint32_t)sid, now = nowUs();
	{
		std::lock_guard<std::mutex> hold(gSurfaceAnswersLock);
		auto it = gSurfaceAnswers.find(key);

		if (it != gSurfaceAnswers.end() && it->second.opacityAt && now - it->second.opacityAt < kSurfaceAnswerUs) {
			*opaque = it->second.opaque;

			return 0;
		}
	}

	const int r = gRealSurfaceOpacity(cid, wid, sid, opaque);

	if (!r) {
		std::lock_guard<std::mutex> hold(gSurfaceAnswersLock);
		SurfaceAnswers &kept = gSurfaceAnswers[key];

		kept.opacityAt = now, kept.opaque = *opaque;
	}

	return r;
}
static int glBindSurface(int cid, int wid, int sid, int a, int b, int c)
{
	const int r = gRealBindSurface(cid, wid, sid, a, b, c);
	{
		std::lock_guard<std::mutex> forget(gSurfaceAnswersLock);   // (bound anew: asked again)

		gSurfaceAnswers.erase((uint64_t)(uint32_t)wid << 32 | (uint32_t)sid);
	}
	std::lock_guard<std::mutex> hold(gGLSurfacesLock);
	gGLBindings[(uint32_t)sid] = { cid, wid };
	RTRACE(40, @"GL surface 0x%x bound: connection 0x%x, window 0x%x (0x%x 0x%x 0x%x) -> %d", sid, cid, wid, a, b, c, r);
	return r;
}
// (the caller holds gGLSurfacesLock) `g` as the window system has the surface with its id now; false when it is not bound or has no size
static bool glServerSurface(GLSurface &g)
{
	static int (*bounds)(int, int, int, CGRect *) = (int (*)(int, int, int, CGRect *))dlsym(RTLD_DEFAULT, "CGSGetSurfaceBounds");
	auto it = gGLBindings.find(g.id);
	CGRect r = {};
	if (!bounds || it == gGLBindings.end() || bounds(it->second.cid, it->second.wid, (int)g.id, &r) || r.size.width < 1 || r.size.height < 1)
		return false;
	if (g.width != (uint32_t)r.size.width || g.height != (uint32_t)r.size.height)
		RTRACE(40, @"GL surface 0x%x: the window system's, %.0fx%.0f", g.id, r.size.width, r.size.height);
	g.width = (uint32_t)r.size.width, g.height = (uint32_t)r.size.height;
	return true;
}

// A GL view's front buffer is AppKit's, not ours: -[NSIOAccelSurface frontBuffer] has GL draw each flushed frame into an IOSurface of an
// NSIOSurfacePool, and the window shows that. The pool asks no bytes a row, so it got IOSurface's own pitch, the row rounded to 64, which
// at half of all widths (2241, and 3440, a whole ultrawide screen) is not the multiple of 128 the card walks: a shadow, written back by
// the CPU at every flush, 3-4 ms of a Minecraft frame (2026-12-05). Ask for rows of a multiple of 256 bytes, as our own buffers have.
static void *(*gRealSurfacePool)(void *, SEL, NSDictionary *);   // (an init: void * so ARC retains nothing around self)
static void *surfacePool(void *self, SEL _cmd, NSDictionary *properties)
{
	const NSUInteger row = [properties[(id)kIOSurfaceWidth] unsignedIntegerValue] * [properties[(id)kIOSurfaceBytesPerElement] unsignedIntegerValue];
	if (!row || properties[(id)kIOSurfaceBytesPerRow] || properties[(id)kIOSurfaceAllocSize] || properties[(id)kIOSurfacePlaneInfo])
		return gRealSurfacePool(self, _cmd, properties);
	NSMutableDictionary *aligned = [properties mutableCopy];
	aligned[(id)kIOSurfaceBytesPerRow] = @((row + 255) & ~(NSUInteger)255);
	return gRealSurfacePool(self, _cmd, aligned);
}

// A GL app's display link kept running between its frames. Qt stops a screen's link once it delivered every update requested and
// starts it at the next request; started later than half a frame after a vertical blank, CoreVideo's link skips the next one. Mixxx
// requests each frame's update about 13 ms after the blank, so Qt delivered every other one: its frames were timed by a 30 Hz signal
// and its waveforms stuttered (2026-11-30). A stop is done 50 ms later, unless the app asked for the link again since (a start, or
// whether it runs: what Qt asks before it starts one); the app's own images only, not the system's. RDNA4_DLKEEP=0: as Qt does it.
// Until then the link runs for us only: the app's output is not called once its stop returned, as with CoreVideo's own (Sublime Text
// frees what its callback uses right after the stop, and the calls after it crashed it as it quit, 2026-12-06).
static std::atomic<uint64_t> gLinkAsked;
static CVReturn (*gRealLinkStart)(CVDisplayLinkRef), (*gRealLinkStop)(CVDisplayLinkRef);
static Boolean (*gRealLinkRunning)(CVDisplayLinkRef);
static CVReturn (*gRealLinkSetCallback)(CVDisplayLinkRef, CVDisplayLinkOutputCallback, void *);
static CVReturn (*gRealLinkSetHandler)(CVDisplayLinkRef, CVDisplayLinkOutputHandler);

// A link's output as the app set it, called by ours while the app has not stopped the link
struct KeptLink {
	CVDisplayLinkOutputCallback callback;
	void *context;
	CVDisplayLinkOutputHandler handler;
	std::atomic<bool> stopped { false };   // the app stopped it: its output not called
	std::atomic<int> calls { 0 };           // the app's output running
	std::atomic<uint64_t> thread { 0 };     // on that thread
};
static std::mutex gKeptLinksLock;
static std::unordered_map<CVDisplayLinkRef, KeptLink *> gKeptLinks;   // never freed: a few a process

static uint64_t threadId(void)
{
	uint64_t id = 0;

	pthread_threadid_np(NULL, &id);

	return id;
}

// `link`'s entry, made when `make` (a new output: a link at a freed one's address starts afresh), else NULL when it has none
static KeptLink *keptLink(CVDisplayLinkRef link, bool make)
{
	std::lock_guard<std::mutex> hold(gKeptLinksLock);
	auto it = gKeptLinks.find(link);

	if (it != gKeptLinks.end() || !make)
		return it != gKeptLinks.end() ? it->second : nullptr;

	return gKeptLinks[link] = new KeptLink;
}

static CVReturn keptLinkOutput(KeptLink *k, CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *out, CVOptionFlags in,
                               CVOptionFlags *flags)
{
	CVReturn r = kCVReturnSuccess;

	k->calls++;   // (before the check: a stop then sees the call and waits for it)
	k->thread = threadId();

	if (!k->stopped)
		r = k->handler ? k->handler(link, now, out, in, flags) : k->callback(link, now, out, in, flags, k->context);

	k->thread = 0;
	k->calls--;

	return r;
}

static CVReturn keptLinkCallback(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *out, CVOptionFlags in,
                                 CVOptionFlags *flags, void *k)
{
	return keptLinkOutput((KeptLink *)k, link, now, out, in, flags);
}

static CVReturn keptLinkSetCallback(CVDisplayLinkRef link, CVDisplayLinkOutputCallback callback, void *context)
{
	KeptLink *k = keptLink(link, true);

	k->callback = callback, k->context = context, k->handler = nil, k->stopped = false;

	return gRealLinkSetCallback(link, callback ? keptLinkCallback : nullptr, callback ? k : nullptr);
}

static CVReturn keptLinkSetHandler(CVDisplayLinkRef link, CVDisplayLinkOutputHandler handler)
{
	KeptLink *k = keptLink(link, true);

	k->handler = handler, k->callback = nullptr, k->stopped = false;

	if (!handler)
		return gRealLinkSetHandler(link, nil);

	return gRealLinkSetHandler(link, ^CVReturn(CVDisplayLinkRef l, const CVTimeStamp *now, const CVTimeStamp *out, CVOptionFlags in,
	                                           CVOptionFlags *flags) {
		return keptLinkOutput(k, l, now, out, in, flags);
	});
}

static CVReturn keptLinkStart(CVDisplayLinkRef link)
{
	KeptLink *k = keptLink(link, false);

	gLinkAsked++;

	if (k)
		k->stopped = false;

	return gRealLinkRunning(link) ? kCVReturnSuccess : gRealLinkStart(link);
}

// Running as the app sees it: not after its stop, while we keep the link
static Boolean keptLinkRunning(CVDisplayLinkRef link)
{
	KeptLink *k = keptLink(link, false);

	gLinkAsked++;

	return !(k && k->stopped) && gRealLinkRunning(link);
}

static CVReturn keptLinkStop(CVDisplayLinkRef link)
{
	KeptLink *k = keptLink(link, false);

	if (!k)   // its output set before ours were in place: stopped as CoreVideo does
		return gRealLinkStop(link);

	const uint64_t asked = gLinkAsked.load();

	k->stopped = true;

	// as CoreVideo's stop: a call of the app's output under way finished first, unless it is ours (a stop from the output), at most 100 ms
	for (int i = 0; i < 1000 && k->calls.load() && k->thread.load() != threadId(); i++)
		usleep(100);

	CVDisplayLinkRetain(link);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		if (gLinkAsked.load() == asked)
			gRealLinkStop(link);
		CVDisplayLinkRelease(link);
	});

	return kCVReturnSuccess;
}

static bool keepDisplayLinks(void)
{
	static const BOOL on = !getenv("RDNA4_DLKEEP") || atoi(getenv("RDNA4_DLKEEP"));
	bool kept = false;

	if (!on)
		return false;

	// CoreVideo's own, before any import is ours: an image may import only some of them (Chromium's GPU process has no
	// CVDisplayLinkIsRunning), and one of ours then called through a null pointer at its first start (Steam's, 2026-12-15)
	gRealLinkStart = (CVReturn (*)(CVDisplayLinkRef))dlsym(RTLD_DEFAULT, "CVDisplayLinkStart");
	gRealLinkStop = (CVReturn (*)(CVDisplayLinkRef))dlsym(RTLD_DEFAULT, "CVDisplayLinkStop");
	gRealLinkRunning = (Boolean (*)(CVDisplayLinkRef))dlsym(RTLD_DEFAULT, "CVDisplayLinkIsRunning");
	gRealLinkSetCallback = (CVReturn (*)(CVDisplayLinkRef, CVDisplayLinkOutputCallback, void *))dlsym(RTLD_DEFAULT,
	                                                                                                   "CVDisplayLinkSetOutputCallback");
	gRealLinkSetHandler = (CVReturn (*)(CVDisplayLinkRef, CVDisplayLinkOutputHandler))dlsym(RTLD_DEFAULT, "CVDisplayLinkSetOutputHandler");

	if (!gRealLinkStart || !gRealLinkStop || !gRealLinkRunning || !gRealLinkSetCallback || !gRealLinkSetHandler)
		return false;

	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *n = _dyld_get_image_name(i);
		const auto *image = (const struct mach_header_64 *)_dyld_get_image_header(i);
		void *real = nullptr;

		if (!strncmp(n, "/System/", 8) || !strncmp(n, "/usr/lib/", 9) || strstr(n, "AMDRadeonRDNA4"))
			continue;

		// the outputs first (alone they change nothing), then the start, and the stop only with it: a stop kept for a start that is not
		// seen would never be done. Whether it runs is asked of ours where the image asks at all.
		const bool setCallback = rebindImport(image, "CVDisplayLinkSetOutputCallback", (void *)keptLinkSetCallback, &real);
		const bool setHandler = rebindImport(image, "CVDisplayLinkSetOutputHandler", (void *)keptLinkSetHandler, &real);

		if ((setCallback || setHandler) && rebindImport(image, "CVDisplayLinkStart", (void *)keptLinkStart, &real) &&
		    rebindImport(image, "CVDisplayLinkStop", (void *)keptLinkStop, &real)) {
			(void)rebindImport(image, "CVDisplayLinkIsRunning", (void *)keptLinkRunning, &real);
			kept = true;
		}
	}

	return kept;
}

static void glSurfacesInstall(void)
{
	static std::mutex lock;
	static bool tried;   // set once the renderer was there to decide (the device is made before it is loaded)
	std::lock_guard<std::mutex> hold(lock);
	if (tried || !strcmp(getprogname(), "WindowServer"))
		return;
	const struct mach_header_64 *sky = nullptr, *gl = nullptr;
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *n = _dyld_get_image_name(i);
		if (strstr(n, "/SkyLight.framework/"))
			sky = (const struct mach_header_64 *)_dyld_get_image_header(i);
		// a GL process: its renderer, or OpenGL.framework (our device is made while its GL context is, before a window's surface is
		// bound, and the renderer may not be loaded yet then)
		if (strstr(n, "AppleMetalOpenGLRenderer") || strstr(n, "/OpenGL.framework/Versions/A/OpenGL"))
			gl = (const struct mach_header_64 *)_dyld_get_image_header(i);
	}
	if (!sky || !gl)   // not a GL process (again at the next GL drawable)
		return;
	tried = true;
	const bool ok = rebindImport(sky, "IOAccelCreateSurface", (void *)glCreateSurface, (void **)&gRealCreateSurface) &&
	                rebindImport(sky, "IOAccelDestroySurface", (void *)glDestroySurface, (void **)&gRealDestroySurface) &&
	                rebindImport(sky, "IOAccelSurfaceControl", (void *)glSurfaceControl, (void **)&gRealSurfaceControl) &&
	                rebindImport(sky, "IOAccelSetSurfaceFramebufferShape", (void *)glSetShape, (void **)&gRealSetShape) &&
	                rebindImport(sky, "IOAccelSetSurfaceScale", (void *)glSetScale, (void **)&gRealSetScale) &&
	                rebindImport(sky, "IOAccelWaitForSurface", (void *)glWaitForSurface, (void **)&gRealWaitForSurface);
	bool bind = false;
	for (uint32_t i = 0; i < _dyld_image_count(); i++)
		if (strstr(_dyld_get_image_name(i), "/OpenGL.framework/Versions/A/OpenGL"))
			bind |= rebindImport((const struct mach_header_64 *)_dyld_get_image_header(i), "CGSBindSurface", (void *)glBindSurface, (void **)&gRealBindSurface) &&
			        rebindImport((const struct mach_header_64 *)_dyld_get_image_header(i), "CGSRemoveSurface", (void *)glRemoveSurface, (void **)&gRealRemoveSurface);
	bool asked = false;
	for (uint32_t i = 0; i < _dyld_image_count() && surfaceAnswersKept(); i++)
		if (strstr(_dyld_get_image_name(i), "/AppKit.framework/Versions/C/AppKit"))
			asked = rebindImport((const struct mach_header_64 *)_dyld_get_image_header(i), "CGSGetSurfaceBinding", (void *)glSurfaceBinding, (void **)&gRealSurfaceBinding) &&
			        rebindImport((const struct mach_header_64 *)_dyld_get_image_header(i), "CGSGetSurfaceOpacity", (void *)glSurfaceOpacity, (void **)&gRealSurfaceOpacity);
	Method pool = class_getInstanceMethod(NSClassFromString(@"NSIOSurfacePool"), NSSelectorFromString(@"initWithSurfaceProperties:"));
	if (pool) {
		gRealSurfacePool = (void *(*)(void *, SEL, NSDictionary *))method_getImplementation(pool);
		method_setImplementation(pool, (IMP)surfacePool);
	}

	static const BOOL consumed = !getenv("RDNA4_SWAPCONSUMED") || atoi(getenv("RDNA4_SWAPCONSUMED"));
	bool waits = false;

	for (uint32_t i = 0; i < _dyld_image_count() && consumed; i++)
		if (strstr(_dyld_get_image_name(i), "/AppKit.framework/Versions/C/AppKit"))
			waits = rebindImport((const struct mach_header_64 *)_dyld_get_image_header(i), "CAImageQueueGetUnconsumedImageCount",
			                     (void *)glUnconsumed, (void **)&gRealUnconsumed);

	const bool links = keepDisplayLinks();
	RLOG(@"RDNA4MTL: GL window surfaces in this process: %@%@%@%@%@%@", ok ? @"ours" : @"NOT redirected (SkyLight's imports not found)",
	     bind ? @", their bindings followed" : @"", asked ? @", their bindings and opacity asked for 4 times a second" : @"",
	     pool ? @", AppKit's front buffers with rows of 256" : @"", links ? @", its display links kept between frames" : @"",
	     waits ? @", swaps wait for their image consumed" : @"");
}

// A GL window's drawable: the IOSurfaces of the surface with its id (setDrawableSurface)
@interface RDNA4GLDrawable : NSObject
@end
@implementation RDNA4GLDrawable {
	uint32_t _sid;
}
// (the caller holds gGLSurfacesLock) this process's surface with the id, else WindowServer's (before Tahoe): its size, our buffers
- (GLSurface *)surface
{
	if (GLSurface *g = glSurfaceWithId(_sid))
		return g;
	if (!_sid || !gGLBindings.count(_sid))
		return nullptr;
	GLSurface &g = gGLServerSurfaces[_sid];
	g.id = _sid;
	return glServerSurface(g) ? &g : nullptr;
}
- (int)setDrawableSurface:(unsigned)surface mode:(unsigned long long)mode colorDepthMode:(unsigned)depth face:(unsigned)face level:(unsigned)level
                 volatile:(unsigned)vol fixedSource:(unsigned)fixed scaleOptions:(unsigned)scale scaledWidth:(unsigned)w scaledHeight:(unsigned)h
{
	_sid = surface;
	RTRACE(40, @"GL drawable: surface 0x%x mode 0x%llx depth %u scale 0x%x %ux%u", surface, mode, depth, scale, w, h);
	return 0;
}
// +1: the renderer CFReleases what it gets (GLRDrawable, after making its textures of it); given +0, every lookup over-released the
// window's buffer, and Mixxx crashed releasing one that was gone (2026-11-21)
- (IOSurfaceRef)lookupIOSurfaceAtIndex:(unsigned long long)i
{
	std::lock_guard<std::mutex> hold(gGLSurfacesLock);
	GLSurface *g = [self surface];
	if (!g || i >= 2)
		return nullptr;
	glSurfaceBuffers(*g);
	// WindowServer's surface (before Tahoe): one buffer for both. There the renderer draws a frame into one of the two in turn and then
	// copies the first into the layer's own surface, which is what the window shows: with two, every other frame shown was the one
	// before (Mixxx's waveforms jumped back and forth, their beat grid doubled, 2026-11-29).
	if (!glSurfaceWithId(_sid))
		i = 0;
	return g->buffers[i] ? (IOSurfaceRef)CFRetain(g->buffers[i]) : nullptr;
}
- (unsigned)width { std::lock_guard<std::mutex> hold(gGLSurfacesLock); GLSurface *g = [self surface]; return g ? g->width : 0; }
- (unsigned)height { std::lock_guard<std::mutex> hold(gGLSurfacesLock); GLSurface *g = [self surface]; return g ? g->height : 0; }
- (unsigned)surfaceWidth { return [self width]; }
- (unsigned)surfaceHeight { return [self height]; }
- (int)clearDrawable { _sid = 0; return 0; }
- (int)setSwapInterval:(int)interval limit:(int)limit { return 0; }
- (int)setSwapRectX:(unsigned)x y:(unsigned)y w:(unsigned)w h:(unsigned)h { return 0; }
- (unsigned long long)windowMode { return 0; }
- (int)signalSharedEvent:(id)e value:(unsigned long long)v operation:(unsigned long long)op { return 0; }
RDNA4_ANSWER_MISSING
@end

@implementation RDNA4MTLDevice {
	id _rdnaCompiler;
	std::once_flag _compilerOnce;
	id<MTLBuffer> _handles;           // (handle:words:count:) the slots, the spare T# in each free one: an explicit-LOD sample reads past its
	NSMutableIndexSet *_freeHandles;  // handle's slot (RDNA4_MTLC_LEVEL_FIRST), and an all-zero T# can stall the texture unit
	uint64_t _spareHandle;            // (spareHandle)
	id<MTLBuffer> _defaultComputeTable;
	io_service_t _service;
	uint64_t _registryID;
	__weak id _accelService;   // Metal's MTLIOAccelService for our service
	rdna4_t _gpu;
	BOOL _open;
	dispatch_queue_t _work;   // runs committed command buffers, in commit order (every queue's)
	// gfx: made by the first render pipeline; _misc and _ib hold kSlots state pages and IB pages, used in turn by the draws
	std::atomic<bool> _gfxReady;
	rdna4_buffer_t _rings, _spare, _misc, _ib;
	uint8_t *_miscCpu, *_ibCpu;
	// A slot's level tables as they stand in its state page (draw:): ready, the spare texel's T# everywhere but the textures of held
	bool _levelsReady[kSlots];
	uint16_t _levelsHeld[kSlots][2];
	// The same invariant for level 0, independent of the level tables: compute may overwrite just the first 4 KiB.
	bool _tablesReady[kSlots];
	uint16_t _texHeld[kSlots][2];
	uint32_t _spareWords[8];   // the spare texel's T#, once made
	bool _spareWordsMade;
	rdna4_buffer_t _idle;   // gpuBarrierCopyFrom:'s word: the card's end-of-pipe write of _idleSeq, waited for
	uint32_t _idleSeq;   // _misc and _ib in this process: snooped host memory, written in place (through the kext: 55 us a draw)
	uint64_t _slotFence[kSlots], _lastFence;   // a slot's draw's fence, while it may still run; the last draw's
	RDNA4MTLRenderPipeline *_slotPipe[kSlots];   // what each slot's draw is (pipeline, vertices, instances, target size and format): a hang
	uint32_t _slotWhat[kSlots][5];               // names the draws in flight (described then: formatted for each draw, 4000 a second, it cost)
	NSHashTable *_drawnInFlight;               // the targets of the draws since the last drainGfx (work queue only)
	os_unfair_lock _dirtyVramLock;
	NSMutableArray<RDNA4MTLBuffer *> *_dirtyVramBuffers;
	std::atomic<uint32_t> _dirtyVramCount;
	dispatch_queue_t _finishing;               // finishAfterDraws
	NSMutableDictionary<NSString *, RDNA4MTLTexture *> *_standIns;   // standInFor:, by size and samples
	NSMutableDictionary<NSNumber *, RDNA4MTLRenderPipeline *> *_copyPipelines;   // self-read 2D shader copies by pixel format
	NSMutableDictionary<NSNumber *, RDNA4MTLRenderPipeline *> *_blitPipelines;   // 2D sub-rect blit draws by pixel format
	NSMutableDictionary<NSString *, RDNA4MTLRenderPipeline *> *_depthClearPipelines;   // fullscreen depth/stencil clear draws
	NSMutableDictionary<NSNumber *, RDNA4MTLRenderPipeline *> *_depthCopyPipelines;    // fullscreen depth-to-depth copy draws
	BOOL _drawsInFlight;                       // a draw since the last drainGfx: drainGfx checks _lastSlot's stream fence word
	uint32_t _slot, _lastSlot;
	BOOL _gfxWorkloadHint, _batchHasCompute;
	uint32_t _batchFirst, _batchCount;   // the slots written and not yet submitted (queueSlot, flushBatch): consecutive, from _batchFirst
	BOOL _sdmaAsync;                     // kext advertises RDNA4_FLAG_SDMA_ASYNC (SDMA1 up)
	BOOL _timelineSync;                  // kext advertises RDNA4_FLAG_TIMELINE (hardware GFX wait on SDMA fence)
	uint32_t _pendingSdmaFence;          // the last SDMA1 copy batch not yet waited for (0: none)
	uint32_t _batchTail;                 // dwords in the batch's last slot, before its padding
	uint32_t _batchPackedDwords;         // total dwords from _batchFirst, including appends to the last slot
	uint32_t _slotDwords[kSlots];        // L3-A: each slot's real dwords (without the 4 KiB NOP padding)
	BOOL _overlapRun;                    // draws overlapping on the card since the last barrier, in this batch: their caches unflushed
	BOOL _batchRingsSet;                 // current batch has already programmed the GE attribute/pos/prim rings
	BOOL _batchPreambleSet, _batchPrimResetDirty;
	BOOL _hwHizEnabled;                  // PA_SC_HIZ_INFO.SURFACE_ENABLE is 1 in the card's state (persists across batches and compute)
	BOOL _deltaDrawStateValid;
	DeltaDrawState _deltaDrawState;
	BOOL _clComputeRun;                  // OpenCL dispatches chaining across slots in this batch (L0/L1 invalidated per dispatch, idleBarrier at batch end)
	BOOL _clRunInvalidatedL2;
	BOOL _clRunTouchedHost;
	BOOL _clConcurrentOpen;              // trailing CS_PARTIAL_FLUSH omitted for MTLDispatchTypeConcurrent dispatches
	BOOL _gpuIdleSynced;                 // YES when all prior work on gfx ring ended with an idleBarrier (no redundant leading idleBarrier needed)
	std::atomic<bool> _l2CleanForCompute;
	std::atomic<uint64_t> _l2InvGen;
	uint32_t _clPackOff;                 // next 64-byte-aligned kernarg offset in _batchFirst + _batchCount - 1 when _clComputeRun
	uint64_t _clProgGpu;                 // last compute state in the current packed run
	uint32_t _clRsrc1, _clRsrc2, _clLds, _clTmpring, _clSize[3];
	uint64_t _runColour[8], _runDepth, _runStencil, _runHiz;   // what the run draws into: colour by attachment, depth, stencil, HiZ
	uint64_t _runRange[kSlots][2];       // the index memory its draws read and its index jobs wrote, [start, end)
	uint32_t _runRanges;
	// What each slot's work may touch of memory the CPU's index jobs use, until the slot is taken again or a drain: [start, end) of what it
	// writes or reads as indices, and of a copy's source. A slot whose work could write anywhere has the whole range.
	uint64_t _slotUse[kSlots][2][2];
	// The last gfx fence known to have passed (takeSlot, drainGfx, the finishing queue): a slot whose fence it covers reads and
	// writes nothing any more. Its _slotUse was only cleared by a drain or when the slot came round again; once a GL app's command
	// buffers ended without draining, 512 slots of stale ranges made nearly every index job's memory "in flight": Mixxx ran 4173
	// of them on the card, each with its barrier, and 100 on the CPU (2026-11-29).
	std::atomic<uint64_t> _fencePassed;
	std::atomic<uint64_t> _submittedFence;
	std::atomic<uint32_t> _pendingBatch;
	uint8_t _slotKind[kSlots];   // (RDNA4_DRAWTIME) what the slot ran: kSlotDraw (kSlotRunFirst), kSlotDispatch, kSlotBarrier; kSlotBatchFirst
	NSString *_slotName[kSlots]; // (RDNA4_DRAWTIME) its draw's pipeline, "vertex / fragment"
	uint64_t _slotVerts[kSlots]; // (RDNA4_DRAWTIME) its draw's vertices times instances
	uint64_t _drawTimePrev;      // the GPU timestamp of the last timed draw seen ended
	BOOL _drawTimeGap;           // a dispatch or barrier slot since it
	rdna4_program_t _resolve[2], _mipPlanes, _copyPlane, _copyPlane4;
	rdna4_buffer_t _gfxScratch;     // the draws' scratch ring (gfxScratch), made at the first draw whose shaders use scratch
	rdna4_buffer_t _csScratch;      // the compute ring dispatches' scratch ring
	RDNA4MTLBuffer *_copyLayouts;   // rdna4_copy_plane's layouts, a ring of kCopyLayouts (the kernel reads its layout by address)
	uint32_t _copyLayoutNext;
	rdna4_program_t _fsr[2];   // easu, rcas (upscale:into:)
	rdna4_buffer_t _fsrMid;    // EASU's output, RCAS's input: the largest drawable upscaled so far
}

static NSString *serviceString(io_service_t service, CFStringRef key);

// Our own accelerator: by its class, which a sandbox lets a process see where it refuses the properties (WebKit's GPU process,
// iokit-get-properties), else by its property
static bool isOurAccelerator(io_service_t service)
{
	io_name_t cls = "";
	return (!IOObjectGetClass(service, cls) && !strcmp(cls, "RDNA4Accelerator")) || serviceString(service, CFSTR("RDNA4Accelerator"));
}

+ (void)load
{
	Protocol *spi = objc_getProtocol("MTLDeviceSPI");   // Metal's private protocol, also asserted by MTLAddDevice
	if (spi)
		class_addProtocol(self, spi);
}

// WindowServer on our own accelerator: an abort's stack into the unified log (ReportCrash writes few reports for a process that keeps
// crashing). ponytail: backtrace_symbols and os_log are not async-signal-safe; this process is dying anyway.
static void abortStack(int sig)
{
	void *frames[64];
	const int n = backtrace(frames, 64);
	char **names = backtrace_symbols(frames, n);
	for (int i = 0; names && i < n; i++)
		os_log(OS_LOG_DEFAULT, "RDNA4MTL abort: %{public}s", names[i]);
	signal(sig, SIG_DFL);
	raise(sig);
}

- (instancetype)initWithAcceleratorPort:(io_service_t)service
{
	if (isOurAccelerator(service) && !strcmp(getprogname(), "WindowServer") && !gAbortStack) {
		gAbortStack = true;
		// kept as SIGABRT's handler over WindowServer's own from a timer too, for 2 minutes (it may abort before its first commit)
		static dispatch_source_t keep;
		keep = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
		__block int ticks = 0;
		dispatch_source_set_timer(keep, DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(keep, ^{
			struct sigaction now;
			if (!sigaction(SIGABRT, NULL, &now) && now.sa_handler != abortStack)
				signal(SIGABRT, abortStack);
			if (++ticks >= 2400)
				dispatch_source_cancel(keep);
		});
		dispatch_resume(keep);
	}
	// always on our own accelerator (rdna4accel.cpp: no other device there), else only with RDNA4_NATIVE_MTL
	if (!getenv("RDNA4_NATIVE_MTL") && !isOurAccelerator(service)) {
		self = [super init];   // before the nil return: _MTLDevice's dealloc expects its init to have run
		return nil;
	}
	return [self initNativeWithAcceleratorPort:service];
}

- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service
{
	self = [super init];
	if (!self)
		return nil;
	gGlDevice = self;
	// which build this process runs, and whether arrays and 3D images go to the card's memory: a benchmark's log then says what it measured
	static const char build[] = __DATE__ " " __TIME__;
	static bool stamped;
	if (!stamped) {
		stamped = true;
		RLOG(@"RDNA4MTL: driver build %s, arrays and 3D images in VRAM: %s", build, vramTexArraysOn() ? "on" : "off");
	}
	glSurfacesInstall();   // (a GL process: before SkyLight binds its window surfaces)
	superResolutionInstall();
	rdna4RegisterVideoDecoders(service);
	IOObjectRetain(service);
	_service = service;
	IORegistryEntryGetRegistryEntryID(service, &_registryID);
	// through the accelerator first (a sandboxed app, WebKit's GPU process, may open only an IOAccelerator's clients), else our service
	// (the native spike's own service, debug.rdna4_nativemtl=1, makes a client of type RDNA4_NATIVE_UC_TYPE that is not the runtime's:
	// mtlprobe's native checks then had no gfx, 2026-11-20)
	rdna4_info_t info = {};
	kern_return_t viaAccel = rdna4_open_accelerator(&_gpu, service);
	if (!viaAccel && (viaAccel = rdna4_info(&_gpu, &info)))
		rdna4_close(&_gpu);
	const kern_return_t kr = viaAccel ? rdna4_open(&_gpu) : KERN_SUCCESS;
	_open = kr == KERN_SUCCESS;
	if (_open && viaAccel)
		rdna4_info(&_gpu, &info);   // (the runtime's own client: not asked above)
	gKextHeld = info.flags & (RDNA4_FLAG_HELD | RDNA4_FLAG_APPHELD | RDNA4_FLAG_NATIVEHELD);   // (appHeld, heldOn; 0: no answer)
	if (viaAccel)
		RTRACE(4, @"RDNA4MTLDevice: the runtime client through the accelerator: %s", rdna4_error(viaAccel));
	// user-interactive: WindowServer's main thread waits for its submits (commitAndWaitUntilSubmitted); at the default QoS it ran at 31
	_work = dispatch_queue_create("RDNA4MTL work", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
	dispatch_queue_set_specific(_work, &kWorkQueueKey, &kWorkQueueKey, NULL);
	_gpuIdleSynced = YES;
	_l2CleanForCompute.store(false, std::memory_order_relaxed);
	_l2InvGen.store(1, std::memory_order_relaxed);
	_dirtyVramLock = OS_UNFAIR_LOCK_INIT;
	_dirtyVramBuffers = [NSMutableArray array];
	_dirtyVramCount.store(0, std::memory_order_relaxed);
	RLOG(@"RDNA4MTLDevice: for service 0x%x (registry ID 0x%llx): the kext's runtime client: %s", service, _registryID,
	      _open ? "open" : rdna4_error(kr));
	return _open ? self : nil;   // no device without the GPU (the router then makes Apple's)
}

- (void)dealloc
{
	_dirtyVramBuffers = nil;
	_copyPipelines = nil;
	_blitPipelines = nil;
	_depthClearPipelines = nil;
	_depthCopyPipelines = nil;
	ringCodeCachePurge(&_gpu);
	vramPoolPurge(&_gpu);
	clImportCachePurge(&_gpu);
	drainImportedFree();
	rdna4_buffer_t *gfx[5] = { &_rings, &_spare, &_misc, &_ib, &_idle };
	for (int i = 0; i < 4; i++)
		if (gfx[i]->handle)
			rdna4_free(&_gpu, gfx[i]);
	if (_gfxScratch.handle)
		rdna4_free(&_gpu, &_gfxScratch);
	if (_csScratch.handle)
		rdna4_free(&_gpu, &_csScratch);
	slabForget(&_gpu);
	if (_open)
		rdna4_close(&_gpu);
	IOObjectRelease(_service);
}

- (id)compiler
{
	if (id compiler = [super compiler])
		return compiler;
	if (!_open)
		return nil;
	std::call_once(_compilerOnce, [self] { _rdnaCompiler = paravirtCompiler(self); });
	return _rdnaCompiler;
}

- (rdna4_t *)gpu { return _open ? &_gpu : NULL; }

static inline BOOL keepComputeL2On(void)
{
	static const char *const env = getenv("RDNA4_L2_KEEP");
	return !env || atoi(env) != 0;
}

static inline BOOL skipBatchRingsOn(void)
{
	static const char *const env = getenv("RDNA4_SKIP_BATCH_RINGS");
	return !env || atoi(env) != 0;
}

- (void)invalidateComputeL2 { _l2CleanForCompute.store(false, std::memory_order_release); }
- (void)noteComputeL2Invalidated
{
	_l2InvGen.fetch_add(1, std::memory_order_acq_rel);
	_l2CleanForCompute.store(true, std::memory_order_release);
}
- (uint64_t)l2InvGen { return _l2InvGen.load(std::memory_order_acquire); }

- (BOOL)registerDirtyVramBuffer:(RDNA4MTLBuffer *)buf
{
	if (!buf)
		return NO;
	os_unfair_lock_lock(&_dirtyVramLock);
	if (_dirtyVramBuffers.count >= 64) {
		os_unfair_lock_unlock(&_dirtyVramLock);
		return NO;
	}
	[_dirtyVramBuffers addObject:buf];
	_dirtyVramCount.store((uint32_t)_dirtyVramBuffers.count, std::memory_order_release);
	os_unfair_lock_unlock(&_dirtyVramLock);
	return YES;
}

- (void)snapshotDirtyVramForCommandBuffer:(RDNA4MTLCommandBuffer *)cb inPlace:(BOOL)inPlace
{
	if (!_dirtyVramCount.load(std::memory_order_acquire))
		return;
	os_unfair_lock_lock(&_dirtyVramLock);
	NSArray<RDNA4MTLBuffer *> *list = _dirtyVramBuffers;
	_dirtyVramBuffers = [NSMutableArray array];
	_dirtyVramCount.store(0, std::memory_order_release);
	os_unfair_lock_unlock(&_dirtyVramLock);
	if (!list.count)
		return;
	const uint64_t stageMax = inPlace ? (256u << 10) : (4u << 20);
	for (RDNA4MTLBuffer *b in list) {
		uint64_t lo = 0, hi = 0;
		if (![b takeDirtyVramLo:&lo hi:&hi] || lo >= hi)
			continue;
		const uint64_t len = hi - lo;
		const uint8_t *src = (const uint8_t *)b.contents + lo;
		if (len <= stageMax && (lo & 3) == 0 && (len & 3) == 0 && self.gfx) {
			__unsafe_unretained id<MTLBuffer> staged = nil;
			NSUInteger off = 0;
			[cb stage:src length:(NSUInteger)len into:&staged offset:&off];
			if (staged && (staged.gpuAddress & 3) == 0 && (off & 3) == 0) {
				[cb hold:staged];
				[cb hold:b];
				[cb addStagedVramCopy:(RDNA4Copy){ staged.gpuAddress + off, b.gpuAddress + lo, len, 0 }];
				continue;
			}
		}
		if (inPlace) {
			const uint64_t hostGpu = [b syncHostGpu];
			if (hostGpu) {
				[cb hold:b];
				[cb addStagedVramCopy:(RDNA4Copy){ hostGpu + lo, b.gpuAddress + lo, len, 0 }];
				continue;
			}
		}
		const kern_return_t kr = [b writeVramAt:lo from:src length:len];
		if (kr != KERN_SUCCESS)
			[cb recordStagedVramError:rdna4Error(@"deferred VRAM snapshot upload fallback", kr)];
	}
}

// A wave's slot in the draws' scratch ring: 64 lanes of 256 bytes (an odd count of 256s spreads the channels)
static const uint32_t kGfxScratchWaveBytes = (16u << 10) | 256u;

// (work queue) The draws' scratch ring, as radeonsi's for gfx11+: SPI_TMPRING_SIZE's WAVES per shader engine (32 a CU, 64 CUs, over 4
// engines) and WAVESIZE in 256-byte units, the ring sized for 8 engines; *tmpring its value, 0 when there is none. A fragment shader that
// spills or keeps a local array in scratch had no ring at all: WindowServer's video wallpaper shader (TimgXcn_IybrN3Oc3mtc4nlnlnlXq,
// SCRATCH_EN) took 6 to 18 ms a 4K draw, three quarters of its card time, and the frames of the apps on top came late (2026-12-04).
// One size for every draw (a draw whose shaders need more a wave is refused, draw:pipeline:target:): 68 MB of VRAM in each process that draws
// with scratch, made at its first such draw. /var/tmp/RDNA4_GFXSCRATCH=0 (or the variable) leaves it out.
- (uint64_t)gfxScratch:(uint32_t *)tmpring
{
	enum : uint64_t { kWaveBytes = kGfxScratchWaveBytes, kWavesPerEngine = 512, kEngines = 8 };
	static const BOOL on = !diagEnv("RDNA4_GFXSCRATCH") || atoi(diagEnv("RDNA4_GFXSCRATCH"));   // /var/tmp/RDNA4_GFXSCRATCH=0: none

	*tmpring = 0;
	if (!on)
		return 0;
	if (!_gfxScratch.handle && rdna4_alloc(&_gpu, kWaveBytes * kWavesPerEngine * kEngines, &_gfxScratch))
		_gfxScratch = rdna4_buffer_t {};
	*tmpring = _gfxScratch.handle ? (uint32_t)(kWavesPerEngine | (kWaveBytes >> 8) << 12) : 0;

	return _gfxScratch.handle ? _gfxScratch.gpu : 0;
}

- (BOOL)gfx
{
	if (!_open)
		return NO;
	if (_gfxReady.load(std::memory_order_acquire))
		return YES;
	@synchronized(self) {
		if (_gfxReady.load(std::memory_order_relaxed))
			return YES;
		rdna4_info_t info;
		kern_return_t kr = rdna4_info(&_gpu, &info);
		// WindowServer makes its device about a second before the kext's gfx ring is up (rig, 2026-11-19): wait for it, up to 15 s
		for (int i = 0; i < 150 && !kr && (info.flags & RDNA4_FLAG_VM) && !(info.flags & RDNA4_FLAG_GFX); i++) {
			usleep(100000);
			kr = rdna4_info(&_gpu, &info);
		}
		if (kr || !(info.flags & RDNA4_FLAG_VM) || !(info.flags & RDNA4_FLAG_GFX)) {
			rdna4Error([NSString stringWithFormat:@"no client gfx IBs (flags 0x%llx: a private GPU VM and rdna4-gfx=2 needed)", info.flags], kr);
			return NO;
		}
		_gfxWorkloadHint = (info.flags & RDNA4_FLAG_GFX_WORKLOAD) != 0;
		_sdmaAsync = (info.flags & RDNA4_FLAG_SDMA_ASYNC) != 0;
		_timelineSync = (info.flags & RDNA4_FLAG_TIMELINE) != 0;
		const uint64_t ringBytes = rdna4_tri_ring_bytes() + RDNA4_TRIRUN_RING_SLACK;
		static const uint8_t zeros[65536] = {};
		if ((kr = rdna4_alloc(&_gpu, ringBytes, &_rings)) || (!_spare.handle && (kr = rdna4_alloc(&_gpu, sizeof zeros, &_spare))) ||
		    (kr = rdna4_write(&_gpu, &_spare, 0, zeros, sizeof zeros)) || (kr = rdna4_alloc_host(&_gpu, kSlots * kMiscBytes, &_misc, (void **)&_miscCpu)) ||
		    (kr = rdna4_alloc_host_flags(&_gpu, kSlots * RDNA4_TRIRUN_PAGE, RDNA4_HOST_EXECUTABLE, &_ib, (void **)&_ibCpu)) ||
		    (kr = rdna4_alloc_host(&_gpu, 4096, &_idle, NULL))) {
			rdna4Error(@"the gfx buffers", kr);
			return NO;
		}
		if (!rdna4_trirun_rings_fit(_rings.gpu, _rings.bytes, rdna4_tri_ring_bytes())) {
			rdna4Error(@"the 2 MiB-aligned ring block does not fit its allocation", 0);
			return NO;
		}
		_gfxReady.store(true, std::memory_order_release);
		return YES;
	}
}

- (uint64_t)gfxRings { return rdna4_trirun_rings_va(_rings.gpu); }

// By the root texture: a pass draws into a level's view (level:) or a view, the next draw samples the texture; by the object, that draw
// missed the barrier and read texels not yet written: squares in every menu's glass blur, popping in and out (2026-11-22)
- (BOOL)drawnInFlight:(RDNA4MTLTexture *)t { return [_drawnInFlight containsObject:t.root]; }
- (void)trackDrawWrite:(RDNA4MTLTexture *)t
{
	if (!t)
		return;
	_drawnInFlight = _drawnInFlight ?: [NSHashTable weakObjectsHashTable];
	[_drawnInFlight addObject:t.root];
}

// ponytail: a whole BGRA8 texture per depth size that is never written (CB_TARGET_MASK 0); the colour block's registers only need
// something of that size. Its memory could be skipped with a target of no format.
- (RDNA4MTLTexture *)standInFor:(RDNA4MTLTexture *)depth
{
	const NSUInteger samples = MAX(depth.samples, 1u);
	NSString *key = [NSString stringWithFormat:@"%lux%lux%lu", (unsigned long)depth.width, (unsigned long)depth.height, (unsigned long)samples];
	@synchronized(self) {
		if (RDNA4MTLTexture *t = _standIns[key])
			return t;
	}
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:depth.width
	                                                                             height:depth.height mipmapped:NO];
	d.usage = MTLTextureUsageRenderTarget;
	d.storageMode = MTLStorageModePrivate;
	if (samples > 1)
		d.textureType = MTLTextureType2DMultisample, d.sampleCount = samples;
	RDNA4MTLTexture *made = (RDNA4MTLTexture *)[self newTextureWithDescriptor:d];
	if (![made isKindOfClass:[RDNA4MTLTexture class]])
		return nil;
	@synchronized(self) {
		_standIns = _standIns ?: [NSMutableDictionary dictionary];
		if (RDNA4MTLTexture *existing = _standIns[key])
			return existing;
		if (_standIns.count >= 8)
			[_standIns removeAllObjects];
		_standIns[key] = made;
		return made;
	}
}

- (BOOL)dropStandIns
{
	@synchronized(self) {
		const BOOL any = _standIns.count > 0;
		[_standIns removeAllObjects];
		return any;
	}
}

- (id)copyPipelineForFormat:(MTLPixelFormat)format
{
	const MTLPixelFormat fmt = tiledRtRawFormat(format);
	if (fmt == MTLPixelFormatInvalid)
		return nil;
	@synchronized(self) {
		if (!_copyPipelines)
			_copyPipelines = [NSMutableDictionary dictionary];
		NSNumber *key = @(fmt);
		if (RDNA4MTLRenderPipeline *cached = _copyPipelines[key])
			return cached;
		id<MTLLibrary> library = bundleLibrary(self);
		MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
		d.vertexFunction = [library newFunctionWithName:@"rdna4_clear_vertex"];
		d.fragmentFunction = [library newFunctionWithName:@"rdna4_copy_fragment"];
		d.colorAttachments[0].pixelFormat = fmt;
		d.rasterSampleCount = 1;
		NSError *error = nil;
		RDNA4MTLRenderPipeline *p = d.vertexFunction && d.fragmentFunction
		                          ? [[RDNA4MTLRenderPipeline alloc] initWithDevice:self descriptor:d error:&error]
		                          : nil;
		if (!p)
			RLOG(@"RDNA4MTL: the copy pipeline for format %lu: %@", (unsigned long)format, error.localizedDescription ?: @"no functions");
		else
			_copyPipelines[key] = p;
		return p;
	}
}

- (id)blitPipelineForFormat:(MTLPixelFormat)format
{
	const MTLPixelFormat fmt = tiledRtRawFormat(format);
	if (fmt == MTLPixelFormatInvalid)
		return nil;
	@synchronized(self) {
		if (!_blitPipelines)
			_blitPipelines = [NSMutableDictionary dictionary];
		NSNumber *key = @(fmt);
		if (RDNA4MTLRenderPipeline *cached = _blitPipelines[key])
			return cached;
		id<MTLLibrary> library = bundleLibrary(self);
		MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
		d.vertexFunction = [library newFunctionWithName:@"rdna4_clear_vertex"];
		d.fragmentFunction = [library newFunctionWithName:@"rdna4_blit_fragment"];
		d.colorAttachments[0].pixelFormat = fmt;
		d.rasterSampleCount = 1;
		NSError *error = nil;
		RDNA4MTLRenderPipeline *p = d.vertexFunction && d.fragmentFunction
		                          ? [[RDNA4MTLRenderPipeline alloc] initWithDevice:self descriptor:d error:&error]
		                          : nil;
		if (!p)
			RLOG(@"RDNA4MTL: the blit pipeline for format %lu: %@", (unsigned long)format, error.localizedDescription ?: @"no functions");
		else
			_blitPipelines[key] = p;
		return p;
	}
}

- (id)depthClearPipelineForDepth:(MTLPixelFormat)depthFormat stencil:(MTLPixelFormat)stencilFormat samples:(NSUInteger)samples
{
	if (depthFormat == MTLPixelFormatInvalid && stencilFormat == MTLPixelFormatInvalid)
		return nil;
	const NSUInteger sc = MAX(samples, (NSUInteger)1);
	NSString *key = [NSString stringWithFormat:@"%lu %lu %lu", (unsigned long)depthFormat, (unsigned long)stencilFormat, (unsigned long)sc];
	@synchronized(self) {
		if (!_depthClearPipelines)
			_depthClearPipelines = [NSMutableDictionary dictionary];
		if (RDNA4MTLRenderPipeline *cached = _depthClearPipelines[key])
			return cached;
		id<MTLLibrary> library = bundleLibrary(self);
		MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
		d.vertexFunction = [library newFunctionWithName:@"rdna4_depth_clear_vertex"];
		d.fragmentFunction = nil;
		d.depthAttachmentPixelFormat = depthFormat;
		d.stencilAttachmentPixelFormat = stencilFormat;
		d.rasterSampleCount = sc;
		NSError *error = nil;
		RDNA4MTLRenderPipeline *p = d.vertexFunction ? [[RDNA4MTLRenderPipeline alloc] initWithDevice:self descriptor:d error:&error] : nil;
		if (!p)
			RLOG(@"RDNA4MTL: the depth clear pipeline (%@): %@", key, error.localizedDescription ?: @"no vertex function");
		else
			_depthClearPipelines[key] = p;
		return p;
	}
}

// A fullscreen draw copying one depth texture into another (SAME format, 1 sample): the depth block's own writes into a DCC-compressed
// depth target (CP DMA ignores PTE.D). Used by copyDepthImage when either side has DCC.
- (id)depthCopyPipelineForFormat:(MTLPixelFormat)format
{
	if (format != MTLPixelFormatDepth32Float && format != MTLPixelFormatDepth16Unorm)
		return nil;
	@synchronized(self) {
		if (!_depthCopyPipelines)
			_depthCopyPipelines = [NSMutableDictionary dictionary];
		NSNumber *key = @(format);
		if (RDNA4MTLRenderPipeline *cached = _depthCopyPipelines[key])
			return cached;
		id<MTLLibrary> library = bundleLibrary(self);
		MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
		d.vertexFunction = [library newFunctionWithName:@"rdna4_clear_vertex"];
		d.fragmentFunction = [library newFunctionWithName:@"rdna4_depth_copy_fragment"];
		d.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid;
		d.depthAttachmentPixelFormat = format;
		d.rasterSampleCount = 1;
		NSError *error = nil;
		RDNA4MTLRenderPipeline *p = d.vertexFunction && d.fragmentFunction
		                            ? [[RDNA4MTLRenderPipeline alloc] initWithDevice:self descriptor:d error:&error] : nil;
		if (!p)
			RLOG(@"RDNA4MTL: the depth copy pipeline (format %lu): %@", (unsigned long)format,
			     error.localizedDescription ?: @"no vertex or fragment function");
		else
			_depthCopyPipelines[key] = p;
		return p;
	}
}

// A clear of colour 0 and of the depth and stencil by one draw: the depth clear's vertex (its z in buffer 0) with the colour clear's fragment.
- (id)fusedClearPipelineForColor:(MTLPixelFormat)colorFormat depth:(MTLPixelFormat)depthFormat stencil:(MTLPixelFormat)stencilFormat samples:(NSUInteger)samples
{
	if (colorFormat == MTLPixelFormatInvalid || (depthFormat == MTLPixelFormatInvalid && stencilFormat == MTLPixelFormatInvalid))
		return nil;
	const NSUInteger sc = MAX(samples, (NSUInteger)1);
	NSString *key = [NSString stringWithFormat:@"fused %lu %lu %lu %lu", (unsigned long)colorFormat, (unsigned long)depthFormat, (unsigned long)stencilFormat, (unsigned long)sc];
	@synchronized(self) {
		if (!_depthClearPipelines)
			_depthClearPipelines = [NSMutableDictionary dictionary];
		if (RDNA4MTLRenderPipeline *cached = _depthClearPipelines[key])
			return cached;
		id<MTLLibrary> library = bundleLibrary(self);
		MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
		d.vertexFunction = [library newFunctionWithName:@"rdna4_depth_clear_vertex"];
		d.fragmentFunction = [library newFunctionWithName:@"rdna4_clear_fragment0"];
		d.colorAttachments[0].pixelFormat = colorFormat;
		d.depthAttachmentPixelFormat = depthFormat;
		d.stencilAttachmentPixelFormat = stencilFormat;
		d.rasterSampleCount = sc;
		NSError *error = nil;
		RDNA4MTLRenderPipeline *p = d.vertexFunction && d.fragmentFunction
		                          ? [[RDNA4MTLRenderPipeline alloc] initWithDevice:self descriptor:d error:&error] : nil;
		if (!p)
			RLOG(@"RDNA4MTL: the fused clear pipeline (%@): %@", key, error.localizedDescription ?: @"no vertex or fragment function");
		else
			_depthClearPipelines[key] = p;
		return p;
	}
}

// A slot's IB onto the gfx ring; again while the ring is full (kIOReturnBusy: every client's submissions in it at once, at most 128;
// kIOReturnNoResources: no room for the packets), for up to 2 s.
// The next slot for a draw or a barrier, its earlier use waited for. Its IB page goes onto the ring with the pages written before it in
// one submit (queueSlot, flushBatch): a batch is submitted before the slots wrap (its pages must be one range) and at 32 slots (a slot is
// never waited for while its own batch is unsubmitted: 128 slots).
- (NSError *)takeSlot:(uint32_t *)slot
{
	*slot = _slot++ % kSlots;
	NSError *why = _batchCount && (!*slot || _batchCount >= kBatchSlots) ? [self flushBatch] : nil;
	if (why)
		return why;
	const uint64_t t0 = nowUs();
	// (a fence known to have passed is not asked for: the kext's call takes its lock, which every client's submits take: 44 us a slot
	// on Mixxx's main thread, 693 ms in 5 s, 2026-11-30)
	[self refreshFencePassed];
	const BOOL passed = _slotFence[*slot] <= _fencePassed.load();
	const kern_return_t kr = !passed ? rdna4_wait_gfx_fence(&_gpu, _slotFence[*slot], 2000, NULL) : KERN_SUCCESS;
	statAdd(kStatSlotUs, nowUs() - t0);
	if (kr)
		return rdna4Error([NSString stringWithFormat:@"waiting for slot %u's earlier draw", *slot], kr);
	[self fencePassed:_slotFence[*slot]];
	_slotFence[*slot] = 0;
	memset(_slotUse[*slot], 0, sizeof _slotUse[*slot]);
	// The last draw's slot taken again: that draw is done, and its stream fence word is the new use's. Command buffers that end without a
	// drain (finishAfterDraws) come round to it: "the last stream's fence reads 0" at the next drain (WindowServer, 2026-11-29).
	if (*slot == _lastSlot)
		_drawsInFlight = NO;

	if (const uint8_t kind = _slotKind[*slot]) {
		_slotKind[*slot] = 0;
		NSString *name = _slotName[*slot];
		const uint64_t verts = _slotVerts[*slot];
		_slotName[*slot] = nil;
		if (kind & kSlotDraw) {
			const uint64_t ts = *(volatile uint64_t *)(_miscCpu + (uint64_t)*slot * kMiscBytes + 8);
			// A batch's first: the time before the CP began it (the ring idle or another client's work in it: OpenMW 50-240 us, 2026-11-29)
			// and from there to its draw's end (18 us)
			const uint64_t began = *(volatile uint64_t *)(_miscCpu + (uint64_t)*slot * kMiscBytes + 16);
			if ((kind & kSlotBatchFirst) && began && _drawTimePrev && began >= _drawTimePrev && ts >= began && ts - _drawTimePrev < 100000000) {
				static uint64_t n, idle, startup;
				n++, idle += began - _drawTimePrev, startup += ts - began;
				if (!(n % 1000)) {
					RLOG(@"RDNA4MTL drawtime: batch starts: %llu, before the CP began them %.1f us each, from there to the first draw's end %.1f us",
					     n, idle / 100.0 / n, startup / 100.0 / n);
					n = idle = startup = 0;
				}
			}
			// a batch's first from when the CP began it: from the draw before, its pipeline was charged the ring's idle time before the
			// batch (WindowServer's YCbCr wallpaper draw seemed to take 4 ms, 2026-12-01)
			const uint64_t from = (kind & kSlotBatchFirst) && began && ts >= began && began >= _drawTimePrev ? began : _drawTimePrev;

			if (from && ts > from && ts - from < 100000000) {
				drawTimeAdd(kind | (_drawTimeGap ? 0x80 : 0), ts - from);
				drawTimeByPipeline(name, ts - from, verts);
			}
			_drawTimePrev = ts, _drawTimeGap = NO;
		} else {
			_drawTimeGap = YES;
		}
	}
	return nil;
}

// Slot `slot`'s IB (n dwords in its page) padded to the page's end with a NOP and added to the batch: the pages of consecutive slots are
// then one IB. One submit (a kext call, 8 us) a draw was a third of WindowServer's wait for its frames' submits (2026-11-20).
// (diagnostic, RDNA4_DRAWTIME=1) Each draw's end as the card's 100 MHz clock, in its state page at +8: the time between consecutive draws'
// ends, by kind, logged every 20000 draws. Where the card's time per draw goes (OpenMW, 2026-11-24).
enum { kSlotDraw = 1, kSlotRunFirst = 2, kSlotDispatch = 4, kSlotBarrier = 8, kSlotBatchFirst = 16 };
static BOOL drawTimeOn(void)
{
	static const BOOL on = diagEnv("RDNA4_DRAWTIME") && atoi(diagEnv("RDNA4_DRAWTIME")) == 1;
	return on;
}

static void drawTimeAdd(uint32_t kind, uint64_t ticks)
{
	static const char *const names[4] = { "in a run", "a run's first", "after a dispatch or barrier", "a batch's first" };
	static uint64_t count[4], sum[4], hist[4][8], total;
	const int c = kind & kSlotBatchFirst ? 3 : kind & 0x80 ? 2 : kind & kSlotRunFirst ? 1 : 0;
	int b = 0;
	while (b < 7 && ticks >= (100ull << b))   // buckets: < 1, 2, 4 .. 64 us, more
		b++;
	count[c]++, sum[c] += ticks, hist[c][b]++;
	if (++total < 5000)
		return;
	for (int i = 0; i < 4; i++)
		if (count[i])
			RLOG(@"RDNA4MTL drawtime: %@: %llu draws, %.1f us each, %.1f ms in all; <1 %llu <2 %llu <4 %llu <8 %llu <16 %llu <32 %llu <64 %llu more %llu",
			     @(names[i]), count[i], sum[i] / 100.0 / count[i], sum[i] / 1e5, hist[i][0], hist[i][1], hist[i][2], hist[i][3], hist[i][4],
			     hist[i][5], hist[i][6], hist[i][7]);
	memset(count, 0, sizeof count), memset(sum, 0, sizeof sum), memset(hist, 0, sizeof hist), total = 0;
}

// (RDNA4_DRAWTIME) The card's time by pipeline: every 5000 draws, the ten that took the most of it (MetalQuake, 2026-11-24).
static void drawTimeByPipeline(NSString *name, uint64_t ticks, uint64_t verts)
{
	static NSMutableDictionary<NSString *, NSMutableArray<NSNumber *> *> *by;
	static uint64_t total, draws;
	if (!by)
		by = [NSMutableDictionary dictionary];
	NSMutableArray<NSNumber *> *e = by[name ?: @"?"] ?: (by[name ?: @"?"] = [@[ @0, @0, @0 ] mutableCopy]);
	e[0] = @(e[0].unsignedLongLongValue + 1), e[1] = @(e[1].unsignedLongLongValue + ticks), e[2] = @(e[2].unsignedLongLongValue + verts);
	total += ticks;
	if (++draws < 5000)
		return;
	NSArray<NSString *> *keys = [by keysSortedByValueUsingComparator:^NSComparisonResult(NSArray *a, NSArray *b) {
		return [b[1] compare:a[1]];
	}];
	RLOG(@"RDNA4MTL drawtime: %llu draws, %.1f ms of card time; by pipeline:", draws, total / 1e5);
	for (NSUInteger i = 0; i < MIN(keys.count, (NSUInteger)10); i++)
		RLOG(@"RDNA4MTL drawtime:   %.1f ms (%.0f%%) in %@ draws, %.1f us and %llu vertices each: %@", by[keys[i]][1].unsignedLongLongValue / 1e5,
		     100.0 * by[keys[i]][1].unsignedLongLongValue / total, by[keys[i]][0], by[keys[i]][1].unsignedLongLongValue / 100.0 /
		     by[keys[i]][0].unsignedLongLongValue, by[keys[i]][2].unsignedLongLongValue / by[keys[i]][0].unsignedLongLongValue, keys[i]);
	[by removeAllObjects];
	total = draws = 0;
}

static void widenRange(uint64_t r[2], uint64_t at, uint64_t bytes)
{
	if (!bytes)
		return;
	r[0] = r[1] ? MIN(r[0], at) : at;
	r[1] = MAX(r[1], at + bytes);
}

static void padSlot(uint32_t *page, uint32_t n)
{
	const uint32_t room = RDNA4_TRIRUN_PAGE / 4 - n;
	if (room == 1)
		page[n] = 0xffff1000u;   // the one-dword NOP (PACKET3(NOP, 0x3FFF))
	else if (room)
		page[n] = 0xc0001000u | (room - 2) << 16;   // NOP: a header and room - 1 dwords skipped
}

// takeSlot waits for each page and flushes before wrap. A packed slot starts no later than its own page;
// the same batch fence protects all those pages. State and timestamps still use the original slot number.
- (uint32_t *)slotIbDst:(uint32_t)slot
{
	if (directPackIbOn()) {
		const uint32_t baseSlot = _batchCount ? _batchFirst : slot;
		return (uint32_t *)(_ibCpu + (uint64_t)baseSlot * RDNA4_TRIRUN_PAGE) + _batchPackedDwords;
	}
	return (uint32_t *)(_ibCpu + (uint64_t)slot * RDNA4_TRIRUN_PAGE);
}

- (uint32_t *)batchTailDst
{
	if (directPackIbOn())
		return (uint32_t *)(_ibCpu + (uint64_t)_batchFirst * RDNA4_TRIRUN_PAGE) + _batchPackedDwords;
	const uint32_t tailSlot = _batchFirst + _batchCount - 1;
	return (uint32_t *)(_ibCpu + (uint64_t)tailSlot * RDNA4_TRIRUN_PAGE) + _batchTail;
}

- (void)queueSlot:(uint32_t)slot dwords:(uint32_t)n
{
	_deltaDrawStateValid = NO;
	_slotDwords[slot] = n;
	if (!packIbOn())
		padSlot((uint32_t *)(_ibCpu + (uint64_t)slot * RDNA4_TRIRUN_PAGE), n);
	_pendingBatch.store(1, std::memory_order_release);
	if (!_batchCount) {
		_batchFirst = slot;
		_batchPackedDwords = 0;
		if (_slotKind[slot])
			_slotKind[slot] |= kSlotBatchFirst;
	}
	_batchCount++;
	_batchTail = n;
	_batchPackedDwords += n;
	_gpuIdleSynced = NO;
}

- (NSError *)flushBatch
{
	_deltaDrawStateValid = NO;
	if (!_batchCount)
		return nil;
	// L1-C: with the timeline capability the gfx IB itself waits in hardware for the pending SDMA copies (WAIT_REG_MEM on the
	// client's SDMA fence) instead of the CPU blocking here; otherwise fall back to [self waitPendingSdma].
	const BOOL waitSdmaInHw = _pendingSdmaFence && _timelineSync && hwSdmaWaitOn();
	if (_pendingSdmaFence && !waitSdmaInHw) {
		if (NSError *sdma = [self waitPendingSdma])   // the draws behind it may read what the copy wrote
			return sdma;
	}
	if (_overlapRun || _clComputeRun) {   // the run's caches written back and waited for, behind its last slot: nothing after this IB finds them dirty
		uint32_t *dst = [self batchTailDst];
		uint32_t added = 0;
		if (_clConcurrentOpen) {
			dst[added++] = Pm4::header(Pm4::OpEventWrite, 0);
			dst[added++] = 7u | 4u << 8;   // EVENT_WRITE: CS_PARTIAL_FLUSH, EVENT_INDEX 4
			_clConcurrentOpen = NO;
		}
		added += [self idleBarrier:dst + added];
		_batchTail += added;
		_batchPackedDwords += added;
		const uint32_t tailSlot = _batchFirst + _batchCount - 1;
		_slotDwords[tailSlot] = _batchTail;
		if (!packIbOn())
			padSlot((uint32_t *)(_ibCpu + (uint64_t)tailSlot * RDNA4_TRIRUN_PAGE), _batchTail);
		if (_clComputeRun && _clRunTouchedHost)
			[self invalidateComputeL2];
		_overlapRun = NO;
		_runDepth = 0;
		_runStencil = 0;
		_runHiz = 0;
		_clComputeRun = NO;
		_clRunInvalidatedL2 = NO;
		_clRunTouchedHost = NO;
		_gpuIdleSynced = YES;
	}
	const uint32_t first = _batchFirst, count = _batchCount;
	uint32_t submitDwords = count * (RDNA4_TRIRUN_PAGE / 4);
	if (packIbOn() && count) {
		uint32_t *const batchBase = (uint32_t *)(_ibCpu + (uint64_t)first * RDNA4_TRIRUN_PAGE);
		uint32_t packed = _batchPackedDwords;
		if (!directPackIbOn()) {
			packed = _slotDwords[first];
			for (uint32_t i = 1; i < count; i++) {
				const uint32_t len = _slotDwords[first + i];
				if (len) {
					memmove(batchBase + packed, batchBase + (size_t)i * (RDNA4_TRIRUN_PAGE / 4), (size_t)len * 4);
					packed += len;
				}
			}
		}
		if (!packed) {
			batchBase[0] = 0xffff1000u;   // a one-dword NOP: SubmitGfxIb needs at least one dword
			packed = 1;
		}
		submitDwords = packed;
	}
	__sync_synchronize();   // the pages in memory before the card reads them
	const uint64_t t0 = nowUs();
	uint64_t fence = 0;
	uint64_t flags = _gfxWorkloadHint && _batchHasCompute ? RDNA4_GFX_IB_COMPUTE : 0;
	if (waitSdmaInHw) {
		flags |= RDNA4_GFX_IB_WAIT_SDMA | (static_cast<uint64_t>(_pendingSdmaFence) << 32);
		_pendingSdmaFence = 0;
	}
	_batchHasCompute = NO;
	_batchCount = 0;
	_batchPackedDwords = 0;
	_batchRingsSet = NO; _batchPreambleSet = NO; _batchPrimResetDirty = NO;
	const kern_return_t kr = [self submitIb:(uint64_t)first * RDNA4_TRIRUN_PAGE dwords:submitDwords flags:flags fence:&fence];
	statAdd(kStatSubmitUs, nowUs() - t0);
	if (kr) {
		if (!_batchCount)
			_pendingBatch.store(0, std::memory_order_release);
		return rdna4Error([NSString stringWithFormat:@"%u draws and barriers onto the gfx ring", count], kr);
	}
	for (uint32_t i = 0; i < count; i++)
		_slotFence[first + i] = fence;
	_lastFence = fence;
	_submittedFence.store(fence, std::memory_order_release);
	if (!_batchCount)
		_pendingBatch.store(0, std::memory_order_release);
	return nil;
}

- (NSError *)waitPendingSdma
{
	if (!_pendingSdmaFence)
		return nil;
	const uint32_t fence = _pendingSdmaFence;
	_pendingSdmaFence = 0;
	const kern_return_t kr = rdna4_wait_sdma_fence(&_gpu, fence, 2000, NULL);
	if (kr)
		return rdna4Error([NSString stringWithFormat:@"waiting for SDMA copy fence %u", fence], kr);
	return nil;
}

// L1-B: a batch of linear VRAM copies on SDMA1, beside the gfx ring. Returns YES if it handled the copies (then *errOut is the result);
// NO to fall back to CP_DMA in the gfx ring (host/upload copies, fills, small copies, old kext, ring full).
- (BOOL)trySdmaCopy:(const RDNA4Copy *)copies count:(uint32_t)count flushAfter:(BOOL)flushAfter error:(NSError **)errOut
{
	if (!_sdmaAsync || !sdmaCopyOn() || !copies || !count)
		return NO;
	uint64_t total = 0;
	for (uint32_t i = 0; i < count; i++) {
		const RDNA4Copy &c = copies[i];
		if (!c.src || !c.bytes || ((c.src | c.dst | c.bytes) & 3))
			return NO;
		total += c.bytes;
	}
	if (total < sdmaMinBytes())
		return NO;
	if (_batchCount) {
		NSError *why = [self flushBatch];
		if (why) {
			if (errOut)
				*errOut = why;
			return YES;
		}
	}
	uint32_t afterGfx = (uint32_t)_lastFence;
	uint64_t sdmaFence = 0;
	for (uint32_t base = 0; base < count; base += RDNA4_SDMA_MAX_OPS) {
		const uint32_t n = MIN(count - base, RDNA4_SDMA_MAX_OPS);
		RDNA4SdmaCopyOp ops[RDNA4_SDMA_MAX_OPS];
		for (uint32_t i = 0; i < n; i++) {
			ops[i].src_va = copies[base + i].src;
			ops[i].dst_va = copies[base + i].dst;
			ops[i].bytes = copies[base + i].bytes;
		}
		uint64_t fence = 0;
		kern_return_t kr = kIOReturnBusy;
		for (int tries = 0; tries < 50; tries++) {
			kr = rdna4_submit_sdma_copy(&_gpu, afterGfx, ops, n, &fence);
			if (kr != kIOReturnBusy)
				break;
			if (_pendingSdmaFence) {
				NSError *why = [self waitPendingSdma];
				if (why) {
					if (errOut)
						*errOut = why;
					return YES;
				}
			}
			usleep(200);
		}
		if (kr == kIOReturnUnsupported && base == 0)
			return NO;
		if (kr) {
			if (errOut)
				*errOut = rdna4Error([NSString stringWithFormat:@"%u copies on the SDMA engine", n], kr);
			return YES;
		}
		_pendingSdmaFence = (uint32_t)fence;
		sdmaFence = fence;
		afterGfx = 0;   // later chunks wait on the SDMA1 ring's own order
	}
	if (!sdmaFence)
		return NO;
	_deltaDrawStateValid = NO;
	_overlapRun = NO;
	_runDepth = 0;
	_runStencil = 0;
	_runHiz = 0;
	_gpuIdleSynced = NO;   // the next gfx draw/barrier emits ACQUIRE_MEM (invalidates L0/L1/GL1)
	statAdd(kStatSelfReads, 1);
	statAdd(kStatSelfReadBytes, total);
	if (flushAfter) {
		NSError *why = [self waitPendingSdma];
		if (errOut)
			*errOut = why;
	}
	return YES;
}

- (kern_return_t)submitIb:(uint64_t)offset dwords:(uint32_t)n flags:(uint64_t)flags fence:(uint64_t *)fence
{
	kern_return_t kr;
	for (int tries = 0; ((kr = rdna4_submit_gfx_ib_flags(&_gpu, &_ib, offset, n, flags, fence)) == kIOReturnBusy || kr == kIOReturnNoResources) && tries < 20000;
	     tries++)
		usleep(100);
	return kr;
}

// An IB of its own in the next slot, as the PV host's rowsOnCard: its idle barrier (RELEASE_MEM of a new sequence number with the colour
// caches flushed and the L2 written back, end of pipe: after every draw before; WAIT_REG_MEM for it), then DMA_DATA through the L2 (CP_SYNC
// on the last: the CP goes on once it is copied); the next draw's ACQUIRE_MEM invalidates the shader caches. Waiting instead for the last
// draw's own stream fence word hung the ring within seconds (2026-11-20, cause not found). On the CPU (a drain, then 33 MB a 4K target), it
// was most of WindowServer's frame time.
- (NSError *)gpuBarrier:(const RDNA4Copy *)copies count:(uint32_t)count
{
	return [self gpuBarrier:copies count:count fresh:NO flushAfter:NO];
}

- (NSError *)gpuBarrier:(const RDNA4Copy *)copies count:(uint32_t)count fresh:(BOOL)fresh
{
	return [self gpuBarrier:copies count:count fresh:fresh flushAfter:NO];
}

- (NSError *)gpuBarrier:(const RDNA4Copy *)copies count:(uint32_t)count fresh:(BOOL)fresh flushAfter:(BOOL)flushAfter
{
	return [self gpuBarrier:copies count:count fresh:fresh flushAfter:flushAfter uploads:NO];
}

// `uploads`: every copy's source is memory of the CPU's, read past the L2 (SRC_SEL 0).
- (NSError *)gpuBarrier:(const RDNA4Copy *)copies count:(uint32_t)count fresh:(BOOL)fresh flushAfter:(BOOL)flushAfter uploads:(BOOL)uploads
{
	_deltaDrawStateValid = NO;
	// the gfx buffers made first, as a draw does (a pass whose first work is a clear, GL's into its window's buffer, reached them unmade:
	// a null IB page, 2026-11-21)
	if (!self.gfx)
		return rdna4Error(@"a copy or fill on the card without the device's gfx buffers", 0);
	if (!uploads && count > 0) {
		NSError *sdmaErr = nil;
		if ([self trySdmaCopy:copies count:count flushAfter:flushAfter error:&sdmaErr])
			return sdmaErr;
	}
	if (_pendingSdmaFence) {
		NSError *sdmaErr = [self waitPendingSdma];
		if (sdmaErr)
			return sdmaErr;
	}
	static uint32_t ib[RDNA4_TRIRUN_PAGE / 4];
	uint32_t n = ((_lastFence || _batchCount) && !_gpuIdleSynced) ? [self idleBarrier:ib] : 0;
	// An upload's source is the CPU's memory, read past the L2 (SRC_SEL 0): no L2 line of it can be stale, so the L2's lines of the
	// destinations stay (the DMA writes through it), and only the shader caches are invalidated after the copies (below). A whole-L2 flush
	// a batch instead cost 600-1200 of Geekbench 7's Managed uploads a subtest (2026-12-12). RDNA4_UPLOAD_SRC_HOST=0: as before.
	static const char *const srcHostEnv = getenv("RDNA4_UPLOAD_SRC_HOST");
	const bool srcHost = uploads && !(srcHostEnv && srcHostEnv[0] && !atoi(srcHostEnv));
	if (fresh && count) {   // ACQUIRE_MEM as a draw run's first: what the CPU wrote since is not read from stale L2 lines
		const uint32_t acquire[8] = { 0xc0065800u, 0, 0xffffffffu, 0x00ffffffu, 0, 0, 0x0000000au,
		                              srcHost ? 0x00000381u : 0x0000c3b1u };
		memcpy(ib + n, acquire, sizeof acquire);
		n += 8;
		if (!srcHost) {
			[self noteComputeL2Invalidated];
		}
	}
	uint64_t total = 0;
	for (uint32_t c = 0; c < count; c++)
	for (uint64_t at = 0, bytes = copies[c].bytes; at < bytes;) {
		if (n + 7 > sizeof ib / 4 - 1)
			return rdna4Error([NSString stringWithFormat:@"%u copies on the card: more than their IB holds", count], 0);
		// 32 MiB a packet (BYTE_COUNT is 26 bits from gfx9 on, Mesa's S_415_BYTE_COUNT_GFX9): 1 MiB ones overflowed the page for vkQuake's
		// 4K multisampled depth clear (device lost, 2026-11-21)
		const uint32_t len = (uint32_t)MIN(bytes - at, (uint64_t)1 << 25);
		const uint64_t from = copies[c].src + at, to = copies[c].dst + at;
		const bool fill = !copies[c].src;   // SRC_SEL DATA: the pattern (in SRC_ADDR_LO) over the bytes
		total += fill ? 0 : len;
		const uint32_t dma[7] = { 0xc0055000u, 3u << 20 | (fill ? 2u : srcHost ? 0u : 3u) << 29 | (c + 1 == count && at + len >= bytes ? 1u << 31 : 0),
			                      fill ? copies[c].pattern : (uint32_t)from, fill ? 0 : (uint32_t)(from >> 32), (uint32_t)to, (uint32_t)(to >> 32),
			                      len };   // DST_SEL, SRC_SEL: the L2; CP_SYNC on the last
		memcpy(ib + n, dma, sizeof dma);
		n += 7;
		at += len;
	}
	if (count && !flushAfter) {
		if (n + 8 > sizeof ib / 4 - 1)
			return rdna4Error([NSString stringWithFormat:@"%u copies on the card: no room for post-DMA cache invalidation", count], 0);
		// Invalidate shader L0/L1/GL1 (GLI/GLM/GLK/GLV/GL1) after CP_DMA writes through L2 so subsequent draws/dispatches do not read stale L1 lines.
		const uint32_t postAcquire[8] = { 0xc0065800u, 0, 0xffffffffu, 0x00ffffffu, 0, 0, 0x0000000au, 0x000003b1u };
		memcpy(ib + n, postAcquire, sizeof postAcquire);
		n += 8;
	}
	if (flushAfter && count) {
		if (n + 16 > sizeof ib / 4 - 1)
			return rdna4Error([NSString stringWithFormat:@"%u copies on the card: no room for trailing barrier", count], 0);
		n += [self idleBarrier:ib + n];
	}
	if (!n)
		return nil;   // nothing in flight to wait for, nothing to copy
	uint32_t slot = 0;
	NSError *why = [self takeSlot:&slot];
	if (why)
		return why;
	// (RDNA4_DRAWTIME) its end on the card's clock, as a draw's, and what it filled and copied: a barrier's own time
	const BOOL timed = drawTimeOn() && n + 8 + 1 <= RDNA4_TRIRUN_PAGE / 4;
	if (timed) {
		if (!_batchCount && n + 8 + 6 + 1 <= RDNA4_TRIRUN_PAGE / 4) {
			const uint64_t at = _misc.gpu + (uint64_t)slot * kMiscBytes + 16;   // the clock as the CP starts the batch
			const uint32_t start[6] = { 0xc0044000u, 9u | 5u << 8 | 1u << 16 | 1u << 20, 0, 0, (uint32_t)at, (uint32_t)(at >> 32) };
			memmove(ib + 6, ib, n * 4);
			memcpy(ib, start, sizeof start);
			n += 6;
		}
		const uint64_t at = _misc.gpu + (uint64_t)slot * kMiscBytes + 8;
		const uint32_t stamp[8] = { Pm4::header(Pm4::OpReleaseMem, 6), 0x528u, 3u << 29, (uint32_t)at, (uint32_t)(at >> 32), 0, 0, 0 };
		memcpy(ib + n, stamp, sizeof stamp);
		n += 8;
		uint64_t filled = 0;
		for (uint32_t c = 0; c < count; c++)
			filled += copies[c].src ? 0 : copies[c].bytes;
		_slotName[slot] = [NSString stringWithFormat:@"(barrier: %.0f MB filled, %.0f MB copied, n=%u u=%d f=%d)", filled / 1e6, total / 1e6,
		                                               count, uploads ? 1 : 0, flushAfter ? 1 : 0];
		_slotVerts[slot] = 0;
	}
	memcpy([self slotIbDst:slot], ib, n * 4);
	_slotKind[slot] = timed ? kSlotBarrier | kSlotDraw : drawTimeOn() ? kSlotBarrier : 0;
	[self queueSlot:slot dwords:n];   // (_lastSlot stays the last draw's: its stream fence is what drainGfx checks)
	_gpuIdleSynced = (count == 0 || flushAfter);
	_slotPipe[slot] = nil;
	for (uint32_t c = 0; c < count; c++) {
		widenRange(_slotUse[slot][0], copies[c].dst, copies[c].bytes);
		if (copies[c].src)
			widenRange(_slotUse[slot][1], copies[c].src, copies[c].bytes);
	}
	if (_clComputeRun && _clRunTouchedHost)
		[self invalidateComputeL2];
	_overlapRun = NO;
	_runDepth = 0;
	_runStencil = 0;
	_runHiz = 0;
	_clComputeRun = NO;
	_clRunInvalidatedL2 = NO;
	_clRunTouchedHost = NO;
	[_drawnInFlight removeAllObjects];
	statAdd(kStatSelfReads, total ? 1 : 0);
	statAdd(kStatSelfReadBytes, total);
	statAdd(kStatBarriers, 1);
	return nil;
}

- (const rdna4_program_t *)mipPlanesKernel
{
	return [self planeProgram:&_mipPlanes named:"rdna4_mip_planes"];
}

- (const rdna4_program_t *)copyPlaneKernel
{
	return [self planeProgram:&_copyPlane named:"rdna4_copy_plane"];
}

- (const rdna4_program_t *)copyPlane4Kernel
{
	return [self planeProgram:&_copyPlane4 named:"rdna4_copy_plane4"];
}

// Twice the ring's slots: a layout comes round again only after its copy's slot was taken again, which waits for that copy to be done (a
// layout is written before its own copy takes a slot, hence the margin). With 256, copies queued at the wallpaper animation's start read
// layouts rewritten under them (a display tinted red for half a second, 2026-12-02).
enum { kCopyLayouts = 2 * kSlots };

- (BOOL)copyRowsByKernel:(uint64_t)from pitch:(uint64_t)fromPitch to:(uint64_t)to pitch:(uint64_t)toPitch rowBytes:(uint64_t)rowBytes
                    rows:(NSUInteger)rows error:(NSError **)why
{
	static const BOOL on = !diagEnv("RDNA4_KERNELCOPY") || atoi(diagEnv("RDNA4_KERNELCOPY"));
	static const char *const copy4Env = diagEnv("RDNA4_KERNELCOPY4");
	static const BOOL copy4On = !copy4Env || !copy4Env[0] || atoi(copy4Env) != 0;
	if (!on || !rows || !rowBytes || rows > UINT32_MAX)
		return NO;

	uint64_t unit = 0;
	if (!((from | to | fromPitch | toPitch | rowBytes) & 15))
		unit = 16;
	else if (copy4On && !((from | to | fromPitch | toPitch | rowBytes) & 3))
		unit = 4;
	else
		return NO;

	if (rowBytes / unit > (uint64_t)UINT32_MAX - 63 || fromPitch / unit > UINT32_MAX || toPitch / unit > UINT32_MAX)
		return NO;
	const __uint128_t srcSpan = (__uint128_t)(rows - 1) * fromPitch + rowBytes;
	const __uint128_t dstSpan = (__uint128_t)(rows - 1) * toPitch + rowBytes;
	if (srcSpan > (__uint128_t)UINT32_MAX * unit || dstSpan > (__uint128_t)UINT32_MAX * unit)
		return NO;

	const rdna4_program_t *k = unit == 16 ? [self copyPlaneKernel] : [self copyPlane4Kernel];
	const uint32_t user = k ? (k->rsrc2 >> 1) & 0x1f : 0;

	if (!k || !self.gfx || (k->rsrc2 & 1) || user != ((k->properties >> 3 & 1) ? 2u : 0u) || (k->properties & 1u << 1))
		return NO;

	uint32_t *layout = NULL;
	uint64_t layoutGpu = 0;

	@synchronized(self) {
		_copyLayouts = _copyLayouts ?: [[RDNA4MTLBuffer alloc] initWithDevice:self length:kCopyLayouts * 16 options:MTLResourceStorageModeShared];
		if (!_copyLayouts)
			return NO;
		const uint32_t at = _copyLayoutNext++ % kCopyLayouts;
		layout = (uint32_t *)_copyLayouts.contents + 4 * at;
		layoutGpu = _copyLayouts.gpuAddress + 16 * at;
	}

	layout[0] = (uint32_t)(rowBytes / unit), layout[1] = (uint32_t)rows, layout[2] = (uint32_t)(fromPitch / unit), layout[3] = (uint32_t)(toPitch / unit);
	const uint32_t size[3] = { 64, 1, 1 }, groups[3] = { (layout[0] + 63) / 64, layout[1], 1 };
	const struct { uint64_t buffers[3]; uint32_t dims[6]; uint64_t textures; } args =
	    { { from, to, layoutGpu }, { 64, 1, 1, layout[0], layout[1], 1 }, 0 };
	*why = [self dispatchOnRing:k groups:groups size:size args:(const uint8_t *)&args length:sizeof args indices:RDNA4IndexJob {}];
	return YES;
}

- (const rdna4_program_t *)planeProgram:(rdna4_program_t *)program named:(const char *)name
{
	@synchronized(self) {
		if (program->handle)
			return program;
		rdna4_info_t info;
		if (!_open || rdna4_info(&_gpu, &info) || !(info.flags & RDNA4_FLAG_DMA) || (info.flags & RDNA4_FLAG_WEDGED))
			return NULL;
		for (const MtlKernel &kernel : kMtlKernels) {
			if (!strcmp(kernel.name, name) && !rdna4_load(&_gpu, kernel.elf, kernel.size, kernel.name, program))
				return program;
		}
		return NULL;
	}
}

// As the PV host's stageTextures: an image instruction on an all-zero T# can stall the texture unit (an unbound slot hung WindowServer's
// first native draws and with them the gfx ring, 2026-11-20).
- (const rdna4_program_t *)resolveKernel:(BOOL)srgb
{
	const char *name = srgb ? "rdna4_resolve_srgb" : "rdna4_resolve";
	@synchronized(self) {
		rdna4_program_t *p = &_resolve[srgb ? 1 : 0];
		for (unsigned i = 0; !p->handle && i < kMtlKernelCount; i++)
			if (!strcmp(kMtlKernels[i].name, name) && rdna4_load(&_gpu, kMtlKernels[i].elf, kMtlKernels[i].size, name, p))
				return NULL;
		return p->handle ? p : NULL;
	}
}

- (void)spareImage:(uint32_t[8])t
{
	@synchronized(self) {
		if (!_spare.handle) {
			static const uint8_t zeros[65536] = {};
			if (rdna4_alloc(&_gpu, sizeof zeros, &_spare) || rdna4_write(&_gpu, &_spare, 0, zeros, sizeof zeros))
				_spare.handle = 0;
		}
	}
	linearImage(t, _spare.gpu, 42, 4 | 5 << 3 | 6 << 6 | 7 << 9, 1, 1, RDNA4_MTLC_SPARE_PITCH);
}

- (uint64_t)spareHandle
{
	@synchronized(self) {
		if (!_spareHandle) {
			uint32_t spare[8];
			[self spareImage:spare];
			_spareHandle = [self handle:0 words:spare count:8];
		}
		return _spareHandle;
	}
}

// ponytail: 32768 slots (1 MiB) for the process, its textures and samplers that were asked their gpuResourceID; a second slab if that runs out.
- (uint64_t)handle:(uint64_t)handle words:(const uint32_t *)words count:(unsigned)count
{
	static const NSUInteger kHandles = 32768;
	@synchronized(self) {
		if (!_handles) {
			uint32_t spare[8];
			[self spareImage:spare];
			_handles = [self newBufferWithLength:kHandles * 32 options:MTLResourceStorageModeShared];
			for (NSUInteger i = 0; _handles && i < kHandles; i++)
				memcpy((uint8_t *)_handles.contents + 32 * i, spare, 32);
			_freeHandles = [NSMutableIndexSet indexSetWithIndexesInRange:NSMakeRange(0, kHandles)];
		}
		if (!handle && _handles && _freeHandles.count) {
			const NSUInteger i = _freeHandles.firstIndex;
			[_freeHandles removeIndex:i];
			handle = _handles.gpuAddress + 32 * i;
		}
		if (handle)
			memcpy((uint8_t *)_handles.contents + (handle - _handles.gpuAddress), words, 4 * count);
		return handle;
	}
}

- (void)freeHandle:(uint64_t)handle
{
	if (!handle)
		return;
	uint32_t spare[8];
	[self spareImage:spare];
	@synchronized(self) {
		memcpy((uint8_t *)_handles.contents + (handle - _handles.gpuAddress), spare, 32);
		[_freeHandles addIndex:(NSUInteger)(handle - _handles.gpuAddress) / 32];
	}
}

- (uint64_t)spareBuffer
{
	if (_spare.gpu)   // (asked for each dispatch: not its T# built each time)
		return _spare.gpu;
	uint32_t t[8];
	[self spareImage:t];   // makes it
	return _spare.gpu;
}

- (uint64_t)defaultComputeTable
{
	@synchronized(self) {
		if (!_defaultComputeTable) {
			uint8_t table[0x400] = {};
			uint32_t spare[8];
			[self spareImage:spare];
			for (int i = 0; i < 16; i++)
				memcpy(table + RDNA4_MTLC_TABLE_TEXTURES + 32 * i, spare, 32);
			_defaultComputeTable = [self newBufferWithBytes:table length:sizeof table options:MTLResourceStorageModeShared];
		}
		return _defaultComputeTable.gpuAddress;
	}
}
- (dispatch_queue_t)work { return _work; }

// Waits for the draws submitted so far (on the work queue: before the CPU or the compute queue touches what they wrote, and at the end of
// a command buffer). The gfx fences are ordered, so the last one is enough; its stream's own fence word says the stream ran to its end.
// An idle barrier: the draws before it done, the caches flushed and the L2 written back (gpuBarrier's opening, a ring dispatch's ends).
- (uint32_t)idleBarrier:(uint32_t *)ib
{
	const uint32_t flags = Pm4::kReleaseGcrSeq | Pm4::kReleaseGcrGl2Wb | Pm4::kReleaseCachePolicy3 | Pm4::kEventCacheFlushTs | Pm4::kReleaseEventIndex5;
	if (pwsBarrierOn()) {
		// RELEASE_MEM: CACHE_FLUSH_AND_INV_TS + GL2_WB + SEQ, PWS_ENABLE(bit31)=1, event index 5, no memory write;
		// ACQUIRE_MEM: PWS_STAGE_SEL=CP_PFP(4) COUNTER=TS PWS_ENA2=1 COUNT=0, PWS_ENA=1, GCR_CNTL=0x10000 (SEQ_FORWARD only, no cache ops)
		const uint32_t pws[16] = {
			Pm4::header(Pm4::OpReleaseMem, 6), 0x80000000u | flags, 0, 0, 0, 0, 0, 0,
			0xc0065800u, 0x00022000u, 0xffffffffu, 0x01ffffffu, 0, 0, 0x80000000u, 0x00010000u
		};
		memcpy(ib, pws, sizeof pws);
		return 16;
	}
	const uint64_t word = _idle.gpu;
	const uint32_t seq = ++_idleSeq ?: ++_idleSeq;
	const uint32_t barrier[15] = { Pm4::header(Pm4::OpReleaseMem, 6), flags, Pm4::kReleaseData32, (uint32_t)word, (uint32_t)(word >> 32), seq, 0, 0,
		0xc0053c00u, 3u | 1u << 4 | 1u << 8, (uint32_t)word, (uint32_t)(word >> 32), seq, 0xffffffffu, 4 };
	memcpy(ib, barrier, sizeof barrier); return 15;
}

- (uint64_t)computeScratch:(uint32_t)privateBytes wave32:(BOOL)wave32 tmpring:(uint32_t *)tmpring
{
	constexpr uint32_t kWavesPerEngine = 256u, kEngines = 8u, kMaxWaveBytes = 64u << 10, kMargin = 256u;
	if (privateBytes == UINT32_MAX) {
		*tmpring = 0;
		return 0;
	}
	const uint64_t perWave = (((uint64_t)privateBytes + kMargin) * (wave32 ? 32u : 64u) + 255u) & ~255ull;
	if (perWave > kMaxWaveBytes) {
		*tmpring = 0;
		return 0;
	}
	if (!_csScratch.handle && rdna4_alloc(&_gpu, (uint64_t)kMaxWaveBytes * kWavesPerEngine * kEngines, &_csScratch))
		_csScratch = rdna4_buffer_t {};
	*tmpring = _csScratch.handle ? (kWavesPerEngine | (uint32_t)(perWave >> 8) << 12) : 0;
	return _csScratch.handle ? _csScratch.gpu : 0;
}

// User data other than the kernarg pointer stays with the kext's dispatch (rdna4_dispatch).
- (BOOL)canDispatchOnRing:(const rdna4_program_t *)k
{
	return [self canDispatchOnRing:k privateBytes:0];
}

- (BOOL)canDispatchOnRing:(const rdna4_program_t *)k privateBytes:(uint32_t)privateBytes
{
	// On for GL apps (Apple's renderer runs a kernel per draw: OpenMW spent over half its time in those round trips, and drew twice as
	// much on the ring, 2026-11-23) and OpenCL compute; elsewhere opt-in, not yet run under WindowServer. RDNA4_RINGDISPATCH=0 or 1 decides for a process.
	static const char *const env = diagEnv("RDNA4_RINGDISPATCH");
	const BOOL on = env ? atoi(env) == 1 : (gGlPrograms.load() || gClPrograms.load() || !isWindowServer());
	const uint32_t user = (k->rsrc2 >> 1) & 0x1f;
	if (!on || !self.gfx || user != ((k->properties >> 3 & 1) ? 2u : 0u) || (k->properties & 1u << 1))
		return NO;
	if (k->rsrc2 & 1) {
		if (privateBytes == UINT32_MAX)
			return NO;
		const uint64_t perWave = (((uint64_t)privateBytes + 256u) * ((k->properties & 1u << 10) ? 32u : 64u) + 255u) & ~255ull;
		if (perWave > (64u << 10))
			return NO;
	}
	return YES;
}

- (NSError *)flushConcurrentCompute
{
	if (!_clConcurrentOpen)
		return nil;
	if (_clComputeRun && _batchCount > 0 && _batchTail + 2 <= RDNA4_TRIRUN_PAGE / 4) {
		const uint32_t tailSlot = _batchFirst + _batchCount - 1;
		uint32_t *dst = [self batchTailDst];
		dst[0] = Pm4::header(Pm4::OpEventWrite, 0);
		dst[1] = 7u | 4u << 8;   // EVENT_WRITE: CS_PARTIAL_FLUSH, EVENT_INDEX 4
		_batchTail += 2;
		_batchPackedDwords += 2;
		_slotDwords[tailSlot] = _batchTail;
		if (!packIbOn())
			padSlot((uint32_t *)(_ibCpu + (uint64_t)tailSlot * RDNA4_TRIRUN_PAGE), _batchTail);
		if (!directPackIbOn())
			__sync_synchronize();
		_clConcurrentOpen = NO;
		return nil;
	}
	_clConcurrentOpen = NO;
	return [self flushBatch];
}

// As the kext's launch (src/compute.cpp), in a slot of the gfx ring: the draws before it waited for on the card (idle barrier), the
// caches invalidated (the draw stream's opening ACQUIRE_MEM), the program, its resources, the kernarg pointer in USER_DATA_0/1 (the
// kernargs in the slot's state page, past its stream fence word), DISPATCH_DIRECT as a compute packet (SHADER_TYPE 1), the idle barrier
// again for what reads its results. Register offsets: GC seg0 (src/gfxregs.hpp) + 0x1260 - SET_SH_REG's 0x2c00.
- (NSError *)dispatchOnRing:(const rdna4_program_t *)k groups:(const uint32_t[3])groups size:(const uint32_t[3])size args:(const uint8_t *)args length:(uint32_t)argsLength
                     indices:(RDNA4IndexJob)job
{
	return [self dispatchOnRing:k groups:groups size:size args:args length:argsLength indices:job privateBytes:0 concurrent:NO vramOnly:NO];
}

- (NSError *)dispatchOnRing:(const rdna4_program_t *)k groups:(const uint32_t[3])groups size:(const uint32_t[3])size args:(const uint8_t *)args length:(uint32_t)argsLength
                     indices:(RDNA4IndexJob)job privateBytes:(uint32_t)privateBytes
{
	return [self dispatchOnRing:k groups:groups size:size args:args length:argsLength indices:job privateBytes:privateBytes concurrent:NO vramOnly:NO];
}

- (NSError *)dispatchOnRing:(const rdna4_program_t *)k groups:(const uint32_t[3])groups size:(const uint32_t[3])size args:(const uint8_t *)args length:(uint32_t)argsLength
                     indices:(RDNA4IndexJob)job privateBytes:(uint32_t)privateBytes concurrent:(BOOL)concurrent vramOnly:(BOOL)vramOnly
{
	_deltaDrawStateValid = NO;
	_batchPreambleSet = NO; _batchPrimResetDirty = NO;
	const uint64_t kernargBytes = MAX((uint64_t)argsLength, k->kernargBytes);
	if (kernargBytes > kMiscBytes - 0x100)
		return rdna4Error([NSString stringWithFormat:@"a dispatch's %llu bytes of kernargs", kernargBytes], 0);
	uint64_t scratchVa = 0;
	uint32_t tmpring = 0;
	if (k->rsrc2 & 1) {
		scratchVa = [self computeScratch:privateBytes wave32:(k->properties & 1u << 10) != 0 tmpring:&tmpring];
		if (!scratchVa)
			return rdna4Error(@"allocating compute ring scratch", kIOReturnNoMemory);
	}
	const uint32_t lds = ((uint32_t)k->ldsBytes + 1023) / 1024 * 1024 / 512;   // ldsSizeField: 1 KiB granules in 512-byte units
	const uint32_t rsrc2 = ((uint32_t)k->rsrc2 & ~(0x1ffu << 15)) | lds << 15;
	const uint32_t curTmpring = (k->rsrc2 & 1) ? tmpring : 0;
	const uint64_t alignedKa = (kernargBytes + 63ull) & ~63ull;
	static const char *const chainEnv = getenv("RDNA4_CL_CHAIN");
	const BOOL clChainOn = !chainEnv || atoi(chainEnv) != 0;
	const BOOL inClCandidate = !job.outBytes && !_overlapRun && (gClPrograms.load() || !isWindowServer()) && clChainOn;
	if (inClCandidate && _clComputeRun && _batchCount > 0 && !drawTimeOn() &&
	    _batchTail + 66 <= RDNA4_TRIRUN_PAGE / 4 && _clPackOff + alignedKa <= kMiscBytes) {
		const uint32_t tailSlot = _batchFirst + _batchCount - 1;
		uint8_t *kernarg = _miscCpu + (uint64_t)tailSlot * kMiscBytes + _clPackOff;
		if (_clPackOff < kMiscTables)
			_tablesReady[tailSlot] = false;
		if (_clPackOff + kernargBytes > kMiscTables)
			_levelsReady[tailSlot] = false;
		memset(kernarg, 0, kernargBytes);
		memcpy(kernarg, args, argsLength);
		const uint64_t kernargGpu = _misc.gpu + (uint64_t)tailSlot * kMiscBytes + _clPackOff;
		const BOOL sameProg = _clProgGpu == k->gpu && _clRsrc1 == (uint32_t)k->rsrc1 && _clRsrc2 == rsrc2 && _clLds == lds;
		const BOOL needL2Inv = !vramOnly && !_clRunInvalidatedL2;
		if (!vramOnly)
			_clRunTouchedHost = YES;
		uint32_t ib[64], n = 0;
		if (!(_clConcurrentOpen && concurrent) || needL2Inv) {
			if (_clConcurrentOpen) {
				ib[n++] = Pm4::header(Pm4::OpEventWrite, 0);
				ib[n++] = 7u | 4u << 8;
				_clConcurrentOpen = NO;
			}
			// Inside a run that already invalidated, the shader caches GLK/GLV/GL1 only: a compute dispatch writes no graphics metadata,
			// and GLI_INV drops L0 (the instruction cache of the kernels still being dispatched). A program change adds GLI_INV.
			const uint32_t gcr = needL2Inv ? 0x0000c3b1u : (sameProg ? 0x00000380u : 0x00000381u);
			const uint32_t acquire[8] = { 0xc0065800u, 0, 0xffffffffu, 0x00ffffffu, 0, 0, 0x0000000au, gcr };
			memcpy(ib + n, acquire, sizeof acquire), n += 8;
			if (gcr == 0x0000c3b1u) {
				[self noteComputeL2Invalidated];
				_clRunInvalidatedL2 = YES;
			}
		}
		auto sh = [&](uint32_t reg, std::initializer_list<uint32_t> v) {
			ib[n++] = 0xc0007600u | (uint32_t)v.size() << 16;
			ib[n++] = reg;
			for (uint32_t x : v)
				ib[n++] = x;
		};
		if (!sameProg) {
			sh(0x20c, { (uint32_t)(k->gpu >> 8), (uint32_t)(k->gpu >> 40) });                               // COMPUTE_PGM_LO, HI
			sh(0x212, { (uint32_t)k->rsrc1, rsrc2 });                                                         // RSRC1, RSRC2 (LDS_SIZE)
			sh(0x228, { (uint32_t)k->rsrc3 });                                                                // RSRC3
		}
		if (curTmpring != _clTmpring) {
			sh(0x218, { curTmpring });                                                                        // COMPUTE_TMPRING_SIZE
			if (k->rsrc2 & 1)
				sh(0x210, { (uint32_t)(scratchVa >> 8), (uint32_t)(scratchVa >> 40) });                       // COMPUTE_DISPATCH_SCRATCH_BASE
		}
		if (_clSize[0] != size[0] || _clSize[1] != size[1] || _clSize[2] != size[2])
			sh(0x207, { size[0], size[1], size[2] });                                                         // COMPUTE_NUM_THREAD_X, Y, Z
		if ((k->rsrc2 >> 1) & 0x1f)
			sh(0x240, { (uint32_t)kernargGpu, (uint32_t)(kernargGpu >> 32) });                               // COMPUTE_USER_DATA_0, 1
		ib[n++] = 0xc0031502u;   // DISPATCH_DIRECT, SHADER_TYPE compute
		ib[n++] = groups[0], ib[n++] = groups[1], ib[n++] = groups[2];
		ib[n++] = 1u | 1u << 2 | (k->properties & 1u << 10 ? 1u << 15 : 0u);   // COMPUTE_SHADER_EN, FORCE_START_AT_000, CS_W32_EN
		if (concurrent) {
			_clConcurrentOpen = YES;
		} else {
			ib[n++] = Pm4::header(Pm4::OpEventWrite, 0), ib[n++] = 7u | 4u << 8;   // EVENT_WRITE: CS_PARTIAL_FLUSH, EVENT_INDEX 4
			_clConcurrentOpen = NO;
		}
		memcpy([self batchTailDst], ib, n * 4);
		_batchTail += n;
		_batchPackedDwords += n;
		_slotDwords[tailSlot] = _batchTail;
		if (!packIbOn())
			padSlot((uint32_t *)(_ibCpu + (uint64_t)tailSlot * RDNA4_TRIRUN_PAGE), _batchTail);
		if (!directPackIbOn())
			__sync_synchronize();
		_clPackOff += (uint32_t)alignedKa;
		_clProgGpu = k->gpu;
		_clRsrc1 = (uint32_t)k->rsrc1;
		_clRsrc2 = rsrc2;
		_clLds = lds;
		_clTmpring = curTmpring;
		_clSize[0] = size[0], _clSize[1] = size[1], _clSize[2] = size[2];
		return nil;
	}
	uint32_t slot = 0;
	NSError *taken = [self takeSlot:&slot];
	if (taken)
		return taken;
	uint8_t *kernarg = _miscCpu + (uint64_t)slot * kMiscBytes + 0x100;
	_tablesReady[slot] = false;
	if (0x100 + kernargBytes > kMiscTables)
		_levelsReady[slot] = false;
	memset(kernarg, 0, kernargBytes);
	memcpy(kernarg, args, argsLength);
	const uint64_t kernargGpu = _misc.gpu + (uint64_t)slot * kMiscBytes + 0x100;
	// Apple's GL renderer's fixIndexBuffer, inside a run of draws: while its memory is none that the run's draws and jobs have used, the draws
	// before it go on, and the draw after it needs it finished, nothing more (CS_PARTIAL_FLUSH). The run's first draw invalidated the caches.
	// GL reuses these outputs and counts on Metal's hazard tracking: about 3 % of the jobs write the indices of one of the 4 draws before them,
	// and written under a draw still reading them, that draw fetched vertices from wild addresses and its wave stopped (MEMVIOL, 2026-11-23).
	auto untouched = [&](uint64_t at, uint64_t bytes) {
		for (uint32_t i = 0; i < _runRanges; i++)
			if (at < _runRange[i][1] && _runRange[i][0] < at + bytes)
				return false;
		return true;
	};
	const BOOL inRun = job.outBytes && _overlapRun && _runRanges < kSlots && untouched(job.out, job.outBytes) && (!job.inBytes || untouched(job.in, job.inBytes));
	const BOOL inClChain = !inRun && !job.outBytes && (gClPrograms.load() || !isWindowServer()) && clChainOn;
	const BOOL clCont = inClChain && _clComputeRun && _batchCount > 0;
	if (!inClChain && !vramOnly)
		[self invalidateComputeL2];
	const BOOL needL2Inv = inClChain ? ((!clCont && !(keepComputeL2On() && _l2CleanForCompute.load(std::memory_order_acquire))) || (!vramOnly && !_clRunInvalidatedL2)) : YES;
	if (inRun)
		_runRange[_runRanges][0] = job.out, _runRange[_runRanges][1] = job.out + job.outBytes, _runRanges++;
	uint32_t ib[112], n = 0;
	if (_clConcurrentOpen && (!clCont || !concurrent || needL2Inv)) {
		ib[n++] = Pm4::header(Pm4::OpEventWrite, 0);
		ib[n++] = 7u | 4u << 8;
		_clConcurrentOpen = NO;
	}
	if (!(inRun || clCont || _gpuIdleSynced))
		n += [self idleBarrier:ib + n];
	uint32_t emittedGcr = 0;
	if (!inRun && (!(clCont && concurrent && _clConcurrentOpen) || needL2Inv)) {
		const uint32_t gcr = (inClChain && !needL2Inv) ? 0x00000381u : 0x0000c3b1u;
		emittedGcr = gcr;
		const uint32_t acquire[8] = { 0xc0065800u, 0, 0xffffffffu, 0x00ffffffu, 0, 0, 0x0000000au, gcr };
		memcpy(ib + n, acquire, sizeof acquire), n += 8;
		if (gcr == 0x0000c3b1u) {
			if (inClChain)
				[self noteComputeL2Invalidated];
			else
				[self invalidateComputeL2];
		}
	}
	auto sh = [&](uint32_t reg, std::initializer_list<uint32_t> v) {
		ib[n++] = 0xc0007600u | (uint32_t)v.size() << 16;
		ib[n++] = reg;
		for (uint32_t x : v)
			ib[n++] = x;
	};
	sh(0x20c, { (uint32_t)(k->gpu >> 8), (uint32_t)(k->gpu >> 40) });                               // COMPUTE_PGM_LO, HI
	sh(0x212, { (uint32_t)k->rsrc1, rsrc2 });                                                         // RSRC1, RSRC2 (LDS_SIZE)
	sh(0x228, { (uint32_t)k->rsrc3 });                                                                // RSRC3
	sh(0x215, { 0 });                                                                                 // COMPUTE_RESOURCE_LIMITS
	if (k->rsrc2 & 1) {
		sh(0x218, { tmpring });                                                                       // COMPUTE_TMPRING_SIZE
		sh(0x210, { (uint32_t)(scratchVa >> 8), (uint32_t)(scratchVa >> 40) });                       // COMPUTE_DISPATCH_SCRATCH_BASE
	} else {
		sh(0x218, { 0 });                                                                             // COMPUTE_TMPRING_SIZE
	}
	sh(0x216, { 0xffffffffu, 0xffffffffu });                                                         // STATIC_THREAD_MGMT_SE0, SE1
	sh(0x219, { 0xffffffffu, 0xffffffffu });                                                         // SE2, SE3
	sh(0x22b, { 0, 0, 0, 0 });                                                                        // SE4..SE7: none on Navi 48
	sh(0x204, { 0, 0, 0 });                                                                           // COMPUTE_START_X, Y, Z
	sh(0x207, { size[0], size[1], size[2] });                                                         // COMPUTE_NUM_THREAD_X, Y, Z
	if ((k->rsrc2 >> 1) & 0x1f)
		sh(0x240, { (uint32_t)kernargGpu, (uint32_t)(kernargGpu >> 32) });                           // COMPUTE_USER_DATA_0, 1
	ib[n++] = 0xc0031502u;   // DISPATCH_DIRECT, SHADER_TYPE compute
	ib[n++] = groups[0], ib[n++] = groups[1], ib[n++] = groups[2];
	ib[n++] = 1u | 1u << 2 | (k->properties & 1u << 10 ? 1u << 15 : 0u);   // COMPUTE_SHADER_EN, FORCE_START_AT_000, CS_W32_EN
	// The kernel done before the barrier: RELEASE_MEM implies only the vertex and pixel stages idle (Mesa's ac_barrier.c).
	if (inClChain && concurrent) {
		_clConcurrentOpen = YES;
	} else {
		ib[n++] = Pm4::header(Pm4::OpEventWrite, 0), ib[n++] = 7u | 4u << 8;   // EVENT_WRITE: CS_PARTIAL_FLUSH, EVENT_INDEX 4
		_clConcurrentOpen = NO;
	}
	if (inClChain) {
		_clComputeRun = YES;
		_overlapRun = NO;
		_runDepth = 0;
		_runStencil = 0;
		_runHiz = 0;
		if (!clCont)
			_clRunTouchedHost = !vramOnly;
		else if (!vramOnly)
			_clRunTouchedHost = YES;
		if (emittedGcr == 0x0000c3b1u)
			_clRunInvalidatedL2 = YES;
		else if (!clCont)
			_clRunInvalidatedL2 = NO;
		_clPackOff = 0x100 + (uint32_t)alignedKa;
		_clProgGpu = k->gpu;
		_clRsrc1 = (uint32_t)k->rsrc1;
		_clRsrc2 = rsrc2;
		_clLds = lds;
		_clTmpring = curTmpring;
		_clSize[0] = size[0], _clSize[1] = size[1], _clSize[2] = size[2];
	} else if (!inRun) {
		n += [self idleBarrier:ib + n];
		if (_clComputeRun && _clRunTouchedHost)
			[self invalidateComputeL2];
		_overlapRun = NO;
		_runDepth = 0;
		_runStencil = 0;
		_runHiz = 0;
		_clComputeRun = NO;
		_clRunInvalidatedL2 = NO;
		_clRunTouchedHost = NO;
	}
	memcpy([self slotIbDst:slot], ib, n * 4);
	if (!directPackIbOn())
		__sync_synchronize();
	// Packed dispatches append to this batch. Draws and copies do not clear its hint.
	_batchHasCompute = YES;
	_slotKind[slot] = drawTimeOn() ? kSlotDispatch : 0;
	[self queueSlot:slot dwords:n];   // (_lastSlot stays the last draw's: its stream fence is what drainGfx checks)
	if (!inClChain && !inRun)
		_gpuIdleSynced = YES;
	_slotPipe[slot] = nil;   // (no stream fence of its own: the batch's fence is what drainGfx waits for)
	if (job.outBytes) {
		widenRange(_slotUse[slot][0], job.out, job.outBytes);
		widenRange(_slotUse[slot][1], job.in, job.inBytes);
	} else {
		_slotUse[slot][0][0] = 0, _slotUse[slot][0][1] = UINT64_MAX;   // another kernel: it may write anything
	}
	return nil;
}

- (void)fencePassed:(uint64_t)fence
{
	uint64_t seen = _fencePassed.load();

	while (fence > seen && !_fencePassed.compare_exchange_weak(seen, fence))
		;
}

// The client's read-only seqno page (L1-A): the last gfx fence the card has written is visible without a syscall or the kext's lock.
- (void)refreshFencePassed
{
	uint32_t hw = 0;
	if (rdna4_peek_gfx_fence(&_gpu, &hw) && hw)
		[self fencePassed:hw];
}

- (uint64_t)vramRetireFence
{
	uint64_t sub = _submittedFence.load(std::memory_order_acquire);
	for (;;) {
		const uint32_t pending = _pendingBatch.load(std::memory_order_acquire);
		const uint64_t sub2 = _submittedFence.load(std::memory_order_acquire);
		if (sub == sub2)
			return pending ? sub + 1 : sub;
		sub = sub2;
	}
}

- (uint64_t)vramFencePassed
{
	[self refreshFencePassed];
	return _fencePassed.load(std::memory_order_acquire);
}

- (BOOL)indexMemoryBusy:(uint64_t)at bytes:(uint64_t)bytes
{
	[self refreshFencePassed];
	const uint64_t passed = _fencePassed.load();

	for (uint32_t s = 0; s < kSlots; s++) {
		if (_slotFence[s] && _slotFence[s] <= passed)   // (submitted and done; one not submitted yet has no fence)
			continue;

		for (int r = 0; r < 2; r++)
			if (at < _slotUse[s][r][1] && _slotUse[s][r][0] < at + bytes)
				return YES;
	}

	return NO;
}

// A learned fixIndexBuffer on the CPU, ahead of the slots in its batch: no slot of its own on the ring. The memory must be none that work still in
// flight reads or writes (GL reuses these outputs, see dispatchOnRing). The batch this job's draw goes in is submitted after this write and
// opens with ACQUIRE_MEM, so the card's caches hold nothing older of it.
- (BOOL)indicesOnCpu:(RDNA4MTLComputePipeline *)k job:(const RDNA4IndexJob &)j
{
	uint32_t kind = k.indexKinds;
	// Forms left that no job has told apart yet (a list's, a strip's and a fan's kernel write the same for one triangle): the list's,
	// while the job is one they write alike
	if ((kind & kIndexTriSeq) && !(kind & (kIndexQuadSeq | kIndexTri16)) && j.threads == 1 && *j.count >= 3)
		kind = kIndexTriSeq;
	if (cpuIndexMode() != 1 || !j.outCpu || k.indexChecks < 16 || __builtin_popcount(kind) != 1 || !indexFormCovers(kind, j))
		return NO;
	uint64_t inBytes, outBytes;
	indexBytes(kind, j, &inBytes, &outBytes);
	if (inBytes && j.in < j.out + outBytes && j.out < j.in + inBytes)
		return NO;
	if ([self indexMemoryBusy:j.out bytes:outBytes] || (inBytes && [self indexMemoryBusy:j.in bytes:inBytes])) {
		statAdd(kStatIndexBusy, 1);
		return NO;
	}
	return fixIndices(kind, j, j.outCpu);
}

// After a job on the card: which forms its result matches. The first 16 of a pipeline's jobs (more while two forms still match, up to 256);
// RDNA4_CPUINDEX=2 every job, and logs a pipeline that stops matching.
- (NSError *)learnIndices:(RDNA4MTLComputePipeline *)k job:(const RDNA4IndexJob &)j
{
	const int mode = cpuIndexMode();
	const uint32_t before = k.indexKinds, checks = k.indexChecks;
	const BOOL learning = checks < 16 || (__builtin_popcount(before) > 1 && checks < 256);
	if (!j.outCpu || !j.threads || !before || !(mode == 2 || (mode == 1 && learning)))
		return nil;
	if (NSError *why = [self drainGfx])
		return why;
	const uint64_t bytes = MIN(24 * j.threads, j.outRoom);
	std::vector<uint8_t> mine(bytes);
	uint32_t kinds = before;
	for (uint32_t kind = 1; kind <= kIndexKindLast; kind <<= 1) {
		if (!(kinds & kind))
			continue;
		memcpy(mine.data(), j.outCpu, bytes);
		if (!indexFormCovers(kind, j) || !fixIndices(kind, j, mine.data()) || memcmp(mine.data(), j.outCpu, bytes))
			kinds &= ~kind;
	}
	k.indexKinds = kinds;
	k.indexChecks = checks + 1;
	if (kinds != before && (!kinds || mode == 2))
		RLOG(@"RDNA4MTL: fixIndexBuffer %p: forms 0x%x -> 0x%x after %u jobs (this one %llu primitives, count %u)", k, before, kinds, checks + 1,
		     j.threads, *j.count);
	else if (checks + 1 == 16 && __builtin_popcount(kinds) == 1)
		RLOG(@"RDNA4MTL: fixIndexBuffer %p: form 0x%x learned", k, kinds);
	return nil;
}

// A command buffer's end. RDNA4_ASYNCDONE=0 or 1 decides for a process; by default a GL app's and WindowServer's end on their own queue, in
// order, while the work queue goes on to the next. One that cannot (it has surfaces to write back or drawables to present) drains, after those before it ended.
- (void)finishAfterDraws:(void (^)(NSError *))finish canOverlap:(BOOL)canOverlap
{
	static const char *const env = getenv("RDNA4_ASYNCDONE");
	if (!canOverlap || !(env ? atoi(env) == 1 : gGlPrograms.load() || heldOn() || !isWindowServer())) {
		NSError *drained = [self drainGfx];
		if (_finishing)
			dispatch_sync(_finishing, ^{});
		finish(drained);
		return;
	}
	NSError *flushed = [self flushBatch];
	const uint64_t fence = _lastFence;
	if (!_finishing)
		_finishing = dispatch_queue_create("RDNA4MTL finishing", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
	rdna4_t *gpu = &_gpu;
	dispatch_async(_finishing, ^{
		const kern_return_t kr = !flushed && fence ? rdna4_wait_gfx_fence(gpu, fence, 2000, NULL) : KERN_SUCCESS;
		if (!kr && !flushed)
			[self fencePassed:fence];
		finish(flushed ?: kr ? rdna4Error(@"waiting for a command buffer's draws", kr) : nil);
	});
}

- (dispatch_queue_t)finishing { return _finishing; }

- (void)drainForUnload
{
	if (dispatch_get_specific(&kWorkQueueKey)) {
		[self drainGfx];
		if (_finishing)
			dispatch_sync(_finishing, ^{});
	} else {
		dispatch_sync(_work, ^{
			[self drainGfx];
			if (_finishing)
				dispatch_sync(_finishing, ^{});
		});
	}
}

- (NSError *)drainGfx
{
	NSError *flushed = [self flushBatch];
	if (flushed)
		return flushed;
	if (NSError *sdma = [self waitPendingSdma])
		return sdma;
	if (!_lastFence)
		return nil;
	[_drawnInFlight removeAllObjects];
	_runDepth = 0;
	_runStencil = 0;
	_runHiz = 0;
	const uint64_t fence = _lastFence;
	const BOOL drew = _drawsInFlight;
	_drawsInFlight = NO;
	uint32_t streamFence = 0;
	uint64_t fences[kSlots];
	memcpy(fences, _slotFence, sizeof fences);
	_lastFence = 0;
	memset(_slotFence, 0, sizeof _slotFence);
	const uint64_t t0 = nowUs();
	kern_return_t kr = rdna4_wait_gfx_fence(&_gpu, fence, 2000, NULL);
	statAdd(kStatDrainUs, nowUs() - t0);
	if (!kr)
		[self fencePassed:fence];
	if (!kr)
		streamFence = *(volatile uint32_t *)(_miscCpu + (uint64_t)_lastSlot * kMiscBytes);
	if (kr) {
		NSMutableArray *inFlight = [NSMutableArray array];
		for (uint32_t i = 0; i < kSlots; i++)
			if (fences[i] && _slotPipe[i])
				[inFlight addObject:[NSString stringWithFormat:@"%llu %@ (%u vertices x %u, %ux%u format %u)", fences[i], _slotPipe[i].names,
				                                               _slotWhat[i][0], _slotWhat[i][1], _slotWhat[i][2], _slotWhat[i][3], _slotWhat[i][4]]];
		return rdna4Error([NSString stringWithFormat:@"waiting for the draws (fence %llu; in flight: %@)", fence,
		                                             [inFlight componentsJoinedByString:@"; "]], kr);
	}
	memset(_slotUse, 0, sizeof _slotUse);
	// The last stream's own fence can show a few microseconds after the batch's (2 us, MetalGraphicsPlayground's MSAA sample, about 1
	// drain in 1000, 2026-11-24): its pixels are written back before it, so it is waited for (up to 2 ms) before the draws count as done
	// for the CPU. ("the draws finished but the last stream's fence reads 0" before, the command buffer failed.)
	for (const uint64_t s0 = nowUs(); drew && streamFence != 1 && nowUs() - s0 < 2000;)
		streamFence = *(volatile uint32_t *)(_miscCpu + (uint64_t)_lastSlot * kMiscBytes);
	if (drew && streamFence != 1)
		return rdna4Error([NSString stringWithFormat:@"the draws finished but the last stream's fence reads %u", streamFence], 0);
	_gpuIdleSynced = YES;
	return nil;
}

// One draw, submitted (not waited for: drainGfx): the PV host's runDraw for a single-sampled target of a colourInfo format, blended or not.
- (NSError *)draw:(const RDNA4Draw *)d pipeline:(RDNA4MTLRenderPipeline *)p target:(RDNA4MTLTexture *)t beside:(const RDNA4Beside *)beside
{
	return [self draw:d pipeline:p target:t beside:beside leadingBarrier:NO finishBarrier:NO];
}

- (NSError *)draw:(const RDNA4Draw *)d pipeline:(RDNA4MTLRenderPipeline *)p target:(RDNA4MTLTexture *)t beside:(const RDNA4Beside *)beside
    finishBarrier:(BOOL)finishBarrier
{
	return [self draw:d pipeline:p target:t beside:beside leadingBarrier:NO finishBarrier:finishBarrier];
}
- (NSError *)draw:(const RDNA4Draw *)d pipeline:(RDNA4MTLRenderPipeline *)p target:(RDNA4MTLTexture *)t beside:(const RDNA4Beside *)beside
    leadingBarrier:(BOOL)leadingBarrier finishBarrier:(BOOL)finishBarrier
{
	if (d->type > 4 || !d->count || !d->instances || d->count > (1u << 24))
		return rdna4Error([NSString stringWithFormat:@"a draw of %u vertices, type %u, %u instances: not run", d->count, d->type, d->instances], 0);
	// a pipeline with no format at the attachment the pass has a texture for: Metal writes no colour there (MetalGraphicsPlayground's
	// depth prepasses into its G-buffer pass)
	const MTLPixelFormat format = [p formatOf:d->attachment];
	const BOOL unformatted = format == MTLPixelFormatInvalid;
	if (!d->depthOnly && !unformatted && format != t.pixelFormat)
		return rdna4Error([NSString stringWithFormat:@"the pipeline's colour attachment %u format %lu is not the target's %lu", d->attachment,
		                                             (unsigned long)format, (unsigned long)t.pixelFormat], 0);
	// How many targets the fragment code exports (mrtExports), and those of attachments 1 on drawn here (beside); the rest masked off
	const uint32_t exports = p.mrtExports && !p.exportsNothing ? (uint32_t)__builtin_popcount(p.mrtExports) : 1;
	__unsafe_unretained RDNA4MTLTexture *other[8] = {};
	for (uint32_t k = 1; beside && k < exports; k++)
		if ((other[k] = beside->at[k]) && ([p formatOf:k] != other[k].pixelFormat || other[k].gpuBase & 0xff))
			return rdna4Error([NSString stringWithFormat:@"the pipeline's colour attachment %u cannot be drawn beside the first", k], 0);
	// (RDNA4_NODRAW, a measurement) the draw dropped before it is built: what the app makes of a frame without this path's CPU and card time
	static const BOOL noDraw = getenv("RDNA4_NODRAW") != nullptr;
	if (noDraw)
		return nil;
	static uint32_t ib[RDNA4_TRIRUN_PAGE / 4];   // staging for draws not built directly in the packed IB (work queue only)
	static uint64_t misc[kMiscBytes / 8];   // staging for RDNA4_DIRECT_MISC=0
	// Draws into the same targets overlap on the card across both GL and native Metal apps (WindowServer, Chrome, Electron): each used to
	// flush caches and drain behind every draw. Switching target/depth/stencil ends the run with a barrier, as does batch end. RDNA4_OVERLAP=0 or 1 decides.
	static const char *const overlapEnv = getenv("RDNA4_OVERLAP");
	// (A shader that writes memory or reads colour attachment 0 via framebuffer fetch is not in a run: draws after it need its output flushed.)
	const BOOL overlap = (overlapEnv ? atoi(overlapEnv) == 1 : YES) && !((p.vs[7] | p.ps[7]) >> 17 & 1);
	bool moved = t.gpuBase != _runColour[0];
	for (uint32_t k = 1; k < exports; k++)
		moved |= other[k] && other[k].gpuBase != _runColour[k];
	if (_clComputeRun)
		if (NSError *why = [self flushBatch])
			return why;
	[self invalidateComputeL2];
	const bool depthMoved = (d->depthGpu && _runDepth && d->depthGpu != _runDepth) ||
	                        (d->stencilGpu && _runStencil && d->stencilGpu != _runStencil) ||
	                        ((_runHiz || _runDepth) && d->hizGpu != _runHiz);
	if (!leadingBarrier && _overlapRun && (!overlap || moved || depthMoved || (d->indexGpu && _runRanges >= kSlots)))
		if (NSError *why = [self gpuBarrier:NULL count:0])
			return why;
	uint32_t slot = 0;
	NSError *taken = [self takeSlot:&slot];
	if (taken)
		return taken;
	const BOOL needLeading = leadingBarrier && (_lastFence || _batchCount) && !_gpuIdleSynced;
	// A slot taken and left out (a return below before queueSlot) is queued as NOPs: a batch is its slots' pages one after the other, and
	// the card ran the page left in the run (zeros) and hung the gfx ring for good (a depth-only pass's empty scissor, 2026-11-22).
	struct Pad {
		__unsafe_unretained RDNA4MTLDevice *device;
		uint32_t slot;
		bool queued;
		~Pad() { if (!queued) [device queueSlot:slot dwords:0]; }
	} pad = { self, slot, false };
	uint64_t t0 = nowUs();
	kern_return_t kr = KERN_SUCCESS;
	const uint64_t miscGpu = _misc.gpu + (uint64_t)slot * kMiscBytes;
	const uint32_t *vs = p.vs, *ps = p.ps, outs = p.outs, ins = p.ins;
	const BOOL noColour = (ps[7] >> 31) || p.exportsNothing || d->depthOnly || unformatted;
	// dual-source blending (the fragment header's bit 18: the colour and its [[color(0), index(1)]]; Sublime Text's subpixel text through
	// Apple's GL-on-Metal renderer), as the PV host: both exports in the colour's format and in CB_SHADER_MASK, DISABLE_DUAL_QUAD, no SX
	// blend optimisation
	const BOOL dualSource = (ps[7] >> 18 & 1) && !noColour;
	const BOOL depthOut = ps[7] >> 19 & 1;   // the fragment shader exports its depth (MRTZ)
	// KILL_ENABLE: any fragment shader may discard (discard_fragment, alpha to coverage, a cut-out shadow caster); without it the depth
	// block wrote the depth of fragments the shader then discarded (early Z): Daggerfall Unity's billboards white, their light falling on
	// the depth of their transparent texels (2026-11-22)
	const BOOL fastDepthClear = d->depthOnly && noColour && !depthOut && !((p.vs[7] | p.ps[7]) >> 17 & 1) && !p.alphaToCoverage && (d->depthGpu || d->stencilGpu);
	const BOOL sideEffectPs = (ps[7] >> 17 & 1) != 0;
	const BOOL mayKill = !earlyZOn() || !p.noKill || p.alphaToCoverage;
	const BOOL fastNoColour = noColour && !depthOut && !sideEffectPs && !mayKill && (d->depthGpu || d->stencilGpu);
	const uint32_t dbShader = (fastNoColour || fastDepthClear)
	                        ? 0x10u
	                        : ((noColour ? 0x600u : 0x10u) | (mayKill ? 0x40u : 0u));
	// Blending as the PV host's runDraw: the colour pass and, when alpha's equation differs and both are written, an alpha-only pass after it
	// (the card ignores SEPARATE_ALPHA_BLEND). ponytail: a colour factor reading destination alpha sees the alpha from before the draw.
	const uint32_t *blend = [p blendOf:d->attachment];
	const uint32_t mask = (blend[9] >> 3 & 1) | (blend[9] >> 1 & 2) | (blend[9] << 1 & 4) | (blend[9] << 3 & 8);   // Metal's A, B, G, R bits
	const BlendPass rgbPass(blend[3], blend[4], blend[5]), alphaPass(blend[6], blend[7], blend[8]);
	const bool split = blend[2] && rgbPass.control != alphaPass.control && (mask & 7) && (mask & 8);
	const BlendPass &first = mask & 7 ? rgbPass : alphaPass;
	// The other targets' write masks (CB_TARGET_MASK's bits, of both passes) and blending, each as the first's
	uint32_t besideMask = 0, besideAlpha = 0, control[8] = {}, opt[8] = {}, alphaControl[8] = {}, alphaOpt[8] = {};
	for (uint32_t k = 1; k < exports; k++) {
		opt[k] = 0x06000600u;
		if (!other[k])
			continue;
		const uint32_t *b = [p blendOf:k];
		const uint32_t m = (b[9] >> 3 & 1) | (b[9] >> 1 & 2) | (b[9] << 1 & 4) | (b[9] << 3 & 8);
		const BlendPass rgb(b[3], b[4], b[5]), alpha(b[6], b[7], b[8]);
		const bool two = b[2] && rgb.control != alpha.control && (m & 7) && (m & 8);
		const BlendPass &one = m & 7 ? rgb : alpha;
		besideMask |= (two ? m & 7 : m) << 4 * k;
		if (b[2])
			control[k] = one.control, opt[k] = one.opt;
		if (two)
			besideAlpha |= (m & 8) << 4 * k, alphaControl[k] = alpha.control, alphaOpt[k] = alpha.opt;
	}
	const uint32_t sx = d->scissor[0], sy = d->scissor[1], sx2 = MIN(sx + d->scissor[2], (uint32_t)t.width), sy2 = MIN(sy + d->scissor[3], (uint32_t)t.height);
	if (sx >= sx2 || sy >= sy2)
		return nil;   // nothing inside the scissor rectangle
	const uint64_t rings = self.gfxRings;
	const uint32_t width = (uint32_t)t.width, height = (uint32_t)t.height, pitch = (uint32_t)(t.rowBytes / t.bpp);
	const float *v = d->viewport;
	// Metal's point, line, line strip, triangle, triangle strip: DI_PT_* and the NGG stage's output primitive
	static const uint32_t kPrimitive[5][2] = { { 1, 0 }, { 2, 1 }, { 3, 1 }, { 4, 2 }, { 6, 2 } };
	// As the PV host's patch table. Multisampling (a 2x or 4x target; else one sample): CB_COLOR0_ATTRIB NUM_FRAGMENTS, ATTRIB3 COLOR_SW_MODE
	// 64KB_2D, PA_SC_AA_CONFIG MSAA_NUM_SAMPLES and MSAA_EXPOSED_SAMPLES, PA_SC_MODE_CNTL_0 MSAA_ENABLE, DB_EQAA, the centroid order and the
	// sample positions of a quad's four pixels (radeonsi's si_state_msaa.c), PA_SC_SAMPLE_PROPERTIES.MAX_SAMPLE_DIST (RADV's).
	static const uint32_t kLocs[3] = { 0, 0x0000cc44u, 0x622ae6aeu }, kCentroid[3] = { 0, 0x10101010u, 0x32103210u }, kMaxDist[3] = { 0, 4, 6 };
	const uint32_t logSamples = t.samples == 4 ? 2 : t.samples == 2 ? 1 : 0;
	const struct { uint32_t opcode, reg, value; } patch[] = {
		// SPI_SHADER_PGM_RSRC1, RSRC2 of the GS and PS; RSRC2's USER_SGPR: 4 for the vertex stage (and ES_VGPR_COMP_CNT 1: InstanceID
		// in v4), 2 for the fragment stage (air2amdgpu.cpp)
		{ 0x76, 0x8a, vs[3] }, { 0x76, 0x8b, (vs[4] & ~0x3003eu) | 4u << 1 | 1u << 16 },
		{ 0x76, 0x0a, ps[3] }, { 0x76, 0x0b, (ps[4] & ~0x3003eu) | 2u << 1 },
		{ 0x69, 0x197, ps[5] }, { 0x69, 0x198, ps[6] },                   // SPI_PS_INPUT_ENA, SPI_PS_INPUT_ADDR
		{ 0x69, 0x31e, (pitch - 1) << 16 | (height - 1) },               // CB_COLOR0_ATTRIB2: MIP0_WIDTH (the pitch), MIP0_HEIGHT
		{ 0x69, 0x31c, fdccControl(t.dcc, logSamples) },                // CB_COLOR0_FDCC_CONTROL: 256B blocks, fragment compression for MSAA
		{ 0x69, 0x3b0, colourInfo((uint32_t)t.pixelFormat, isBgra(t.pixelFormat)) },   // CB_COLOR0_INFO
		{ 0x69, 0x82, (width - 1) | (height - 1) << 16 },                // PA_SC_WINDOW_SCISSOR_BR (inclusive)
		{ 0x69, 0x94, sx | sy << 16 }, { 0x69, 0x95, (sx2 - 1) | (sy2 - 1) << 16 },   // PA_SC_VPORT_SCISSOR_0_TL, _BR: the scissor, BR inclusive
		{ 0x69, 0x10f, floatBits(v[2] / 2) }, { 0x69, 0x110, floatBits(v[0] + v[2] / 2) },    // PA_CL_VPORT_XSCALE, XOFFSET
		{ 0x69, 0x111, floatBits(-v[3] / 2) }, { 0x69, 0x112, floatBits(v[1] + v[3] / 2) },   // YSCALE (Metal's y up), YOFFSET
		{ 0x79, 0x242, kPrimitive[d->type][0] }, { 0x79, 0x266, kPrimitive[d->type][1] },     // VGT_PRIMITIVE_TYPE, VGT_GS_OUT_PRIM_TYPE
		{ 0x76, 0x31, outs ? (outs - 1) | ins << 11 : 0x400u },          // SPI_SHADER_GS_OUT_CONFIG_PS
		{ 0x69, 0x207, 0x00000240u | (d->openGLClip ? d->faceCull : 4u) | (d->provokingLast ? 1u << 19 : 0) },   // PA_SU_SC_MODE_CNTL: clockwise front, or an OpenGL draw's winding and culled faces; PROVOKING_VTX_LAST
		{ 0x69, 0x1e0, blend[2] ? first.control : 0 },                   // CB_BLEND0_CONTROL
		{ 0x69, 0x1d8, dualSource ? 0u : blend[2] ? first.opt : 0x06000600u },   // SX_MRT0_BLEND_OPT: else BLEND_DISABLED; NONE for dual source
		{ 0x69, 0x216, dualSource ? 0x00cc0011u : 0x00cc0010u },         // CB_COLOR_CONTROL: ROP3 copy, MODE normal; DISABLE_DUAL_QUAD
		{ 0x69, 0x214, noColour ? 0u : (split ? mask & 7 : mask) | besideMask },   // CB_TARGET_MASK
		// SPI_SHADER_COL_FORMAT: 32_ABGR (both sources, or every target the code exports to)
		{ 0x69, 0x195, exports > 1 ? 0x99999999u >> (32 - 4 * exports) : noColour ? 0u : dualSource ? 0x99u : 9u },
		{ 0x69, 0x215, exports > 1 ? 0xffffffffu >> (32 - 4 * exports) : dualSource ? 0xffu : 0xfu },   // CB_SHADER_MASK: the exports' channels
		// DB_SHADER_CONTROL; with the shader's depth Z_EXPORT_ENABLE and LATE_Z (Z_ORDER 0); SPI_SHADER_Z_FORMAT 32_R for it, else ZERO
		{ 0x69, 0x1b, depthOut ? (dbShader & ~0x30u) | 1u : dbShader },
		{ 0x69, 0x194, depthOut ? 1u : 0u },
		{ 0x69, 0x31b, logSamples }, { 0x69, 0x31f, 0x01000000u | (logSamples || t.tiled2D ? 3u << 15 : 0u) }, { 0x69, 0x2f8, logSamples | logSamples << 20 },
		{ 0x69, 0x292, 0x22u | (logSamples ? 1u : 0u) }, { 0x69, 0x1e, 0x00110000u | logSamples << 8 | logSamples << 12 },
		{ 0x69, 0x2fc, kCentroid[logSamples] }, { 0x69, 0x2fd, kCentroid[logSamples] }, { 0x69, 0x2fe, kLocs[logSamples] },
		{ 0x69, 0x302, kLocs[logSamples] }, { 0x69, 0x306, kLocs[logSamples] }, { 0x69, 0x30a, kLocs[logSamples] }, { 0x69, 0x317, kMaxDist[logSamples] },
	};
	// The draw in place of the template's DRAW_INDEX_AUTO: blend colour, the fragment inputs, the stages' tables (USER_DATA_GS_0/1, _PS_0/1),
	// the first vertex and base instance (USER_DATA_GS_2/3), NUM_INSTANCES, DRAW_INDEX_AUTO.
	uint32_t seq[512], m = 0;
#define PUT(x) (seq[m++] = (x))
	if (d->depthGpu || d->stencilGpu) {   // the depth and stencil tests, as the PV host's (src/pvgpu.cpp runDraw)
		PUT(0xc0026900u), PUT(0x001), PUT(0), PUT(0);   // DB_DEPTH_VIEW, DB_DEPTH_VIEW1: slice 0, mip 0
		PUT(0xc00b6900u), PUT(0x005);                   // DB_DEPTH_SIZE_XY, DB_Z_INFO, DB_STENCIL_INFO, Z read/write and stencil bases
		PUT((d->depthWidth - 1) | (d->depthHeight - 1) << 16);
		PUT((d->depthGpu ? 3 | 3u << 4 : 0) | logSamples << 2);   // Z_32_FLOAT, SW_64KB_2D (else Z_INVALID), NUM_SAMPLES as the colour's
		PUT(d->stencilGpu ? 1 | 3u << 4 | 1u << 29 : 0);         // STENCIL_8, SW_64KB_2D, TILE_STENCIL_DISABLE (else STENCIL_INVALID)
		const uint64_t bases[4] = { d->depthGpu, d->depthGpu, d->stencilGpu, d->stencilGpu };
		for (int i = 0; i < 4; i++)
			PUT((uint32_t)(bases[i] >> 8)), PUT((uint32_t)(bases[i] >> 40));
		PUT(0xc0026900u), PUT(0x01c);   // DB_DEPTH_CONTROL: the stencil's part, Z_ENABLE, Z_WRITE_ENABLE, ZFUNC; DB_STENCIL_CONTROL
		PUT((d->stencilGpu ? d->stencilDepthControl : 0) | (d->depthGpu ? 2u | (d->depthWrite ? 4u : 0u) | d->depthCompare << 4 : 0));
		PUT(d->stencilGpu ? d->stencilControl : 0);
		if (d->stencilGpu)   // DB_STENCIL_REF, DB_STENCIL_OPVAL (1: the increments' step), DB_STENCIL_READ_MASK, DB_STENCIL_WRITE_MASK
			PUT(0xc0046900u), PUT(0x022), PUT(d->stencilRef), PUT(0x101), PUT(d->stencilReadMask), PUT(d->stencilWriteMask);
	}
	if (d->hizGpu) {
		PUT(0xc0016900u), PUT(0x2e5), PUT(1u | (3u << 2));   // PA_SC_HIZ_INFO: SURFACE_ENABLE=1, FORMAT=0 unorm16, SW_MODE=SW_64KB_2D (3)
		PUT(0xc0036900u), PUT(0x2e7);                         // PA_SC_HIZ_BASE, PA_SC_HIZ_BASE_EXT, PA_SC_HIZ_SIZE_XY
		PUT((uint32_t)(d->hizGpu >> 8));
		PUT((uint32_t)(d->hizGpu >> 40) & 0xffu);
		PUT((d->hizWidth - 1) | ((d->hizHeight - 1) << 16));
		PUT(0xc0016900u), PUT(0x293), PUT(0x060201b1u);       // PA_SC_MODE_CNTL_1: WALK_ALIGN8_PRIM_FITS_ST=0 with HiZ
	} else if (_hwHizEnabled) {
		PUT(0xc0016900u), PUT(0x2e5), PUT(0);                 // PA_SC_HIZ_INFO: SURFACE_ENABLE=0
		PUT(0xc0016900u), PUT(0x293), PUT(0x060201b5u);       // PA_SC_MODE_CNTL_1: WALK_ALIGN8_PRIM_FITS_ST=1
	}
	if (d->depthGpu) {   // the viewport's depth range: z = znear + ndc z (Metal's 0..1) * (zfar - znear), kept between the two
		// OpenGL's ndc z is -1..1 (DX_CLIP_SPACE_DEF off). Its renderer hands over the middle of its depth range as znear and the far end as
		// zfar, so scale and offset are Metal's, and the depths kept start as far before the middle as zfar is past it. Clipped as Metal's,
		// everything in the near half was gone (Minecraft 26.3 showed sky and no terrain, 2026-12-04)
		const bool gl = d->openGLClip;
		const float zn = d->depthRange[0], zf = d->depthRange[1], from = gl ? 2 * zn - zf : zn;
		PUT(0xc0026900u), PUT(0x113), PUT(floatBits(zf - zn)), PUT(floatBits(zn));   // PA_CL_VPORT_ZSCALE, ZOFFSET
		PUT(0xc0026900u), PUT(0x115), PUT(floatBits(fminf(from, zf))), PUT(floatBits(fmaxf(from, zf)));   // PA_SC_VPORT_ZMIN_0, ZMAX_0
		PUT(0xc0016900u), PUT(0x204), PUT(1u << 24 | (gl ? 0 : 1u << 19));   // PA_CL_CLIP_CNTL: DX_LINEAR_ATTR_CLIP_ENA, DX_CLIP_SPACE_DEF
	}
	PUT(0xc0046900u), PUT(0x105);   // CB_BLEND_RED .. ALPHA
	for (int i = 0; i < 4; i++)
		PUT(floatBits(d->blendColour[i]));
	if (ins) {
		PUT(0xc0006900u | ins << 16), PUT(0x199);
		for (uint32_t k = 0; k < ins; k++)
			PUT(p.inputCntl[k]);
	}
	PUT(0xc0016900u), PUT(0x191), PUT(p.sprite ? 0x86bu : 0x869u);   // SPI_INTERP_CONTROL_0
	const uint32_t staticEnd = m;
	for (unsigned st = 0; st < 2; st++) {
		const uint64_t table = miscGpu + 0x400 + 0x400 * st;
		PUT(0xc0027600u), PUT(st ? 0x0c : 0x8c), PUT((uint32_t)table), PUT((uint32_t)(table >> 32));
	}
	if (d->indexGpu) {   // VGT_INDEX_TYPE (SET_UCONFIG_REG_INDEX, as RADV)
		PUT(0xc0017a00u), PUT(0x243 | 2u << 28), PUT(d->indexBytes == 4 ? 1 : 0);
		if (d->type == 2 || d->type == 4) {   // Metal's primitive restart for indexed strips (the PV host's): GE_MULTI_PRIM_IB_RESET_EN, the index
			PUT(0xc0017900u), PUT(0x24b), PUT(5);
			PUT(0xc0016900u), PUT(0x103), PUT(d->indexBytes == 4 ? 0xffffffffu : 0xffffu);
		}
	}
	// CB_COLOR1 .. 7 of the other targets, as the patches above set CB_COLOR0's: BASE, VIEW, VIEW2, ATTRIB, FDCC_CONTROL and ATTRIB2,
	// ATTRIB3 nine registers apart a target; BASE_EXT, INFO and the blending's one apart. The stream's own writes leave their INFO invalid
	for (uint32_t k = 1; k < exports; k++) {
		__unsafe_unretained RDNA4MTLTexture *o = other[k];
		if (!o)
			continue;
		PUT(0xc0056900u), PUT(0x318 + 9 * k), PUT((uint32_t)(o.gpuBase >> 8)), PUT(0), PUT(0), PUT(logSamples), PUT(fdccControl(o.dcc, logSamples));
		PUT(0xc0026900u), PUT(0x31e + 9 * k), PUT(((uint32_t)(o.rowBytes / o.bpp) - 1) << 16 | ((uint32_t)o.height - 1));
		PUT(0x01000000u | (logSamples || o.tiled2D ? 3u << 15 : 0u));
		PUT(0xc0016900u), PUT(0x390 + k), PUT((uint32_t)(o.gpuBase >> 40) & 0xff);
		PUT(0xc0016900u), PUT(0x3b0 + k), PUT(colourInfo((uint32_t)o.pixelFormat, isBgra(o.pixelFormat)));
		PUT(0xc0016900u), PUT(0x1e0 + k), PUT(control[k]);
		PUT(0xc0016900u), PUT(0x1d8 + k), PUT(opt[k]);
	}
	for (uint32_t pass = 0; pass < (split || besideAlpha ? 2u : 1u); pass++) {
		if (pass) {   // the alpha pass
			const uint32_t regs[3][2] = { { 0x1e0, alphaPass.control }, { 0x1d8, alphaPass.opt }, { 0x214, (split ? mask & 8 : 0) | besideAlpha } };
			for (int r = 0; r < 3; r++)
				PUT(0xc0016900u), PUT(regs[r][0]), PUT(regs[r][1]);
			for (uint32_t k = 1; k < exports; k++)
				if (besideAlpha >> 4 * k & 8)
					PUT(0xc0016900u), PUT(0x1e0 + k), PUT(alphaControl[k]), PUT(0xc0016900u), PUT(0x1d8 + k), PUT(alphaOpt[k]);
			// into several: the depth the first pass wrote tested equal and not written again, the stencil not written again
			if (beside && d->depthGpu && d->depthWrite) {
				PUT(0xc0016900u), PUT(0x01c);
				PUT((d->stencilGpu ? d->stencilDepthControl : 0) | 2u | (uint32_t)MTLCompareFunctionEqual << 4);
			}
			if (beside && d->stencilGpu)
				PUT(0xc0016900u), PUT(0x025), PUT(0);
		}
		PUT(0xc0027600u), PUT(0x8e), PUT(d->start), PUT(d->baseInstance);
		PUT(0xc0002f00u), PUT(d->instances);
		if (d->indexGpu)   // DRAW_INDEX_2 {max indices, address, count, initiator}
			PUT(0xc0042700u), PUT(d->count), PUT((uint32_t)d->indexGpu), PUT((uint32_t)(d->indexGpu >> 32)), PUT(d->count), PUT(0);
		else
			PUT(0xc0012d00u), PUT(d->count), PUT(2);
	}
#undef PUT
	const int overlapMode = needLeading
	                      ? (skipBatchRingsOn() && _batchCount > 0 && _batchRingsSet ? 1 : 0)
	                      : (_overlapRun ? 2 : (skipBatchRingsOn() && _batchCount > 0 && _batchRingsSet ? 1 : 0));
	// a shader with scratch (SCRATCH_EN in either stage's RSRC2): the ring set first (SPI_TMPRING_SIZE, SPI_GFX_SCRATCH_BASE_LO, _HI).
	// One whose lanes need more than the ring's slot holds for a wave of 64 is refused: it would write into the next wave's.
	const BOOL scratchUsed = (vs[4] | ps[4]) & 1;

	if (scratchUsed && 64ull * p.scratchBytes > kGfxScratchWaveBytes)
		return rdna4Error([NSString stringWithFormat:@"%@: %u bytes of scratch a lane, more than the ring's %u", p.names, p.scratchBytes,
		                                             kGfxScratchWaveBytes / 64], 0);

	const BOOL primResetStrip = d->indexGpu && (d->type == 2 || d->type == 4);
	const uint32_t barDwords = pwsBarrierOn() ? 16u : 15u;
	const uint32_t finishReserve = 16u;
	static uint16_t places[2][sizeof patch / sizeof patch[0]];   // first matching register in the full stream
	static bool placesReady[2];
	const int kind = outs ? 1 : 0;
	const BOOL wantStrip = overlap && overlapMode >= 1 && _batchPreambleSet && !_batchPrimResetDirty && preambleSkipOn();
	const FastDrawTemplate &ft = fastDrawTemplate(kind);
	const BOOL useFast = fastPm4On() && wantStrip && ft.valid && placesReady[kind] && !scratchUsed && !needLeading;
	constexpr size_t kPatchCount = sizeof patch / sizeof patch[0];
	static_assert(kPatchCount <= sizeof(_deltaDrawState.patchValues) / sizeof(_deltaDrawState.patchValues[0]), "delta patch capacity");
	const uint32_t dynDwords = m - staticEnd;
	const BOOL deltaCandidate = deltaDrawOn() && overlap && exports == 1 && !split && !besideAlpha && !primResetStrip &&
	                            !scratchUsed && !leadingBarrier && !finishBarrier && !drawTimeOn() && ft.valid &&
	                            staticEnd <= sizeof(_deltaDrawState.staticSeq) / sizeof(_deltaDrawState.staticSeq[0]) &&
	                            dynDwords == (d->indexGpu ? 23u : 17u);
	BOOL deltaHit = NO;
	if (deltaCandidate && useFast && overlapMode == 2 && _overlapRun && _batchCount > 0 && _batchRingsSet && _deltaDrawStateValid &&
	    _deltaDrawState.kind == (uint8_t)kind && _deltaDrawState.staticLen == staticEnd &&
	    _deltaDrawState.code == p.code && _deltaDrawState.target == t.gpuBase && _deltaDrawState.rings == rings &&
	    memcmp(_deltaDrawState.staticSeq, seq, (size_t)staticEnd * 4) == 0) {
		deltaHit = YES;
		for (size_t i = 0; i < kPatchCount; i++)
			if (_deltaDrawState.patchValues[i] != patch[i].value) {
				deltaHit = NO;
				break;
			}
	}
	const BOOL ibWroteDirect = useFast && directPackIbOn();
	uint32_t *dstIb = ib;
	uint32_t total = 0;
	BOOL stripped = NO;
	if (useFast) {
		// Keep both shared recorders' alignment and 48-bit end checks, even for the omitted ring writes.
		const uint64_t code = p.code, target = t.gpuBase;
		const uint32_t ringAlign = outs ? RDNA4_TRICOL_RING_ALIGN : RDNA4_TRI_RING_ALIGN;
		if ((code & 0xff) || (target & 0xff) || (rings & (ringAlign - 1)) || (miscGpu & 3) ||
		    ((code | target | rings | miscGpu) >> 48) || ((code + (outs ? RDNA4_TRICOL_CODE_BYTES : RDNA4_TRI_CODE_BYTES)) >> 48) ||
		    ((target + (outs ? RDNA4_TRICOL_TARGET_BYTES : RDNA4_TRI_TARGET_BYTES)) >> 48) ||
		    ((rings + (outs ? Gfx12DrawCol::kColRingBytes : Gfx12Draw::kRingBytes)) >> 48) || ((miscGpu + 4) >> 48))
			return rdna4Error(@"the stream builder refused the draw's addresses", 0);
		const uint32_t unstrippedTotal = ft.rawLen - 3 + m;
		if (unstrippedTotal > sizeof ib / 4)
			return rdna4Error(@"the stream has no draw to replace, or the draw does not fit its page", 0);
		if (unstrippedTotal + 16 > RDNA4_TRIRUN_PAGE / 4)
			return rdna4Error([NSString stringWithFormat:@"a draw's stream of %u dwords cannot overlap", unstrippedTotal], 0);
		const unsigned mi = overlapMode >= 2 ? 1 : 0;
		const uint32_t shift = mi ? 207u : 199u, prefixLen = ft.prefixLen[mi];
		total = prefixLen + m + 8;
		stripped = YES;
		if (ibWroteDirect)
			dstIb = [self slotIbDst:slot];
		if (deltaHit) {
			total = dynDwords + 8;
			memcpy(dstIb, seq + staticEnd, (size_t)dynDwords * 4);
		} else {
			memcpy(dstIb, ft.prefix[mi], prefixLen * 4);
			const uint64_t va[3] = { code, code + (outs ? RDNA4_TRICOL_PS_OFFSET : RDNA4_TRI_PS_OFFSET), target };
			for (uint32_t i = 0; i < ft.relocCount[mi]; i++) {
				const auto &r = ft.relocs[mi][i];
				dstIb[r.dword] = (uint32_t)((va[r.sym] >> r.shift) & r.mask);
			}
			for (size_t i = 0; i < sizeof patch / sizeof patch[0]; i++)
				dstIb[places[kind][i] - shift] = patch[i].value;
			memcpy(dstIb + prefixLen, seq, m * 4);
			total = prefixLen + m + 8;
		}
		uint32_t *tail = dstIb + total - 8;
		memcpy(tail, ft.tail, sizeof ft.tail);
		tail[ft.fenceLo] = (uint32_t)miscGpu;
		tail[ft.fenceHi] = (uint32_t)(miscGpu >> 32);
	} else {
		const rdna4_tri_va where = { p.code, t.gpuBase, rings, miscGpu };
		const rdna4_tricol_va whereCol = { p.code, t.gpuBase, rings, miscGpu };
		const uint32_t n = outs ? rdna4_tricol_record(ib, &whereCol) : rdna4_tri_record(ib, &where);
		if (!n)
			return rdna4Error(@"the stream builder refused the draw's addresses", 0);
		bool compactPlaces = ft.valid;
		for (size_t i = 0; i < sizeof patch / sizeof patch[0]; i++) {
			uint16_t &place = places[kind][i];
			if (!place) {
				const uint32_t *at = streamReg(ib, n, patch[i].opcode, patch[i].reg);
				if (!at)
					return rdna4Error([NSString stringWithFormat:@"the stream lacks register 0x%x", patch[i].reg], 0);
				place = (uint16_t)(at - ib);
			}
			if (place < 245 || place >= ft.drawAt)
				compactPlaces = false;
			ib[place] = patch[i].value;
		}
		placesReady[kind] = compactPlaces;
		for (uint32_t i = 0; i + 3 <= n; i++)
			if (ib[i] == 0xc0012d00u && n - 3 + m <= sizeof ib / 4) {
				memmove(&ib[i + m], &ib[i + 3], (n - i - 3) * 4);
				memcpy(&ib[i], seq, m * 4);
				total = n - 3 + m;
				break;
			}
		if (!total)
			return rdna4Error(@"the stream has no draw to replace, or the draw does not fit its page", 0);
		if (overlap && (total + 16 > RDNA4_TRIRUN_PAGE / 4 || !overlapStream(ib, total, overlapMode)))   // (the run's end barrier fits behind it)
			return rdna4Error([NSString stringWithFormat:@"a draw's stream of %u dwords cannot overlap", total], 0);
		uint32_t tmpring = 0;
		const uint64_t scratch = scratchUsed && total + 5 + 16 <= RDNA4_TRIRUN_PAGE / 4 ? [self gfxScratch:&tmpring] : 0;

		if (scratch) {
			const uint32_t ring[5] = { 0xc0036900u, 0x1ba, tmpring, (uint32_t)(scratch >> 8), (uint32_t)(scratch >> 40) };

			memmove(ib + 5, ib, total * 4);
			memcpy(ib, ring, sizeof ring);
			total += 5;
		}

		const uint32_t beforeStrip = total;
		if (wantStrip)
			total = stripBatchPreamble(ib, total, overlapMode);
		stripped = (total != beforeStrip);
		if (needLeading) {
			if (total + barDwords + finishReserve > RDNA4_TRIRUN_PAGE / 4)
				return rdna4Error([NSString stringWithFormat:@"a copy draw's stream of %u dwords has no room for leading barrier", total], 0);
			memmove(ib + barDwords, ib, (size_t)total * 4);
			total += [self idleBarrier:ib];
			_overlapRun = NO;
			_runDepth = 0;
			_runStencil = 0;
			_runHiz = 0;
			[_drawnInFlight removeAllObjects];
			statAdd(kStatBarriers, 1);
		}
	}
	// The stream fits. Only now touch the slot's state page: a rejected draw leaves its tables intact.
	const BOOL levels = (vs[7] | ps[7]) >> 16 & 1;   // a stage samples at explicit LODs: levels 1-7 of each texture (one level: level 0's T#)
	// Textures past 15 (+0x4200) and handles (+0x4c00) need the whole page. Otherwise level tables are updated separately below.
	const BOOL highTextures = (([p texturesOf:0] | [p texturesOf:1]) >> 16) != 0 || d->handles != NULL;
	const size_t miscBytes = highTextures ? kMiscBytes : kMiscTables;
	const BOOL directMisc = directMiscOn();
	uint64_t *const dstMisc = directMisc ? (uint64_t *)(_miscCpu + (uint64_t)slot * kMiscBytes) : misc;
	const BOOL incrementalTables = directMisc && !highTextures && _tablesReady[slot];
	if (incrementalTables)
		dstMisc[0] = dstMisc[1] = dstMisc[2] = 0;   // fence and both GPU timestamps
	else
		memset(dstMisc, 0, miscBytes);
	for (unsigned st = 0; st < 2; st++)
		for (unsigned k = 0; k < kTableBuffers; k++) {
			// 28-30 past both tables, as the PV host's (MoltenVK binds vertex buffers from 30 down: left at 0, vkQuake's world draws
			// read address 0 and hung the gfx ring, 2026-11-21)
			const uint32_t at = k >= 28 ? RDNA4_MTLC_HIGH_BUFFERS + 0x20 * st + 8 * (k - 28)
			                            : 0x400 + 0x400 * st + (k < 8 ? 8 * k : RDNA4_MTLC_TABLE_MORE_BUFFERS + 8 * (k - 8));
			dstMisc[at / 8] = d->table[st][k] ?: _spare.gpu;
		}
	auto *vertexRecords = (uint32_t *)((uint8_t *)dstMisc + 0x400 + RDNA4_MTLC_TABLE_ATTRIBUTES);
	memcpy(vertexRecords, p.attributes, 16 * 16);
	for (uint32_t bits = d->dynamicAttributes; bits; bits &= bits - 1) {
		const unsigned a = __builtin_ctz(bits);
		vertexRecords[4 * a + 1] = d->strides[a];
	}
	((uint32_t *)dstMisc)[(0x800 + RDNA4_MTLC_TABLE_ATTACHMENT) / 4] = d->attachment;
	((uint32_t *)dstMisc)[(0x800 + RDNA4_MTLC_TABLE_ALPHA_TO_COVERAGE) / 4] = p.alphaToCoverage;
	((uint32_t *)dstMisc)[(0x400 + RDNA4_MTLC_TABLE_LAYER) / 4] = d->layer;
	// the target as an image, for shaders that read it (framebuffer fetch: RDNA4_MTLC_TABLE_FRAMEBUFFER). ponytail: a pixel the same draw
	// covers twice reads its first write, not the value from before the draw (the PV host's reads a staged copy).
	[t descriptor:(uint32_t *)((uint8_t *)dstMisc + 0x800 + RDNA4_MTLC_TABLE_FRAMEBUFFER)];
	if (!_spareWordsMade) {
		[self spareImage:_spareWords];
		_spareWordsMade = _spare.handle != 0;
	}
	const uint32_t *spare = _spareWords;
	uint32_t bound[2] = {};   // the textures 0-15 of each stage that have a T#
	static const uint32_t none[8] = {};
	static_assert(0x800 + RDNA4_MTLC_TEXTURE_AT(kTextures) <= kMiscBytes, "textures 16-30 fit the state page");
	static_assert(0x800 + RDNA4_MTLC_TABLE_TEXTURE_HANDLES + 8 * kMaxTextures <= kMiscBytes, "the texture handles fit the state page");
	static_assert(0x400 + RDNA4_MTLC_TABLE_TEXTURE_HANDLES >= 0x800 + RDNA4_MTLC_TEXTURE_AT(kTextures) &&
	              0x400 + RDNA4_MTLC_TABLE_TEXTURE_HANDLES + 8 * kMaxTextures <= 0x800 + RDNA4_MTLC_TABLE_TEXTURE_HANDLES,
	              "the vertex stage's handles between the fragment stage's textures 16-30 and its handles");
	static_assert(sizeof(d->samplers[0]) == kStageTextures * 16, "one contiguous S# table per stage");
	for (unsigned st = 0; st < 2; st++) {   // the T#s at RDNA4_MTLC_TEXTURE_AT(n), the S#s at +576 + 16 n of the stage's table (include/rdna4mtlc.h)
		uint8_t *table = (uint8_t *)dstMisc + 0x400 + 0x400 * st;
		if (incrementalTables) {
			// Refresh every bound image, and restore the spare over any binding this slot lost since its last draw.
			uint32_t mine = 0;
			for (unsigned k = 0; k < kStageTextures; k++) {
				const uint32_t *tx = d->textures[st][k];
				if (tx[0] | tx[1] | tx[2] | tx[3] | tx[4] | tx[5] | tx[6] | tx[7])
					mine |= 1u << k;
			}
			for (uint32_t dirty = mine | _texHeld[slot][st]; dirty; dirty &= dirty - 1) {
				const uint32_t k = (uint32_t)__builtin_ctz(dirty);
				memcpy(table + RDNA4_MTLC_TEXTURE_AT(k), mine >> k & 1 ? d->textures[st][k] : spare, 32);
			}
			bound[st] = mine;
		} else {
			for (unsigned k = 0; k < (highTextures ? kTextures : kStageTextures); k++) {   // unbound: the spare texel (here and at every level)
				const bool has = memcmp(d->textures[st][k], none, 32) != 0;
				memcpy(table + RDNA4_MTLC_TEXTURE_AT(k), has ? d->textures[st][k] : spare, 32);
				if (has && k < kStageTextures)
					bound[st] |= 1u << k;
			}
		}
		if (directMisc && !highTextures)
			_texHeld[slot][st] = (uint16_t)bound[st];
		memcpy(table + RDNA4_MTLC_TABLE_SAMPLERS, d->samplers[st], kStageTextures * 16);
		uint64_t *handle = (uint64_t *)(table + RDNA4_MTLC_TABLE_TEXTURE_HANDLES);   // 0-30: their T#s just written, 31-127: recorded
		for (unsigned k = 0; d->handles && k < kMaxTextures; k++)
			handle[k] = k < kTextures ? miscGpu + 0x400 + 0x400 * st + RDNA4_MTLC_TEXTURE_AT(k) : d->handles[st * kHandleTextures + (k - kTextures)];
	}
	_tablesReady[slot] = directMisc && !highTextures && _spareWordsMade;
	const BOOL timed = drawTimeOn() && total + 8u + finishReserve <= RDNA4_TRIRUN_PAGE / 4;
	if (timed && !_batchCount && total + 8u + 6u + finishReserve <= RDNA4_TRIRUN_PAGE / 4) {   // a batch's first: the clock as the CP starts it, at +16
		const uint64_t at = miscGpu + 16;   // COPY_DATA: GPU_CLOCK_COUNT (9), 64 bits, to memory, confirmed
		const uint32_t start[6] = { 0xc0044000u, 9u | 5u << 8 | 1u << 16 | 1u << 20, 0, 0, (uint32_t)at, (uint32_t)(at >> 32) };
		memmove(dstIb + 6, dstIb, total * 4);
		memcpy(dstIb, start, sizeof start);
		total += 6;
	}
	if (timed) {   // RELEASE_MEM: BOTTOM_OF_PIPE_TS, EVENT_INDEX 5, DATA_SEL 3 (the 64-bit GPU clock)
		const uint64_t at = miscGpu + 8;
		const uint32_t stamp[8] = { Pm4::header(Pm4::OpReleaseMem, 6), 0x528u, 3u << 29, (uint32_t)at, (uint32_t)(at >> 32), 0, 0, 0 };
		memcpy(dstIb + total, stamp, sizeof stamp);
		total += 8;
	}
	// Each level's own image (a texture of fewer levels: its last), unbound ones the spare texel's. Level `level` of stage st's texture k:
	// as recorded, else its level 0
	auto levelImage = [&](uint32_t st, uint32_t k, uint32_t level) -> const uint32_t * {
		const uint32_t *image = d->textures[st][k];
		if (d->levelT && (d->levelMask[st] >> k & 1)) {
			const uint32_t before = (st ? __builtin_popcount(d->levelMask[0]) : 0) + __builtin_popcount(d->levelMask[st] & ((1u << k) - 1));
			image = d->levelT + (before * (RDNA4_MTLC_LEVELS - 1) + level - 1) * 8;
		}
		return memcmp(image, none, 32) ? image : spare;
	};
	auto levelAt = [](uint32_t st, uint32_t k, uint32_t level) { return RDNA4_MTLC_LEVEL_STRIDE * (level - 1) + 0x400 * st + 32 * k; };
	if (levels && highTextures) {   // with the whole page
		for (unsigned st = 0; st < 2; st++)
			for (uint32_t level = 1; level < RDNA4_MTLC_LEVELS; level++)
				for (unsigned k = 0; k < kStageTextures; k++)
					memcpy((uint8_t *)dstMisc + kMiscTables + levelAt(st, k, level), levelImage(st, k, level), 32);
	} else if (levels) {
		// Into the slot's page: the textures this draw binds, and the spare texel's over those the page still has from an earlier draw.
		// The rest of its 224 T#s hold that already. (All of them built, zeroed and copied for every draw was a third of a draw's cost.)
		uint8_t *tables = _miscCpu + (uint64_t)slot * kMiscBytes + kMiscTables;
		if (!_levelsReady[slot]) {
			memset(tables, 0, kMiscBytes - kMiscTables);
			for (unsigned st = 0; st < 2; st++)
				for (uint32_t level = 1; level < RDNA4_MTLC_LEVELS; level++)
					for (unsigned k = 0; k < kStageTextures; k++)
						memcpy(tables + levelAt(st, k, level), spare, 32);
			_levelsHeld[slot][0] = _levelsHeld[slot][1] = 0;
			_levelsReady[slot] = _spareWordsMade;
		}
		for (unsigned st = 0; st < 2; st++) {
			const uint32_t mine = bound[st] | (d->levelT ? d->levelMask[st] : 0);
			for (uint32_t left = mine | _levelsHeld[slot][st]; left; left &= left - 1) {
				const uint32_t k = (uint32_t)__builtin_ctz(left);
				for (uint32_t level = 1; level < RDNA4_MTLC_LEVELS; level++)
					memcpy(tables + levelAt(st, k, level), mine >> k & 1 ? levelImage(st, k, level) : spare, 32);
			}
			_levelsHeld[slot][st] = (uint16_t)mine;
		}
	}
	const BOOL inlineFinish = finishBarrier && (total + barDwords <= RDNA4_TRIRUN_PAGE / 4);
	if (inlineFinish)
		total += [self idleBarrier:dstIb + total];
	statAdd(kStatBuildUs, nowUs() - t0);
	t0 = nowUs();
	if (!directMisc)
		memcpy(_miscCpu + (uint64_t)slot * kMiscBytes, misc, miscBytes);
	if (highTextures)   // (over the level tables)
		_levelsReady[slot] = false;
	if (!ibWroteDirect)
		memcpy([self slotIbDst:slot], ib, total * 4);
	if (!directPackIbOn())
		__sync_synchronize();   // direct packing publishes the whole batch once, in flushBatch
	statAdd(kStatWriteUs, nowUs() - t0);
	if (kr)
		return rdna4Error([NSString stringWithFormat:@"a draw of %u vertices (%u dwords)", d->count, total], kr);
	_slotKind[slot] = timed ? (uint8_t)(kSlotDraw | (overlap && _overlapRun ? 0 : kSlotRunFirst)) : 0;
	static const BOOL drawName = getenv("RDNA4_DRAWNAME") != nullptr;   // (RDNA4_DRAWTIME) by shader, place in the batch and target too
	_slotName[slot] = !timed ? nil : !drawName ? p.names : [NSString stringWithFormat:@"%@ 0x%llx %s %ux%u", p.names, p.code,
	                                                        !_batchCount ? "batch-first" : overlap && _overlapRun ? "in-run" : "run-first",
	                                                        (uint32_t)t.width, (uint32_t)t.height];
	_slotVerts[slot] = (uint64_t)d->count * MAX(d->instances, 1u);
	[self queueSlot:slot dwords:total];
	pad.queued = true;
	if (deltaCandidate && !inlineFinish) {
		if (!deltaHit) {
			_deltaDrawState.kind = (uint8_t)kind;
			_deltaDrawState.staticLen = staticEnd;
			_deltaDrawState.code = p.code;
			_deltaDrawState.target = t.gpuBase;
			_deltaDrawState.rings = rings;
			for (size_t i = 0; i < kPatchCount; i++)
				_deltaDrawState.patchValues[i] = patch[i].value;
			memcpy(_deltaDrawState.staticSeq, seq, (size_t)staticEnd * 4);
		}
		_deltaDrawStateValid = YES;
	}
	if (!overlap || overlapMode == 0)
		_batchRingsSet = YES;
	_batchPreambleSet = YES;
	_batchPrimResetDirty = primResetStrip ? YES : (stripped ? _batchPrimResetDirty : NO);
	_hwHizEnabled = d->hizGpu != 0;
	_lastSlot = slot;
	_drawsInFlight = YES;
	if (d->indexGpu)
		widenRange(_slotUse[slot][0], d->indexGpu, (uint64_t)d->count * d->indexBytes);
	if ((p.vs[7] | p.ps[7]) >> 17 & 1)
		_slotUse[slot][1][0] = 0, _slotUse[slot][1][1] = UINT64_MAX;   // a shader that writes memory
	if (overlap && !inlineFinish) {
		_runRanges = _overlapRun ? _runRanges : 0;
		if (!_overlapRun) {   // what the run draws into, attachment by attachment: a draw into other memory in one of them ends it
			_runColour[0] = t.gpuBase;
			for (uint32_t k = 1; k < 8; k++)
				_runColour[k] = other[k] ? other[k].gpuBase : 0;
			_runDepth = d->depthGpu;
			_runStencil = d->stencilGpu;
			_runHiz = d->hizGpu;
		} else {
			if (d->depthGpu)
				_runDepth = d->depthGpu;
			if (d->stencilGpu)
				_runStencil = d->stencilGpu;
			if (d->hizGpu)
				_runHiz = d->hizGpu;
		}
		_overlapRun = YES;
		if (d->indexGpu)
			_runRange[_runRanges][0] = d->indexGpu, _runRange[_runRanges][1] = d->indexGpu + (uint64_t)d->count * d->indexBytes, _runRanges++;
	}
	if (!noColour) {
		const uint32_t cx = d->covered[0], cy = d->covered[1], cx2 = MIN(cx + d->covered[2], (uint32_t)t.width), cy2 = MIN(cy + d->covered[3], (uint32_t)t.height);
		if (cx < cx2 && cy < cy2)
			statAdd(t.onSurface ? kStatDrawnSurface : kStatDrawnOwn, (uint64_t)(cx2 - cx) * (cy2 - cy) * t.bpp);
		[t heldRows:cy to:cy2 width:cx2];
		if (cx < cx2 && cy < cy2)
			wroteRect(t.identity, cx, cy, cx2, cy2);
		if (!_drawnInFlight)
			_drawnInFlight = [NSHashTable weakObjectsHashTable];
		[_drawnInFlight addObject:t.root];
		for (uint32_t k = 1; k < exports; k++)   // the others drawn with it: written and in flight as the first
			if (__unsafe_unretained RDNA4MTLTexture *o = other[k]) {
				if (cx < cx2 && cy < cy2)
					statAdd(o.onSurface ? kStatDrawnSurface : kStatDrawnOwn, (uint64_t)(cx2 - cx) * (cy2 - cy) * o.bpp);
				[o heldRows:cy to:cy2 width:cx2];
				if (cx < cx2 && cy < cy2)
					wroteRect(o.identity, cx, cy, cx2, cy2);
				[_drawnInFlight addObject:o.root];
			}
	}
	_slotPipe[slot] = p;
	const uint32_t what[5] = { d->count, d->instances, (uint32_t)t.width, (uint32_t)t.height, (uint32_t)t.pixelFormat };
	memcpy(_slotWhat[slot], what, sizeof what);
	if (inlineFinish) {
		_overlapRun = NO;
		_runDepth = 0;
		_runStencil = 0;
		_runHiz = 0;
		_gpuIdleSynced = YES;
		[_drawnInFlight removeAllObjects];
		statAdd(kStatBarriers, 1);
	} else if (finishBarrier) {
		if (NSError *why = [self gpuBarrier:NULL count:0])
			return why;
	}
	return nil;
}

- (void)_setAcceleratorService:(id)service
{
	_accelService = service;
}

- (void)_removeRequested
{
}

// What MTLCopyDeviceForRegistryID hands out (Metal's _MTLIOAccelCopyDeviceForRegistryID: [[service weakDevice] _deviceWrapper]; CoreDisplay
// finds the display's device so): the outermost object of the device, a validation layer's when there is one, else the device itself.
- (id)_deviceWrapper { return self; }
// SkyLight's CompositorMetal::new_compositor takes the device whose acceleratorPort is the display's accelerator (else no compositor:
// "Unable to composite display due to null compositor", a black desktop)
- (io_service_t)acceleratorPort { return _service; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isRemovable { return NO; }
- (BOOL)isHeadless { return NO; }
- (MTLDeviceLocation)location { return MTLDeviceLocationSlot; }   // a PCIe card (System Settings' Displays pane asks)
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)peerGroupID { return 0; }   // not in a peer group (MoltenVK asks)
- (uint32_t)peerIndex { return 0; }
- (uint32_t)peerCount { return 0; }

// Metal's file-backed archive loader requires a target architecture to select a precompiled slice.
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error
{
	if (descriptor.url && ![self targetDeviceArchitecture]) {
		if (error)
			*error = [NSError errorWithDomain:MTLBinaryArchiveDomain code:MTLBinaryArchiveErrorInternalError
			                         userInfo:@{NSLocalizedDescriptionKey: @"RX4Darwin has no Metal target architecture for loading a precompiled binary archive."}];
		return nil;
	}
	return [super newBinaryArchiveWithDescriptor:descriptor error:error];
}

// The card's name as the kext publishes it on the GPU (`model`: "AMD Radeon RX 9070 XT"); apps and games show it. ("AMD" stays in it: Apple's
// GL renderer looks for it, below.)
- (NSString *)name
{
	static NSString *name;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		CFTypeRef model = _service ? IORegistryEntrySearchCFProperty(_service, kIOServicePlane, CFSTR("model"), kCFAllocatorDefault,
		                                                             kIORegistryIterateRecursively | kIORegistryIterateParents) : NULL;
		if (model && CFGetTypeID(model) == CFDataGetTypeID())
			name = [[NSString alloc] initWithBytes:CFDataGetBytePtr((CFDataRef)model) length:strnlen((const char *)CFDataGetBytePtr((CFDataRef)model),
			                                                                                           (size_t)CFDataGetLength((CFDataRef)model))
			                              encoding:NSUTF8StringEncoding];
		else if (model && CFGetTypeID(model) == CFStringGetTypeID())
			name = [(__bridge NSString *)model copy];
		if (model)
			CFRelease(model);
		if (![name hasPrefix:@"AMD"])
			name = @"AMD Radeon RDNA4";
	});
	return name;
}
// Apple's GL-on-Metal renderer takes AMD's limits only for a device of AMD's own driver's class (GLDDeviceRec::initWithDisplayMask: the name
// has "AMD" and the class name is BronzeMtlDevice; else NVIDIA's). Among them: the encoder sets GL's provoking vertex itself
// (setProvokingVertexMode:). Without, GL kept its last-vertex convention by rewriting every triangle draw's indices with a fixIndexBuffer
// dispatch first: OpenMW's draws, a dispatch each, about a fifth of its render thread in this driver (2026-12-03). The other limits
// that come with AMD's: the fill mode set by the encoder (glPolygonMode; a no-op here), depth for GL_ZERO_TO_ONE clip control.
// To that renderer only: other x86_64 system code checks for this class name too (14 matches in the shared cache).
- (NSString *)className
{
	Dl_info caller;
	if (dladdr(__builtin_return_address(0), &caller) && caller.dli_fname && strstr(caller.dli_fname, "/AppleMetalOpenGLRenderer.bundle/"))
		return @"BronzeMtlDevice";
	return [super className];
}
// Apple's GL-on-Metal renderer takes its renderer string and its per-vendor limits from this ("AMD" or "ATI" for AMD's)
- (NSString *)vendorName { return @"AMD"; }
- (uint64_t)registryID { return _registryID; }
- (BOOL)hasUnifiedMemory { return NO; }
// (0 by the catch-all before: Core Image's icon kernels asked) 256 bytes, the sampler's linear and buffer texture base alignment
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { return 256; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { return 256; }
- (NSUInteger)maxBufferLength { return 256ull << 20; }   // matches kHostMaxBuffer (src/compute.hpp)
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	return [[RDNA4MTLBuffer alloc] initWithDevice:self length:length options:options];
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options
{
	RDNA4MTLBuffer *b = [[RDNA4MTLBuffer alloc] initWithDevice:self length:length options:options zeroed:NO];
	if (b && length) {
		if (b.contents)
			memcpy(b.contents, pointer, length);
		if (b.vram) {
			if (b.contents)
				[b didModifyRange:NSMakeRange(0, length)];
			else
				[b writeVramAt:0 from:pointer length:length];
		}
	}
	if (b && !b.vram) {
		const NSUInteger aligned = (((length ?: 1) + 4095) & ~4095ull);
		if (aligned > length)
			memset((uint8_t *)b.contents + length, 0, aligned - length);
	}
	return b;
}

- (BOOL)supportsRaytracing { return YES; }
- (BOOL)supportsTextureSwizzle { return YES; }   // (views with a swizzle: newTextureViewWithPixelFormat:...swizzle:)
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count == 1; }
// 1, 2 and 4 samples (2x/4x MSAA textures and resolves). Apple's GL-on-Metal renderer asks the private supportsSampleCount: (answered NO
// as a missing selector, it made no context: "invalid memory allocation", 2026-11-21).
- (BOOL)supportsTextureSampleCount:(NSUInteger)count { return count == 1 || count == 2 || count == 4; }
- (BOOL)supportsSampleCount:(NSUInteger)count { return [self supportsTextureSampleCount:count]; }

// A texture over the caller's memory (Core Animation's tiled textures), as a buffer of it and a linear texture over that.
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)d
                                          offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr
{
	RDNA4MTLBuffer *b = (RDNA4MTLBuffer *)[self newBufferWithBytesNoCopy:bytes length:length options:MTLResourceStorageModeShared deallocator:nil];
	return b ? [[RDNA4MTLTexture alloc] initWithBuffer:b descriptor:d offset:offset bytesPerRow:bpr] : nil;
}

// What Apple's paravirtual device answers (mtlprobe features, Tahoe 26.6.2, 2026-11-20): _MTLDevice's own defaults describe an Apple GPU
// (Apple family 1, programmable blending, memoryless targets, ...), and Core Animation chose techniques of those for our device that
// the paravirtual one never sees (an empty mask shader hung WindowServer). The same draws and the same translator serve both, so the same
// answers; ray tracing and the buffer size limit are our own.
// Tier 2 and Metal3: MoltenVK then writes its descriptor sets' argument buffers itself (gpuAddress, gpuResourceID), no encoder (which we lack)
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; }
// Mac2 as well, as every Metal 2 Mac GPU answers: ANGLE (Chrome's and WebKit's WebGL) has no Metal renderer without it
- (BOOL)supportsFamily:(MTLGPUFamily)family { return family == 2001 || family == 2002 || family == 3001 || family == 3002 || family == MTLGPUFamilyMetal3; }   // Mac1, Mac2, Common1, Common2
- (uint64_t)dedicatedMemorySize { return 1073741824ull; }
- (uint64_t)deviceLinearReadOnlyTextureAlignmentBytes { return 256ull; }
- (uint64_t)deviceLinearTextureAlignmentBytes { return 256ull; }
- (uint64_t)doubleFPConfig { return 0ull; }
- (uint64_t)featureProfile { return 10000ull; }
- (uint64_t)halfFPConfig { return 0ull; }
- (uint64_t)iosurfaceReadOnlyTextureAlignmentBytes { return 16ull; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)isFixedLinePointFillDepthGradientSupported { return YES; }
- (BOOL)isPlacementHeapSupported { return NO; }
- (uint64_t)linearTextureAlignmentBytes { return 256ull; }
- (uint64_t)llvmVersion { return 32023ull; }
- (NSUInteger)maxArgumentBufferSamplerCount { return 1024ull; }
- (uint64_t)maxColorAttachments { return 8ull; }
- (uint64_t)maxComputeTextures { return 128ull; }
- (uint64_t)maxComputeThreadgroupMemory { return RDNA4_MAX_LDS; }
- (uint64_t)maxCustomSamplePositions { return 8ull; }
- (uint64_t)maxFragmentTextures { return 128ull; }
- (uint64_t)maxFramebufferStorageBits { return 1024ull; }
- (uint64_t)maxIOCommandsInFlight { return 8ull; }
- (uint64_t)maxIndirectBuffers { return 64ull; }
- (uint64_t)maxIndirectSamplersPerDevice { return 1024ull; }
- (uint64_t)maxIndirectTextures { return 128ull; }
- (uint64_t)maxInterpolants { return 32ull; }
- (uint64_t)maxInterpolatedComponents { return 124ull; }
- (uint64_t)maxTessellationFactor { return 64ull; }
- (uint64_t)maxTextureBufferWidth { return 134217728ull; }
- (uint64_t)maxTextureDimensionCube { return 16384ull; }
- (uint64_t)maxTextureHeight2D { return 16384ull; }
- (uint64_t)maxTextureWidth1D { return 16384ull; }
- (uint64_t)maxTextureWidth2D { return 16384ull; }
- (uint64_t)maxTotalComputeThreadsPerThreadgroup { return 1024ull; }
- (uint64_t)maxTransferRate { return 63015384608ull; }
- (uint64_t)maxVertexTextures { return 128ull; }
- (uint64_t)maxViewportCount { return 16ull; }
- (uint64_t)maxVisibilityQueryOffset { return 262136ull; }
- (uint64_t)metalAssertionsEnabled { return 0ull; }
- (uint64_t)minConstantBufferAlignmentBytes { return 256ull; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier1; }
- (uint64_t)sharedMemorySize { return 5726625792ull; }
- (uint64_t)singleFPConfig { return 0ull; }
- (uint64_t)supportPriorityBand { return 0ull; }
- (BOOL)supportsArrayOfSamplers { return YES; }
- (BOOL)supportsArrayOfTextures { return YES; }
- (BOOL)supportsBaseVertexInstanceDrawing { return YES; }
// Attributes at any byte offset and stride: the translator reads each component from its dword (SH_MEM_CONFIG allows unaligned loads).
// Without it Apple's GL-on-Metal renderer refuses kitty's cell arrays and draws each of its ~3000 instances alone (2026-11-21).
- (BOOL)supportsUnalignedVertexFetch { return YES; }
- (BOOL)supportsBlackOrWhiteSamplerBorderColors { return YES; }
- (BOOL)supportsBufferPrefetchStatistics { return NO; }
- (BOOL)supportsBufferWithIOSurface { return NO; }
- (BOOL)supportsBufferlessClientStorageTexture { return YES; }
- (BOOL)supportsCombinedMSAAStoreAndResolveAction { return YES; }
- (BOOL)supportsCompressedTextureViewSPI { return NO; }
- (BOOL)supportsCountingOcclusionQuery { return YES; }
- (BOOL)supportsDeadlineProfile { return NO; }
- (BOOL)supportsDepthClipMode { return YES; }
- (BOOL)supportsDynamicControlPointCount { return NO; }
- (BOOL)supportsFastMathInfNaNPropagation { return NO; }
- (BOOL)supportsFillTexture { return NO; }
- (BOOL)supportsFixedLinePointFillDepthGradient { return YES; }
- (BOOL)supportsFloat16InfNanFiltering { return YES; }
- (BOOL)supportsForceSeamsOnCubemaps { return YES; }
- (BOOL)supportsFragmentBufferWrites { return YES; }
- (BOOL)supportsFragmentOnlyEncoders { return NO; }
- (BOOL)supportsIABHashForTools { return NO; }
- (BOOL)supportsIndirectDrawAndDispatch { return YES; }
- (BOOL)supportsIndirectTessellation { return YES; }
- (BOOL)supportsIndirectTextures { return YES; }
- (BOOL)supportsIndirectWritableTextures { return YES; }
- (BOOL)supportsInvariantVertexPosition { return NO; }
- (BOOL)supportsLayeredRendering { return YES; }
- (BOOL)supportsLimitedYUVFormats { return NO; }
- (BOOL)supportsMSAADepthResolve { return YES; }
- (BOOL)supportsMemorylessRenderTargets { return NO; }
- (BOOL)supportsMipLevelsSmallerThanBlockSize { return YES; }
- (BOOL)supportsMirrorClampToEdgeSamplerMode { return YES; }
- (BOOL)supportsMutableTier1ArgumentBuffers { return YES; }
- (BOOL)supportsNonPrivateDepthStencilTextures { return NO; }
- (BOOL)supportsNonPrivateMSAATextures { return NO; }
- (BOOL)supportsNonUniformThreadgroupSize { return YES; }
- (BOOL)supportsNonZeroTextureWriteLOD { return NO; }
- (BOOL)supportsPacked32TextureBufferWrites { return YES; }
- (BOOL)supportsPartialRenderMemoryBarrier { return YES; }
- (BOOL)supportsPlacementHeaps { return NO; }
- (BOOL)supportsPrimitiveRestartOverride { return NO; }
- (BOOL)supportsProgrammableBlending { return NO; }
- (BOOL)supportsRayTracingTraversalMetrics { return NO; }
- (BOOL)supportsReadWriteBufferArguments { return YES; }
- (BOOL)supportsReadWriteTextureArguments { return YES; }
- (BOOL)supportsReadWriteTextureCubeArguments { return YES; }
- (BOOL)supportsRelaxedTextureViewRequirements { return NO; }
- (BOOL)supportsRenderMemoryBarrier { return YES; }
- (BOOL)supportsRenderTargetTextureRotation { return NO; }
- (BOOL)supportsRenderTextureWrites { return YES; }
- (BOOL)supportsRenderToLinearTextures { return NO; }
- (BOOL)supportsSIMDGroup { return YES; }
- (BOOL)supportsSamplerCompareFunction { return YES; }
- (BOOL)supportsSeparateDepthStencil { return NO; }
- (BOOL)supportsShaderLODAverage { return NO; }
- (BOOL)supportsSharedStorageHeapResources { return NO; }
- (BOOL)supportsSharedStorageTextures { return NO; }
- (BOOL)supportsSharedTextureHandles { return NO; }
- (BOOL)supportsTessellation { return YES; }
- (BOOL)supportsTextureCubeArray { return YES; }
- (BOOL)supportsTextureOutOfBoundsReads { return YES; }
- (BOOL)supportsViewportAndScissorArray { return YES; }

- (uint64_t)recommendedMaxWorkingSetSize { return kHostWorkingSet; }
// Core Animation compares this with the recommended set. Cached host buffers
// still consume the kext quota, even after their Metal resources are released.
- (NSUInteger)currentAllocatedSize { return (NSUInteger)hostWorkingSetBytes(); }
- (NSUInteger)maxThreadgroupMemoryLength { return RDNA4_MAX_LDS; }   // 64 KiB per work-group (RDNA4_MAX_LDS)

- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)d
{
	if ([d isKindOfClass:[MTLInstanceAccelerationStructureDescriptor class]])   // 'RAS2': a header and 64 bytes an instance
		return (MTLAccelerationStructureSizes){ .accelerationStructureSize = 16 + 64 * ((MTLInstanceAccelerationStructureDescriptor *)d).instanceCount,
		                                        .buildScratchBufferSize = 16 };
	NSUInteger triangles = 0;
	if ([d isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]])
		for (MTLAccelerationStructureGeometryDescriptor *g in ((MTLPrimitiveAccelerationStructureDescriptor *)d).geometryDescriptors)
			if ([g isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]])
				triangles += ((MTLAccelerationStructureTriangleGeometryDescriptor *)g).triangleCount;
	return (MTLAccelerationStructureSizes){ .accelerationStructureSize = (NSUInteger)rtBytes(triangles), .buildScratchBufferSize = 16 };
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size
{
	return [[RDNA4MTLAccelerationStructure alloc] initWithDevice:self size:size];
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d
{
	return [self newAccelerationStructureWithSize:[self accelerationStructureSizesWithDescriptor:d].accelerationStructureSize];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	RDNA4MTLTexture *t = [RDNA4MTLTexture textureWithDevice:self descriptor:descriptor iosurface:surface plane:plane];
	if (!t) {   // Core Animation then has a surface it does not track (push_surface asserts "found != slist->end ()")
		const OSType f = surface ? IOSurfaceGetPixelFormat(surface) : 0;
		RTRACE(20, @"no texture of IOSurface %u ('%c%c%c%c' %zux%zu plane %lu) as format %lu type %lu %lux%lu usage 0x%lx", surface ? IOSurfaceGetID(surface) : 0,
		       (char)(f >> 24), (char)(f >> 16), (char)(f >> 8), (char)f, surface ? IOSurfaceGetWidth(surface) : 0, surface ? IOSurfaceGetHeight(surface) : 0,
		       (unsigned long)plane, (unsigned long)descriptor.pixelFormat, (unsigned long)descriptor.textureType, (unsigned long)descriptor.width,
		       (unsigned long)descriptor.height, (unsigned long)descriptor.usage);
	}
	return t;
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *, NSUInteger))deallocator
{
	RDNA4MTLBuffer *b = [[RDNA4MTLBuffer alloc] initWithDevice:self bytesNoCopy:pointer length:length options:options deallocator:deallocator];
	// (past the kext's largest import no copy is made in its place: the caller's memory may be one the GPU is to write)
	if (b || length > kPieceMax)
		return b;
	// Read-only memory (a CGImage's pixels, say) cannot be wired for the GPU to write (the kext's import): a copy, which nobody can have
	// changed, and the owner's deallocator kept until it goes.
	b = [self newBufferWithBytes:pointer length:length options:options];
	if (b && deallocator)
		[b keepOwner:^{ deallocator(pointer, length); }];
	return b;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	const MTLPixelFormat f = descriptor.pixelFormat;
	const NSUInteger n = descriptor.sampleCount;
	if ((f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatStencil8 || f == MTLPixelFormatDepth32Float_Stencil8) &&
	    ((descriptor.textureType == MTLTextureType2D && n == 1) || (descriptor.textureType == MTLTextureType2DMultisample && (n == 2 || n == 4)) ||
	     ((descriptor.textureType == MTLTextureTypeCube || descriptor.textureType == MTLTextureType2DArray) && n == 1)) &&
	    descriptor.width && descriptor.height && descriptor.width <= 16384 && descriptor.height <= 16384)
		return [[RDNA4MTLTexture alloc] initDepthWithDevice:self descriptor:descriptor];
	RDNA4MTLTexture *t = [[RDNA4MTLTexture alloc] initWithDevice:self descriptor:descriptor];
	if (!t)
		RTRACE(20, @"no texture of format %lu type %lu %lux%lux%lu, %lu levels, %lu samples, storage %lu", (unsigned long)f,
		       (unsigned long)descriptor.textureType, (unsigned long)descriptor.width, (unsigned long)descriptor.height,
		       (unsigned long)descriptor.depth, (unsigned long)descriptor.mipmapLevelCount, (unsigned long)n, (unsigned long)descriptor.storageMode);
	return t;
}

- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error
{
	if (!url.isFileURL || ![NSFileManager.defaultManager isReadableFileAtPath:url.path]) {
		if (error)
			*error = rdna4Error([NSString stringWithFormat:@"no metallib at %@", url], 0);
		return nil;
	}
	id<MTLLibrary> lib = [super newLibraryWithURL:url error:error];   // Metal's own (function constants, descriptors); ours if it refuses
	if (lib)
		return lib;
	return [[RDNA4MTLLibrary alloc] initWithDevice:self path:url.path];
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)error
{
	return [self newLibraryWithURL:[NSURL fileURLWithPath:path] error:error];
}

// Metal's own parser first: its functions carry their AIR, no file needed (a sandboxed GPU process, ANGLE's library, cannot write one)
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error
{
	id<MTLLibrary> lib = [super newLibraryWithData:data error:error];
	if (lib)
		return lib;
	NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:
	                                             [NSString stringWithFormat:@"rdna4mtl-%d-%@.metallib", getpid(), NSUUID.UUID.UUIDString]];
	if (![(NSData *)data writeToFile:path atomically:NO]) {
		if (error)
			*error = rdna4Error([NSString stringWithFormat:@"cannot write %@", path], 0);
		return nil;
	}
	if (error)
		*error = nil;
	return [[RDNA4MTLLibrary alloc] initWithDevice:self path:path];
}

- (id<MTLComputePipelineState>)computePipelineWithFunction:(id<MTLFunction>)function linked:(NSArray<id<MTLFunction>> *)linked
                                                     error:(NSError **)error
{
	if (function.device != self) {
		if (error)
			*error = rdna4Error(@"a function of another device", 0);
		return nil;
	}
	return [[RDNA4MTLComputePipeline alloc] initWithDevice:self function:function linked:linked error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function error:(NSError **)error
{
	return [self computePipelineWithFunction:function linked:nil error:error];
}

// Core Animation's compute pipelines (calculate_average_luma, which picks the menu bar's text colour) come with a descriptor; _MTLDevice's own
// answer failed and Core Animation aborted, logging the user out (2026-11-20). The descriptor's private linked functions go with the function
// (MPS's depthwise convolution calls its steps through them).
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self computePipelineWithFunction:descriptor.computeFunction linked:descriptor.linkedFunctions.privateFunctions error:error];
}

static id computeReflection(id<MTLDevice> device, id<MTLFunction> function, MTLPipelineOption options)
{
	NSData *d = glState(function) ? glReflection(function, [NSData data]) : nil;
	Class c = objc_getClass("MTLComputePipelineReflectionInternal");
	SEL init = sel_registerName("initWithSerializedData:device:options:flags:");
	if (!d || !c || ![c instancesRespondToSelector:init])
		return nil;
	typedef id (*Init)(id __attribute__((ns_consumed)), SEL, id, id, unsigned long long, unsigned long long) __attribute__((ns_returns_retained));
	return ((Init)objc_msgSend)([c alloc], init,
		(id)dispatch_data_create(d.bytes, d.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT), device, options, 0ull);
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options
                                                         reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                              error:(NSError **)error
{
	id<MTLComputePipelineState> state = [self newComputePipelineStateWithDescriptor:descriptor error:error];
	if (reflection)
		*reflection = state ? computeReflection(self, descriptor.computeFunction, options) : nil;
	return state;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                                                            options:(MTLPipelineOption)options
                                                         reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                              error:(NSError **)error
{
	id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:function error:error];
	if (reflection)
		*reflection = state ? computeReflection(self, function, options) : nil;
	return state;
}

- (id<MTLFence>)newFence { return [[RDNA4MTLFence alloc] initWithDevice:self]; }

- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments
{
	return [[RDNA4MTLArgumentEncoder alloc] initWithDevice:self arguments:arguments];
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
	return [[RDNA4MTLSamplerState alloc] initWithDevice:self descriptor:descriptor];
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
	return [[RDNA4MTLDepthStencilState alloc] initWithDevice:self descriptor:descriptor];
}

// The same descriptor gets the same pipeline, as from Metal's own device. Apple's GL-on-Metal renderer asks anew for its built-in blits
// many times a second (OpenMW with shader water: 26721 pipelines in nine minutes), each with its own code buffer, until allocations
// failed and the renderer aborted, 2026-11-23. ponytail: one cache a process (one device), NSCache keeps up to 512.
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	static NSCache *made = ^{
		NSCache *c = [NSCache new];
		c.countLimit = 512;
		return c;
	}();
	MTLRenderPipelineDescriptor *key = [descriptor copy];
	RDNA4MTLRenderPipeline *pipeline = [made objectForKey:key];
	if (pipeline)
		return pipeline;
	pipeline = [[RDNA4MTLRenderPipeline alloc] initWithDevice:self descriptor:descriptor error:error];
	if (pipeline && !pipeline.broken)
		[made setObject:pipeline forKey:key];
	return pipeline;
}

// The asynchronous forms: made as the synchronous ones, the handler called on another thread as Metal's (MoltenVK waits for it holding a
// lock the handler takes). Answered by _MTLDevice's own before, the handler never came and vkQuake waited for good (2026-11-21).
static dispatch_queue_t pipelineQueue(void) { return dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0); }
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	dispatch_async(pipelineQueue(), ^{
		NSError *error = nil;
		id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:descriptor error:&error];
		handler(state, error);
	});
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	dispatch_async(pipelineQueue(), ^{
		NSError *error = nil;
		MTLAutoreleasedRenderPipelineReflection reflection = nil;
		id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:descriptor options:options reflection:&reflection
		                                                                         error:&error];
		handler(state, reflection, error);
	});
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler
{
	dispatch_async(pipelineQueue(), ^{
		NSError *error = nil;
		id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:function error:&error];
		handler(state, error);
	});
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
	dispatch_async(pipelineQueue(), ^{
		NSError *error = nil;
		MTLAutoreleasedComputePipelineReflection reflection = nil;
		id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:function options:options reflection:&reflection error:&error];
		handler(state, reflection, error);
	});
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
	id<MTLFunction> function = descriptor.computeFunction;   // read now: the caller may reuse its descriptor
	NSArray<id<MTLFunction>> *linked = descriptor.linkedFunctions.privateFunctions;
	dispatch_async(pipelineQueue(), ^{
		NSError *error = nil;
		id<MTLComputePipelineState> state = [self computePipelineWithFunction:function linked:linked error:&error];
		id reflection = state ? computeReflection(self, function, options) : nil;
		handler(state, reflection, error);
	});
}

static id serializedVertexDescriptor(MTLVertexDescriptor *d)   // as Metal serializes it for a reflection (nil: it has nothing)
{
	return [d respondsToSelector:@selector(newSerializedDescriptor)] ? ((id (*)(id, SEL))objc_msgSend)(d, @selector(newSerializedDescriptor)) : nil;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error
{
	id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:descriptor error:error];
	if (reflection) {
		// GL's programs: Metal's own reflection object from the compiler service's data, which names their arguments (Apple's GL-on-Metal
		// renderer binds the uniform buffers it lists, and none without it: every uniform read 0, 2026-11-21). Others: none, as before.
		NSData *v = glReflection(descriptor.vertexFunction, glStageData(descriptor, 0)), *f = glReflection(descriptor.fragmentFunction, glStageData(descriptor, 1));
		Class c = objc_getClass("MTLRenderPipelineReflectionInternal");
		SEL init = sel_registerName("initWithVertexData:fragmentData:serializedVertexDescriptor:device:options:flags:");
		id r = nil;
		// the vertex stage's input reflection needs the pipeline's vertex descriptor, serialized as Metal does (nil: Metal aborted)
		id vd = serializedVertexDescriptor(descriptor.vertexDescriptor);
		// A program that reads no vertex attribute (gl_VertexID alone: Minecraft's clouds) has an empty vertex descriptor, which serializes to
		// nothing: it got no reflection, and GL bound it no uniform and no texture. Reflected with one attribute the shader does not read.
		if (v && !vd) {
			MTLVertexDescriptor *one = [MTLVertexDescriptor vertexDescriptor];
			one.attributes[30].format = MTLVertexFormatFloat;
			one.attributes[30].bufferIndex = 30;
			one.layouts[30].stride = 4;
			vd = serializedVertexDescriptor(one);
		}
		if (state && (v || f) && c && [c instancesRespondToSelector:init] && (!v || vd))
			r = ((id (*)(id, SEL, id, id, id, id, unsigned long long, unsigned long long))objc_msgSend)([c alloc], init,
				v ? (id)dispatch_data_create(v.bytes, v.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) : nil,
				f ? (id)dispatch_data_create(f.bytes, f.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) : nil, vd, self, options, 0ull);
		*reflection = r;
		if ((v || f) && !r)
			RLOG(@"RDNA4MTL: pipeline %@ / %@: no reflection from its GL programs' data", descriptor.vertexFunction.name, descriptor.fragmentFunction.name);
	}
	return state;
}

// GL windows: our own drawable, and their surfaces' sizes (GLSurface above)
- (id)newGLDrawable { glSurfacesInstall(); return [RDNA4GLDrawable new]; }
- (int)getSurfaceMode:(unsigned long long *)mode width:(unsigned *)width height:(unsigned *)height forId:(unsigned)sid
{
	std::lock_guard<std::mutex> hold(gGLSurfacesLock);
	const GLSurface *g = glSurfaceWithId(sid);
	if (!g)
		return -1;
	*mode = g->options, *width = g->width, *height = g->height;
	return 0;
}

- (id<MTLCommandQueue>)newCommandQueue
{
	return [[RDNA4MTLCommandQueue alloc] initWithDevice:self limit:0];
}

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count
{
	return [[RDNA4MTLCommandQueue alloc] initWithDevice:self limit:count];
}
// (Apple's GL-on-Metal renderer makes its queue so: _MTLDevice's answer was nil and the GL context failed, 2026-11-21)
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(id)descriptor   // (MTLCommandQueueDescriptor: macOS 15)
{
	return [[RDNA4MTLCommandQueue alloc]
		initWithDevice:self
		         limit:[descriptor respondsToSelector:@selector(maxCommandBufferCount)] ? [[descriptor valueForKey:@"maxCommandBufferCount"] unsignedIntegerValue] : 0];
}

RDNA4_ANSWER_MISSING
@end

// ---- heaps

// A heap's buffers are pieces of its own memory, given back to it when made aliasable or gone, as Metal's: MPS takes its temporaries from
// heaps and makes each aliasable once it is done with it, while the object lives on (in an autorelease pool Geekbench 7 does not drain).
// With memory of its own for each, they added up to the kext's 4 GiB of host memory per process within one workload (2026-12-05). Its
// memory is taken when its first buffer is, all at once; a heap larger than the kext's largest buffer a chunk at a time. A piece is handed
// out as it was left, not zeroed: work encoded before it was given back may still be to run. A buffer for which it has no room gets memory
// of its own, and so do its textures. In WindowServer every buffer still has its own (it keeps no temporaries by the thousand, and its
// heaps' reuse is untried). RDNA4_HEAPS=0: so everywhere.
constexpr uint64_t kHeapChunk = 64ull << 20, kHeapLargest = 256ull << 20;   // a large heap's chunk of small buffers; the kext's largest
// base: where it lies in the heap; free: its free ranges, offset -> length
struct HeapChunk { rdna4_buffer_t buf; void *cpu; uint64_t base; bool vram = false; std::map<uint64_t, uint64_t> free; };

@implementation RDNA4MTLHeap {
	RDNA4MTLDevice *_device;
	NSUInteger _size;
	MTLStorageMode _storage;
	std::mutex _lock;
	std::vector<HeapChunk> _chunks;
	uint64_t _committed, _taken;   // the bytes of its chunks, and of its buffers' pieces of them
}

@synthesize label;

- (instancetype)initWithDevice:(RDNA4MTLDevice *)device descriptor:(MTLHeapDescriptor *)d
{
	if ((self = [super init])) {
		_device = device;
		_size = d.size;
		_storage = d.storageMode;
	}
	return self;
}

- (void)dealloc
{
	for (HeapChunk &c : _chunks) {
		if (c.vram) {
			rdna4_free(_device.gpu, &c.buf);
			gHeapBytes -= c.buf.bytes;
		} else {
			if (c.buf.handle)
				poolPut(_device.gpu, c.buf, c.cpu, c.buf.bytes);
			else
				slabPut(_device.gpu, c.buf, c.cpu);
			gHostLive -= c.buf.bytes, gHostCount -= 1, gHeapBytes -= c.buf.bytes;
		}
	}
	gHeapTaken -= _taken;
}

- (uint64_t)room { return ((_size + 4095) & ~(uint64_t)4095) - _committed; }   // (locked) bytes of its size it has no chunk for yet

// The smallest free range that holds `bytes` (whole pages), of a new chunk when none does and its size allows one.
- (BOOL)take:(uint64_t)bytes piece:(HeapPiece *)piece
{
	std::lock_guard<std::mutex> hold(_lock);
	size_t chunk = SIZE_MAX;
	uint64_t at = 0, length = UINT64_MAX;
	for (size_t i = 0; i < _chunks.size(); i++)
		for (auto &range : _chunks[i].free)
			if (range.second >= bytes && range.second < length)
				chunk = i, at = range.first, length = range.second;
	if (chunk == SIZE_MAX) {
		if (self.room < bytes)
			return NO;
		HeapChunk c;
		// (a large buffer of a large heap's: a chunk of just its size)
		length = (_size <= kHeapLargest) ? self.room : bytes >= kHeapChunk / 2 ? bytes : MIN(self.room, MAX(bytes, kHeapChunk));
		if (_storage == MTLStorageModePrivate && !isWindowServer() && vramManagedOn()) {
			kern_return_t kr = rdna4_alloc(_device.gpu, length, &c.buf);
			if (outOfMemory(kr) && dropKept(_device.gpu))
				kr = rdna4_alloc(_device.gpu, length, &c.buf);
			if (kr == KERN_SUCCESS) {
				c.vram = true;
				c.cpu = nullptr;
				gHeapBytes += c.buf.bytes;
			}
		}
		if (!c.vram) {
			if (allocHostBuffer(_device.gpu, length, &c.buf, &c.cpu))
				return NO;
			gHostLive += c.buf.bytes, gHostCount += 1, gHeapBytes += c.buf.bytes;
		}
		c.base = _committed;
		_committed += c.buf.bytes;
		chunk = _chunks.size(), at = 0, length = c.buf.bytes;
		c.free[0] = length;
		_chunks.push_back(std::move(c));
	}
	HeapChunk &c = _chunks[chunk];
	c.free.erase(at);
	if (length > bytes)
		c.free[at + bytes] = length - bytes;
	*piece = { { c.vram ? c.buf.handle : 0, c.buf.gpu + at, bytes }, c.vram ? nullptr : static_cast<uint8_t *>(c.cpu) + at, chunk, at, c.base + at, c.vram };
	_taken += bytes, gHeapTaken += bytes;
	return YES;
}

- (void)giveBack:(const HeapPiece *)piece
{
	std::lock_guard<std::mutex> hold(_lock);
	std::map<uint64_t, uint64_t> &free = _chunks[piece->chunk].free;
	uint64_t at = piece->at, length = piece->buf.bytes;
	_taken -= length, gHeapTaken -= length;
	auto next = free.lower_bound(at);
	if (next != free.end() && at + length == next->first)
		length += next->second, next = free.erase(next);
	if (next != free.begin()) {
		auto before = std::prev(next);
		if (before->first + before->second == at) {
			before->second += length;
			return;
		}
	}
	free[at] = length;
}

- (id<MTLDevice>)device { return _device; }
- (MTLStorageMode)storageMode { return _storage; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLResourceOptions)resourceOptions { return (MTLResourceOptions)_storage << MTLResourceStorageModeShift; }
- (MTLHeapType)type { return MTLHeapTypeAutomatic; }
- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize
{
	std::lock_guard<std::mutex> hold(_lock);
	return (NSUInteger)MIN(_taken, (uint64_t)_size);
}
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)protectionOptions { return 0; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment   // (every piece starts on a page)
{
	std::lock_guard<std::mutex> hold(_lock);
	uint64_t most = MIN(self.room, kHeapLargest);
	for (HeapChunk &c : _chunks)
		for (auto &range : c.free)
			most = MAX(most, range.second);
	return (NSUInteger)most;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	static const bool pieces = strcmp(getprogname(), "WindowServer") && (!getenv("RDNA4_HEAPS") || atoi(getenv("RDNA4_HEAPS")));
	HeapPiece piece;
	if (pieces && _device.gpu && length <= kHeapLargest && [self take:((length ?: 1) + 4095) & ~4095ull piece:&piece])
		return [[RDNA4MTLBuffer alloc] initWithDevice:_device heap:self piece:&piece length:length options:options];
	return [_device newBufferWithLength:length options:options];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	return [_device newTextureWithDescriptor:descriptor];
}

RDNA4_ANSWER_MISSING
@end

@implementation RDNA4MTLDevice (Heaps)

- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
	return [[RDNA4MTLHeap alloc] initWithDevice:self descriptor:descriptor];
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d
{
	const TextureFormat *fm = textureFormat((uint32_t)d.pixelFormat);
	const NSUInteger row = (d.width * (fm ? fm->bpp : 4) + 255) & ~(NSUInteger)255;
	return (MTLSizeAndAlign){ .size = row * d.height * MAX(d.depth, (NSUInteger)1) * MAX(d.arrayLength, (NSUInteger)1) * 2, .align = 256 };
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	return (MTLSizeAndAlign){ .size = (length + 4095) & ~(NSUInteger)4095, .align = 4096 };
}

@end

// ---- the router (the native desktop)

// The paravirtual accelerator's Metal plug-in class while the kext routes it here (src/accelcensus.cpp routePv: debug.rdna4_nativemtl=2 or 3,
// rdna4-nativews): a process the accelerator's RDNA4NativeProcesses names (WindowServer), or one started with RDNA4_NATIVE_MTL=router, gets our
// device for it; every other process Apple's paravirtual device, from Apple's bundle (RDNA4AppleMetalPluginName, ...ClassName), as before.
@interface RDNA4MTLRouter : _MTLDevice
@end

@implementation RDNA4MTLRouter

// A named process (WindowServer) that keeps starting: its third start within two minutes gets Apple's device, so that a crash on ours
// ends with the desktop back (a file of start times in the process's own temporary directory, which WindowServer's sandbox lets it write).
static BOOL crashLooping(NSString *me)
{
	NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:@"rdna4-native-starts"];
	const double now = NSDate.date.timeIntervalSince1970;
	NSMutableArray<NSNumber *> *starts = [NSMutableArray array];
	for (NSString *line in [[NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil] componentsSeparatedByString:@"\n"])
		if (line.doubleValue > now - 120)
			[starts addObject:@(line.doubleValue)];
	const BOOL looping = starts.count >= 2;
	if (!looping)
		[starts addObject:@(now)];
	[[starts componentsJoinedByString:@"\n"] writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
	if (looping)
		RLOG(@"RDNA4MTLRouter: %@: started %lu times in two minutes on the native device: Apple's this time", me, (unsigned long)starts.count);
	return looping;
}

static NSString *serviceString(io_service_t service, CFStringRef key)
{
	CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
	NSString *s = v && CFGetTypeID(v) == CFStringGetTypeID() ? (__bridge NSString *)v : nil;
	if (v && !s)
		CFRelease(v);
	return s ? CFBridgingRelease(v) : nil;
}

- (instancetype)initWithAcceleratorPort:(io_service_t)service
{
	self = [super init];   // _MTLDevice's dealloc expects its init to have run; this object goes, the one returned stays
	NSString *me = @(getprogname());
	NSArray *native = [serviceString(service, CFSTR("RDNA4NativeProcesses")) componentsSeparatedByString:@","];
	// RDNA4_NATIVE_MTL=router: this process on our device here too (=1 alone makes our device for its own service, RDNA4NativeMetal, and
	// leaves Apple's here: the checks compare the two)
	const char *env = getenv("RDNA4_NATIVE_MTL");
	if ((env && !strcmp(env, "router")) || ([native containsObject:me] && !crashLooping(me))) {
		RDNA4MTLDevice *d = [[RDNA4MTLDevice alloc] initNativeWithAcceleratorPort:service];
		RLOG(@"RDNA4MTLRouter: %@: the native device%s", me, d ? "" : " could not be made: Apple's paravirtual device");
		if (d)
			return (id)d;
	}
	NSString *name = serviceString(service, CFSTR("RDNA4AppleMetalPluginName")) ?: @"AppleParavirtGPUMetal";
	NSString *cls = serviceString(service, CFSTR("RDNA4AppleMetalPluginClassName")) ?: @"AppleParavirtDevice";
	NSBundle *bundle = [NSBundle bundleWithPath:[NSString stringWithFormat:@"/System/Library/Extensions/%@.bundle", name]];
	NSError *why = nil;
	Class apple = [bundle loadAndReturnError:&why] ? NSClassFromString(cls) : nil;
	if (!apple) {
		RLOG(@"RDNA4MTLRouter: %@: Apple's %@ (%@) could not be loaded: %@", me, cls, name, why);
		return nil;
	}
	return [(id)[apple alloc] initWithAcceleratorPort:service];
}

@end

// ---- Super Resolution: FSR 1 for drawables smaller than their layer (docs/fsr1-upscaling-plan.md)
//
// A game that renders below the screen's resolution sets its CAMetalLayer's drawableSize smaller than the pixels the layer covers, and Core
// Animation scales its frames up (bilinear). With Super Resolution on (RDNA4Gadget's setting, or RDNA4_FSR=1), the layer is kept at its
// own size instead: the app is told the size it asked for and draws into a texture of that size (RDNA4UpscaledDrawable's `small`), which
// FSR 1 upscales (EASU) and sharpens (RCAS) into the layer's real drawable when it is presented. 8-bit and 10-bit drawables (BGRA8,
// RGBA8 and their sRGB forms, RGB10A2, BGR10A2); RGBA16Float (EDR) is left to Core Animation.

static const CFStringRef kGadgetDomain = CFSTR("com.rx4darwin.RDNA4Gadget");   // where RDNA4Gadget keeps the settings

static BOOL fsrWanted(void)
{
	if (const char *env = getenv("RDNA4_FSR"))
		return atoi(env) != 0;
	return CFPreferencesGetAppBooleanValue(CFSTR("SuperResolution"), kGadgetDomain, NULL);
}

// RCAS's sharpness in thousandths of a stop (0 sharpest; AMD's samples: 0.2 stops)
static uint32_t fsrSharpness(void)
{
	if (const char *env = getenv("RDNA4_FSR_SHARPNESS"))
		return (uint32_t)atoi(env);
	Boolean set = false;
	const CFIndex v = CFPreferencesGetAppIntegerValue(CFSTR("Sharpness"), kGadgetDomain, &set);
	return set && v >= 0 ? (uint32_t)v : 200;
}

// The render scale in percent (RenderScale, RDNA4_FSR_SCALE): below 100, an app asking for a full-size drawable is given one that much
// smaller in each direction, upscaled back (FSR 1's Ultra Quality 77, Quality 67, Balanced 59, Performance 50); 100 (the default) leaves it.
static uint32_t fsrRenderScale(void)
{
	Boolean set = false;
	const char *env = getenv("RDNA4_FSR_SCALE");
	const long v = env ? atol(env) : CFPreferencesGetAppIntegerValue(CFSTR("RenderScale"), kGadgetDomain, &set);
	return (env || set) && v >= 25 && v < 100 ? (uint32_t)v : 100;
}

// The FSR kernels' pixel format (fsr1.cl's fmt): 0 8-bit channels, 1 10-bit, 2 RGBA16Float; -1 none they take
static int fsrPixelFormat(MTLPixelFormat f)
{
	switch (f) {
	case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB:
		return 0;
	case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatBGR10A2Unorm:
		return 1;
	case MTLPixelFormatRGBA16Float:
		return 2;
	default:
		return -1;
	}
}

// What Super Resolution takes from a layer: 8-bit and 10-bit drawables (EDR's RGBA16Float is left to Core Animation)
static BOOL fsrFormat(MTLPixelFormat f) { const int k = fsrPixelFormat(f); return k == 0 || k == 1; }

@implementation RDNA4MTLDevice (SuperResolution)

- (NSError *)upscale:(RDNA4MTLTexture *)src width:(uint32_t)sw height:(uint32_t)sh into:(RDNA4MTLTexture *)dst hdr:(BOOL)hdr
{
	const MTLPixelFormat f = dst.pixelFormat;
	const int kind = fsrPixelFormat(f);
	if (kind < 0 || src.pixelFormat != f || src.samples > 1 || dst.samples > 1 || !src.gpuBase || !dst.gpuBase || !sw || !sh ||
	    sw > src.width || sh > src.height)
		return rdna4Error([NSString stringWithFormat:@"an upscale of a format %lu texture into a format %lu one", (unsigned long)src.pixelFormat,
		                                             (unsigned long)f], 0);
	const uint32_t dw = (uint32_t)dst.width, dh = (uint32_t)dst.height, bpp = dst.bpp;
	@synchronized(self) {
		if (!_fsr[1].handle && (rdna4_load(&_gpu, kFsr1CodeObject, sizeof kFsr1CodeObject, "easu", &_fsr[0]) ||
		                        rdna4_load(&_gpu, kFsr1CodeObject, sizeof kFsr1CodeObject, "rcas", &_fsr[1])))
			return rdna4Error(@"the FSR kernels", 0);
		const uint64_t bytes = (uint64_t)dw * dh * bpp;
		if (_fsrMid.bytes < bytes) {
			if (_fsrMid.handle)
				rdna4_free(&_gpu, &_fsrMid);
			if (const kern_return_t kr = allocVram(self, bytes, &_fsrMid, NO))
				return rdna4Error(@"the upscale's intermediate image", kr);
		}
	}
	NSError *why = [dst.held sync];
	if (!why && dst.held)
		why = [self drainGfx];   // (the held copy's fill went to the gfx ring, the dispatches to a compute queue)
	if (why)
		return why;
	const uint32_t fmt = (uint32_t)kind | (hdr && kind == 2 ? 4u : 0u);
	// the kernels' arguments (fsr1.cl's easu and rcas): pitches in pixels, sizes
	struct __attribute__((packed)) { uint64_t src, dst; uint32_t srcPitch, dstPitch, srcW, srcH, dstW, dstH, fmt; } easu = {
		src.gpuBase, _fsrMid.gpu, (uint32_t)(src.rowBytes / bpp), dw, sw, sh, dw, dh, fmt };
	struct __attribute__((packed)) { uint64_t src, dst; uint32_t srcPitch, dstPitch, w, h, sharpness, fmt; } rcas = {
		_fsrMid.gpu, dst.gpuBase, dw, (uint32_t)(dst.rowBytes / bpp), dw, dh, fsrSharpness(), fmt };
	const uint32_t groups[3] = { (dw + 63) / 64, dh, 1 }, size[3] = { 64, 1, 1 };
	kern_return_t kr = rdna4_dispatch(&_gpu, &_fsr[0], groups, size, &easu, sizeof easu, 1000, NULL);
	if (!kr)
		kr = rdna4_dispatch(&_gpu, &_fsr[1], groups, size, &rcas, sizeof rcas, 1000, NULL);
	return kr ? rdna4Error(@"an FSR upscale", kr) : nil;
}

@end

@implementation RDNA4UpscaledDrawable {
	id<CAMetalDrawable> _real;
	RDNA4MTLTexture *_small;
}

- (instancetype)initWithReal:(id<CAMetalDrawable>)real small:(RDNA4MTLTexture *)small
{
	if ((self = [super init]))
		_real = real, _small = small;
	return self;
}

- (id<CAMetalDrawable>)real { return _real; }
- (RDNA4MTLTexture *)small { return _small; }
- (id<MTLTexture>)texture { return _small; }
- (CAMetalLayer *)layer { return _real.layer; }
- (NSUInteger)drawableID { return _real.drawableID; }
- (CFTimeInterval)presentedTime { return _real.presentedTime; }
// (the app's handler is given this drawable, the one it presented; kept by the real one until it was presented, as Metal's are)
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)block
{
	RDNA4UpscaledDrawable *me = self;
	[_real addPresentedHandler:^(id<MTLDrawable>) { block(me); }];
}
// Presented without a command buffer: through one of its own (the upscale is a step of a command buffer)
- (void)present
{
	static id<MTLCommandQueue> queue;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ queue = [_small.device newCommandQueue]; });
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	[cb presentDrawable:self];
	[cb commit];
}
- (void)presentAtTime:(CFTimeInterval)time { [self present]; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)duration { [self present]; }
- (id)forwardingTargetForSelector:(SEL)sel { return _real; }   // (anything else a drawable answers: the real one's)

@end

static void (*gRealSetDrawableSize)(id, SEL, CGSize);
static CGSize (*gRealDrawableSize)(id, SEL);
static id (*gRealNextDrawable)(id, SEL);
static const void *const kUpscaledSize = &kUpscaledSize;   // a layer's: the size the app asked for (NSValue) while it is upscaled
static const void *const kSmallTexture = &kSmallTexture;   // a real drawable's texture's: the small texture the app draws into for it

static void fsrSetDrawableSize(CAMetalLayer *layer, SEL sel, CGSize size)
{
	// the pixels the layer covers on the screen: its bounds at its window's scale (a game may set contentsScale to fit its smaller
	// frames: Unity's 1920x1080 in a 2560x1440 window), else at its own
	id view = layer.delegate;
	const CGFloat window = [view respondsToSelector:@selector(window)] ? [[view valueForKeyPath:@"window.backingScaleFactor"] doubleValue] : 0;
	const CGFloat scale = window > 0 ? window : layer.contentsScale;
	const CGSize own = CGSizeMake(round(layer.bounds.size.width * scale), round(layer.bounds.size.height * scale));
	// (a layer with no device yet counts: SDL sets the size first; the first drawable undoes it if the device is not ours)
	const BOOL ours = (!layer.device || [(id)layer.device isKindOfClass:[RDNA4MTLDevice class]]) && fsrFormat(layer.pixelFormat) && size.width >= 1 &&
	                  size.height >= 1 && size.width <= 16384 && size.height <= 16384 && own.width <= 16384 && own.height <= 16384 && fsrWanted();
	CGSize small = size, real = own;   // what the app draws, what is presented
	BOOL up = ours && size.width < own.width * 0.95 && size.height < own.height * 0.95;   // the app's own smaller frames
	const uint32_t renderScale = ours && !up ? fsrRenderScale() : 100;
	if (renderScale < 100 && size.width >= own.width * 0.95 && size.height >= own.height * 0.95) {   // a full-size one: at the render scale
		small = CGSizeMake(MAX(round(size.width * renderScale / 100), 1.0), MAX(round(size.height * renderScale / 100), 1.0));
		real = size, up = YES;
	}
	NSValue *was = objc_getAssociatedObject(layer, kUpscaledSize);
	if (up && !(was && CGSizeEqualToSize(was.sizeValue, small)))
		RLOG(@"RDNA4MTL: Super Resolution: %.0fx%.0f frames upscaled to %.0fx%.0f%s", small.width, small.height, real.width, real.height,
		     renderScale < 100 ? " (render scale)" : "");
	objc_setAssociatedObject(layer, kUpscaledSize, up ? [NSValue valueWithSize:small] : nil, OBJC_ASSOCIATION_RETAIN);
	gRealSetDrawableSize(layer, sel, up ? real : size);
}

static CGSize fsrDrawableSize(CAMetalLayer *layer, SEL sel)
{
	NSValue *asked = objc_getAssociatedObject(layer, kUpscaledSize);
	return asked ? asked.sizeValue : gRealDrawableSize(layer, sel);
}

static id fsrNextDrawable(CAMetalLayer *layer, SEL sel)
{
	NSValue *asked = objc_getAssociatedObject(layer, kUpscaledSize);
	if (asked && ![(id)layer.device isKindOfClass:[RDNA4MTLDevice class]]) {   // another device's layer after all: the size asked for
		objc_setAssociatedObject(layer, kUpscaledSize, nil, OBJC_ASSOCIATION_RETAIN);
		gRealSetDrawableSize(layer, @selector(setDrawableSize:), asked.sizeValue);
		asked = nil;
	}
	id<CAMetalDrawable> real = gRealNextDrawable(layer, sel);
	RDNA4MTLTexture *big = (RDNA4MTLTexture *)real.texture;
	if ([(id)big isKindOfClass:[RDNA4MTLTexture class]])
		[big holdAsDrawable];   // drawn in VRAM, composited from there by WindowServer
	const NSUInteger w = (NSUInteger)asked.sizeValue.width, h = (NSUInteger)asked.sizeValue.height;
	// (not one larger than asked for: a layer resized since, say; the app gets the real one)
	if (!asked || ![(id)big isKindOfClass:[RDNA4MTLTexture class]] || big.width <= w || big.height <= h)
		return real;
	RDNA4MTLTexture *small = objc_getAssociatedObject(big, kSmallTexture);
	if (!small || small.width != w || small.height != h || small.pixelFormat != big.pixelFormat) {
		MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:big.pixelFormat width:w height:h mipmapped:NO];
		d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
		d.storageMode = MTLStorageModePrivate;
		if (!(small = (RDNA4MTLTexture *)[layer.device newTextureWithDescriptor:d]))
			return real;
		objc_setAssociatedObject(big, kSmallTexture, small, OBJC_ASSOCIATION_RETAIN);
	}
	return [[RDNA4UpscaledDrawable alloc] initWithReal:real small:small];
}

// Once a process, when its first device of ours is made (not in WindowServer: its layers are not apps' frames)
static void superResolutionInstall(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		if (!strcmp(getprogname(), "WindowServer"))
			return;
		Class c = [CAMetalLayer class];
		gRealSetDrawableSize = (void (*)(id, SEL, CGSize))method_setImplementation(class_getInstanceMethod(c, @selector(setDrawableSize:)),
		                                                                          (IMP)fsrSetDrawableSize);
		gRealDrawableSize = (CGSize (*)(id, SEL))method_setImplementation(class_getInstanceMethod(c, @selector(drawableSize)), (IMP)fsrDrawableSize);
		gRealNextDrawable = (id (*)(id, SEL))method_setImplementation(class_getInstanceMethod(c, @selector(nextDrawable)), (IMP)fsrNextDrawable);
		// MetalFX's spatial scaler, once MetalFX is loaded (each image added, the ones already there first): answered on our device
		_dyld_register_func_for_add_image([](const struct mach_header *, intptr_t) { metalFXInstall(); });
	});
}

// ---- Anti-Lag (1): the CPU kept at most one frame ahead of the card
//
// A game whose CPU runs frames ahead of the card shows each frame later than the input it read: Metal lets it queue up to three
// drawables. With Anti-Lag on (RDNA4Gadget's setting, or RDNA4_ANTILAG=1), a commit that presents returns only once the frame before it has
// finished on the card, so the next frame (and its input) starts as late as it can and still keep the card busy, as AMD's Radeon Anti-Lag
// does in its Windows driver. Anti-Lag 2 (VK_AMD_anti_lag, games that mark their frames) is Mesa's layer for Vulkan apps instead.

static BOOL antiLagWanted(void)
{
	if (const char *env = getenv("RDNA4_ANTILAG"))
		return atoi(env) != 0;
	return CFPreferencesGetAppBooleanValue(CFSTR("AntiLag"), kGadgetDomain, NULL);
}

static void antiLagPace(id<MTLCommandBuffer> presenting)
{
	static std::mutex lock;
	static id<MTLCommandBuffer> previous;   // the last frame committed before this one (ponytail: one for the process, not each layer)
	static const bool windowServer = !strcmp(getprogname(), "WindowServer");
	if (windowServer || !antiLagWanted())
		return;
	id<MTLCommandBuffer> wait;
	{
		std::lock_guard<std::mutex> hold(lock);
		wait = previous;
		previous = presenting;
	}
	static std::atomic<bool> said;
	const uint64_t t0 = nowUs();
	[wait waitUntilCompleted];
	if (wait && !said.exchange(true))
		RLOG(@"RDNA4MTL: Anti-Lag: frames paced (the first waited %llu us for the frame before)", nowUs() - t0);
}

// ---- MetalFX's spatial scaler on our device: AMD FSR 1 (docs/fsr3-metalfx-plan.md, step 2)
//
// MetalFX says it supports our device, but its own spatial scaler comes back nil on it (its passes are Apple-GPU code), so a game asking
// for one (Quake II's Metal port, MetalQuake) gets none. Asked for with our device, -[MTLFXSpatialScalerDescriptor newSpatialScalerWithDevice:]
// gives an RDNA4FXSpatialScaler instead: FSR 1's EASU and RCAS on the card (upscale:width:height:into:hdr:), recorded as a step of the
// app's command buffer. MetalFX is found by name, not linked: it is loaded only in the processes that use it.

@interface RDNA4FXSpatialScaler : NSObject <MTLFXSpatialScaler>
- (instancetype)initWithDescriptor:(MTLFXSpatialScalerDescriptor *)d device:(RDNA4MTLDevice *)device;
@end

@implementation RDNA4FXSpatialScaler {
	RDNA4MTLDevice *_device;
}
@synthesize inputContentWidth = _inputContentWidth, inputContentHeight = _inputContentHeight, colorTexture = _colorTexture,
            outputTexture = _outputTexture, colorTextureFormat = _colorTextureFormat, outputTextureFormat = _outputTextureFormat,
            inputWidth = _inputWidth, inputHeight = _inputHeight, outputWidth = _outputWidth, outputHeight = _outputHeight,
            colorProcessingMode = _colorProcessingMode, fence = _fence;

- (instancetype)initWithDescriptor:(MTLFXSpatialScalerDescriptor *)d device:(RDNA4MTLDevice *)device
{
	if ((self = [super init])) {
		_device = device;
		_colorTextureFormat = d.colorTextureFormat, _outputTextureFormat = d.outputTextureFormat;
		_inputWidth = _inputContentWidth = d.inputWidth, _inputHeight = _inputContentHeight = d.inputHeight;
		_outputWidth = d.outputWidth, _outputHeight = d.outputHeight;
		_colorProcessingMode = d.colorProcessingMode;
	}
	return self;
}

- (MTLTextureUsage)colorTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)outputTextureUsage { return MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget; }

- (void)encodeToCommandBuffer:(id<MTLCommandBuffer>)commandBuffer
{
	RDNA4MTLTexture *src = (RDNA4MTLTexture *)_colorTexture, *dst = (RDNA4MTLTexture *)_outputTexture;
	if (![(id)commandBuffer isKindOfClass:[RDNA4MTLCommandBuffer class]] || ![(id)src isKindOfClass:[RDNA4MTLTexture class]] ||
	    ![(id)dst isKindOfClass:[RDNA4MTLTexture class]]) {
		RTRACE(4, @"MetalFX spatial scaler: textures or a command buffer not of this device: not encoded");
		return;
	}
	const uint32_t w = (uint32_t)MIN(_inputContentWidth ?: src.width, src.width), h = (uint32_t)MIN(_inputContentHeight ?: src.height, src.height);
	[(RDNA4MTLCommandBuffer *)commandBuffer recordUpscale:src width:w height:h into:dst
	                                                  hdr:_colorProcessingMode == MTLFXSpatialScalerColorProcessingModeHDR];
}

@end

// (a new... method: it returns a retained object, the caller releases it; plain functions would hand back an autoreleased one, which
// Quake II's ref_metal then released once too often and crashed on)
typedef id (*NewScalerFn)(id, SEL, id) __attribute__((ns_returns_retained));
static NewScalerFn gRealNewSpatialScaler;

// RDNA4Gadget's "MetalFX upscaling: AMD FSR" (on unless turned off): off, MetalFX's own scalers are asked (none that work on the card)
static BOOL metalFXWanted(void)
{
	Boolean set = false;
	const Boolean on = CFPreferencesGetAppBooleanValue(CFSTR("MetalFXFSR"), kGadgetDomain, &set);
	return !set || on;
}

__attribute__((ns_returns_retained)) static id fxNewSpatialScaler(MTLFXSpatialScalerDescriptor *d, SEL sel, id<MTLDevice> device)
{
	if (![(id)device isKindOfClass:[RDNA4MTLDevice class]] || !metalFXWanted())
		return gRealNewSpatialScaler(d, sel, device);
	if (fsrPixelFormat(d.colorTextureFormat) < 0 || d.colorTextureFormat != d.outputTextureFormat || !d.inputWidth || !d.inputHeight ||
	    !d.outputWidth || !d.outputHeight) {
		RLOG(@"RDNA4MTL: MetalFX spatial scaler of format %lu into %lu: not one FSR takes", (unsigned long)d.colorTextureFormat,
		     (unsigned long)d.outputTextureFormat);
		return nil;
	}
	RLOG(@"RDNA4MTL: MetalFX spatial scaler: AMD FSR 1, %lux%lu to %lux%lu, format %lu%s", (unsigned long)d.inputWidth,
	     (unsigned long)d.inputHeight, (unsigned long)d.outputWidth, (unsigned long)d.outputHeight, (unsigned long)d.colorTextureFormat,
	     d.colorProcessingMode == MTLFXSpatialScalerColorProcessingModeHDR ? " (HDR)" : "");
	return [[RDNA4FXSpatialScaler alloc] initWithDescriptor:d device:(RDNA4MTLDevice *)device];
}

// The temporal one: FSR 3.1's upscaler (RDNA4FXTemporal.mm)
__attribute__((ns_returns_retained)) id rdna4NewTemporalScaler(MTLFXTemporalScalerDescriptor *d, id<MTLDevice> device);
static NewScalerFn gRealNewTemporalScaler;

__attribute__((ns_returns_retained)) static id fxNewTemporalScaler(MTLFXTemporalScalerDescriptor *d, SEL sel, id<MTLDevice> device)
{
	if (![(id)device isKindOfClass:[RDNA4MTLDevice class]] || !metalFXWanted())
		return gRealNewTemporalScaler(d, sel, device);
	return rdna4NewTemporalScaler(d, device);
}

static void metalFXInstall(void)
{
	static std::atomic<bool> done;
	if (done.load(std::memory_order_relaxed))
		return;
	Class c = NSClassFromString(@"MTLFXSpatialScalerDescriptor"), t = NSClassFromString(@"MTLFXTemporalScalerDescriptor");
	Method m = c ? class_getInstanceMethod(c, @selector(newSpatialScalerWithDevice:)) : nullptr;
	Method mt = t ? class_getInstanceMethod(t, @selector(newTemporalScalerWithDevice:)) : nullptr;
	if (!m || !mt || done.exchange(true))
		return;
	gRealNewSpatialScaler = (NewScalerFn)method_setImplementation(m, (IMP)fxNewSpatialScaler);
	gRealNewTemporalScaler = (NewScalerFn)method_setImplementation(mt, (IMP)fxNewTemporalScaler);
}
