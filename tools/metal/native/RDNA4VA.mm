// The VA driver half of the driver bundle (docs/vcn-plan.md route 3, docs/avd-interface.md): AppleGVA opens this binary as the
// accelerator's IODVDBundleName and calls its AVD_CreateAVDAccelerator / AVD_DestroyAVDAccelerator, the pair AMD's and Intel's VA
// drivers export. Create answers as AMD's does (the accelerator's function table, a capability list with the VCN engine and its
// functions); the driver decodes HEVC, VP9 and H.264 and encodes H.264 on the card through RADV (RDNA4VAHevc.mm, RDNA4VP9Decoder.mm,
// RDNA4VAH264.mm, RDNA4Encoder.mm). The first calls of each table function are logged (os_log "rdna4va").
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "RDNA4Encoder.h"
#include "RDNA4JpegDecoder.h"
#include "RDNA4VP9Decoder.h"
#include "RDNA4VkVideo.h"

#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <memory>
#include <mach-o/dyld.h>
#include <string>
#include <execinfo.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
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
bool hevcAvailable();   // RADV opened and the card's decode queue found (once per process)
void *hevcDecoderCreate();
void hevcDecoderDestroy(void *decoder);
void *h264VaCreate();   // RDNA4VAH264.mm
void h264VaDestroy(void *decoder);
bool h264VaDecode(void *decoder, const uint8_t *data, const uint8_t *bitstream, size_t bitstreamBytes, IOSurfaceRef surface);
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

Engine engine, engine0;
Function hevc, vp9, h264, h264Buddy, h264Conversion, h264Post, enc20, encH264, encHevc, jpegDecoder, jpegScaler;
Engine *engineList[2] = { &engine, &engine0 };
Function *functionList[11] = { &hevc, &vp9, &h264, &h264Buddy, &h264Conversion, &h264Post, &enc20, &encH264, &encHevc, &jpegDecoder,
                              &jpegScaler };
Capabilities capabilities;

// A function on the VCN engine: `in` in (the bitstream, 'rawb', for a decoder), the given surface formats out, each with the word
// `outFlag` beside it. AppleGVA's HEVC and VP9 match outputs by fourcc alone; its H.264 setup (stripped code at 0x7ffa0c5b5218 in
// the extracted AppleGVA, matcher 0x7ffa0c5aedc9) wants {fourcc, 5}, as Intel's driver lists them: with 1, "ctx_info.error = d".
Function decodeFunction(uint32_t kind, uint64_t sub, std::initializer_list<const char *> outs, const char *in = "rawb",
                        uint32_t outFlag = 1) {
	Function f {};
	f.kind = kind;
	f.sub = sub;
	f.engine = 4;
	f.bandwidth = f.bandwidth2 = kBandwidth;
	f.inCount = 1;
	f.in[0] = { fourcc(in), 1 };
	for (const char *o : outs)
		f.out[f.outCount++] = { fourcc(o), outFlag };
	return f;
}

