// The VA driver half of the driver bundle (docs/vcn-plan.md route 3, docs/avd-interface.md): AppleGVA opens this binary as the
// accelerator's IODVDBundleName and calls its AVD_CreateAVDAccelerator / AVD_DestroyAVDAccelerator, the pair AMD's and Intel's VA
// drivers export. Stage 2 of reading the interface: Create answers as AMD's does (the accelerator's function table, a capability
// list with one VCN engine and HEVC decode); every function of the table logs its arguments (os_log "rdna4va") and succeeds
// without doing anything, to see what AppleGVA calls with what.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <os/log.h>

static os_log_t va_log() {
	static os_log_t l = os_log_create("org.rdna4.va", "avd");
	return l;
}

// `n` bytes (at most 256) at `p` if they can be read, without faulting on a value that is no pointer.
static void dump(const char *what, uint64_t p, size_t n = 64) {
	uint8_t b[256];
	n = n > sizeof(b) ? sizeof(b) : n;
	vm_size_t got = 0;
	if (p < 0x1000 || vm_read_overwrite(mach_task_self(), p, n, reinterpret_cast<vm_address_t>(b), &got) != KERN_SUCCESS || got != n)
		return;
	for (size_t at = 0; at < n; at += 64) {
		char hex[129];
		for (size_t i = 0; i < 64 && at + i < n; i++)
			snprintf(hex + 2 * i, 3, "%02x", b[at + i]);
		os_log_error(va_log(), "rdna4va: %{public}s +0x%zx -> %{public}s", what, at, hex);
	}
}

// Who called: the first few return addresses as image + offset (static addresses in the extracted image = its base + offset).
static void callers(const char *what) {
	void *frames[8];
	const int n = backtrace(frames, 8);
	for (int i = 1; i < n; i++) {
		Dl_info info {};
		if (dladdr(frames[i], &info) && info.dli_fname) {
			const char *name = strrchr(info.dli_fname, '/');
			os_log_error(va_log(), "rdna4va: %{public}s caller %d: %{public}s+0x%lx", what, i, name ? name + 1 : info.dli_fname,
			             static_cast<unsigned long>(reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(info.dli_fbase)));
		}
	}
}

// RDNA4VAHevc.mm: a decoder per context (null without the card's Vulkan), one picture decoded into `surface` per call.
void *hevcDecoderCreate();
void hevcDecoderDestroy(void *decoder);
bool hevcDecode(void *decoder, const uint8_t *data, uint32_t width, uint32_t height, IOSurfaceRef surface);

