// The VA driver half of the driver bundle (docs/vcn-plan.md route 3, docs/avd-interface.md): AppleGVA opens this binary as the
// accelerator's IODVDBundleName and calls its AVD_CreateAVDAccelerator / AVD_DestroyAVDAccelerator, the pair AMD's and Intel's VA
// drivers export. Stage 2 of reading the interface: Create answers as AMD's does (the accelerator's function table, a capability
// list with one VCN engine and HEVC decode); every function of the table logs its arguments (os_log "rdna4va") and succeeds
// without doing anything, to see what AppleGVA calls with what.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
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
struct Capabilities {
	uint32_t   engineCount, pad0;
	Engine   **engines;
	uint32_t   functionCount, pad1;
	Function **functions;
};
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
	hevc.sub = 0x400;
	hevc.engine = 4;
	hevc.bandwidth = hevc.bandwidth2 = kBandwidth;
	hevc.inCount = 1;
	hevc.in[0] = { fourcc("rawb"), 1 };
	hevc.outCount = 1;
	hevc.out[0] = { fourcc("NV12"), 1 };
	capabilities = { 1, 0, engineList, 1, 0, functionList };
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

int driverState;   // what CreateDriver hands out

// AVD_DriverBitstreamBufferPoolInfo (AMD: AvdVAContext::AllocateBitStreamBufferPool): the pool's kind at 0, the size of each
// buffer at 8, its fourcc at 0xc ('rawb'), the count at 0x14 (1 to 32), and at 0x18 an array the driver fills with each buffer's
// CPU address; AppleGVA writes the bitstream into them. Two pools: kind 0 or 0x16, and kind 5.
struct BitstreamPoolInfo { uint32_t kind, pad0, bytes, fourcc, unknown, count; void **buffers; };
struct BitstreamPool { uint32_t bytes, count; void *buffers[32]; };
BitstreamPool bitstreamPools[2];

uint64_t allocateBitstreamPool(uint64_t infoAddress) {
	auto *info = reinterpret_cast<BitstreamPoolInfo *>(infoAddress);
	if (!info || !info->buffers || info->count < 1 || info->count > 32 || (info->kind && info->kind != 0x16 && info->kind != 5))
		return 5;
	BitstreamPool &pool = bitstreamPools[info->kind == 5];
	for (uint32_t i = 0; i < pool.count; i++)
		vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(pool.buffers[i]), pool.bytes);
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
	os_log_error(va_log(), "rdna4va: %{public}s(0x%llx, 0x%llx, 0x%llx, 0x%llx)", kNames[N], a0, a1, a2, a3);
	char what[48];
	snprintf(what, sizeof(what), "%s arg1", kNames[N]);
	dump(what, a1, 128);
	snprintf(what, sizeof(what), "%s arg2", kNames[N]);
	dump(what, a2, 64);
	if (N == 0 && a0)   // CreateDriver(void **driver, AVD_DriverCreate *)
		*reinterpret_cast<void **>(a0) = &driverState;
	if (N == 5)         // AllocateBitstreamBufferPool(driver, info)
		return allocateBitstreamPool(a1);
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
		snprintf(flag, sizeof(flag), "%s/../../Resources/rdna4va-enabled", self.dli_fname);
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
	accelerator.state = &driverState;
	for (int i = 0; i < 16; i++)
		accelerator.table[i] = Entries::entries[i];
	*out = &accelerator;
	return 0;
}

extern "C" __attribute__((visibility("default"))) int AVD_DestroyAVDAccelerator(void *accel) {
	os_log_error(va_log(), "rdna4va: AVD_DestroyAVDAccelerator(%p)", accel);
	return 0;
}