void fillCapabilities(bool vpa) {
	engine = Engine {};
	engine.type = 4;
	strlcpy(engine.name, "vcn0 engine", sizeof(engine.name));
	engine.bandwidth = kBandwidth;
	// AppleGVA's HEVC decoder looks for sub-kind 0x800 (createDecoderFunctionInfo passes its codec 0x40): AMD's entry 5, with its
	// formats: 8-bit NV12, its full-range twin, and their 10-bit forms.
	hevc = decodeFunction(1, 0x800, { "NV12", "x420", "420f", "xf20" });
	// AppleGVAVPXDecoder (VideoToolbox's "VPX HW Decoder", needs the kext's IOGVAXDecode): AppleGVA's VP9 flow looks up its
	// decode function with codec 0x80, which its function finder answers with sub-kind 0x1000, no buddy (Intel's driver is the
	// only other one with VP9 for AppleGVA). Its output formats as HEVC's (the VP9 flow asks for x420 and xf20 at 10 bits).
	vp9 = decodeFunction(1, 0x1000, { "NV12", "x420", "420f", "xf20" });
	// VideoToolbox's own H.264 (GVA) decoder: sub-kind 0x8 with a kind-0x10 buddy (AMD's entries 0 and 20: NV12 out, the buddy NV12
	// in), and a kind-0x80 "conversion" function whose buddy is the decoder (AMD's entry 9, 'rawb' in and out): AppleGVA's
	// createDecoderInstance wants it (m_conv_cap) and compares its engine's name. Its encoder lookup (kind 2, sub-kind 0x10) falls
	// back to a type-0 engine and compares that one's name too (with none, the name was NULL and strcmp crashed): engine0, which
	// runs no function.
	engine0 = Engine {};
	engine0.type = 0;
	strlcpy(engine0.name, "uvd0 engine", sizeof(engine0.name));
	h264Buddy = decodeFunction(0x10, 0x1, { "NV12", "2vuy" }, "NV12", 5);
	h264 = decodeFunction(1, 0x8, { "NV12" }, "rawb", 5);
	h264.buddy = &h264Buddy;
	h264Conversion = decodeFunction(0x80, 0x1, { "rawb" });
	h264Conversion.buddy = &h264;
	// Its post-processor: VideoToolbox's H.264 (GVA) request lists a kind-2, sub-kind-0x10 function; without a format converter
	// (kind 0x10, sub-kind 0x20, only looked for when 2vuy or BGRA is asked for) AppleGVA wants one whose inputs take the decoder's
	// output and whose outputs give the format asked for (stripped code at 0x7ffa0c5b3488 and 0x7ffa0c5b385c), else
	// "ctx_info.error = d" (2026-11-29).
	h264Post = decodeFunction(2, 0x10, { "NV12", "420v", "420f", "2vuy" }, "NV12", 5);
	// Encoders: kind 0x20 (AMD's ScheduleCommand sends it to EncodePicture), sub-kinds 0x20, 0x800 and 0x1000 (AMD's entries 24 to
	// 26: NV12 in, 'rawb' out, no buddy). VideoToolbox's H.264 (GVA) encoder takes 0x800, its HEVC one (AppleGVAHEVCEncoder) 0x1000;
	// 0x20 is AMD's too, its user not seen.
	enc20 = decodeFunction(0x20, 0x20, { "rawb" }, "NV12");
	encH264 = decodeFunction(0x20, 0x800, { "rawb" }, "NV12");
	encHevc = decodeFunction(0x20, 0x1000, { "rawb" }, "NV12");
	capabilities = Capabilities {};
	capabilities.engineCount = 2;
	capabilities.engines = engineList;
	// AppleVPA (ImageIO's hardware JPEG path, reached through the kext's rdna4-vpanub=1 entry, docs/jpeg-plan.md step 2): its
	// Scheduler_JPEG::create_decode_node looks for a function of kind 1, sub-kind 0x400, listed for AppleVPA alone; its commands
	// are decoded in scheduleCommands. ponytail: one capability list per process, so a process using both AppleGVA and AppleVPA
	// sees the last Create's.
	jpegDecoder = decodeFunction(1, 0x400, { "420v", "420f", "2vuy", "BGRA", "NV12" });
	// Its create_scaler_node then wants kind 2, sub-kind 0x800 (a post-processor, as H.264's kind 2, 0x10).
	jpegScaler = decodeFunction(2, 0x800, { "420v", "420f", "2vuy", "BGRA", "NV12" }, "NV12");
	capabilities.functionCount = vpa ? 11 : 9;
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
struct Driver { BitstreamPool pools[2], pixelPool; };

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
			const Function *found = nullptr;
			for (uint32_t f = 0; f < capabilities.functionCount; f++)
				if (a->kind == functionList[f]->kind && a->sub == functionList[f]->sub && a->engine == functionList[f]->engine)
					found = functionList[f];
			a->bandwidth = found ? static_cast<uint32_t>(found->bandwidth) : 0;
			if (!found)
				return 1;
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
// sub: the function's sub-kind (codec); decoder: HEVC's (RDNA4VAHevc.mm), vp9: VP9's. vkLease first: destroyed last, after the
// Vulkan sessions the members below hold.
struct Context { vkv::Lease vkLease; uint32_t width = 0, height = 0, at18 = 0, at10 = 0; void *decoder = nullptr; uint64_t sub = 0;
                 std::unique_ptr<vp9::Decoder> vp9; void *h264 = nullptr;
                 bool encode = false; std::unique_ptr<enc::Encoder> encoder;
                 std::unique_ptr<rdna4jpeg::Decoder> jpeg;   // AppleVPA's JPEG decoder function (sub-kind 0x400)
                 uint32_t ringAt = 0;   // encode (AppleGVAHEVCEncoder): where the next picture goes in the bitstream buffer
                 uint32_t kind = 0;     // the function's kind: a sub-kind alone is not unique (HEVC's decoder and JPEG's scaler are 0x800)
};

uint64_t createContexts(uint64_t initAddress) {
	auto *init = reinterpret_cast<ContextInit *>(initAddress);
	if (!init || !init->info)
		return 5;
	// The card's Vulkan, opened by the first session that decodes or encodes in this process: without it the session fails here
	// (VideoToolbox then uses the CPU), not later (a session accepted but never given a picture hangs whatever waits for it: Tahoe's
	// video wallpapers did, 2026-11-29).
	ContextInfo *info = init->info;
	// AppleVPA's JPEG decoder and scaler need no Vulkan: the decoder goes through the kext's JPEG queue on a connection of its own.
	bool jpegOnly = true;
	for (uint32_t i = 0; i < info->count; i++) {
		auto *f = static_cast<const uint8_t *>(info->functions[i]);
		const uint32_t kind = *reinterpret_cast<const uint32_t *>(f);
		const uint64_t sub = *reinterpret_cast<const uint64_t *>(f + 8);
		jpegOnly &= (kind == 1 && sub == jpegDecoder.sub) || (kind == 2 && sub == jpegScaler.sub);
	}
	vkv::Lease deviceLease;
	if (!jpegOnly) {
		deviceLease = vkv::Lease::acquire();
		if (!deviceLease) {
			os_log_error(va_log(), "rdna4va: no contexts in %{public}s: the card's Vulkan did not open", getprogname());
			return 1;
		}
	}
	for (uint32_t i = 0; i < info->count; i++) {
		auto *f = static_cast<const uint8_t *>(info->functions[i]);
		dump("function info", reinterpret_cast<uint64_t>(f), 128);
		auto *c = new Context;
		c->width = *reinterpret_cast<const uint32_t *>(f + 0x20);
		c->height = *reinterpret_cast<const uint32_t *>(f + 0x24);
		c->at18 = *reinterpret_cast<const uint32_t *>(f + 0x18);
		c->at10 = *reinterpret_cast<const uint32_t *>(f + 0x10);
		c->sub = *reinterpret_cast<const uint64_t *>(f + 8);
		const uint32_t kind = *reinterpret_cast<const uint32_t *>(f);
		c->kind = kind;
		if (!jpegOnly)
			c->vkLease = vkv::Lease::acquire();
		if (kind == 1 && c->sub == hevc.sub)
			c->decoder = hevcDecoderCreate();
		if (kind == 1 && c->sub == vp9.sub)
			c->vp9 = std::make_unique<vp9::Decoder>(c->width, c->height);
		if (kind == 1 && c->sub == h264.sub)
			c->h264 = h264VaCreate();
		c->encode = kind == 0x20;
		if ((kind == 1 && c->sub == hevc.sub && !c->decoder) ||
		    (kind == 1 && c->sub == jpegDecoder.sub && !(c->jpeg = rdna4jpeg::Decoder::make()))) {   // (no JPEG queue or no free connection)
			delete c;
			for (uint32_t j = 0; j < i; j++) {
				auto *prev = static_cast<Context *>(info->contexts[j]);
				if (prev->decoder)
					hevcDecoderDestroy(prev->decoder);
				if (prev->h264)
					h264VaDestroy(prev->h264);
				delete prev;
			}
			return 1;
		}
		os_log_error(va_log(), "rdna4va: context %u: sub-kind 0x%llx, %ux%u (0x18 %u, 0x10 %u)", i, c->sub, c->width, c->height,
		             c->at18, c->at10);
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
		// AppleVPA's JPEG decoder limits (id 8): {count, up to 16 32-bit values, the largest width at 0x44, height at 0x48}; its scaler's
		// (id 5): eight doubles, the least and largest input width and height, then the same for the output (docs/jpeg-plan.md,
		// step 2). The card's JPEG decoder takes 64 to 16384 a side (Mesa's ac_video.c). ponytail: the list's meaning is not known;
		// a guess of output pixel formats, which AppleVPA accepted (card, 2026-12-01).
		if (p.kind == 1 && p.sub == 0x400 && p.id == 8 && p.value) {
			auto *limits = static_cast<uint32_t *>(p.value);
			const uint32_t formats[] = { fourcc("420f"), fourcc("420v"), fourcc("2vuy"), fourcc("BGRA") };
			limits[0] = 4;
			memcpy(limits + 1, formats, sizeof(formats));
			limits[0x44 / 4] = 16384;
			limits[0x48 / 4] = 16384;
		}
		if (p.kind == 2 && p.sub == 0x800 && p.id == 5 && p.value) {
			const double scaler[8] = { 16, 16, 16384, 16384, 16, 16, 16384, 16384 };
			memcpy(p.value, scaler, sizeof(scaler));
		}
		if (p.kind == 1 && p.id == 0xb && p.value)
			*static_cast<TileInfo *>(p.value) = { 16, 16, 65536, 64, 64, 8192, 4352 };
	}
	return 0;
}

// Encode configuration (kind 0x20; AMD hands each to its encoder's configure(id, value)): ids 4 and 5 at the start of a session,
// not read yet. What the encoder needs comes with each picture (encodePicture).
uint64_t setContextParameters(uint64_t address) {
	auto *list = reinterpret_cast<ContextParamList *>(address);
	if (!list || !list->params)
		return 5;
	for (uint32_t i = 0; i < list->count; i++) {
		const ContextParam &p = list->params[i];
		if (p.kind != 0x20)
			continue;
		os_log_error(va_log(), "rdna4va: encode parameter %u (sub-kind 0x%llx)", p.id, p.sub);
	}
	return 0;
}

// AVD_DriverBitstreamBufferRequirementInfo (AMD: AvdVAInterface::GetBitstreamBufferInfo): the function's kind at 0 (its sub-kind
// at 4, engine at 8), a flag at 0xc AMD refuses (1), the buffer's size at 0x10 and fourcc at 0x14; out: AMD's alignments, 64 and
// 128 at 0x1c, 0 and 128 at 0x2c for decode and encode. HEVC does not ask.
uint64_t getBitstreamBufferInfo(uint64_t address) {
	auto *r = reinterpret_cast<uint32_t *>(address);
	if (!r)
		return 5;
	if ((r[0] != 1 && r[0] != 2 && r[0] != 0x80 && r[0] != 0x20) || r[3] == 1)
		return 1;
	r[0x1c / 4] = 64;
	r[0x20 / 4] = 128;
	r[0x2c / 4] = 0;
	r[0x30 / 4] = 128;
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
			if (c->decoder)
				hevcDecoderDestroy(c->decoder);
			if (c->h264)
				h264VaDestroy(c->h264);
			delete c;
		}
	}
	return 0;
}