namespace {
// docs/avd-interface.md "The capability data".
struct Format { uint32_t fourcc, flag; };
struct Engine {
	uint32_t type;
	char     name[0x84];
	uint64_t bandwidth;
	uint32_t zero;
	uint32_t pad;
};
static_assert(sizeof(Engine) == 0x98, "Engine");
struct Function {
	uint32_t  kind, pad0;
	uint64_t  sub;
	uint32_t  engine, pad1;
	uint64_t  bandwidth, bandwidth2;
	uint32_t  inCount;
	Format    in[64];
	uint32_t  outCount;
	Format    out[64];
	Function *buddy;
};
static_assert(sizeof(Function) == 0x438 && __builtin_offsetof(Function, outCount) == 0x22c &&
              __builtin_offsetof(Function, buddy) == 0x430, "Function");
// AMD's block is AvdCapability + 8 .. + 0x490; AppleGVA reads past the four header fields, so ours has the same size: AMD's
// accelerator's status record at 0x20 (0x68 bytes), each engine's throughput in units of 0x5a000 at 0x88 (what
// GetDecoderBandwidthLimit reports, multiplied back), its load in percent at 0xb8 (AMD: AvdCapability::refreshCapabilityList).
struct Capabilities {
	uint32_t   engineCount, pad0;
	Engine   **engines;
	uint32_t   functionCount, pad1;
	Function **functions;
	uint8_t    status[0x68];
	uint64_t   units[6];
	uint32_t   loadPercent[6];
	uint8_t    rest[0x490 - 8 - 0xd0];
};
static_assert(__builtin_offsetof(Capabilities, units) == 0x88 && __builtin_offsetof(Capabilities, loadPercent) == 0xb8 &&
              sizeof(Capabilities) == 0x488, "Capabilities");
struct Caps {   // AVD_CreateAVDAccelerator's third argument, 0x128 bytes
	uint32_t      renderer, zero;
	Capabilities *capabilities;
	uint64_t      one;
	uint32_t      zero2;
	char          name[16];
};

constexpr uint32_t fourcc(const char *s) { return uint32_t(s[0]) << 24 | uint32_t(s[1]) << 16 | uint32_t(s[2]) << 8 | uint32_t(s[3]); }
constexpr uint64_t kBandwidth = 7680ull * 4320 * 60;   // ponytail: AMD's per-chip number; 8K60 in pixels a second until its unit is read

Engine engine;
Function hevc;
Engine *engineList[1] = { &engine };
Function *functionList[1] = { &hevc };
Capabilities capabilities;

void fillCapabilities() {
	engine = Engine {};
	engine.type = 4;
	strlcpy(engine.name, "vcn0 engine", sizeof(engine.name));
	engine.bandwidth = kBandwidth;
	hevc = Function {};
	hevc.kind = 1;
	hevc.sub = 0x800;   // AppleGVA's HEVC decoder looks for this one (createDecoderFunctionInfo passes its codec 0x40): AMD's entry 5
	hevc.engine = 4;
	hevc.bandwidth = hevc.bandwidth2 = kBandwidth;
	hevc.inCount = 1;
	hevc.in[0] = { fourcc("rawb"), 1 };
	hevc.outCount = 4;   // AMD's for entry 5: 8-bit NV12, its full-range twin, and their 10-bit forms
	hevc.out[0] = { fourcc("NV12"), 1 };
	hevc.out[1] = { fourcc("x420"), 1 };
	hevc.out[2] = { fourcc("420f"), 1 };
	hevc.out[3] = { fourcc("xf20"), 1 };
	capabilities = Capabilities {};
	capabilities.engineCount = 1;
	capabilities.engines = engineList;
	capabilities.functionCount = 1;
	capabilities.functions = functionList;
	capabilities.units[0] = kBandwidth / 0x5a000;
}

// The accelerator object: the driver's state, then the function table (docs/avd-interface.md).
struct Accelerator {
	void *state;
	void *table[16];
};
static_assert(sizeof(Accelerator) == 0x88, "Accelerator");

const char *const kNames[16] = { "CreateDriver", "DeleteDriver", "CreateContexts", "DeleteContexts", "GetBitstreamBufferInfo",
	"AllocateBitstreamBufferPool", "FreeBitstreamBufferPool", "GetPixelBufferInfo", "AllocatePixelBufferPool",
	"FreePixelBufferPool", "ScheduleAVDCommands", "QueryAVDCommandStatus", "SetContextParameter", "GetContextParameter",
	"SetDriverParameter", "GetDriverParameter" };


// AVD_DriverBitstreamBufferPoolInfo (AMD: AvdVAContext::AllocateBitStreamBufferPool): the pool's kind at 0, the size of each
// buffer at 8, its fourcc at 0xc ('rawb'), the count at 0x14 (1 to 32), and at 0x18 an array the driver fills with each buffer's
// CPU address; AppleGVA writes the bitstream into them. Two pools: kind 0 or 0x16, and kind 5.
struct BitstreamPoolInfo { uint32_t kind, pad0, bytes, fourcc, unknown, count; void **buffers; };
struct BitstreamPool { uint32_t bytes, count; void *buffers[32]; };
// A driver, as CreateDriver hands it out: one per AppleGVA session, each with its own bitstream pools (CMPhoto's HEIC tiles open many
// sessions at once: with pools shared, a new session freed the buffers another was writing into, 2026-11-29).
struct Driver { BitstreamPool pools[2]; };

void freePool(BitstreamPool &pool) {
	for (uint32_t i = 0; i < pool.count; i++)
		vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(pool.buffers[i]), pool.bytes);
	pool = {};
}

// AVD_DriverParamList: a count, then an array of {uint32 id; void *value} (AMD: AvdVAInterface::GetDriverParameter). AMD answers
// 1 (two hardware words), 2 and 8 (content-protection key exchange), 9 (function availability), 13 (decoder bandwidth limit) and
// 14 (the capability data); any other id is unsupported (1).
struct DriverParam { uint32_t id, pad; void *value; };
struct DriverParamList { uint32_t count, pad; DriverParam *params; };
struct FunctionAvailability { uint32_t kind, sub, engine, bandwidth; };