uint32_t word32(const uint8_t *p, uint32_t at) {
	uint32_t v;
	memcpy(&v, p + at, 4);
	return v;
}

// A word at `p`, or 0 where nothing is mapped (for walking AppleGVA's structures).
uint64_t readWord(uint64_t p) {
	uint64_t v = 0;
	vm_size_t got = 0;
	if (p < 0x1000 || vm_read_overwrite(mach_task_self(), p, 8, reinterpret_cast<vm_address_t>(&v), &got) != KERN_SUCCESS || got != 8)
		return 0;
	return v;
}

// AVD_CmdList {uint32 count; AVD_CmdInfo **commands} and AVD_RefConList {uint32 count (the same); out: void **refcons}; each command
// gets a handle QueryAVDCommandStatus is later asked about (AMD: AvdVAContext::ScheduleCommandList, ScheduleCommand). An
// AVD_CmdInfo: kind 0 and sub-kind 8 (as the function entries; decode: 1 or 0x80), the context at 0x18, the decode data at 0x20,
// a dependency at 0x28, at 0x30 the output (its +0x20 -> +0x10: the IOSurface; AMD: DecodePicture).
struct CmdList { uint32_t count, pad; uint8_t **commands; };
struct RefConList { uint32_t count, pad; void **refcons; };
uint32_t refconSerial;

// Whether `p` is an IOSurface object: its class (the isa, without the pointer-authentication and tag bits) that of one made here.
bool isSurface(uint64_t p) {
	static const uint64_t surfaceClass = [] {
		NSDictionary *props = @{ (id)kIOSurfaceWidth: @16, (id)kIOSurfaceHeight: @16, (id)kIOSurfaceBytesPerElement: @4 };
		IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
		const uint64_t c = s ? *reinterpret_cast<const uint64_t *>(s) & 0x00007ffffffffff8ull : 0;
		if (s)
			CFRelease(s);
		return c;
	}();
	return surfaceClass && (readWord(p) & 0x00007ffffffffff8ull) == surfaceClass;
}

// One encode command (kind 0x20, docs/avd-interface.md "Encode"). Two callers lay the picture out differently, both as AMD's driver
// reads it; either way the access unit goes into the bitstream buffer as a ring, and the picture's size in bits into a status block:
// - AppleGVA's H.264 encoder (sub-kind 0x800; AppleGVA's Branch_Encoder1_AMD2::outputFrame): the source at data +0x20, its POC at
//   +0x18 (0: an IDR picture), the QP its rate control chose at +0x10 of the block +0x328 points to; the ring data +0 {kind, +4 the
//   buffer's index, +8 its size, +0xc the read offset, +0x10 the write offset the driver moves past the picture}; the bits at +0x6c
//   of the block +0x330 points to.
// - AppleGVAHEVCEncoder (sub-kind 0x1000; AMD's AVDHevcEncDataProcessor::ProcessEncodeStatus): the source at data +0x10, the
//   parameter sets' fields at +0x318/+0x320/+0x328 (VPS, SPS, PPS: set on the first picture), the slice's at +0x350, the QP at
//   +0x10 of the block +0x3b0 points to, the buffer's index at +0x398; the ring runs on from picture to picture (the driver keeps
//   where it is), the write offset after the picture goes to +0x3a8, the bits to +0x68 of the block +0x3b8 points to.
void encodePicture(Driver *driver, Context *c, uint8_t *data) {
	const uint64_t d = reinterpret_cast<uint64_t>(data);
	const bool hevcPlugin = c->sub == 0x1000;
	// (a picture not encoded reports 0 bits: the encoder then fails the frame instead of sending stale bytes)
	const uint64_t status = data ? readWord(d + (hevcPlugin ? 0x3b8 : 0x330)) : 0;
	const uint32_t bitsAt = hevcPlugin ? 0x68 : 0x6c;
	if (status)
		*reinterpret_cast<uint32_t *>(status + bitsAt) = 0;
	const uint64_t source = data ? readWord(d + (hevcPlugin ? 0x10 : 0x20)) : 0;
	IOSurfaceRef surface = isSurface(source) ? reinterpret_cast<IOSurfaceRef>(source) : nullptr;
	BitstreamPool *pool = driver ? &driver->pools[0] : nullptr;
	if (!surface || !pool || !pool->count || !status) {
		os_log_error(va_log(), "rdna4va: encode: no source surface (0x%llx), bitstream buffer or status block", source);
		return;
	}
	if (!c->encoder) {   // (the source's size: the context's is rounded up to whole macroblocks, 1920x1088 for 1080p)
		enc::Config config;
		config.hevc = c->sub != 0x800;
		config.width = static_cast<uint32_t>(IOSurfaceGetWidth(surface));
		config.height = static_cast<uint32_t>(IOSurfaceGetHeight(surface));
		config.keyInterval = 0;   // (the caller's own choice of IDR pictures)
		c->encoder = std::make_unique<enc::Encoder>(config);
	}
	// HEVC: an I picture (slice type 2 at +0x14 of the slice fields +0x350 points to; it sends one on a scene change without
	// parameter sets, and marks it a sync sample) is made an IDR one: only IDR pictures are encoded without a reference here.
	bool key = word32(data, 0x18) == 0;
	if (hevcPlugin) {
		const uint64_t slice = readWord(d + 0x350);
		const bool intra = slice && (readWord(slice + 0x10) >> 32) == 2;   // (the 32 bits at +0x14)
		key = readWord(d + 0x318) || intra;
	}
	// The QP the caller's rate control chose for the picture (H.264: 20 without a bitrate, 39 at 1 Mbit/s for 720p)
	const uint64_t rate = readWord(d + (hevcPlugin ? 0x3b0 : 0x328));
	const int qp = rate ? static_cast<int>(readWord(rate + 0x10) & 0xffffffff) : -1;
	const uint64_t refSurf = hevcPlugin && word32(data, 0x20) ? readWord(d + 0x28) : 0;
	const uint64_t reconSurf = hevcPlugin ? readWord(d + 0x390) : 0;
	std::vector<uint8_t> out;
	bool wasKey = false;
	if (!c->encoder->ready() || !c->encoder->encode(surface, key, out, wasKey, qp, refSurf, reconSurf)) {
		os_log_error(va_log(), "rdna4va: encode: picture not encoded (%zu bytes)", out.size());
		return;
	}
	const uint32_t index = word32(data, hevcPlugin ? 0x398 : 4), ring = hevcPlugin ? pool->bytes : word32(data, 8),
	               read = hevcPlugin ? c->ringAt : word32(data, 0xc);
	if (index >= pool->count || !ring || ring > pool->bytes || read >= ring || out.size() >= ring) {
		os_log_error(va_log(), "rdna4va: encode: ring %u of %u bytes, read at %u: %zu bytes not placed", index, ring, read, out.size());
		return;
	}
	auto *buffer = static_cast<uint8_t *>(pool->buffers[index]);
	const size_t first = std::min<size_t>(out.size(), ring - read);
	memcpy(buffer + read, out.data(), first);
	memcpy(buffer, out.data() + first, out.size() - first);
	const uint32_t end = static_cast<uint32_t>((read + out.size()) % ring);
	if (hevcPlugin) {
		c->ringAt = end;
		*reinterpret_cast<uint64_t *>(data + 0x3a8) = end;
	} else {
		*reinterpret_cast<uint32_t *>(data + 0x10) = end;
	}
	*reinterpret_cast<uint32_t *>(status + bitsAt) = static_cast<uint32_t>(out.size() * 8);
	if (refconSerial < 6)
		os_log_error(va_log(), "rdna4va: encode: surface %u (%zux%zu), QP %d: %zu bytes at %u%{public}s", IOSurfaceGetID(surface),
		             IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), qp, out.size(), read, wasKey ? ", IDR" : "");
}

// Each command decoded before this returns: its refcon then says done (1) to QueryAVDCommandStatus.
// Whether `p` is an IOSurface: its first word, read with vm_read (a word that is not a pointer is only refused), has the class of an
// IOSurface this process made (x86_64's non-pointer isa: the class bits alone, without the retain count).
bool isSurfaceObject(uint64_t p) {
	constexpr uint64_t kIsaMask = 0x00007ffffffffff8ull;
	static const uint64_t isa = [] {
		IOSurfaceRef probe = IOSurfaceCreate((__bridge CFDictionaryRef) @{ (id)kIOSurfaceWidth : @16, (id)kIOSurfaceHeight : @16,
		                                                                   (id)kIOSurfaceBytesPerElement : @4 });
		const uint64_t word = probe ? readWord(reinterpret_cast<uint64_t>(probe)) : 0;
		if (probe)
			CFRelease(probe);
		return word;
	}();
	return p > 0x1000 && isa && (readWord(p) & kIsaMask) == (isa & kIsaMask);
}