uint64_t getDriverParameters(uint64_t listAddress) {
	auto *list = reinterpret_cast<DriverParamList *>(listAddress);
	if (!list || !list->params)
		return 5;
	for (uint32_t i = 0; i < list->count; i++) {
		DriverParam &p = list->params[i];
		os_log_error(va_log(), "rdna4va: driver parameter %u (value %p)", p.id, p.value);
		dump("driver parameter value", reinterpret_cast<uint64_t>(p.value), 32);
		switch (p.id) {
		case 9: {
			auto *a = static_cast<FunctionAvailability *>(p.value);
			if (a->kind != hevc.kind || a->sub != hevc.sub || a->engine != hevc.engine) {
				a->bandwidth = 0;
				return 1;
			}
			a->bandwidth = static_cast<uint32_t>(hevc.bandwidth);
			break;
		}
		case 13:
			*static_cast<uint32_t *>(p.value) = static_cast<uint32_t>(kBandwidth / 0x5a000 * 0x5a000);
			break;
		case 14:
			p.value = &capabilities;
			break;
		default:
			return 1;
		}
	}
	return 0;
}

// AVD_DriverContextInit: {AVD_DriverContextInfo *info; out: the capability data}; the info: {uint32 count; AVD_FunctionInfo
// **functions; out: void **contexts}, one context per function (AMD: AvdVAInterface::CreateContexts). An AVD_FunctionInfo gives
// AMD's CreateDecoder the 32-bit values at 0x20 and 0x24 (the size), 0x18 and 0x10.
struct ContextInfo { uint32_t count, pad; void **functions; void **contexts; };
struct ContextInit { ContextInfo *info; void *capabilities; };
struct Context { uint32_t width, height, at18, at10; void *decoder; };

uint64_t createContexts(uint64_t initAddress) {
	auto *init = reinterpret_cast<ContextInit *>(initAddress);
	if (!init || !init->info)
		return 5;
	ContextInfo *info = init->info;
	for (uint32_t i = 0; i < info->count; i++) {
		auto *f = static_cast<const uint8_t *>(info->functions[i]);
		dump("function info", reinterpret_cast<uint64_t>(f), 128);
		auto *c = new Context { *reinterpret_cast<const uint32_t *>(f + 0x20), *reinterpret_cast<const uint32_t *>(f + 0x24),
		                        *reinterpret_cast<const uint32_t *>(f + 0x18), *reinterpret_cast<const uint32_t *>(f + 0x10),
		                        hevcDecoderCreate() };
		os_log_error(va_log(), "rdna4va: context %u: %ux%u (0x18 %u, 0x10 %u)", i, c->width, c->height, c->at18, c->at10);
		info->contexts[i] = c;
	}
	init->capabilities = &capabilities;
	return 0;
}

// AVD_ContextParamList {uint32 count; entries}, 0x30 bytes each: kind at 0 and sub-kind at 8 (as the functions'), the parameter id
// at 0x20, its value at 0x28 (AMD: AvdVAInterface::GetContextParameter answers id 0xb only, and success to the rest). Id 0xb is
// what AppleGVAHEVCDecoder hands VTTileDecoderSessionSetTileDecodeRequirements for tile decoding (CMPhoto's HEIC grids): tile
// width and height pixel alignment, the maximum canvas row bytes (AppleGVA derives the maximum canvas width from it), the smallest
// and largest tile. Left zero, CMPhoto divided by it and the Wallpaper settings crashed; too small, every HEIC tile failed
// (2026-11-29). Pictures are copied into the canvas row by row, so any alignment does; the sizes are VCN 5's for HEVC.
struct ContextParam { uint32_t kind, pad0; uint64_t sub; uint64_t unused[2]; uint32_t id, pad1; void *value; };
static_assert(sizeof(ContextParam) == 0x30, "ContextParam");
struct ContextParamList { uint32_t count, pad; ContextParam *params; };
struct TileInfo { uint32_t widthAlign, heightAlign, maxCanvasRowBytes, minWidth, minHeight, maxWidth, maxHeight; };

uint64_t getContextParameters(uint64_t address) {
	auto *list = reinterpret_cast<ContextParamList *>(address);
	if (!list || !list->params)
		return 5;
	for (uint32_t i = 0; i < list->count; i++) {
		const ContextParam &p = list->params[i];
		if (p.kind == 1 && p.id == 0xb && p.value)
			*static_cast<TileInfo *>(p.value) = { 16, 16, 65536, 64, 64, 8192, 4352 };
	}
	return 0;
}