uint64_t scheduleCommands(Driver *driver, uint64_t listAddress, uint64_t refconsAddress) {
	auto *list = reinterpret_cast<CmdList *>(listAddress);
	auto *refcons = reinterpret_cast<RefConList *>(refconsAddress);
	if (!list || !refcons || list->count != refcons->count)
		return 5;
	for (uint32_t i = 0; i < list->count; i++) {
		uint8_t *cmd = list->commands[i];
		auto *context = *reinterpret_cast<Context **>(cmd + 0x18);
		const auto *data = *reinterpret_cast<const uint8_t **>(cmd + 0x20);
		if (context && context->encode) {
			encodePicture(driver, context, const_cast<uint8_t *>(data));
			refcons->refcons[i] = reinterpret_cast<void *>(static_cast<uintptr_t>(++refconSerial));
			continue;
		}
		// H.264 (VideoToolbox's GVA decoder): each picture comes as the decoder's command (kind 1) and its buddy's (kind 0x10, the same
		// output surface): the first decodes, the second has nothing left to do. The output: command +0x30 -> +0x20 -> +0x10; the
		// slices: the driver's bitstream buffer (docs/avd-interface.md "H.264").
		if (context && context->h264) {
			bool ok = true;
			IOSurfaceRef out = nullptr;
			if (*reinterpret_cast<const uint32_t *>(cmd) == 1) {
				const uint64_t output = readWord(readWord(reinterpret_cast<uint64_t>(cmd) + 0x30) + 0x20);
				out = output ? reinterpret_cast<IOSurfaceRef>(readWord(output + 0x10)) : nullptr;
				if (out && CFGetTypeID(out) != IOSurfaceGetTypeID())
					out = nullptr;
				const BitstreamPool *pool = driver ? &driver->pools[0] : nullptr;
				ok = data && out && pool && pool->count &&
				     h264VaDecode(context->h264, data, static_cast<const uint8_t *>(pool->buffers[0]), pool->bytes, out);
			}
			if (!ok || refconSerial < 2)
				os_log_error(va_log(), "rdna4va: h264 command %u (kind %u): surface %u: %{public}s", refconSerial,
				             *reinterpret_cast<const uint32_t *>(cmd), out ? IOSurfaceGetID(out) : 0, ok ? "decoded" : "not decoded");
			refcons->refcons[i] = reinterpret_cast<void *>(static_cast<uintptr_t>(++refconSerial));
			continue;
		}
		// AppleVPA's JPEG decode (ImageIO's hardware path, docs/jpeg-plan.md step 2): one command, the decoder's function with the
		// scaler's after it at +0x40. The bitstream buffer holds the whole JPEG file; the decoder's data +0 is the IOSurface it wants
		// the picture in (4K 4:2:0: '420f'). Decoded when the surface is the size and format our decoder writes for that image, else
		// refused, and AppleVPA leaves it to the CPU. ponytail: the scaler (for smaller outputs) is not run; a command that needs it
		// gets the decoder's picture only.
		if (context && ((context->kind == 1 && context->sub == jpegDecoder.sub) || (context->kind == 2 && context->sub == jpegScaler.sub))) {
			const BitstreamPool *pool = driver ? &driver->pools[0] : nullptr;
			const uint64_t surfaceWord = data ? readWord(reinterpret_cast<uint64_t>(data)) : 0;
			IOSurfaceRef out = isSurfaceObject(surfaceWord) ? reinterpret_cast<IOSurfaceRef>(surfaceWord) : nullptr;
			const uint64_t start = mach_absolute_time();
			jpeg::Image image;
			const bool parsed = context->jpeg && pool && pool->count && jpeg::parse(static_cast<const uint8_t *>(pool->buffers[0]), pool->bytes, image);
			const uint64_t parsedAt = mach_absolute_time();
			const bool fits = parsed && out && IOSurfaceGetWidth(out) == image.width && IOSurfaceGetHeight(out) == image.height &&
			                  IOSurfaceGetPixelFormat(out) == rdna4jpeg::pixelFormat(image.sampling);
			const bool ok = fits && context->jpeg->decode(image, out);
			mach_timebase_info_data_t tb;
			mach_timebase_info(&tb);
			auto ms = [&](uint64_t a, uint64_t b) { return double(b - a) * tb.numer / tb.denom / 1e6; };
			const double parseMs = ms(start, parsedAt), commandMs = ms(start, mach_absolute_time());
			static int logged;
			if (!ok || logged++ < 4) {
				const char *result = "decoded";
				if (!parsed)
					result = image.why ? image.why : "no decoder or no bitstream";
				else if (!ok)
					result = "refused";
				const OSType f = out ? IOSurfaceGetPixelFormat(out) : 0;
				os_log_error(va_log(), "rdna4va: JPEG command: %ux%u into surface %u (%zux%zu '%c%c%c%c'): %{public}s (parse %.2f ms, all %.2f ms)",
				             image.width, image.height, out ? IOSurfaceGetID(out) : 0, out ? IOSurfaceGetWidth(out) : 0,
				             out ? IOSurfaceGetHeight(out) : 0, char(f >> 24), char(f >> 16), char(f >> 8), char(f), result, parseMs, commandMs);
			}
			if (!ok)
				return 1;
			refcons->refcons[i] = reinterpret_cast<void *>(static_cast<uintptr_t>(++refconSerial));
			continue;
		}
		if (context && context->sub == vp9.sub) {   // VP9: decode data {+0 the frame, +8 its size, +0x1250 the output surface}
			const uint8_t *frame = data ? *reinterpret_cast<const uint8_t *const *>(data) : nullptr;
			const uint32_t bytes = data ? *reinterpret_cast<const uint32_t *>(data + 8) : 0;
			IOSurfaceRef out = data ? *reinterpret_cast<IOSurfaceRef const *>(data + 0x1250) : nullptr;
			if (out && CFGetTypeID(out) != IOSurfaceGetTypeID())
				out = nullptr;
			bool shown = false;
			const auto r = frame && bytes && out && context->vp9 ? context->vp9->decode(frame, bytes, out, shown, true) : vp9::Decoder::badData;
			if (r != vp9::Decoder::ok || refconSerial < 2)
				os_log_error(va_log(), "rdna4va: vp9 command %u: %u bytes into surface %u: %{public}s", refconSerial, bytes,
				             out ? IOSurfaceGetID(out) : 0, r == vp9::Decoder::ok ? "decoded" : "not decoded");
			refcons->refcons[i] = reinterpret_cast<void *>(static_cast<uintptr_t>(++refconSerial));
			continue;
		}
		// The output: decode data +0x10 (AMD's DecodePicture hands it to getIOSurfaceBuffer).
		IOSurfaceRef surface = data ? *reinterpret_cast<IOSurfaceRef const *>(data + 0x10) : nullptr;
		if (surface && CFGetTypeID(surface) != IOSurfaceGetTypeID())
			surface = nullptr;
		const bool ok = context && context->decoder && hevcDecode(context->decoder, data, context->width, context->height, surface);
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

// AVD_DriverBufferPoolInfo (AMD: AvdVAContext::AllocatePixelBufferPool): the kind at 0 (AMD fills 0xe and 0x1b), width and height
// at 8 and 0xc, the count at 0x10 (1 to 32), at 0x18 the entries, 0x38 bytes each, whose word at 0x30 points to where the driver
// writes the buffer's CPU address; each buffer width x height bytes. VideoToolbox's H.264 (GVA) encoder asks for kind 0xe (its
// per-macroblock QP maps, which AppleGVA writes) and crashed writing into a buffer never given (2026-11-29).
uint64_t allocatePixelPool(Driver *driver, uint64_t infoAddress) {
	auto *info = reinterpret_cast<const uint8_t *>(infoAddress);
	if (!driver || !info)
		return 5;
	const uint32_t kind = word32(info, 0), width = word32(info, 8), height = word32(info, 0xc), count = word32(info, 0x10);
	auto *entries = *reinterpret_cast<uint8_t *const *>(info + 0x18);
	if (!entries || count < 1 || count > 32 || (kind != 0xe && kind != 0x1b))
		return 5;
	BitstreamPool &pool = driver->pixelPool;
	freePool(pool);
	pool = BitstreamPool { width * height, count, {} };
	for (uint32_t i = 0; i < count; i++) {
		void **where = *reinterpret_cast<void **const *>(entries + 0x38 * i + 0x30);
		vm_address_t at = 0;
		if (!where || vm_allocate(mach_task_self(), &at, pool.bytes, VM_FLAGS_ANYWHERE) != KERN_SUCCESS)
			return 7;
		pool.buffers[i] = *where = reinterpret_cast<void *>(at);
	}
	os_log_error(va_log(), "rdna4va: pixel pool (kind 0x%x): %u buffers of %ux%u", kind, count, width, height);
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
		freePool(driver->pixelPool);
		delete driver;
	}
	if (N == 8)         // AllocatePixelBufferPool(driver, info)
		return allocatePixelPool(driver, a1);
	if (N == 9 && driver)   // FreePixelBufferPool(driver, kind)
		freePool(driver->pixelPool);
	if (N == 5)         // AllocateBitstreamBufferPool(driver, info)
		return allocateBitstreamPool(driver, a1);
	if (N == 6 && driver)   // FreeBitstreamBufferPool(driver, kind)
		freePool(driver->pools[a1 == 5]);
	if (N == 15)        // GetDriverParameter(driver, list)
		return getDriverParameters(a1);
	if (N == 2)         // CreateContexts(driver, init)
		return createContexts(a1);
	if (N == 4)         // GetBitstreamBufferInfo(driver, requirements)
		return getBitstreamBufferInfo(a1);
	if (N == 12)        // SetContextParameter(driver, list)
		return setContextParameters(a1);
	if (N == 13)        // GetContextParameter(driver, list)
		return getContextParameters(a1);
	if (N == 3)         // DeleteContexts(driver, list)
		return deleteContexts(a1);
	if (N == 10)        // ScheduleAVDCommands(driver, commands, refcons)
		return scheduleCommands(driver, a1, a2);
	if (N == 11)        // QueryAVDCommandStatus(driver, list)
		return queryStatus(a1);
	return 0;
}
template <int... I> struct Table { static inline void *const entries[] = { reinterpret_cast<void *>(&entry<I>)... }; };
using Entries = Table<0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15>;

Accelerator accelerator;
} // namespace