// AVD_DriverContextDelete {uint32 count; void **contexts} (AMD: AvdVAInterface::DeleteContexts).
struct ContextDelete { uint32_t count, pad; Context **contexts; };

uint64_t deleteContexts(uint64_t address) {
	auto *list = reinterpret_cast<ContextDelete *>(address);
	if (!list || !list->contexts)
		return 5;
	for (uint32_t i = 0; i < list->count; i++) {
		if (Context *c = list->contexts[i]) {
			hevcDecoderDestroy(c->decoder);
			delete c;
		}
	}
	return 0;
}

// AVD_CmdList {uint32 count; AVD_CmdInfo **commands} and AVD_RefConList {uint32 count (the same); out: void **refcons}; each command
// gets a handle QueryAVDCommandStatus is later asked about (AMD: AvdVAContext::ScheduleCommandList, ScheduleCommand). An
// AVD_CmdInfo: kind 0 and sub-kind 8 (as the function entries; decode: 1 or 0x80), the context at 0x18, the decode data at 0x20,
// a dependency at 0x28, at 0x30 the output (its +0x20 -> +0x10: the IOSurface; AMD: DecodePicture).
struct CmdList { uint32_t count, pad; uint8_t **commands; };
struct RefConList { uint32_t count, pad; void **refcons; };
uint32_t refconSerial;

// Each command decoded before this returns: its refcon then says done (1) to QueryAVDCommandStatus.
uint64_t scheduleCommands(uint64_t listAddress, uint64_t refconsAddress) {
	auto *list = reinterpret_cast<CmdList *>(listAddress);
	auto *refcons = reinterpret_cast<RefConList *>(refconsAddress);
	if (!list || !refcons || list->count != refcons->count)
		return 5;
	for (uint32_t i = 0; i < list->count; i++) {
		uint8_t *cmd = list->commands[i];
		auto *context = *reinterpret_cast<Context **>(cmd + 0x18);
		const auto *data = *reinterpret_cast<const uint8_t **>(cmd + 0x20);
		// The output: decode data +0x10 (AMD's DecodePicture hands it to getIOSurfaceBuffer).
		IOSurfaceRef surface = data ? *reinterpret_cast<IOSurfaceRef const *>(data + 0x10) : nullptr;
		if (surface && CFGetTypeID(surface) != IOSurfaceGetTypeID())
			surface = nullptr;
		const bool ok = context && hevcDecode(context->decoder, data, context->width, context->height, surface);
		if (!ok || refconSerial < 2)
			os_log_error(va_log(), "rdna4va: command %u: context %p, surface %p (id %u): %{public}s", refconSerial, context, surface,
			             surface ? IOSurfaceGetID(surface) : 0, ok ? "decoded" : "not decoded");
		refcons->refcons[i] = reinterpret_cast<void *>(static_cast<uintptr_t>(++refconSerial));
	}
	return 0;
}

// AVD_QueryList {uint32 count; entries}, 0x18 bytes each: the refcon at 0, a wait flag at 0xc, out: status at 0x10 (1 done, 2 not
// yet, 3 timed out) and an error at 0x14 (AMD: AvdVAContext::QueryCommandStatus).
struct QueryEntry { void *refcon; uint32_t at8, wait, status, error; };
struct QueryList { uint32_t count, pad; QueryEntry *entries; };

uint64_t queryStatus(uint64_t listAddress) {
	auto *list = reinterpret_cast<QueryList *>(listAddress);
	if (!list || !list->entries)
		return 5;
	for (uint32_t i = 0; i < list->count; i++) {
		list->entries[i].status = 1;
		list->entries[i].error = 0;
	}
	return 0;
}

uint64_t allocateBitstreamPool(Driver *driver, uint64_t infoAddress) {
	auto *info = reinterpret_cast<BitstreamPoolInfo *>(infoAddress);
	if (!driver || !info || !info->buffers || info->count < 1 || info->count > 32 || (info->kind && info->kind != 0x16 && info->kind != 5))
		return 5;
	BitstreamPool &pool = driver->pools[info->kind == 5];
	freePool(pool);
	pool = BitstreamPool { info->bytes, info->count, {} };
	for (uint32_t i = 0; i < info->count; i++) {
		vm_address_t at = 0;
		if (vm_allocate(mach_task_self(), &at, info->bytes, VM_FLAGS_ANYWHERE) != KERN_SUCCESS)
			return 7;
		pool.buffers[i] = info->buffers[i] = reinterpret_cast<void *>(at);
	}
	os_log_error(va_log(), "rdna4va: bitstream pool %d: %u buffers of %u bytes", info->kind == 5, info->count, info->bytes);
	return 0;
}