// The accelerator carrying the kext's video key.
static bool videoEngineUp() {
	CFMutableDictionaryRef match = IOServiceMatching("IOAccelerator");
	if (!match)
		return false;
	NSDictionary *property = @{ @"IOGVARDNA4VideoDecode": @"1" };
	CFDictionarySetValue(match, CFSTR(kIOPropertyMatchKey), (__bridge CFDictionaryRef)property);
	const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, match);
	if (service)
		IOObjectRelease(service);
	return service != IO_OBJECT_NULL;
}

extern "C" __attribute__((visibility("default"))) int AVD_CreateAVDAccelerator(void **out, const void *params, void *capsOut) {
	os_log_error(va_log(), "rdna4va: AVD_CreateAVDAccelerator(%p, %p, %p) from %{public}s", out, params, capsOut, getprogname());
	dump("Create params", reinterpret_cast<uint64_t>(params), 64);
	if (!out || !params || !capsOut)
		return 5;
	*out = nullptr;
	// Only when the kext started the card's video engine (rdna4-vcn=1: its IOGVARDNA4VideoDecode key), read without opening RADV:
	// processes that only ask AppleGVA what the hardware can do (avconferenced and mediaanalysisd at login) held their Vulkan session
	// for good, and the kext's three were gone (2026-11-29). RADV opens with the first context (createContexts).
	if (!videoEngineUp())
		return 1;
	auto *caps = static_cast<Caps *>(capsOut);
	const bool vpa = caps->renderer >= 0x1080000;   // (AppleVPA passes the IntelAccelerator entry's renderer ID)
	os_log_error(va_log(), "rdna4va: Create with renderer 0x%x in: %{public}s", caps->renderer,
	             vpa ? "AppleVPA, a JPEG decode function listed" : "AppleGVA's capability list");
	fillCapabilities(vpa);
	if (!vpa)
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

// Route 4 system-wide (docs/vcn-plan.md): macOS loads plug-ins from /Library/Video/Plug-Ins only when Apple signed them, so the
// driver registers its decoder plug-in's H.264, AV1 and motion JPEG decoders itself, in each process that makes its Metal
// device, when the card decodes video (the kext's IOGVARDNA4VideoDecode key, rdna4-vcn=1): at once when VideoToolbox is loaded,
// else as soon as it is (WebKit's GPU process makes its Metal device first, 2026-11-29). VideoToolbox picks a registered decoder
// over its own only if the registration came before the session (a process that made its Metal device only while setting up
// the session got Apple's).
// VP9 goes through AppleGVA (this driver's VA side), HEVC too.
namespace {

// VideoToolbox builds its decoder list in a process lazily, inside the first decoder lookup (a session or
// VTIsHardwareDecodeSupported): it copies the codec's registry items, then a filter drops those whose IORegistry key no GPU has,
// asking Metal for the GPUs (VTCopyRenderIDArrayForIORegistryKey) the first time. That is what loads this driver in a process with
// no Metal device yet, so our registration lands in the middle of the lookup, after its copy: the first AV1 session failed (-12906)
// and the first hardware query answered no (docs/vcn-plan.md). When that is so, this puts our just-registered items for the codec
// of the item the filter is checking into the filter's output list, so the lookup in progress finds them. Read from Tahoe 26.6.2's
// code (2026-11-30): the filter is found as the frame returning right after its call to VTCopyRenderIDArrayForIORegistryKey, its
// list and current item as its `mov [rbp+d8], r13 / rbx` slots, the registry as its caller's `mov rdi, [rip+X]` before
// FigRegistryCopyFilteredItemList; each is type-checked, and anything not found leaves the lookup as it was.
// ponytail: byte patterns of one macOS build; a VideoToolbox that differs makes this a no-op (the first lookup misses us again).
void joinLookupInProgress() {
	using Item = const void *;
	void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY | RTLD_NOLOAD);
	const auto renderIDs = reinterpret_cast<const uint8_t *>(dlsym(RTLD_DEFAULT, "VTCopyRenderIDArrayForIORegistryKey"));
	const void *copyFiltered = cm ? dlsym(cm, "FigRegistryCopyFilteredItemList") : nullptr;
	auto copyItems = cm ? reinterpret_cast<OSStatus (*)(Item, CFArrayRef *, int)>(dlsym(cm, "FigRegistryCopyItemList")) : nullptr;
	auto copyMatching = cm ? reinterpret_cast<OSStatus (*)(Item, CFDictionaryRef *)>(dlsym(cm, "FigRegistryItemCopyMatchingInfo")) : nullptr;
	auto copyBundle = cm ? reinterpret_cast<OSStatus (*)(Item, CFBundleRef *)>(dlsym(cm, "FigRegistryItemCopyBundle")) : nullptr;
	auto registryType = cm ? reinterpret_cast<CFTypeID (*)()>(dlsym(cm, "FigRegistryGetTypeID")) : nullptr;
	auto itemType = cm ? reinterpret_cast<CFTypeID (*)()>(dlsym(cm, "FigRegistryItemGetTypeID")) : nullptr;
	Dl_info vt {};
	if (!renderIDs || !copyFiltered || !copyItems || !copyMatching || !copyBundle || !registryType || !itemType ||
	    !dladdr(renderIDs, &vt))
		return;
	auto inVT = [&](const uint8_t *p) { Dl_info d {}; return dladdr(p, &d) && d.dli_fbase == vt.dli_fbase; };
	auto callTarget = [](const uint8_t *call) { return call + 5 + *reinterpret_cast<const int32_t *>(call + 1); };
	// 1. the filter's frame (frame pointers, inside this thread's stack)
	const auto top = static_cast<char *>(pthread_get_stackaddr_np(pthread_self()));
	const char *low = top - pthread_get_stacksize_np(pthread_self());
	auto onStack = [&](void *p) { return p > low && p < top - 16 && !(uintptr_t(p) & 7); };
	char *filter = nullptr;
	const uint8_t *ret = nullptr;
	auto **fp = static_cast<void **>(__builtin_frame_address(0));
	for (int depth = 0; onStack(fp) && depth < 64 && !filter; depth++, fp = static_cast<void **>(fp[0])) {
		const auto *r = static_cast<const uint8_t *>(fp[1]);
		if (inVT(r) && r[-5] == 0xe8 && callTarget(r - 5) == renderIDs && onStack(fp[0]))
			filter = static_cast<char *>(fp[0]), ret = r;
	}
	if (!filter)
		return;   // (not inside a lookup: the usual case, a Metal device made before any)
	// 2. its output list (r13) and current item (rbx): the nearest stores of each before the call
	int listSlot = 0, itemSlot = 0;
	for (const uint8_t *p = ret - 9; p > ret - 0x200; p--) {
		if (!listSlot && p[0] == 0x4c && p[1] == 0x89 && p[2] == 0x6d)   // mov [rbp+d8], r13
			listSlot = int8_t(p[3]);
		if (!itemSlot && p[0] == 0x48 && p[1] == 0x89 && p[2] == 0x5d)   // mov [rbp+d8], rbx
			itemSlot = int8_t(p[3]);
	}
	auto list = listSlot ? *reinterpret_cast<CFMutableArrayRef *>(filter + listSlot) : nullptr;
	auto current = itemSlot ? *reinterpret_cast<Item *>(filter + itemSlot) : nullptr;
	if (!list || !current || !onStack(filter + listSlot) || CFGetTypeID(list) != CFArrayGetTypeID() || CFGetTypeID(current) != itemType())
		return;
	// 3. the registry: in the filter's caller, the `mov rdi, [rip+X]` before its call to FigRegistryCopyFilteredItemList's stub
	const auto *caller = static_cast<const uint8_t *>(reinterpret_cast<void **>(filter)[1]);
	Item registry = nullptr;
	for (const uint8_t *p = caller - 5; inVT(caller) && p > caller - 0x800 && inVT(p) && !registry; p--) {
		const uint8_t *stub = p[0] == 0xe8 ? callTarget(p) : nullptr;
		if (!stub || !inVT(stub) || stub[0] != 0xff || stub[1] != 0x25 ||
		    *reinterpret_cast<void *const *>(stub + 6 + *reinterpret_cast<const int32_t *>(stub + 2)) != copyFiltered)
			continue;
		for (const uint8_t *q = p - 7; q > p - 0x30 && !registry; q--)
			if (q[0] == 0x48 && q[1] == 0x8b && q[2] == 0x3d)
				registry = *reinterpret_cast<const Item *>(q + 7 + *reinterpret_cast<const int32_t *>(q + 3));
	}
	if (!registry || CFGetTypeID(registry) != registryType())
		return;
	// 4. the codecs being looked up, and our items for them: hardware, registered in the process (no bundle)
	auto codecsOf = [&](Item item) {
		CFDictionaryRef m = nullptr;
		NSMutableSet *codecs = [NSMutableSet set];
		if (!copyMatching(item, &m) && m) {
			id c = ((__bridge NSDictionary *)m)[@"VTCodecType"];
			[codecs addObjectsFromArray:[c isKindOfClass:[NSArray class]] ? c : c ? @[ c ] : @[]];
			if (![((__bridge NSDictionary *)m)[@"VTIsHardwareAccelerated"] boolValue])
				[codecs removeAllObjects];
			CFRelease(m);
		}
		return codecs;
	};
	// (AV1 only: a first H.264 lookup has Apple's GVA decoder, which reaches our VA driver; with ours joined there, VideoToolbox's
	// decoder service ran the plug-in's H.264 instead, and two clips, CAVLC and a B-pyramid, came out differently, 2026-11-30)
	NSSet *wanted = codecsOf(current);
	CFArrayRef items = nullptr;
	int joined = 0;
	if ([wanted containsObject:@"av01"] && !copyItems(registry, &items, 0) && items) {
		for (CFIndex i = 0; i < CFArrayGetCount(items); i++) {
			Item item = CFArrayGetValueAtIndex(items, i);
			CFBundleRef bundle = nullptr;
			copyBundle(item, &bundle);
			if (bundle) {
				CFRelease(bundle);
				continue;
			}
			NSSet *codecs = codecsOf(item);
			if (codecs.count == 1 && [codecs containsObject:@"av01"] &&
			    !CFArrayContainsValue(list, CFRangeMake(0, CFArrayGetCount(list)), item))
				CFArrayAppendValue(list, item), joined++;
		}
		CFRelease(items);
	}
	os_log_error(va_log(), "rdna4va: vt: in %{public}s's first decoder lookup (%{public}s): %d of our decoders joined it", getprogname(),
	             [[wanted.allObjects componentsJoinedByString:@","] UTF8String], joined);
}

void registerDecoders() {
	Dl_info self {};
	if (!dladdr(reinterpret_cast<const void *>(&registerDecoders), &self) || !self.dli_fname)
		return;
	// <bundle>/Contents/MacOS/<driver> -> <bundle>/Contents/PlugIns/RDNA4VideoDecoders.bundle/Contents/MacOS/RDNA4VideoDecoders
	std::string path(self.dli_fname);
	path = path.substr(0, path.rfind('/'));
	path = path.substr(0, path.rfind('/')) + "/PlugIns/RDNA4VideoDecoders.bundle/Contents/MacOS/RDNA4VideoDecoders";
	void *plugin = dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL);
	auto add = plugin ? reinterpret_cast<OSStatus (*)(FourCharCode)>(dlsym(plugin, "RDNA4RegisterVideoDecoder")) : nullptr;
	const OSStatus h264 = add ? add('avc1') : -1, av1 = add ? add('av01') : -1, mjpeg = add ? add('jpeg') : -1;
	os_log_error(va_log(), "rdna4va: vt: decoders registered in %{public}s: H.264 %d, AV1 %d, JPEG %d%{public}s%{public}s", getprogname(),
	             int(h264), int(av1), int(mjpeg), plugin ? "" : ", plug-in not loaded: ", plugin ? "" : dlerror());
	if (!h264 || !av1)
		joinLookupInProgress();   // (AV1's: a first JPEG lookup that misses ours gets Apple's software decoder)
}

std::atomic<bool> registered;

// dyld's image callback (for the images loaded already, then each new one): VideoToolbox's arrival. The registration runs off the
// callback, outside dyld's lock.
void imageAdded(const struct mach_header *header, intptr_t) {
	Dl_info info {};
	if (registered || !dladdr(header, &info) || !info.dli_fname || !strstr(info.dli_fname, "/VideoToolbox.framework/"))
		return;
	if (!registered.exchange(true))
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ registerDecoders(); });
}

} // namespace

extern "C" void rdna4RegisterVideoDecoders(io_service_t accelerator) {
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		// (the kext's key; its name before 2026-11-29 too, for an older kext)
		CFTypeRef key = IORegistryEntryCreateCFProperty(accelerator, CFSTR("IOGVARDNA4VideoDecode"), kCFAllocatorDefault, 0);
		if (!key)
			key = IORegistryEntryCreateCFProperty(accelerator, CFSTR("RDNA4VideoDecode"), kCFAllocatorDefault, 0);
		if (!key) {
			os_log_error(va_log(), "rdna4va: vt: no decoders in %{public}s: no video decode key readable on the accelerator", getprogname());
			return;
		}
		CFRelease(key);
		bool loaded = false;
		for (uint32_t i = 0; i < _dyld_image_count() && !loaded; i++)
			loaded = strstr(_dyld_get_image_name(i), "/VideoToolbox.framework/") != nullptr;
		if (loaded) {   // (synchronously: the caller may be about to start a session)
			registered = true;
			registerDecoders();
		} else {
			_dyld_register_func_for_add_image(imageAdded);
		}
	});
}