template <int N> uint64_t entry(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
	static int calls;
	if (calls++ < 8) {   // the first few of each: per-frame and per-session calls would flood the log
		os_log_error(va_log(), "rdna4va: %{public}s(0x%llx, 0x%llx, 0x%llx, 0x%llx)", kNames[N], a0, a1, a2, a3);
		callers(kNames[N]);
		char what[48];
		snprintf(what, sizeof(what), "%s arg1", kNames[N]);
		dump(what, a1, 128);
		snprintf(what, sizeof(what), "%s arg2", kNames[N]);
		dump(what, a2, 64);
	}
	auto *driver = reinterpret_cast<Driver *>(a0);
	if (N == 0 && a0)   // CreateDriver(void **driver, AVD_DriverCreate *)
		*reinterpret_cast<void **>(a0) = new Driver {};
	if (N == 1 && driver) {   // DeleteDriver(driver)
		for (BitstreamPool &pool : driver->pools)
			freePool(pool);
		delete driver;
	}
	if (N == 5)         // AllocateBitstreamBufferPool(driver, info)
		return allocateBitstreamPool(driver, a1);
	if (N == 6 && driver)   // FreeBitstreamBufferPool(driver, kind)
		freePool(driver->pools[a1 == 5]);
	if (N == 15)        // GetDriverParameter(driver, list)
		return getDriverParameters(a1);
	if (N == 2)         // CreateContexts(driver, init)
		return createContexts(a1);
	if (N == 13)        // GetContextParameter(driver, list)
		return getContextParameters(a1);
	if (N == 3)         // DeleteContexts(driver, list)
		return deleteContexts(a1);
	if (N == 10)        // ScheduleAVDCommands(driver, commands, refcons)
		return scheduleCommands(a1, a2);
	if (N == 11)        // QueryAVDCommandStatus(driver, list)
		return queryStatus(a1);
	return 0;
}
template <int... I> struct Table { static inline void *const entries[] = { reinterpret_cast<void *>(&entry<I>)... }; };
using Entries = Table<0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15>;

Accelerator accelerator;
} // namespace

extern "C" __attribute__((visibility("default"))) int AVD_CreateAVDAccelerator(void **out, const void *params, void *capsOut) {
	os_log_error(va_log(), "rdna4va: AVD_CreateAVDAccelerator(%p, %p, %p) from %{public}s", out, params, capsOut, getprogname());
	dump("Create params", reinterpret_cast<uint64_t>(params), 64);
	if (!out || !params || !capsOut)
		return 5;
	*out = nullptr;
	// Until it decodes, the driver declines every session (VideoToolbox then decodes on the CPU) unless its bundle carries
	// Resources/rdna4va-enabled, which only test installs do: an accepted session that never delivers a frame hangs whatever
	// waits for it (Tahoe's video wallpapers did, 2026-11-29).
	static const bool enabled = [] {
		Dl_info self {};
		if (!dladdr(reinterpret_cast<void *>(&AVD_CreateAVDAccelerator), &self) || !self.dli_fname)
			return false;
		char flag[PATH_MAX];
		snprintf(flag, sizeof(flag), "%s", self.dli_fname);   // .../Contents/MacOS/<binary>
		if (char *slash = strrchr(flag, '/'))
			snprintf(slash, sizeof(flag) - static_cast<size_t>(slash - flag), "/../Resources/rdna4va-enabled");
		return access(flag, F_OK) == 0;
	}();
	if (!enabled)
		return 1;
	fillCapabilities();
	auto *caps = static_cast<Caps *>(capsOut);
	caps->renderer = 0x1020002;
	caps->capabilities = &capabilities;
	caps->one = 1;
	strlcpy(caps->name, "RDNA4AVDDriver", sizeof(caps->name));
	static int acceleratorState;
	accelerator.state = &acceleratorState;
	for (int i = 0; i < 16; i++)
		accelerator.table[i] = Entries::entries[i];
	*out = &accelerator;
	return 0;
}

extern "C" __attribute__((visibility("default"))) int AVD_DestroyAVDAccelerator(void *accel) {
	os_log_error(va_log(), "rdna4va: AVD_DestroyAVDAccelerator(%p)", accel);
	return 0;
}
