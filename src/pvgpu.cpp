//
//  pvgpu.cpp
//  AMDRadeonRDNA4
//
//  See pvgpu.hpp and docs/m0-pvgpu.md.
//

#include "pvgpu.hpp"
#include "trial.hpp"
#include "klog.hpp"
#include "pvstream.hpp"
#include <Headers/kern_file.hpp>
#include <Headers/kern_patcher.hpp>
#include "pvdraw.hpp"
#include "pm4.hpp"
#include "pvscanout.hpp"
#include "sku.hpp"
#include "compute.hpp"
#include "isa.hpp"
#include "mtlkernels.h"
#include "nggfill_kernel.h"
#include "psfill_kernel.h"
#include "scale_codeobj.h"
#include "../userspace/rdna4-run/gfx12tri.h"     // M4: the triangle streams the host's draws are built from (plain, one attribute)
#include "../userspace/rdna4-run/gfx12tricol.h"
static_assert(Gfx12Draw::kRingBytes == Gfx12DrawCol::kColRingBytes, "one ring block serves both streams");
#include "../userspace/rdna4-run/gfx12trirun.h"
#include "../userspace/rdna4-run/pm4build.h"   // the COMPUTE_* registers of a dispatch
#include "rdna4compute.h"
#include "rdna4mtlc.h"
#include "translator.hpp"
#include "iosurface.hpp"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <sys/sysctl.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

OSDefineMetaClassAndStructors(RDNA4PvNub, IOPCIDevice)

using namespace pvgpu;

// debug.rdna4_pvtalk=1: every draw is logged as the first ones of a task are (what WindowServer draws when a window appears, say).
static int gTalk;
SYSCTL_INT(_debug, OID_AUTO, rdna4_pvtalk, CTLFLAG_RW | CTLFLAG_LOCKED, &gTalk, 0, "AMDRadeonRDNA4: log every paravirtual draw");
static int gPresentOnCard = 1;
SYSCTL_INT(_debug, OID_AUTO, rdna4_pvpresent, CTLFLAG_RW | CTLFLAG_LOCKED, &gPresentOnCard, 0,
	   "AMDRadeonRDNA4: a presented frame copied on the card and flipped to at vblank (1), copied into the display's scanout on the card "
	   "(2: it tears), or with the CPU (0)");
// debug.rdna4_pvdrawsync=1: each draw in an IB of its own with its own fence, not batched: a hang names the draw that did not finish.
// debug.rdna4_pvvblat: when port 0's last VBL event was raised (ns of uptime, mach_absolute_time): the native device times its frames from it
static uint64_t gVblAtNs;
SYSCTL_QUAD(_debug, OID_AUTO, rdna4_pvvblat, CTLFLAG_RD | CTLFLAG_LOCKED, &gVblAtNs, "AMDRadeonRDNA4: when display 0's last VBL event was raised (ns)");
// debug.rdna4_pvvbldelay: a flipping port's VBL event this many microseconds after its vblank (0: at it; at most half a period).
static int gVblDelayUs;
SYSCTL_INT(_debug, OID_AUTO, rdna4_pvvbldelay, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblDelayUs, 0,
	   "AMDRadeonRDNA4: a flipping display's VBL event this many microseconds after its vblank (WindowServer composes later)");
static int gDrawSync;
SYSCTL_INT(_debug, OID_AUTO, rdna4_pvdrawsync, CTLFLAG_RW | CTLFLAG_LOCKED, &gDrawSync, 0,
	   "AMDRadeonRDNA4: submit each paravirtual draw on its own (1), so that a hang names the draw");
static int gPresentWait;
SYSCTL_INT(_debug, OID_AUTO, rdna4_presentwait, CTLFLAG_RW | CTLFLAG_LOCKED, &gPresentWait, 0,
	   "AMDRadeonRDNA4: our display pipes' transactions wait for their frame's copy (diagnostic)");
static int gProfile;
SYSCTL_INT(_debug, OID_AUTO, rdna4_pvprofile, CTLFLAG_RW | CTLFLAG_LOCKED, &gProfile, 0,
	   "AMDRadeonRDNA4: time each submit on the card and name the fragment functions (and copies) that took it longest in the draw stats");
static int gInPlace = 3;
// 32: the displays' frames not kept on the card; 16: no target held on the card either (the other processes' draws through the paravirtual
// device, the wallpaper's, the menu bar's, the icons', which WindowServer on the native device reads from memory; held, they never got there)
void pvFramesInMemory(bool on) { if (on) __atomic_fetch_or(&gInPlace, 32 | 16, __ATOMIC_RELAXED); else __atomic_fetch_and(&gInPlace, ~(32 | 16), __ATOMIC_RELAXED); }
SYSCTL_INT(_debug, OID_AUTO, rdna4_pvinplace, CTLFLAG_RW | CTLFLAG_LOCKED, &gInPlace, 0,
	   "AMDRadeonRDNA4: what draws use in place (1 textures, 2 colour targets; 4 not IOSurface textures, 8 not Metal's); the rest is staged "
	   "(16: without shadows, each draw's own copy; 32: the displays' frames not kept on the card; 2048: indices staged; 8192: Metal's textures "
	   "drawn in place, not held on the card)");

namespace {

constexpr uint32_t kLoggedCmds = 1500;    // FIFO commands logged one by one
constexpr uint32_t kMaxLogLines = 30000;   // M1 reads the protocol from this log (docs/m1-stream.md)
// A draw's colour target: the texture's id, and the pass's mip level for it in bits 24-27 (held targets and the draws' bookkeeping tell
// the levels apart by it; the texture's records are found by the id)
constexpr uint32_t kTargetId = 0xffffff;
// A draw's state page (mGfxMisc): the stages' tables in its first 0x1000 bytes, then its textures' levels (RDNA4_MTLC_LEVEL_FIRST)
constexpr uint32_t kLevelsAt = 0x1000, kMiscPage = 0x5000;
static_assert(kLevelsAt + RDNA4_MTLC_LEVEL_STRIDE * (RDNA4_MTLC_LEVELS - 2) + 0x400 + 32 * 16 <= 0x400 + RDNA4_MTLC_TABLE_TEXTURES_HIGH, "the levels end before textures 16-30");
static_assert(0x800 + RDNA4_MTLC_TEXTURE_AT(RDNA4_MTLC_TEXTURES) <= kMiscPage, "textures 16-30 fit the state page");
static_assert(0x400 + RDNA4_MTLC_TABLE_TEXTURES + RDNA4_MTLC_LEVEL_FIRST == kLevelsAt, "level 1 of the vertex stage's texture 0");
// GpuCoreCount: the compute units of the card, 64 on the RX 9070 XT, 56 on
// the RX 9070 and 48 on the RX 9070 GRE (sku.hpp). From the product
// specification, not read from the card: the kext's IP discovery has
// shader-engine and render-backend counts only. publish() sets it from the GPU
// the nub hangs under; a VM without the card keeps the XT's.
uint32_t gGpuCoreCount { Sku::computeUnits(Sku::kNavi48, Sku::kRevRx9070Xt) };
uint32_t gLogLines { 0 };
RDNA4PvNub *gNub { nullptr };
IOService *gLateParent { nullptr };   // RDNA4PvNub::setLateParent
RDNA4Compute *gCompute { nullptr };   // RDNA4PvNub::setCompute
// The kernel's map of all physical memory (x86_64 PHYSMAP_PTOV: physmap_base + address, up to physmap_max), from the plugin's Lilu callback:
// the guest's pages read and written in place. Each access through an IOMemoryMap of its own made and dropped four or five mappings a page
// (every page-table level and the page), each drop a TLB shootdown on every CPU: thousands a frame, most of a draw's time.
uint8_t *gPhysmap { nullptr }, *gPhysmapEnd { nullptr };

// Physical memory at `pa` for `bytes` through the physmap, or nullptr without one or past its end.
static uint8_t *physPtr(uint64_t pa, uint64_t bytes)
{
	const uint64_t mapped = static_cast<uint64_t>(gPhysmapEnd - gPhysmap);

	if (!gPhysmap || pa + bytes < pa || pa + bytes > mapped)
		return nullptr;

	return gPhysmap + pa;
}

void pvlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pvlog(const char *fmt, ...) {
	const uint32_t n = __atomic_fetch_add(&gLogLines, 1u, __ATOMIC_RELAXED);
	if (n >= kMaxLogLines && !gTalk) {   // asked for with debug.rdna4_pvtalk: logged past the budget
		if (n == kMaxLogLines)
			rdna4Log("AMDRadeonRDNA4: pvgpu: log budget (%u lines) used up\n", kMaxLogLines);
		return;
	}
	char buf[240];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	rdna4Log("AMDRadeonRDNA4: pvgpu: %s\n", buf);
}

// The lines that tell how the host fares (the draw statistics, hangs): past the budget too, which the protocol listings use up.
void pvstat(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pvstat(const char *fmt, ...) {
	char buf[300];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	rdna4Log("AMDRadeonRDNA4: pvgpu: %s\n", buf);
}

// The first three calls of each of the nub's methods: what macOS and Apple's driver do with the nub, in order (the M0 runs on the rig, 2026-10-15/21).
// With rdna4-steptrace=<ms> each of those lines is followed by a pause, so that freeze-watch.sh (a write every 0.5 s) keeps the last one before a stop.
void pvPause() {
	uint32_t ms = 0;
	if (PE_parse_boot_argn("rdna4-steptrace", &ms, sizeof(ms)) && ms)
		IOSleep(ms);
}
#define PVCALL(name) do { static uint32_t calls_; if (__atomic_fetch_add(&calls_, 1u, __ATOMIC_RELAXED) < 3) { pvlog("call: %s", name); pvPause(); } } while (0)

// OpenGL on the paravirtual device, with rdna4-pvgl=1. Off by default since 2026-11-22: the native desktop is the default
// (rdna4-accel=4), where OpenGL runs on the driver's own accelerator (rdna4-accelgl).
static bool glWanted() {
	uint32_t gl = 0;

	(void)PE_parse_boot_argn("rdna4-pvgl", &gl, sizeof(gl));
	return gl != 0;
}

static bool glRendererPatchable();

// Mac GPU family 2 claimed by the paravirtual device (rdna4-pvmac2=1, off unless asked): routeGlPagesNow's patch of AppleParavirtGPUMetal.
// Off by default: with it Chrome takes its Dawn path, whose shaders do not translate yet, and WindowServer hung (watchdog) while it ran
// (2026-11-17).
static bool mac2Wanted() {
	uint32_t mac2 = 0;

	(void)PE_parse_boot_argn("rdna4-pvmac2", &mac2, sizeof(mac2));
	return mac2 != 0;
}

// OpenGL.framework (libGFXShared) loads a renderer for an accelerator only if it names one in IOGLBundleName, which Apple's paravirtual
// accelerator does not: GL then has its software renderer alone. This names Apple's GL-on-Metal renderer (AppleMetalOpenGLRenderer.bundle)
// on the accelerator when it is published. On its own it would abort every GL process (the renderer asserts in
// GLDDeviceRec::initWithDisplayMask: the device's vendor "Apple" is none it knows on Intel) and the guest would refuse every GL render pass
// (no supportsDefaultRasterSampleCount): routeGlPages patches the renderer for both. So only when the renderer on disk has the bytes those
// patches replace (Tahoe 26.6.2's): another one (an update, Sequoia) keeps GL in software instead of aborting its apps.
static bool nameGlBundle(void *, void *, IOService *accel, IONotifier *) {
	if (!glRendererPatchable()) {
		pvlog("OpenGL: AppleMetalOpenGLRenderer is not the one patched (Tahoe 26.6.2's): OpenGL stays in software");
		return true;
	}
	accel->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
	pvlog("OpenGL: IOGLBundleName AppleMetalOpenGLRenderer on %s", accel->getName());
	return true;
}

static void watchForGlAccelerator() {
	if (!glWanted())
		return;

	OSDictionary *match = IOService::serviceMatching("AppleParavirtAccelerator");
	IONotifier *notifier = match ? IOService::addMatchingNotification(gIOFirstPublishNotification, match, nameGlBundle, nullptr) : nullptr;

	OSSafeReleaseNULL(match);
	if (!notifier)
		pvlog("OpenGL: no notification for the paravirtual accelerator: IOGLBundleName not set");
}

// User space: AppleMetalOpenGLRenderer itself patched where its pages come in from disk (Lilu's user patcher does this no
// more from Big Sur on: its isUserDisabled). The kernel's cs_validate_page (Tahoe 26.6.2: void (vnode, pager, page offset in the file,
// data, int *validated, int *tainted, int *nx), the last on the stack) is wrapped; a page it validated at one of these offsets of the
// renderer's universal file (x86_64 slice at 0x4000) whose bytes are exactly these gets the replacement, in the page every process maps.
// - its vendor test (GLDDeviceRec::initWithDisplayMask: strstr(vendorName, "AMD" / "ATI" / "NVIDIA" / "Intel"), else "Unknown GPU!!"
//   and an assertion): its "AMD" becomes "App", so the paravirtual device's "Apple" takes the AMD branch (in-process tests with the vendor
//   renamed to "AMD" drew as the M5, 2026-11-11);
// - its one setDefaultRasterSampleCount: call (GLDContextRec::buildRenderPassDescriptor) becomes a nop: the guest's serializer refuses
//   every pass with one ("Does not support default raster sample count": Tahoe x86's AppleParavirtGPUMetal sets none of PGSerializer's
//   features), and the renderer's passes always have a colour attachment.
namespace {

struct GlPagePatch {
	uint64_t page;   // the page's offset in the file
	uint32_t at, size;
	const uint8_t *find, *replace;
	const char *what;
	bool mac2;       // AppleParavirtGPUMetal's (rdna4-pvmac2), else the GL renderer's
};

const uint8_t kGlVendorFind[16] = {'E', 'R', '_', 'S', 'I', 'Z', 'E', 0, 'A', 'M', 'D', 0, 'A', 'T', 'I', 0};
const uint8_t kGlVendorReplace[16] = {'E', 'R', '_', 'S', 'I', 'Z', 'E', 0, 'A', 'p', 'p', 0, 'A', 'T', 'I', 0};
const uint8_t kGlRasterFind[10] = {0x48, 0x8b, 0x35, 0x4f, 0x54, 0x04, 0x00, 0x41, 0xff, 0xd6};      // movq sel(%rip), %rsi; callq *%r14
const uint8_t kGlRasterReplace[10] = {0x48, 0x8b, 0x35, 0x4f, 0x54, 0x04, 0x00, 0x0f, 0x1f, 0x00};   // ...; nopl (%rax)

// - AppleParavirtGPUMetal's -[AppleParavirtDevice featureProfile] (Tahoe 26.6.2, x86_64 slice at 0x4000, +0xacc3) returns 0x2710, which
//   Metal (getSupportedFamilies) gives Common1, Common2 and Mac1 alone; 0x2711 adds Common3 and Mac2, which ANGLE (WebGL in Safari and
//   Chrome) requires: without it the context is lost at creation (2026-11-17). AppleParavirtGPUIOGPUFamily, whose bundle claims it from
//   the host's device info, is ARM only.
const uint8_t kMac2Find[11] = {0x55, 0x48, 0x89, 0xe5, 0xb8, 0x10, 0x27, 0x00, 0x00, 0x5d, 0xc3};      // movl $0x2710, %eax; ret
const uint8_t kMac2Replace[11] = {0x55, 0x48, 0x89, 0xe5, 0xb8, 0x11, 0x27, 0x00, 0x00, 0x5d, 0xc3};   // movl $0x2711, %eax; ret

const GlPagePatch kGlPagePatches[] = {
	{0x5c000, 0x698, sizeof(kGlVendorFind), kGlVendorFind, kGlVendorReplace, "vendor test: \"AMD\" now \"App\"", false},
	{0x2c000, 0x492, sizeof(kGlRasterFind), kGlRasterFind, kGlRasterReplace, "setDefaultRasterSampleCount: call now a nop", false},
	{0xe000, 0xcc3, sizeof(kMac2Find), kMac2Find, kMac2Replace, "AppleParavirtGPUMetal: featureProfile 0x2711 (Mac2)", true},
};
bool gGlPatches, gMac2Patch;   // which of them are wanted (routeGlPagesNow)

using ValidatePage = void (*)(void *vnode, void *pager, uint64_t offset, const void *data, int *validated, int *tainted, int *nx);
mach_vm_address_t orgValidatePage;
uint32_t glPagesPatched;

// In the page-fault path: two compares for every other page; IOLog (the kernel's own) for the first few patches only.
void wrapValidatePage(void *vnode, void *pager, uint64_t offset, const void *data, int *validated, int *tainted, int *nx) {
	reinterpret_cast<ValidatePage>(orgValidatePage)(vnode, pager, offset, data, validated, tainted, nx);
	if (!data || !validated || !*validated)
		return;
	for (const GlPagePatch &p : kGlPagePatches) {
		auto *page = const_cast<uint8_t *>(static_cast<const uint8_t *>(data));

		if (offset == p.page && (p.mac2 ? gMac2Patch : gGlPatches) && !memcmp(page + p.at, p.find, p.size)) {
			memcpy(page + p.at, p.replace, p.size);
			if (__atomic_fetch_add(&glPagesPatched, 1u, __ATOMIC_RELAXED) < 8)
				IOLog("AMDRadeonRDNA4: pvgpu: page +0x%llx patched: %s\n", offset, p.what);
		}
	}
}

const char kGlRenderer[] = "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer";

} // namespace

// Whether the renderer's file has, at each patch's place, the bytes the patch replaces.
static bool glRendererPatchable() {
	vfs_context_t ctx = vfs_context_create(nullptr);
	vnode_t vn = NULLVP;
	bool ok = ctx && !vnode_lookup(kGlRenderer, 0, &vn, ctx);

	for (const GlPagePatch &p : kGlPagePatches) {
		uint8_t bytes[16];

		if (p.mac2)
			continue;
		ok = ok && p.size <= sizeof(bytes) && !FileIO::readFileData(bytes, static_cast<off_t>(p.page + p.at), p.size, vn, ctx) &&
		     !memcmp(bytes, p.find, p.size);
	}
	if (vn != NULLVP)
		vnode_put(vn);
	if (ctx)
		vfs_context_rele(ctx);
	return ok;
}

void routeGlPagesNow(KernelPatcher &patcher) {
	gGlPatches = glWanted();
	gMac2Patch = mac2Wanted();
	if (!gGlPatches && !gMac2Patch)
		return;

	// cs_validate_page is a function several Lilu plugins wrap (RestrictEvents on every Monterey or later, BlueToolFixup, FeatureUnlock,
	// WhateverGreen, ...), each with routeMultipleLong, as Lilu demands of a function routed more than once: with a short jump here, the next
	// plugin's route ends in Lilu's panic ("previous plugin had short jump type on a multiroute function") while PCI is being configured:
	// the machine resets or hangs right after "console relocated", with no panic log (NVRAM is not up yet).
	KernelPatcher::RouteRequest request {"_cs_validate_page", wrapValidatePage, orgValidatePage};
	const bool ok = patcher.routeMultipleLong(KernelPatcher::KernelID, &request, 1);

	if (!ok)
		patcher.clearError();
	if (gGlPatches)
		pvlog("OpenGL: cs_validate_page %s: AppleMetalOpenGLRenderer %s", ok ? "wrapped" : "NOT wrapped",
		      ok ? "is patched where its pages come in" : "stays as it is");
	if (gMac2Patch)
		pvlog("rdna4-pvmac2: cs_validate_page %s: AppleParavirtGPUMetal %s", ok ? "wrapped" : "NOT wrapped", ok ? "claims Mac2" : "stays as it is");
}

// The PCI class code the nub reports (rdna4-pvgpu-class=<24 bits>, default 0x030000 = display controller). Apple's driver matches by IOPCIMatch alone.
// On the rig AppleGPUWrangler took the nub with 0x030000 and with 0xff0000 alike (it follows the accelerator, not the class).
uint32_t pvClass() {
	uint32_t c = 0x030000;
	(void)Trial::bootArg("rdna4-pvgpu-class", c);
	return c & 0xffffff;
}

// "0xEEEE106B", "0xEEEE106B&0xFFFFFFFF", several separated by blanks: does `ids` match one of them? (IOPCIMatch / IOPCIPrimaryMatch format)
bool matchIds(const char *spec, uint32_t ids) {
	while (*spec) {
		while (*spec == ' ' || *spec == '\t')
			spec++;
		if (!*spec)
			break;
		char *end = nullptr;
		const uint32_t value = static_cast<uint32_t>(strtoul(spec, &end, 0));
		if (end == spec)
			return false;
		uint32_t mask = 0xffffffff;
		if (*end == '&') {
			const char *m = end + 1;
			mask = static_cast<uint32_t>(strtoul(m, &end, 0));
			if (end == m)
				return false;
		}
		if ((ids & mask) == (value & mask))
			return true;
		spec = end;
	}
	return false;
}

const char *stringKey(OSDictionary *table, const char *key) {
	auto *s = OSDynamicCast(OSString, table->getObject(key));
	return s ? s->getCStringNoCopy() : nullptr;
}

// ---- Tahoe's IOPCIDevice slots that MacKernelSDK's header calls reserved (tools/metal/m0/check-vtable.py): free functions with `this` first, SysV ABI ----
constexpr int kSlotConfigRead32 = 272, kSlotConfigRead16 = 273, kSlotConfigRead8 = 274;
constexpr int kSlotConfigWrite32 = 275, kSlotConfigWrite16 = 276, kSlotConfigWrite8 = 277;
constexpr int kSlotConfigureInterrupts = 300, kSlotDeviceMemoryRead = 301, kSlotDeviceMemoryWrite = 302;
// The last real slot (Sequoia 24H232): past the header's vtable, so the copy holds whatever follows ours there.
constexpr int kSlotPowerStateWillChangeToGated = 313;
constexpr int kVtableSlots = 340;
UInt32 tRead32(RDNA4PvNub *n, UInt8 o) { return n->tahoeConfigRead(32, o); }
UInt16 tRead16(RDNA4PvNub *n, UInt8 o) { return static_cast<UInt16>(n->tahoeConfigRead(16, o)); }
UInt8 tRead8(RDNA4PvNub *n, UInt8 o) { return static_cast<UInt8>(n->tahoeConfigRead(8, o)); }
void tWrite32(RDNA4PvNub *n, UInt8 o, UInt32 v) { n->tahoeConfigWrite(32, o, v); }
void tWrite16(RDNA4PvNub *n, UInt8 o, UInt16 v) { n->tahoeConfigWrite(16, o, v); }
void tWrite8(RDNA4PvNub *n, UInt8 o, UInt8 v) { n->tahoeConfigWrite(8, o, v); }
IOReturn tConfigureInterrupts(RDNA4PvNub *, UInt32, UInt32, UInt32, UInt32) { return kIOReturnSuccess; }
IOReturn tPowerGated(RDNA4PvNub *, unsigned long *, unsigned long *, IOService *) { return kIOPMAckImplied; }
IOReturn tDevRead(RDNA4PvNub *n, UInt8 bar, UInt64 off, void *data, UInt8 size, UInt32) { return n->tahoeDeviceMemoryRead(bar, off, data, size); }
IOReturn tDevWrite(RDNA4PvNub *n, UInt8 bar, UInt64 off, UInt64 data, UInt8 size, UInt32) { return n->tahoeDeviceMemoryWrite(bar, off, data, size); }

} // namespace

// ======================================================================================================================================
// The polling host (M0: watches and consumes, executes nothing) and the self-test, on one work loop.
// ======================================================================================================================================

class RDNA4PvHost : public OSObject {
	OSDeclareDefaultStructors(RDNA4PvHost)
public:
	static RDNA4PvHost *start(RDNA4PvNub *nub, uint32_t level);
	// pvPresent: on a host without a guest (startDisplay), made the first time; its tick opens the runtime and shows finished copies.
	static bool display(uint32_t port, uint32_t sid);
	void tick();
	int dumpTexture(uint32_t task, uint32_t id, struct sysctl_req *req);

private:
	friend class RDNA4PvTestOwner;
	void pollRegisters();
	void pollFifo();
	// A source of FIFO commands: the root FIFO ring (channel 0, stamp 0) or the ring of a child channel.
	struct CmdSource {
		const char *tag;
		const uint8_t *ring;      // contiguous mapping of the ring
		uint32_t ringLen;
		uint32_t stampIndex;      // stamp slot the completions of this source go to
		uint32_t channel;         // 0 = root FIFO
	};
	uint32_t consume(const CmdSource &src, uint32_t read, uint32_t n);
	bool barriersMet(const CmdSource &src, const uint8_t *cmd, const pvstream::FifoCommand &c);
	void dumpPayload(const char *tag, const pvstream::FifoCommand &c, const uint8_t *cmd);
	void dumpPage(const char *what, uint32_t pfn);
	uint32_t guestPfn(uint32_t task, uint64_t va, bool write = false);
	bool guestPages(uint32_t task, uint64_t va, uint64_t count, uint64_t *pages, bool *writable = nullptr);
	void dumpGuest(uint32_t task, uint64_t va, uint32_t len);
	bool copyGuest(uint32_t task, uint64_t va, uint8_t *buf, uint32_t len, bool toGuest);
	bool readGuest(uint32_t task, uint64_t va, uint8_t *dst, uint32_t len) { return copyGuest(task, va, dst, len, false); }
	void decodeExec(uint32_t task, const uint64_t (*chunks)[2], uint32_t count);
	void dmaSelfTest();
	bool functionOf(uint32_t task, uint32_t pipeline, char *name, size_t nameCap, uint8_t hash[32], uint64_t *lib);
	bool functionName(uint32_t task, uint32_t fn, char *name, size_t nameCap, uint8_t hash[32], uint64_t *lib);
	uint32_t resourceType(uint32_t task, uint32_t id, uint64_t *desc = nullptr, uint32_t *bytes = nullptr);
	uint32_t load(const uint8_t *elf, uint32_t size, const char *name, uint64_t *launch = nullptr);
	uint32_t program(unsigned kernel);
	// Found by hash, name and, for a name not passed (empty), metallib: functions without a HASH tag share the all-zero hash, and once
	// kernels were loaded a vertex function found a kernel's entry (windows were not drawn).
	struct Jit {
		uint8_t hash[32];
		char name[64];
		uint64_t lib;
		uint32_t program, buffers, written;   // a compute kernel loaded into the runtime
		uint64_t launch[9];                   // and rtLoad's facts of it: [1] kernarg bytes, [3-5] rsrc1-3, [6] properties, [7] LDS, [8] code
		uint32_t texturesWritten;             // bit i: it writes texture index i (include/rdna4mtlc.h)
		uint8_t *gfx;                         // or a vertex or fragment shader: the helper's RGFX blob (air2amdgpu.cpp translateShader)
		uint32_t gfxLen;
		uint32_t helper;                      // gTr.helpers when it was translated (or failed)
		uint64_t used;                        // mJitClock when last asked for
	};
	Jit &jitSlot();
	const Jit *translated(uint32_t task, uint64_t lib, const char *name, const uint8_t hash[32]);
	void translatePipeline(uint32_t task, uint32_t pipeline);
	static void placeShaders(uint32_t *code, const Jit *const shader[3], uint64_t rings, uint32_t outs);
	bool bufferRange(uint32_t task, uint32_t id, uint64_t *va, uint64_t *len);
	bool textureRange(uint32_t task, uint32_t id, uint64_t *va, uint64_t *len, uint32_t *bytesPerRow = nullptr, uint32_t *width = nullptr,
	                  uint32_t *height = nullptr, uint32_t *format = nullptr, uint32_t *storage = nullptr, uint32_t level = 0);
	bool levelRange(uint32_t task, uint32_t id, uint32_t level, uint64_t *va, uint64_t *len, uint32_t *bytesPerRow, uint32_t *width,
	                uint32_t *height, uint32_t *format, uint32_t *storage);
	struct Surface;
	bool surfaceRange(uint32_t task, uint32_t id, Surface &out);
	void dumpTexture(uint32_t task, uint32_t id);
	bool dmaGuest(uint32_t task, uint64_t dstVa, uint64_t srcVa, uint32_t pattern, uint64_t bytes);
public:
	void runBlit(uint32_t task, uint32_t id, const uint8_t *p, uint32_t bytes);
	bool copyWholeTexture(uint32_t task, uint32_t from, uint32_t to, bool *onCard = nullptr);
	bool resolveMsaa(uint32_t task, uint32_t tex);
	uint32_t runRenderPass(uint32_t task, const uint8_t *p, uint32_t bytes);
	uint32_t clearAttachment(uint32_t task, const uint8_t *p);
	uint32_t viewParent(uint32_t task, uint32_t id);
	struct Bindings { uint32_t buffer[RDNA4_MTLC_MAX_BUFFERS]; uint64_t offset[RDNA4_MTLC_MAX_BUFFERS]; uint32_t texture[RDNA4_MTLC_TEXTURES], sampler[16]; };   // by Metal index (0 = none)
	// A draw: Metal's primitive type, first vertex, vertices (indices), instances, base instance, and for an indexed draw the index buffer's
	// resource id, offset and index size (bytes; 0: not indexed).
	struct Draw { uint32_t type, start, count, instances, baseInstance, indexBuffer, indexOffset, indexBytes, blendColor[4]; uint64_t viewport[6]; bool viewportSet;
	              uint64_t scissor[4]; bool scissorSet; uint32_t attachments[8];   // the pass's colour attachments' textures
	              uint32_t stencil, stencilState, stencilRef[2], depth; };   // the pass's stencil texture, setDepthStencilState, the front and
	                                                                        // back references, the pass's depth texture
	// Stencil and depth attachments: on the card only (Metal's are private), 8 (stencil) or 32 (Depth32Float) bits a pixel in the depth
	// block's 64 KiB tiles (gfx12 addrlib: depth and stencil only SW_64KB_2D or SW_256KB_2D), one per task, texture and kind (bytes a pixel:
	// a Depth32Float_Stencil8 texture has both). ponytail: 16 kept, the least used given up; a pass that loads one given up finds it 0.
	struct StencilBuf { uint32_t task, tex, bpp, width, height, samples; uint64_t handle, gpu, bytes, used; int64_t clear; };   // clear: a
	                                                                                                                             // pending 32-bit pattern, or -1
	StencilBuf mStencil[16] = {};
	uint64_t mStencilClock = 0;
	void stencilPass(uint32_t task, uint32_t tex, uint32_t bpp, uint32_t load, uint32_t pattern);
	StencilBuf &stencilSlot(uint32_t task, uint32_t tex, uint32_t bpp);
	const StencilBuf *stencilFor(uint32_t task, uint32_t tex, uint32_t bpp, uint32_t width, uint32_t height, uint32_t samples = 1);
	// A multisampled colour attachment's samples on the card: runDraw draws into them, clearAttachment clears them, resolveMsaa averages them
	// into the attachment's texture at the pass's end. 64KB_2D, whole 128x128-pixel blocks, samples x bytes a pixel; kept by task and texture.
	struct MsaaSurface { uint32_t task, tex, width, height, samples, bpp; uint64_t handle, gpu, bytes, used; };
	MsaaSurface mMsaa[8] = {};
	uint64_t mMsaaClock = 0;
	MsaaSurface *msaaSurface(uint32_t task, uint32_t tex, uint32_t width, uint32_t height, uint32_t samples, uint32_t bpp);
	MsaaSurface *msaaTarget(uint32_t task, uint32_t tex, uint32_t width, uint32_t height, uint32_t bpr, uint32_t bpp);
	void runDraw(uint32_t task, uint32_t target, uint32_t pipeline, const Draw &draw, const Bindings *stage);
	bool indirectArgs(uint32_t task, uint32_t buffer, uint64_t offset, uint32_t (&args)[5]);
	uint32_t viewedTexture(uint32_t task, uint32_t id);
	void runCompute(uint32_t task, uint32_t pipeline, const Bindings &bound, const uint64_t *size);
	// staged: a runtime buffer or the pool; an IOSurface the kernel writes held (prepared) until its rows are written back into it
	struct StagedTexture { uint64_t handle, va; uint8_t *cpu; uint32_t rowBytes, pitch, rowLen, height; bool writable; OSObject *surface;
	                       IOMemoryDescriptor *memory; uint64_t base; };
	struct TextureSource;
	bool textureSource(uint32_t task, uint32_t id, TextureSource &out, uint32_t level = 0);
	bool readTextureRow(uint32_t task, const TextureSource &src, uint32_t y, uint8_t *dst, uint32_t bytes);
	int inkedBytes(uint32_t task, const TextureSource &src, uint32_t bpp);
	bool stageTextures(uint32_t task, const Bindings &bound, uint32_t *table, StagedTexture (&out)[RDNA4_MTLC_TEXTURES], bool talk, const char *stageName,
	                   bool writes, uint32_t texturesWritten = 0, unsigned textures = RDNA4_MTLC_TEXTURES);
	bool releaseTextures(uint32_t task, StagedTexture (&staged)[RDNA4_MTLC_TEXTURES], bool copyBack);
	void levelImages(uint32_t task, const Bindings &bound, const uint32_t *table, uint32_t *levels);
	bool mapGuest(uint32_t task, uint64_t va, uint64_t bytes, uint64_t &handle, uint64_t &gpu, bool write = false);
	bool mapGuestPages(uint32_t task, uint64_t first, uint64_t count, bool write, uint64_t &handle, uint64_t &gpu);
	IOBufferMemoryDescriptor *mHolePage { nullptr };   // what a window's pages that are not there are mapped to
	uint64_t mHolePhys { 0 };
	uint64_t mWindowPages[512] {};
	bool mapMemory(IOMemoryDescriptor *memory, uint64_t offset, uint64_t bytes, uint64_t &handle, uint64_t &gpu);
private:
	struct Mapping;
	Mapping *mapWindow(uint32_t task, uint64_t window);
public:
	bool mapPages(const uint64_t *pages, uint64_t count, uint64_t &handle, uint64_t &gpu, Mapping **entry = nullptr);
	Mapping *keyedMapping(const void *memory, uint32_t task, uint64_t first, uint64_t count);
	void keyMapping(Mapping *m, IOMemoryDescriptor *memory, uint32_t task, uint64_t first);
	void describeRenderPipeline(uint32_t task, uint32_t pipeline);
private:
	void answerDeviceInfo(const pvstream::FifoCommand &c, const uint8_t *cmd);
	void answerComputePipeline(const pvstream::FifoCommand &c, const uint8_t *cmd);
public:
	void noteDraw(uint64_t ns);
private:
	IOReturn submitGfx(uint64_t ib, uint32_t dwords, uint64_t &fence);
	// Draws in flight: submitted without a wait, each with its own state page and IB (slot n of mGfxMisc and mGfxIb, taken in turn), waited
	// for together by waitDraws before anything reads or reuses what they use (a stamp completed, a blit, new shader code, a mapping
	// dropped); only the oldest by roomForDraw when kInFlight are.
	static constexpr uint32_t kSlots = 512;   // batches of kBatchDraws draws, kInFlight of them, each draw a slot
	// At most this many in flight. With three a hang once halted the ring for good; the runtime now ends all of a client's IBs on the ring
	// together (gfxRingRelease waits for its newest fence), and with one each draw waited for the one before: most of a draw's time.
	static constexpr uint32_t kInFlight = 16;
	uint32_t mSlot { 0 }, mPending { 0 };
	// Shader pairs kept on the card, slot n at mGfxCode + n * RDNA4_TRI_CODE_BYTES: WindowServer switches between a few dozen pairs all the
	// time, and with one slot each switch waited for the draws in flight and copied the slot in again.
	static constexpr uint32_t kCodeSlots = 64;   // 640 KiB each: 40 MiB of VRAM
	struct CodeSlot { uint8_t hash[2][32]; uint64_t used; bool valid; };
	CodeSlot mCode[kCodeSlots] {};
	uint64_t mCodeClock { 0 };
	uint32_t codeSlot(const uint8_t *vs, const uint8_t *ps, bool &fresh);
	uint64_t mLastFence { 0 };
	// The fences of what is in flight, oldest first from mFlightAt (mPending of them): when kInFlight are, only the oldest is waited for,
	// and the card is not left idle while the CPU puts the next one together.
	uint64_t mFlight[kInFlight] {};
	uint32_t mFlightAt { 0 };
	// Submits left in flight so far, and the fences of the last kSubmitFences: what used a mapping is waited for alone before it goes.
	static constexpr uint32_t kSubmitFences = 64;
	uint64_t mSubmits { 0 }, mSubmitFence[kSubmitFences] {};
	void waitSubmit(uint64_t submit, uint32_t line = __builtin_LINE());
	// rdna4_pvprofile: each submit's time on the card (RELEASE_MEM of the GPU's 100 MHz clock at its start and end into its slot of
	// mTimes), added up by what it was (a fragment function's name, a copy, a clear, a present) once it is done.
	char mSubmitName[kSubmitFences][24] {};
	struct GpuTime { char name[24]; uint64_t ticks; uint32_t count; };
	GpuTime mGpuTimes[24] {};
	uint64_t mTimedTo { 0 }, mClearBytes { 0 };
	bool profiling();
	uint32_t timeStamp(uint32_t *out, bool end);
	void addTimes();
	struct Dirty { uint32_t key; uint64_t fence; };
	Dirty mDirty[32] {};   // the targets of the draws in flight, key (task << 16) | resource
	uint32_t mDirtyCount { 0 };
	void flying(uint64_t fence, const char *what = "?");
	void landed();
	void roomForDraw(uint32_t line = __builtin_LINE());
	void waitFor(uint64_t fence, uint32_t line = __builtin_LINE());
	void dirtied(uint32_t task, uint32_t id, uint64_t fence);
	void waitDraws(uint32_t line = __builtin_LINE());   // line: the caller's, counted for the draw stats
	void noteWait(uint32_t line);
	struct WaitSite { uint32_t line, count; };
	WaitSite mWaitSites[16] {};
	void readyDraws();
	// Stamps whose command buffers have draws in flight: completed when the card has written the fence of their last draw (each tick and
	// after each wait), so that the host goes on with the next command buffer meanwhile. In order, one queue for all channels.
	struct LateStamp { uint32_t index, value; uint64_t fence, at; };
	static constexpr uint32_t kLateStamps = 64;
	LateStamp mLate[kLateStamps] {};
	uint32_t mLateCount { 0 };
	uint64_t mLateSince { 0 };   // when the oldest was queued
	void stampLater(uint32_t index, uint32_t value);
	void completeLate();
	bool drawing(uint32_t task, uint32_t id) const;
	bool drawnInBatch(uint32_t task, uint32_t id) const;
	struct BlitRegion;
	bool copyTextureRegion(uint32_t task, bool toTexture, uint32_t tex, uint32_t buf, const BlitRegion &r);
	bool copyTexture(uint32_t task, uint32_t from, const uint64_t at[3], uint32_t to, const uint64_t into[3], const uint64_t size[3]);
	bool copyTextureOnCard(uint32_t task, const TextureSource &s, const TextureSource &d);
	void presentTransaction(const pvstream::FifoCommand &c, const uint8_t *cmd);
	void answerDisplaySharedState(const pvstream::FifoCommand &c, const uint8_t *cmd, uint32_t channel);
	void answerDisplayOnline(const pvstream::FifoCommand &c, const uint8_t *cmd);
	void updateCursorGlyph(const pvstream::FifoCommand &c, const uint8_t *cmd);
	// The cursor size the pages announce, and the head's cursor plane's (cursor.cpp; DCN 4.01's limit, Linux's max_cursor_size). Announced
	// larger: at 64 WindowServer drew the pointer itself on a HiDPI display (its 2x images need more); each image is cropped to what it
	// covers, which for the arrow fits the plane.
	static constexpr uint16_t kPvCursorAnnounced = 128;
	void completeStamp(uint32_t index, uint32_t value);
	// A system sleep (RDNA4Compute::powerSleepRequest, the card still powered and taking submissions): what lives only in VRAM
	// written back to the guest, then everything held of the runtime given back, as the card loses its power and VRAM with it;
	// it is all made again on use once the wake has brought the runtime up again.
	static void sleepHook(void *ctx);
	static IOReturn forgetAction(OSObject *owner, void *, void *, void *, void *);
	void forgetRuntime();
	bool openRuntime();   // the host as a client of the runtime (once, and again after a sleep's wake)
	bool mRtAway { false };        // given back at a sleep (forgetRuntime): not opened again before the wake rebuilt the runtime
	uint32_t mRtAwayGen { 0 };     // RDNA4Compute::rtGeneration then
	// display pipes (docs/m1-stream.md s.1b): the shared-state pages the guest announced, the events the host puts into them
	void dropPipes();
	void dropPipe(uint32_t port, const char *why);
	bool pipeStillOurs(uint32_t port);
	void pollDisplay();
	void unmapFifo();
	// child channels (docs/m1-stream.md s.1): DefineChannel -> state record in the root page -> page-list ring
	void mapRoot();
	void defineChannel(uint32_t n);
	void freeChannel(uint32_t n);
	void dropChannels();
	void pollChannels(bool displayOnly = false);
	// A tick's display half between the slices of a translation's wait (translated): the display pipes' channels, the stamps, flips, VBLs
	// and the interrupt. Apple's display pipe resets the GPU when a transaction is not complete within 300 ms (IOAccelDisplayPipe,
	// "IOAccelDisplayPipeTransaction time out after 300ms"); with the channels alone it still did (2026-11-15: no VBL or stamp for 1.8 s).
	void serveDisplay();
	IOReturn waitFence(uint64_t fence, uint32_t ms, uint64_t &ns);   // the card's fence, the cursor and the VBLs served meanwhile
	void dropIrqBits();
	// Set around translations that run before anything is built (scanPipelines; runDraw and runCompute before their batch): a present may
	// run meanwhile, mid-command-buffer showing its surface as the draws so far left it.
	bool mServeDisplay { false };
	bool mInDisplayPoll { false };
	uint32_t mConsuming { 0 };   // the channel pollChannels is in: never entered again from inside it
	uint32_t mBlockingTranslations { 0 };   // translations waited for inside a command buffer, the display channels not served
	void selfTest();

	RDNA4PvNub *mNub { nullptr };
	uint32_t mLevel { 0 };
	IOWorkLoop *mLoop { nullptr };
	IOTimerEventSource *mTimer { nullptr };
	IOPMDriverAssertionID mNoSleep { 0 };   // held while the heads are the displays without a wake path (start)
	uint64_t mBusySince { 0 };           // when the guest last gave the host work (tick: the timer's pace)
	uint32_t mPrev[24] {};
	uint32_t mRegLines { 0 };
	IOMemoryDescriptor *mFifoDesc { nullptr };
	IOMemoryMap *mFifoMap { nullptr };
	uint32_t mFifoPfn { 0 };
	uint32_t mFifoLen { 0 };
	uint64_t mConsumed { 0 };
	uint32_t mIrqBits { 0 };           // INTR_STATUS_GPU bits we raised and have not cleared yet
	uint32_t mReplies { 0 };           // GetDeviceInfo replies sent
	uint64_t mTicks { 0 };
	uint64_t mTickAt { 0 };   // when the last tick ran
	uint32_t mCmdsAtTick { 0 };
	uint32_t mCmds { 0 };               // FIFO commands decoded so far
	uint32_t mBadHeaders { 0 };
	uint32_t mBarrierLines { 0 };
	uint64_t mBarrierSince[17] {};   // per source (0 the root FIFO, n channel n): when its first unmet barrier was seen, 0 none
	uint8_t mDumped[256] {};            // M1: payload dumps per FIFO id so far
	uint32_t mTaskRoot[64] {};          // M1: page-table root PFN per task id (DefineHostTask), for the dumps after a commit
	uint32_t mTaskDefs[64] {};          // DefineHostTasks per task id, and when the last came (an empty resource record's log)
	uint32_t mHeapPage[64] {};          // the task's resource heap's GPU page (SetResourceHeap), 0: page 1 as before one
	uint64_t heapRecord(uint32_t task, uint32_t id) const
	{
		const uint32_t page = mHeapPage[task & 63];

		return (page ? static_cast<uint64_t>(page) << 12 : 0x1000) + 12ull * id;
	}
	uint64_t mTaskDefinedNs[64] {};
	uint32_t mExecSignal { 0 }, mExecStampIndex { 0 };   // the ExecIndirect being decoded: its signal and the stamp slot it completes
	const char *mExecTag { "" };
	uint32_t mExecPayload[128] {}, mExecPayloadDwords { 0 };   // its payload, for an empty resource record's log
	uint32_t *mSeenRec { nullptr };      // scanPipelines: each task's first kScanIds resource records as last read
	uint64_t mTaskActiveNs[64] {};       // when the task was last defined or sent a command buffer
	static constexpr uint32_t kScanIds = 256;
	void scanPipelines();
	struct Deleted { uint32_t task, id; uint64_t at; };            // the last DeleteHostResourceIDs, for an empty resource record's log
	// Page lifetime of freed textures (a diagnostic): each texture's range as the scan last saw it valid, and the last ReleaseFromGPUPageTables
	struct TexSnap { uint32_t task, id; uint64_t va, len, at; bool valid; };
	TexSnap mTexSnap[512] {};
	uint32_t mTexSnapAt { 0 };
	struct Released { uint32_t task; uint64_t va, len, at; };
	Released mReleased[512] {};
	uint32_t mReleasedAt { 0 };
	void logFreedTexture(uint32_t task, uint32_t id);
	// Resources the guest freed in its heap before the host read the draws that use them (an app's unretained command buffer): the record and
	// the descriptor's first bytes as the scan last read them valid, until DeleteHostResourceID or DefineHostTask; their pages stay mapped
	// until then (page-lifetime log, 2026-11-10). Buffers, textures, IOSurfaces, functions; pipelines are PipelineInfo's.
	struct ResShadow { uint32_t task, id, rec[3], descBytes; uint8_t desc[128]; bool valid; };
	static constexpr uint32_t kResShadows = 1024;
	ResShadow *mRes { nullptr };
	uint32_t mResAt { 0 };
	const ResShadow *mLastShadow { nullptr };   // what readRec answered from, for the readDesc after it
	bool readRec(uint32_t task, uint32_t id, uint32_t rec[3]);
	bool readDesc(uint32_t task, const uint32_t rec[3], void *dst, uint32_t bytes);
	void keepResource(uint32_t task, uint32_t id, const uint32_t rec[3]);
	bool findFreedTexture(uint32_t task, uint32_t id, uint32_t rec[3]);
	// A function's name, hash and library as the scan read them when it appeared, its translation asked for then: a library the app frees
	// before its draws (Tahoe) is gone when pipelineInfo looks (task 14: "no metallib", 2026-11-10).
	struct FnInfo { uint32_t task, id; char name[64]; uint8_t hash[32]; uint64_t lib; bool valid; };
	FnInfo mFns[512] {};
	uint32_t mFnsAt { 0 };
	void keepFunction(uint32_t task, uint32_t id);
	const FnInfo *keptFunction(uint32_t task, uint32_t id) const;
	void dropResource(uint32_t task, uint32_t id);
	Deleted mDeleted[256] {};
	uint32_t mDeletedAt { 0 };
	bool mRtOpen { false };              // M2: this host is a client of the card's runtime
	uint64_t mRtTried { 0 };             // the tick of tick()'s last try at opening it
	// mapPages' mappings kept from draw to draw, by their page list: WindowServer draws with the same textures, buffers and targets every
	// frame, and each mapping costs SDMA jobs (page tables) of about 2 ms.
	// Found without its page list by a key as well: an IOSurface's memory (held while cached, so its pages stay) or a task's VA, valid
	// while the task's page table is unchanged (mPtGen). Building the page list for each lookup walked the guest's tables every draw.
	struct Mapping {
		uint64_t *pages { nullptr };
		uint64_t count { 0 }, handle { 0 }, gpu { 0 }, used { 0 };
		uint64_t submit { 0 };   // the submit that uses it last (mSubmits then + 1)
		IOMemoryDescriptor *memory { nullptr };
		uint32_t task { 0 };
		uint64_t first { 0 }, gen { 0 };
		bool keyed { false };
		bool writable { false };   // a guest range whose pages the guest's table all lets the GPU write
		bool window { false };     // mapWindow's: only the pages of `present` (and of `writes`, writable) are the guest's
		uint64_t present[8] {}, writes[8] {};
	};
	// WindowServer uses well over 64 textures, targets and buffers a frame: the small ones pushed the large ones out, and each came back
	// as thousands of pages mapped anew.
	static constexpr uint32_t kMappings = 256;
	uint64_t mPtGen[64] {};             // per task: bumped when the guest changes its page table
	Mapping mMap[kMappings];
	uint64_t mMapClock { 0 };
	// mMapClock when the draw or dispatch being put together began: the mappings it uses (used after it) are not dropped for room, as
	// their addresses are in its tables already (dropped, the card read unmapped memory and hung, the mouse with it).
	uint64_t mMapFloor { 0 };
	void dropMapping(Mapping &m);
	uint32_t mProgram[kMtlKernelCount] {};   // M3: kMtlKernels loaded into it, 0 = not yet
	uint32_t mFnLines { 0 };              // M3: pipeline -> function lines so far
	uint32_t mRenderPipeSeen[16] {};
	struct GfxBuffers { uint64_t handle, gpu; uint8_t *cpu; } mGfxCode {}, mGfxRings {}, mGfxMisc {}, mGfxIb {}, mGfxSpare {};   // M4: kept for the boot once made      // M4: (task << 16) | pipeline of the render pipelines described so far
	bool makeSpare(GfxBuffers &g);
	// A frame copied into a display's scanout by the card (CP DMA in the graphics ring, after the draws that made it), left in flight: the
	// batch's stamp completes once it is done. With the CPU each frame took 2.4 ms (2560x1440) or 5.3 ms (4K) of the host's thread, and
	// two displays at 60 Hz could not be kept up with (a window dragged from one to the other).
	// A port's scanout at a VA of ours (fence: of its last frame's IB). When its frames are flipped at vblank (`flips`: they were copied
	// into the scanout the display reads, torn where the copy overtook the scan), three buffers: the head's own (0) and two of ours; a frame
	// goes into the one the HUBP neither reads nor was asked to show, and is asked for once its copy is done (`queued`: that buffer + 1).
	struct ScanoutMap {
		uint64_t phys, bytes, handle, gpu, fence;
		uint64_t back[2], mc[3], va[3], flipFence;
		uint8_t hubp, otg, queued, mode;   // otg: the one hubp feeds; mode: rdna4_pvpresent when it was set up
		uint32_t triedW, triedH;      // the frame size a mode switch was last tried for
		uint32_t loggedW, loggedH;    // the frame size the present path last logged (one line a change of size)
		uint32_t replaced;            // frames replaced in their buffer before they were asked for (the present statistics)
		uint32_t copySeq;             // rdna4-presentasync: the frame's copy on SDMA1 (rtPresentCopy), 0: in the gfx ring (flipFence)
		uint32_t scaleFence;          // rdna4-presentasync: the frame's scaling on a compute queue (rtSubmitIb), 0: not
		bool flips;
		bool paused;                  // flipping stopped while a frame went by the CPU; the next frame on the card resumes it
	};
	static constexpr uint32_t kScanoutPorts = 8;
	static constexpr uint32_t kPresentIbBytes = 64 * 1024;
	ScanoutMap mScanout[kScanoutPorts] {};
	GfxBuffers mPresentIb {};
	bool presentOnCard(uint32_t port, uint32_t sid);
	bool presentBySdma(ScanoutMap &sm, uint32_t port, uint64_t srcMc, uint64_t bytes);   // rdna4-presentasync=1: see its definition
	static bool presentAsync();
	bool presentByCompute(ScanoutMap &sm, uint32_t port, uint64_t src, uint32_t srcPitch, uint32_t srcW, uint32_t srcH, const PvScanout::Head &h,
	                      bool tenBit);   // rdna4-presentasync=1: see its definition
	bool copyDone(const ScanoutMap &sm) const;   // the port's last frame copied: by SDMA1, scaled on a compute queue, or in the gfx ring
	void waitCopy(ScanoutMap &sm);               // ... waited for (50 ms at most)
	bool presentFrame(uint32_t port, uint32_t surface, uint32_t task);   // by the card (presentOnCard), else by the CPU
	bool startTicks(uint32_t ms);
	static RDNA4PvHost *startDisplay();
	uint32_t mDisplayMisses { 0 };
	static IOReturn presentAction(OSObject *owner, void *port, void *sid, void *ok, void *);
	void displayTick();
	uint64_t presentSource(uint32_t sid, uint64_t bytes, uint64_t *mc = nullptr, const void **owner = nullptr);   // surface sid's frame in VRAM (pvPresentSource): its GPU
	                                                                                                          // address of ours (and its MC address / client), else 0
	// A frame of macOS's scaled modes, larger than any mode of the head ("looks like 2560x1440" draws 5120x2880 on a 3840x2160
	// monitor): scale.cl puts it into the scanout, dispatched in the frame's IB. Its kernargs a slot per port.
	struct ScaleKernel { uint64_t code, argsHandle, argsGpu; uint8_t *argsCpu; uint32_t rsrc[3]; bool wave32, tried; };
	static constexpr uint32_t kScaleArgs = 256;
	ScaleKernel mScale {};
	bool scaleKernel();
	uint32_t scaleFrame(uint32_t *ib, uint32_t port, uint64_t src, uint32_t srcPitch, uint32_t srcW, uint32_t srcH, uint64_t dst,
	                    const PvScanout::Head &h, bool tenBit);
	// debug.rdna4_pvframe: a frame copied into host memory with its present (port + 1 asked for), done once its fence is
	struct FrameGrab { uint64_t handle, gpu, bytes, fence; uint8_t *cpu; uint32_t width, height, pitch; };
	FrameGrab mGrab {};
	volatile uint32_t mGrabWant { 0 };
	volatile bool mGrabReady { false };
	bool mGrabFlying { false };
public:
	int grabFrame(uint32_t port, struct sysctl_req *req);
private:
	int grabFrameOnce(uint32_t port, struct sysctl_req *req);
	void setUpFlips(ScanoutMap &sm, uint32_t port);
	uint32_t flipTarget(ScanoutMap &sm);
	void flipDone();
	bool grabBuffer(uint64_t bytes);
	void scanoutHome(ScanoutMap &sm, uint64_t mc);
	void dropScanout(ScanoutMap &sm);
	void pauseFlips(ScanoutMap &sm);
	bool clearOnCard(uint32_t task, uint32_t tex, uint64_t gpu, uint64_t bytes, uint32_t pattern);
	GfxBuffers mFillCode {};   // nggfill.s and psfill.s, as a shader pair's slot
	bool clearByDraw(uint32_t task, uint32_t tex, uint64_t gpu, uint32_t pitch, uint32_t width, uint32_t height, uint32_t format, bool swap,
	                 const uint64_t rgba[4], const uint32_t *fill = nullptr);
	// Copies by the card (CP DMA in the graphics ring, after the work before them), each with an IB of its own of kDmaIbBytes, taken in turn.
	static constexpr uint32_t kDmaSlots = 8, kDmaIbBytes = 64 * 1024;
	static constexpr uint32_t kDmaRows = kDmaIbBytes / 28 - 8;   // DMA_DATA packets an IB holds, the idle barrier besides
	GfxBuffers mDmaIb {};
	// Draws put together into one IB and submitted at once (rdna4_pvinplace bit 512 off): Safari's live resize drew 26000 times a second,
	// each draw its own submit. The batch goes before any other submit, a wait, a stamp, and at the end of each tick; a misc slot is taken
	// again only once the submit that used it is done (mSlotSubmit).
	static constexpr uint32_t kBatchSlots = 16, kBatchBytes = 128 * 1024, kBatchDraws = 32;
	GfxBuffers mBatchIb {};
	uint64_t mBatchFence[kBatchSlots] {};
	uint32_t mBatchSlot { 0 }, mBatchDwords { 0 }, mBatchDraws { 0 }, mBatchDirty[kBatchDraws] {};
	uint32_t mDrawTarget { 0 };   // the target of the draw whose textures are staged (stageTextures: one it samples is read from a copy)
	uint64_t mBatchedAt { 0 };   // the GPU address the last draw put into the batch went to (named for a hang: CP_IB1_BASE + offset)
	bool mFlushing { false };
	uint64_t mSlotSubmit[kSlots] {};
	// The submit (of flying()'s count) and the draw serial that what is being put together will go out with: one later while a batch is
	// open (it goes first). Taken by a draw that is put into the batch after all, they wait a submit longer than needed.
	uint64_t nextSubmit() const { return mSubmits + 1 + (mBatchDraws ? 1 : 0); }
	uint64_t nextSerial() const { return mDrawSerial + 1 + (mBatchDraws ? 1 : 0); }

	bool batchDraw(const uint32_t *ib, uint32_t dwords, uint32_t task, uint32_t target);
	void flushBatch();
	// Dispatches put into the batch too (GL's fixIndexBuffer before nearly every draw of kitty's: each its own submit and wait on the compute
	// queue took 42 us of the host's thread). Their kernargs in a slot per batch entry, free again with the batch's fence; what they write
	// noted until the batch is waited for, so that the CPU (copyGuest) and the compute queue do not read or write it before.
	static constexpr uint32_t kDispatchArgs = 256;
	GfxBuffers mDispatchArgs {};
	struct RingWrite { uint32_t task; uint64_t va, len, submit; };   // submit: the batch's, which goes out as mSubmits + 1 (markUsed)
	static constexpr uint32_t kRingWrites = kBatchSlots * kBatchDraws;   // a range each of the batches that may be in flight
	RingWrite mRingWrites[kRingWrites] {};
	uint32_t mRingWriteCount { 0 };
	uint64_t mRingLo { 0 }, mRingHi { 0 };   // all of them within: most reads (copyGuest, per texture row) are not, and skip the list
	bool batchDispatch(const Jit &j, const uint8_t *args, uint32_t argBytes, const uint32_t groups[3], const uint32_t groupSize[3]);
	void noteRingWrite(uint32_t task, uint64_t va, uint64_t len);
	bool ringWritten(uint32_t task, uint64_t va, uint64_t len) const;
	uint32_t takeSlot();
	GfxBuffers mTimes {};   // rdna4_pvprofile's slots
	uint64_t mDmaFence[kDmaSlots] {};
	uint32_t mDmaSlot { 0 };
	bool rowsOnCard(uint64_t src, uint32_t srcPitch, uint64_t dst, uint32_t dstPitch, uint32_t rowLen, uint32_t rows);
	// IOSurfaces kept on the card: the displays' frames (the surfaces presented) drawn, cleared, sampled and presented in VRAM, not across
	// the bus in the guest's memory (each pass of WindowServer's read and wrote a 4K frame there, and a present copied it once more). The
	// guest's memory has what they hold only once they are written back, before the CPU reads or writes it (cardToMemory).
	struct CardSurface { OSObject *surface; IOMemoryDescriptor *memory; uint64_t base, bytes, handle, gpu, used; bool loaded; };
	static constexpr uint32_t kCardSurfaces = 8;
	CardSurface mCardSurface[kCardSurfaces] {};
	uint64_t mCardClock { 0 };
	uint32_t mCardLoads { 0 }, mCardBacks { 0 };   // for the draw stats
	CardSurface *cardSurface(const void *surface);
	void keepOnCard(void *surface);
	bool onCard(const Surface &s, uint64_t bytes, uint64_t &gpu);
	void cardToMemory(const void *surface);
	void dropCardSurface(CardSurface &c);
	void dropReleasedSurfaces();
	// A dword in host memory the card writes when everything before it in the ring is done, caches flushed (idleBarrier), and waits for.
	GfxBuffers mIdle {};
	uint32_t mIdleSeq { 0 };
	uint32_t idleBarrier(uint32_t *out);
	// Staging for draws and dispatches: host memory written by the CPU in place, taken in turn (poolTake). A target or texture staged in a
	// runtime buffer of its own cost an allocation, two SDMA copies and a free a draw, each with its page-table syncs.
	static constexpr uint64_t kPoolBytes = 96ull << 20;
	GfxBuffers mGfxPool {};
	struct { uint64_t handle, gpu, bytes; } mHeldCopy {};   // copyHeld's buffer on the card: kept for the boot, grown as needed
	uint64_t mPoolUsed { 0 };
	// The pool in kPoolChunks pieces taken in turn: a piece is used again once the submit that used it last is done (it was used from the
	// start again only when nothing was in flight, and with draws in batches that was seldom: the host drained the card each 24 MiB).
	static constexpr uint32_t kPoolChunks = 8;
	uint64_t mPoolChunkSubmit[kPoolChunks] {};
	uint32_t mUsedChunks { 0 };   // the pieces the draw being put together takes from (a bit each)
	bool poolTake(uint64_t bytes, uint64_t &gpu, uint8_t *&cpu);
	uint32_t mGfxHangLines { 0 };          // M4: draws whose IB did not finish, described so far
	uint32_t mBigCmdLines { 0 };           // ExecIndirect commands too large to decode, reported so far
	static constexpr uint32_t kFaulted = 16;
	uint32_t mFaulted[kFaulted] {}, mFaultedCount { 0 };   // kernels (runtime programs) whose dispatch did not finish: not run again
	void logHang(const char (*name)[64], const Draw &draw, const Bindings *bound, uint32_t count, uint64_t indexGpu, const uint64_t table[2],
	             const uint32_t *seq, uint32_t m);
	// WindowServer alone uses about 60 functions: with 32 entries a translation pushed out one still in use, and a draw then waited
	// for the helper again (seconds for the largest shaders).
	static constexpr uint32_t kJits = 256;
	Jit mJit[kJits] {};                  // M3: functions the helper translated, by hash (program 0: it could not); least recently used replaced
	uint32_t mJits { 0 };
	uint64_t mJitClock { 0 };
	uint32_t mRenderLines { 0 };          // M2: render-pass and texture lines so far (other processes render every frame)
	uint8_t mDrawLines[64] {};            // M4: draw lines per task id, so far (40 each; a new task starts again)
	uint8_t mListed[64] {};               // M4: command buffers listed command by command per task id (the first 2)
	// One FIFO command copied out of the ring for decoding. ExecIndirect lists every resource its command buffer uses: with 1 KiB, a command
	// buffer of more than about 32 textures (a window of as many images, System Settings' panes) did not fit, was skipped, and its stamp
	// still came: WindowServer took the window as drawn and showed it empty.
	uint8_t mWin[64 * 1024] {};

	// Display side. rdna4-pvgpu-disp: bit 0 = report the display online (fill the pipe's info, set the online event), bit 1 = ~60 Hz VBL events for pipes whose
	// guest enabled VBL; default 2, the self-test runs with 3. rdna4-pvgpu-width / -height set the mode (default 1920x1080).
	static constexpr uint32_t kDispOnline = 1, kDispVbl = 2;
	static constexpr uint64_t kVblPeriodNs = 16666667;
	struct Pipe {
		bool live { false };
		IOMemoryDescriptor *desc { nullptr };
		IOMemoryMap *map { nullptr };
		uint32_t page { 0 };
		uint32_t channel { 0 };             // the channel the pipe's DisplaySetupSharedState arrived on (0 = root FIFO): the pipe goes when it does
		uint32_t lastEnabled { 0 };
		uint32_t cursorPos { 0xffffffff };
		uint8_t cursorVisible { 0 };
		uint32_t cursorLines { 0 };
		uint64_t cursorAt { 0 }, cursorGap { 0 };   // when it last moved, and the time between its two moves before that
	};
	Pipe mPipe[pvstream::disp::kMaxPorts];
	uint64_t mDrawStatSince { 0 }, mDrawStatNs { 0 }, mDrawStatMaxNs { 0 };   // noteDraw: the draws of the last 5 s
	// GPU command submission pressure in the same reporting window. submitGfx runs on this host's
	// serialized work-loop path, so these counters need no separate lock.
	uint64_t mSubmitNs { 0 }, mSubmitMaxNs { 0 }, mSubmitCalls { 0 }, mSubmitSlow { 0 };
	uint64_t mSubmitBusyRetries { 0 }, mSubmitNotReadyMs { 0 };
	uint64_t mSubmitBusyWaitNs { 0 }, mSubmitNotReadyWaitNs { 0 };
	uint64_t mSubmitBusyWaitMaxNs { 0 }, mSubmitNotReadyWaitMaxNs { 0 };
	// WindowServer present-path latency: card path, CPU fallback, per-head fence and capacity pressure.
	uint64_t mPresentCardNs { 0 }, mPresentCardMaxNs { 0 }, mPresentCardCalls { 0 };
	uint64_t mPresentFallbackNs { 0 }, mPresentFallbackMaxNs { 0 }, mPresentFallbackCalls { 0 };
	uint64_t mPresentFenceWaitNs { 0 }, mPresentFenceWaitMaxNs { 0 }, mPresentFenceWaitCalls { 0 };
	uint64_t mPresentCapacityNs { 0 }, mPresentCapacityMaxNs { 0 }, mPresentCapacityCalls { 0 };
	uint64_t mPresentFromVram { 0 }, mPresentFromCard { 0 }, mPresentMapped { 0 }, mPresentMapNs { 0 };   // (the 10 s present line) where frames came from
	// Time spent inside rtSubmitGfxIb itself, separate from explicit retry delays.
	uint64_t mSubmitRuntimeNs { 0 }, mSubmitRuntimeMaxNs { 0 }, mSubmitRuntimeCalls { 0 };
	uint64_t mSubmitRuntimeOver250us { 0 }, mSubmitRuntimeOver1ms { 0 };
	// Fence waits are distinct from submit retries: they measure GPU completion back-pressure.
	uint64_t mFenceWaitNs { 0 }, mFenceWaitMaxNs { 0 }, mFenceWaitCalls { 0 }, mFenceWaitFailures { 0 };
	uint64_t mFenceBatchWaitNs { 0 }, mFenceOldestWaitNs { 0 };
	uint32_t mSubmitBusyMaxRetries { 0 }, mSubmitNotReadyMaxMs { 0 };
	uint32_t mSubmitBusyExhausted { 0 }, mSubmitNotReadyExhausted { 0 }, mSubmitFailed { 0 };
	// Time spent inside the 250 us host timer callback, which also services display events.
	uint64_t mTickNs { 0 }, mTickMaxNs { 0 }, mTickCalls { 0 }, mTickOver250us { 0 }, mTickOver1ms { 0 };
	uint64_t mTickPhaseNs[6] {}, mTickPhaseMaxNs[6] {};   // IRQ/late, guest FIFO, pipelines, channels+submit, display, finish
	uint64_t mTickSubphaseNs[7] {}, mTickSubphaseMaxNs[7] {};   // register poll, root map, FIFO poll, channels, batch flush, flip completion, display polling
	uint64_t mTickLastAt { 0 }, mTickGapNs { 0 }, mTickGapMaxNs { 0 }, mTickGapCalls { 0 };
	uint64_t mTickGapOver500us { 0 }, mTickGapOver1ms { 0 }, mTickGapOver2ms { 0 };
	// Deadline-based lateness excludes the callback's own runtime: it measures how late the scheduler starts the next work-loop action.
	uint64_t mTickDeadlineNs { 0 }, mTickLateNs { 0 }, mTickLateMaxNs { 0 }, mTickLateCalls { 0 };
	uint64_t mTickLateOver250us { 0 }, mTickLateOver1ms { 0 }, mTickLateOver2ms { 0 };
	uint64_t mPhaseNs[6] {};            // of those: textures in, target in and submit, the card, target out and the rest; the pipeline and
	                                     // its shaders, the target and the buffers
	uint64_t mMapNs { 0 };              // mapPages' share
	uint32_t mMapMisses { 0 };          // its mappings made anew
	uint64_t mMapPages { 0 }, mCopiedBytes { 0 }, mCopyNs { 0 };   // their pages; the copied textures' bytes and the time their rows took
	uint32_t mWaits { 0 }, mCodeIns { 0 }, mTranslations { 0 };   // and the waits for draws in flight, shader pairs copied in, helper requests
	uint32_t mPresents { 0 };            // frames presented meanwhile
	// Frame timing, per port: frames, frames later than one period after the one before (a frame missed), the time from the VBL to the
	// present (sum and most); and how long the stamps queued behind draws in flight waited (sum, most, count).
	// gaps: frames 1, 2, 3 and 4 to 8 VBLs after the one before; underflows: frames before which the head's HUBP had run out of data;
	// shown: vblanks after which the head showed another buffer (a port flipping its frames: each frame shown, none dropped, if as many)
	struct PortTiming { uint64_t last, vblNs, vblMaxNs; uint32_t frames, missed, gaps[4], underflows, shown; uint64_t vblAt, inUse; uint32_t vblHist[5]; };
	PortTiming mPortTiming[8] {};
	void timePresent(uint32_t port, PortTiming &t);
	uint64_t mLateNs { 0 }, mLateMaxNs { 0 };
	uint64_t mVblLateNs { 0 }, mVblLateMaxNs { 0 };   // how late the VBL events fired (the host's tick was busy)
	uint32_t mVbls { 0 }, mVblsLate { 0 };            // VBL events, those 2 ms or more late
	uint64_t mClocksAt { 0 };   // when the GFX clocks were last counted
	// The draws by their target: a surface on the card, one in the guest's memory, a Metal texture shared, managed or private; their
	// scissor rectangles' bytes.
	uint32_t mTargetDraws[5] {};
	uint32_t mHowDrawn[4] {}, mHoldFailed { 0 };   // draws into a held target, in place, staged, multisampled; holds refused
	struct CopiedTop { uint64_t at, bytes; uint32_t task, width, height, rowBytes, times; bool surface; };
	CopiedTop mCopiedTop[8] {};
	uint64_t mTargetBytes[5] {};
	uint32_t mLateDone { 0 };
	uint32_t mInPlace { 0 }, mCopied { 0 };   // textures read in place, and copied
	// Shadows: textures the card cannot read or write in place (rows not 128 bytes apart) at a pitch it can, in host memory, kept while
	// they hold what the guest has. Translucency samples the same window contents every frame, and WindowServer draws into a surface and
	// samples it right after: copying them anew each time was gigabytes a few seconds.
	struct Shadow {
		OSObject *surface { nullptr };   // held; else a guest texture of `task`
		uint32_t task { 0 };
		uint64_t at { 0 };               // the surface's base, or the texture's VA
		uint32_t rowBytes { 0 }, width { 0 }, height { 0 }, depth { 0 }, bpp { 0 }, pitch { 0 }, lockSeed { 0 }, unlockSeed { 0 };
		uint64_t imageBytes { 0 }, slice { 0 };   // the guest's slices apart, and the shadow's (the card's: rows aligned to 256 then)
		uint64_t handle { 0 }, gpu { 0 }, bytes { 0 }, when { 0 }, used { 0 };
		uint64_t serial { 0 };           // the last draw that read it (mDrawSerial)
		uint8_t *cpu { nullptr };
		bool valid { false };
		bool readOnly { false };         // of a texture shaders only read (type 3): held longer (kShadowAgeReadOnly)
		uint64_t print { 0 };            // a read-only texture's texturePrint when filled
		uint32_t dirty[4] {};            // drawn into since it was filled: x0, y0, x1, y1 in pixels (none while x1 <= x0); refreshShadow
	};
	// A frame's icons and glyphs alone are hundreds of small textures: with 32 shadows they pushed each other out, and each was copied
	// again. Large ones are kept within kShadowBudget.
	static constexpr uint32_t kShadows = 256;
	static constexpr uint64_t kShadowBudget = 256ull << 20, kShadowMax = 96ull << 20;   // the client has 1 GiB of VA for all
	uint64_t mShadowBytes { 0 };
	uint32_t mShadowsFreed { 0 }, mShadowsMade { 0 };   // for the draw stats
	uint32_t mStagedLines { 0 };                         // textures copied for one draw, described in this stats period
	static constexpr uint32_t kRecent = 64;              // the draws submitted last (two batches), logged when the card does not finish them
	char mRecent[kRecent][192] {};
	uint32_t mRecentAt { 0 };
	// Draws not run in this stats period, and the first one's reason and fragment function: what is missing on screen.
	uint32_t mNotRun { 0 };
	uint32_t mShaderLines { 0 };
	uint32_t mTexLines { 0 };            // textures and samplers refused, described in this stats period
	const char *mNotRunWhy { nullptr };
	char mNotRunName[64] {};
	// The same since the boot, by reason (debug.rdna4_pvnotrun): which missing piece costs the most draws.
	struct NotRunReason { const char *why; uint64_t count; char name[48]; };
	static constexpr uint32_t kNotRunReasons = 24;
	NotRunReason mNotRunCensus[kNotRunReasons] {};
	uint64_t mNotRunOther { 0 };   // reasons past the table's size
	void noteNotRun(const char *why, const char *name)
	{
		if (!mNotRun++) {
			mNotRunWhy = why;
			strlcpy(mNotRunName, name, sizeof(mNotRunName));
		}
		for (NotRunReason &r : mNotRunCensus) {
			if (r.why == why) {
				r.count++;
				return;
			}
			if (!r.why) {
				r.why = why;
				r.count = 1;
				strlcpy(r.name, name ? name : "", sizeof(r.name));
				return;
			}
		}
		mNotRunOther++;
	}
public:
	int notRunCensus(struct sysctl_req *req);
private:
	uint32_t mStale[4] {};                               // shadows filled again: dropped, too old, the surface locked since, rewritten
	uint64_t mDrawSerial { 0 };          // draws submitted
	bool shadowIdle(const Shadow &s) const;
	// What the draw being put together uses, noted again with the submit it went out with once it has: a copy the draw itself needed (a
	// shadow filled) goes out before it, and a batch is closed by it, so the draw can go out later than nextSubmit() said.
	static constexpr uint32_t kUsedMax = 64;
	bool mBuilding { false };
	bool mReadsBatched { false };   // the draw being put together samples a texture a draw before it in the open batch drew into
	uint64_t mBatchedReads { 0 };   // such draws since the boot (debug.rdna4_pvnotrun's last line)
	uint64_t mFractionalViewports { 0 };   // draws whose viewport is in fractions of a pixel (debug.rdna4_pvnotrun)
	Mapping *mUsedMaps[kUsedMax] {};
	Shadow *mUsedShadows[kUsedMax] {};
	uint32_t mUsedMapCount { 0 }, mUsedShadowCount { 0 }, mBuildSlot { ~0u };
	void noteUsed(Mapping *m);
	void markUsed(uint64_t submit, uint64_t serial);
	// Held, or read by a draw not submitted yet (being put together, or batched): its address is in that draw's tables already.
	bool shadowBusy(const Shadow &s) const { return isHeld(s) || (s.serial > mDrawSerial && s.serial != ~0ull); }
	void freeShadow(Shadow &s);
	static constexpr uint64_t kShadowAge = 250000000;   // ns
	// A read-only texture's shadow: what writes it are blits and the CPU before its first use (a desktop picture: 59 MB, read across the bus
	// each frame of Mission Control, 1.5 ms a draw, when sampled in place).
	static constexpr uint64_t kShadowAgeReadOnly = 5000000000ull;   // ns
	Shadow mShadows[kShadows];
	uint64_t mShadowClock { 0 };
	uint32_t mCopiesReused { 0 };
	struct ShadowKey {
		OSObject *surface;
		uint32_t task;
		uint64_t at;
		uint32_t rowBytes, width, height, depth, bpp;
		uint64_t imageBytes;
	};
	Shadow *findShadow(const ShadowKey &k);
	bool shadowCurrent(const Shadow &s) const;
	Shadow *makeShadow(const ShadowKey &k);
	bool fillShadow(Shadow &s, IOMemoryDescriptor *memory, bool written);
	bool fillShadowOnCard(Shadow &s, IOMemoryDescriptor *memory);
	bool refreshShadow(Shadow &s, IOMemoryDescriptor *memory);
	void drewInto(const OSObject *surface, uint32_t task, uint64_t at, const Draw &draw, uint32_t width, uint32_t height, uint32_t bpp);
	uint32_t mCardFills { 0 }, mCardFlushes { 0 };   // shadows on the card filled and written back by the card, for the draw stats
	bool shadowTexture(uint32_t task, uint32_t id, const TextureSource &src, uint32_t bpp, uint64_t &gpu, uint32_t &pitch);
	uint64_t texturePrint(uint32_t task, const TextureSource &src, uint32_t bpp);
	void dropShadows(const OSObject *surface, uint32_t task, uint64_t at, bool all = false);
	void clearShadows(const OSObject *surface, uint32_t task, uint64_t at, uint32_t tex, uint32_t pattern);
	void dropShadowRange(uint32_t task, uint64_t va, uint64_t bytes);
	// A colour target the card cannot write in place, drawn into its shadow from the first draw into it until something reads or writes its
	// memory otherwise (flushHeld: its drawn rows written back): the end of the command buffer, a blit, a dispatch, a draw sampling it or
	// drawing over its memory in place, a clear of its memory; its draws left in flight, instead of each draw copying its rows in and out
	// and waiting for the card. The colour block swaps BGRA8 as for a target in place. Up to kHelds at once: with one, WindowServer's
	// passes, which draw into several such targets in turn, wrote one back at each switch (some 450 a second while a translucent window was
	// dragged across the displays' edge, 2026-11-10), each after the card had drained.
	struct HeldTarget {
		bool active { false };
		uint32_t task { 0 }, target { 0 };
		Shadow *shadow { nullptr };
		IOMemoryDescriptor *memory { nullptr };   // a surface's, held and prepared while active
		uint32_t top { 0 }, bottom { 0 };         // the rows drawn
		uint64_t used { 0 };                      // mHeldClock when last held for a draw: the least recently used one goes first
	};
	static constexpr uint32_t kHelds = 8;
	HeldTarget mHelds[kHelds] {};
	HeldTarget *mHeld { nullptr };                // the one holdTarget or clearHeld held last: the current draw's target
	uint64_t mHeldClock { 0 };
	bool isHeld(const Shadow &s) const
	{
		for (const HeldTarget &h : mHelds)
			if (h.active && h.shadow == &s)
				return true;

		return false;
	}
	HeldTarget *heldFor(uint32_t task, uint32_t target);
	HeldTarget &heldSlot();
	void flushHeld(HeldTarget &h);
	void flushHeldIn(const OSObject *surface, uint32_t task, uint64_t at, uint64_t bytes, const HeldTarget *except = nullptr);
	bool copyHeld(const HeldTarget &h, uint32_t width, uint32_t height, uint32_t bpp, uint64_t &gpu, uint32_t &pitch);
	bool clearHeld(uint32_t task, uint32_t tex, uint64_t va, uint32_t width, uint32_t height, uint32_t bpr, uint32_t format, bool swap, const uint64_t rgba[4]);
	bool holdTarget(uint32_t task, uint32_t target, uint64_t va, const Surface &surface, uint32_t width, uint32_t height, uint32_t bpr,
	                uint32_t tp);
public:
	void flushHeld();
private:
	// A render pipeline as its draws need it: its functions with their names, its blend state and vertex descriptor. Kept by the pipeline's
	// and its functions' resource records (an id used again comes with a record of its own): each draw read the descriptor and both
	// metallibs' headers from the guest and searched them, a third of a draw's time.
	struct PipelineInfo {
		uint32_t task { 0 }, pipeline { 0 }, rec[3] {}, fnRec[3][3] {};
		uint64_t pd[8] {};
		uint32_t fn[3] {}, blend[8][10] {}, attributes[RDNA4_MTLC_MAX_ATTRIBUTES][4] {}, skipped[RDNA4_MTLC_MAX_ATTRIBUTES] {};
		bool valid { false }, attributesKnown { false }, named[3] {};
		char name[3][64] {};
		uint8_t hash[3][32] {};
		uint64_t lib[3] {}, used { 0 };
		uint64_t gen { 0 };   // the task's page table (mPtGen) when its functions were last looked for
	};
	static constexpr uint32_t kPipelines = 256;   // also those scanPipelines reads ahead for the other clients
	PipelineInfo mPipelines[kPipelines];
	uint64_t mPipelineClock { 0 };
	const PipelineInfo &pipelineInfo(uint32_t task, uint32_t pipeline);
	uint32_t mDrawStatCount { 0 };
	uint32_t mDisp { kDispVbl };
	pvstream::disp::Info mDispInfo;
	uint32_t mDispBits { 0 };           // INTR_STATUS_DISP bits asserted: level-triggered, dropped once the guest took the pending event
	uint64_t mNextVblNs { 0 };
	// A port flipping its frames: its VBL event when its head's vblank starts, not on the shared tick. Running free, the tick had any
	// phase against the heads' vblanks (and drifted: 60.000 Hz against 59.997 and 60.001), and frames copied close to a vblank were shown
	// one or two vblanks later in turn.
	uint64_t mPortVblNs[8] {};
	uint64_t mPortPeriodNs[8] {};        // measured per-head period, sampled independently of VBL event deadlines
	uint32_t mPortLastLine[8] {}, mPortLineCount[8] {};
	uint64_t mPortLastWrapNs[8] {};
	bool mPortSawWrap[8] {};
	uint64_t mVblSoonest { 0 };          // the earliest VBL event due, shared or a port's
	bool vblDue(uint32_t port, uint64_t now, bool tick);
	uint64_t mLastDispIrqNs { 0 };
	uint32_t mVblFrames { 0 };          // VBL events set (frames due while some pipe had VBL enabled)
	uint32_t mOnlineEvents { 0 }, mOnlineAcks { 0 };
	uint32_t mTransactions { 0 }, mCursorCmds { 0 }, mFlushes { 0 };
	uint32_t mDispCmdLines { 0 };
	uint32_t mRareCmdLines { 0 };
	uint32_t mKickPrev { 0 };

	// Guest-supplied sizes are validated before anything is mapped: at most kMaxChannels channels, rings of at most kMaxRingPages pages.
	static constexpr uint32_t kMaxChannels = 16;
	static constexpr uint32_t kMaxRingPages = 256;
	static constexpr uint32_t kRecordOffset = 0x400, kRecordBytes = 20;   // channel n's state record: root page + 0x400 + (n - 1) * 20
	struct Channel {
		bool live { false };
		bool display { false };            // a display pipe's: its commands came in (presents, cursor; consume)
		uint32_t kind { 0 };               // the record's u16 at +0xc: the channel's stamp index
		uint32_t ringBytes { 0 };
		IOMemoryDescriptor *desc { nullptr };
		IOMemoryMap *map { nullptr };
	};
	Channel mCh[kMaxChannels + 1];
	IOMemoryDescriptor *mRootDesc { nullptr };
	IOMemoryMap *mRootMap { nullptr };
	uint32_t mRootPfn { 0 };
	uint32_t mPendingDefine { 0 };      // channels defined before the root page was announced
	uint32_t mChannelPolls { 0 };

	// self-test state machine (level 2)
	enum Step { kStepIdle, kStepWaitFifo, kStepWaitHostIrq, kStepWaitInterrupt, kStepDisplay, kStepTeardown, kStepDone } mStep { kStepIdle };
	uint32_t mDispPhase { 0 };
	uint64_t mDispT0 { 0 };
	uint32_t mTestVbls { 0 };
	uint32_t mTestSawBit { 0 };
	uint32_t mTestExpectTransactions { 0 };
	uint64_t mStepDeadline { 0 };
	bool mTestOk { true };
	IOBufferMemoryDescriptor *mTestFifo { nullptr };
	IOBufferMemoryDescriptor *mTestReply { nullptr };
	IOBufferMemoryDescriptor *mTestShared { nullptr };  // the display shared state page of the self-test's DisplaySetupSharedState on the root FIFO
	IOBufferMemoryDescriptor *mTestShared2 { nullptr }; // ... and of the one on the child channel
	IOBufferMemoryDescriptor *mTestRoot { nullptr };    // the root page (channel state records)
	IOBufferMemoryDescriptor *mTestChan { nullptr };    // a child channel's page list (page 0) and ring (pages 1..2)
	IOMemoryMap *mTestBar { nullptr };
	uint64_t mTestExpect { 0 };
	IOWorkLoop *mTestLoop { nullptr };
	IOInterruptEventSource *mTestSource { nullptr };
	OSObject *mTestOwner { nullptr };   // IOEventSource does not retain its owner
public:
	volatile uint32_t mTestIrqSeen { 0 };
	void testCheck(bool ok, const char *what);
};

OSDefineMetaClassAndStructors(RDNA4PvHost, OSObject)

namespace {
RDNA4PvHost *gHost { nullptr };
RDNA4PvHost *gDisplayHost { nullptr };   // our own accelerator's (RDNA4PvHost::display): no guest

// Frames the native device keeps in VRAM (pvPresentSource): surface sid presented from the client's buffer, mapped into the host's GPU
// address space when it is first presented (on the host's thread), the mapping dropped there too once the source is (dead).
struct PresentSource { uint32_t sid; const void *client; uint64_t clientHandle, handle, gpu, bytes, mc; bool dead; uint32_t seed; bool app; };   // mc: its VRAM (rdna4-presentasync)
// (app: an app's own drawable in its VRAM (pvShareSource), which WindowServer reads from there (pvMapSource) while the surface's seed is `seed`)
// (32 were too few for three 3840x2160 displays: WindowServer's frames past them were refused, written back from VRAM and copied from
// host memory, 2.4 to 3.9 ms a frame and not 0.6: which surfaces got a place differed from boot to boot, 2026-11-29)
// (256 were too few too once apps shared their drawables (pvShareSource, the native device's appHeld): a Chromium app's window surfaces,
// each kept 5 s, filled them, and a game's drawables were refused beside it: each frame written back from VRAM and composed from host
// memory, presented late, the game waiting for drawables about 50 ms every few frames, 2026-12-04)
constexpr uint32_t kPresentSources = 2048;
constexpr uint32_t kSourceBuckets  = 4096;
constexpr uint32_t kScanoutSidsMax = 256;   // (debug.rdna4_pvscanoutsids: those displays show, a few; its buffer on the kernel stack)
PresentSource gSources[kPresentSources];
int16_t gSourceBuckets[kSourceBuckets];
int16_t gSourceHashPrev[kPresentSources];
int16_t gSourceHashNext[kPresentSources];
int16_t gSourceListPrev[kPresentSources];
int16_t gSourceListNext[kPresentSources];
int16_t gSourceActiveHead { -1 };
int16_t gSourceDeadHead   { -1 };
int16_t gSourceFreeHead   { -1 };
bool    gSourcesReady     { false };
IOLock *gSourceLock { IOLockAlloc() };

uint32_t sourceBucket(uint32_t sid) {
	return ((sid * 0x9e3779b1u) >> 20) & (kSourceBuckets - 1);
}

void ensureSourcesInitLocked() {
	if (gSourcesReady)
		return;
	for (uint32_t b = 0; b < kSourceBuckets; b++)
		gSourceBuckets[b] = -1;
	for (uint32_t i = 0; i < kPresentSources; i++) {
		gSourceHashPrev[i] = gSourceHashNext[i] = -1;
		gSourceListPrev[i] = -1;
		gSourceListNext[i] = (i + 1 < kPresentSources) ? static_cast<int16_t>(i + 1) : -1;
	}
	gSourceActiveHead = -1;
	gSourceDeadHead = -1;
	gSourceFreeHead = 0;
	gSourcesReady = true;
}

void sourceInsertActiveLocked(int16_t idx) {
	const uint32_t b = sourceBucket(gSources[idx].sid);
	const int16_t bh = gSourceBuckets[b];
	gSourceHashPrev[idx] = -1;
	gSourceHashNext[idx] = bh;
	if (bh >= 0)
		gSourceHashPrev[bh] = idx;
	gSourceBuckets[b] = idx;

	gSourceListPrev[idx] = -1;
	gSourceListNext[idx] = gSourceActiveHead;
	if (gSourceActiveHead >= 0)
		gSourceListPrev[gSourceActiveHead] = idx;
	gSourceActiveHead = idx;
}

void retireSourceLocked(int16_t idx) {
	PresentSource &p = gSources[idx];
	if (p.dead || !p.sid)
		return;
	const uint32_t b = sourceBucket(p.sid);
	const int16_t hp = gSourceHashPrev[idx], hn = gSourceHashNext[idx];
	if (hp >= 0)
		gSourceHashNext[hp] = hn;
	else
		gSourceBuckets[b] = hn;
	if (hn >= 0)
		gSourceHashPrev[hn] = hp;
	gSourceHashPrev[idx] = gSourceHashNext[idx] = -1;

	const int16_t lp = gSourceListPrev[idx], ln = gSourceListNext[idx];
	if (lp >= 0)
		gSourceListNext[lp] = ln;
	else
		gSourceActiveHead = ln;
	if (ln >= 0)
		gSourceListPrev[ln] = lp;
	gSourceListPrev[idx] = -1;

	if (p.handle) {
		p.dead = true;
		gSourceListNext[idx] = gSourceDeadHead;
		gSourceDeadHead = idx;
	} else {
		p = {};
		gSourceListNext[idx] = gSourceFreeHead;
		gSourceFreeHead = idx;
	}
}

int16_t allocSourceLocked(const PresentSource &src) {
	const int16_t idx = gSourceFreeHead;
	if (idx < 0)
		return -1;
	gSourceFreeHead = gSourceListNext[idx];
	gSourceListNext[idx] = -1;
	gSources[idx] = src;
	sourceInsertActiveLocked(idx);
	return idx;
}
void hostTick(OSObject *owner, IOTimerEventSource *) {
	if (auto *h = OSDynamicCast(RDNA4PvHost, owner))
		h->tick();
}
uint64_t nowNs() {
	uint64_t abs = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(abs, &ns);
	return ns;
}
uint64_t nowMs() { return nowNs() / 1000000ull; }
} // namespace

// debug.rdna4_pvtex: the texture debug.rdna4_pvtexid names ((task << 16) | resource id) as the guest has it, level 0, slice 0:
// {u32 width, u32 height, u32 Metal pixel format, u32 bytes a pixel, u32 heap record[3], u32 descriptor[29]}, then its rows. To look at
// what a draw sampled or drew into.
static int gTexId;

SYSCTL_INT(_debug, OID_AUTO, rdna4_pvtexid, CTLFLAG_RW | CTLFLAG_LOCKED, &gTexId, 0,
	   "AMDRadeonRDNA4: the texture debug.rdna4_pvtex reads, (task << 16) | resource");

static int texSysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (!rdna4Root())
		return EPERM;

	if (!gHost)
		return ENOENT;

	return gHost->dumpTexture(static_cast<uint32_t>(gTexId) >> 16, gTexId & 0xffff, req);
}

SYSCTL_PROC(_debug, OID_AUTO, rdna4_pvtex, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, texSysctl, "S",
	    "AMDRadeonRDNA4: a guest texture's pixels");

// debug.rdna4_pvframe: the next frame presented on port debug.rdna4_pvframeport as WindowServer composed it, at half size (every
// other pixel; the port + 256: at full size, to look at single pixels: text): {u32 width, u32 height}, then BGRA rows. The scanout
// (rdna4_pvshot) changes while it is read; this is copied by the card with the frame.
static int gFramePort;

SYSCTL_INT(_debug, OID_AUTO, rdna4_pvframeport, CTLFLAG_RW | CTLFLAG_LOCKED, &gFramePort, 0,
	   "AMDRadeonRDNA4: the port debug.rdna4_pvframe reads");

// rdna4-presentasync (boot-arg), debug.rdna4_presentasync (root, from the next present on): the presents' copies on SDMA1 and their scaling on a
// compute queue, not in the gfx ring (-1 until the boot-arg was read). The SDMA1 queue itself is there only with the boot-arg (stageSdma).
static int gPresentAsync = -1;

SYSCTL_INT(_debug, OID_AUTO, rdna4_presentasync, CTLFLAG_RW | CTLFLAG_LOCKED, &gPresentAsync, 0,
	   "AMDRadeonRDNA4: 1: the presents' copies and scaling off the gfx ring (rdna4-presentasync), 0: in it");

static int frameSysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (!rdna4Root())
		return EPERM;

	RDNA4PvHost *h = gHost ? gHost : gDisplayHost;

	return h ? h->grabFrame(static_cast<uint32_t>(gFramePort), req) : ENOENT;
}

SYSCTL_PROC(_debug, OID_AUTO, rdna4_pvframe, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, frameSysctl, "S",
	    "AMDRadeonRDNA4: the next presented frame at half size");

// debug.rdna4_pvscanoutsids: the IOSurface IDs of the present sources (pvPresentSource) a display has shown from VRAM, u32 each. The native
// device writes the others' pixels into their memory after each command buffer (a screenshot's surface, read by another process at once).
// Not root only: WindowServer reads it.
static int scanoutSidsSysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t sids[kScanoutSidsMax], n = 0;

	IOLockLock(gSourceLock);
	ensureSourcesInitLocked();
	for (int16_t idx = gSourceActiveHead; idx >= 0 && n < kScanoutSidsMax; idx = gSourceListNext[idx]) {
		const PresentSource &p = gSources[idx];
		if (p.sid && p.handle && !p.dead)
			sids[n++] = p.sid;
	}
	IOLockUnlock(gSourceLock);

	return SYSCTL_OUT(req, sids, n * sizeof(uint32_t));
}

SYSCTL_PROC(_debug, OID_AUTO, rdna4_pvscanoutsids, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, scanoutSidsSysctl, "S",
	    "AMDRadeonRDNA4: the surfaces displays show from the native device's VRAM");

// Once: by the nub's publish and by the display host (startDisplay), whichever comes first.
static void registerFrameSysctls()
{
	static bool done;

	if (__atomic_exchange_n(&done, true, __ATOMIC_ACQ_REL))
		return;

	sysctl_register_oid(&sysctl__debug_rdna4_pvframeport);
	sysctl_register_oid(&sysctl__debug_rdna4_presentasync);
	sysctl_register_oid(&sysctl__debug_rdna4_pvframe);
	sysctl_register_oid(&sysctl__debug_rdna4_pvscanoutsids);
	sysctl_register_oid(&sysctl__debug_rdna4_presentwait);
}

// debug.rdna4_pvnotrun: the draws the host could not run since the boot, by reason, the most first: "count reason (first function)".
static int notRunSysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return gHost ? gHost->notRunCensus(req) : ENOENT;
}

SYSCTL_PROC(_debug, OID_AUTO, rdna4_pvnotrun, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, notRunSysctl, "A",
	    "AMDRadeonRDNA4: the draws not run since the boot, by reason");

int RDNA4PvHost::notRunCensus(struct sysctl_req *req)
{
	// A copy, sorted: the host thread keeps counting meanwhile (ponytail: the copy can be a count behind).
	NotRunReason sorted[kNotRunReasons];
	memcpy(sorted, mNotRunCensus, sizeof(sorted));
	for (uint32_t i = 1; i < kNotRunReasons; i++)
		for (uint32_t j = i; j > 0 && sorted[j].count > sorted[j - 1].count; j--) {
			const NotRunReason t = sorted[j];
			sorted[j] = sorted[j - 1];
			sorted[j - 1] = t;
		}
	static char text[4096];
	size_t at = 0;
	for (const NotRunReason &r : sorted)
		if (r.why && at < sizeof(text) - 1)
			at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "%llu %s (first \"%s\")\n", r.count, r.why, r.name));
	if (mNotRunOther && at < sizeof(text) - 1)
		at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "%llu other reasons\n", mNotRunOther));
	if (mFractionalViewports && at < sizeof(text) - 1)
		at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "(%llu draws run with a viewport in fractions of a pixel)\n",
		                                   static_cast<unsigned long long>(mFractionalViewports)));
	if (mBatchedReads && at < sizeof(text) - 1)   // run, not refused: how often a draw waited for the batch's draws before it
		at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, "(%llu draws run after a barrier: a texture drawn earlier in their batch)\n",
		                                   static_cast<unsigned long long>(mBatchedReads)));
	if (at >= sizeof(text))
		at = sizeof(text) - 1;
	return SYSCTL_OUT(req, text, at + 1);
}


RDNA4PvHost *RDNA4PvHost::start(RDNA4PvNub *nub, uint32_t level) {
	auto *h = OSTypeAlloc(RDNA4PvHost);
	if (!h || !h->init()) {
		OSSafeReleaseNULL(h);
		return nullptr;
	}
	h->mNub = nub;
	h->mLevel = level;
	translatorInit();
	uint32_t disp = 0;
	if (Trial::option("rdna4-pvgpu-disp", disp))
		h->mDisp = disp & 3;
	if (level >= 2)
		h->mDisp = 3;   // the self-test plays the guest's side of the display events
	if (PvScanout::enabled())
		h->mDisp = kDispOnline | kDispVbl;   // the heads are the displays: they are there, and WindowServer paces on their VBL
	uint32_t w = 0, ht = 0;
	(void)Trial::option("rdna4-pvgpu-width", w);
	(void)Trial::option("rdna4-pvgpu-height", ht);
	if (w || ht) {
		if (w >= 64 && w <= 8192 && ht >= 64 && ht <= 8192) {
			h->mDispInfo.width = h->mDispInfo.modes[0].width = static_cast<uint16_t>(w);
			h->mDispInfo.height = h->mDispInfo.modes[0].height = static_cast<uint16_t>(ht);
		} else {
			pvlog("host: rdna4-pvgpu-width/-height %u x %u ignored (64..8192 each)", w, ht);
		}
	}
	pvlog("host: display side: online event %s, VBL events %s, mode %ux%u", h->mDisp & kDispOnline ? "on" : "off", h->mDisp & kDispVbl ? "on" : "off",
	      h->mDispInfo.modes[0].width, h->mDispInfo.modes[0].height);
	if (!h->startTicks(500)) {   // first tick after the nub had time to register and match
		h->release();
		return nullptr;
	}
	if (gCompute)
		gCompute->setSleepHook(sleepHook, h);

	// The card has no wake path unless rdna4-pm (docs/power-gfx.md: a sleep left both displays dark until a restart), and macOS sleeps
	// after a minute idle here: while the heads are the displays, system idle sleep is held off. Display sleep goes on as before.
	IOPMrootDomain *root = IOService::getPMRootDomain();

	if (PvScanout::enabled() && !RDNA4Compute::requestedPowerManagement() && root) {
		h->mNoSleep = root->createPMAssertion(kIOPMDriverAssertionPreventSystemIdleSleepBit, kIOPMDriverAssertionLevelOn, nub,
		                                      "AMDRadeonRDNA4: the card has no wake path yet");
		pvlog("host: system sleep held off (assertion %llu): the card has no wake path without rdna4-pm", h->mNoSleep);
	}

	return h;
}

// The host's work loop and its tick, the first after `ms`.
bool RDNA4PvHost::startTicks(uint32_t ms) {
	mLoop = IOWorkLoop::workLoop();
	mTimer = mLoop ? IOTimerEventSource::timerEventSource(this, hostTick) : nullptr;
	if (!mTimer || mLoop->addEventSource(mTimer) != kIOReturnSuccess) {
		pvlog("host: no work loop / timer");
		OSSafeReleaseNULL(mTimer);
		OSSafeReleaseNULL(mLoop);
		return false;
	}
	mTimer->setTimeoutMS(ms);
	mTickDeadlineNs = nowNs() + static_cast<uint64_t>(ms) * 1000000ull;
	return true;
}

RDNA4PvHost *RDNA4PvHost::startDisplay() {
	auto *h = OSTypeAlloc(RDNA4PvHost);
	if (!h || !h->init()) {
		OSSafeReleaseNULL(h);
		return nullptr;
	}
	if (!h->startTicks(1)) {   // the first tick opens the runtime
		h->release();
		return nullptr;
	}
	if (gCompute)
		gCompute->setSleepHook(sleepHook, h);   // ponytail: the one hook; our pipes run without the paravirtual host
	registerFrameSysctls();
	pvlog("host: display host made for our accelerator's display pipes");
	return h;
}

// The display host's tick: the runtime opened (here, on the tick's shallow stack, as tick() does), the frames whose copies are done
// flipped to; again soon while one is queued.
void RDNA4PvHost::displayTick() {
	if (gCompute && !mRtOpen)
		(void)openRuntime();
	flipDone();
	for (const ScanoutMap &sm : mScanout)
		if (sm.queued) {
			mTimer->setTimeoutUS(250);
			break;
		}
}

bool RDNA4PvHost::display(uint32_t port, uint32_t sid) {
	bool ok = false;

	if (!gDisplayHost)   // (made on the display machine's one pipe work loop: no race)
		gDisplayHost = startDisplay();

	if (!gDisplayHost)
		return PvScanout::present(port, sid, 0);

	gDisplayHost->mLoop->runAction(presentAction, gDisplayHost, &port, &sid, &ok);
	return ok;
}

IOReturn RDNA4PvHost::presentAction(OSObject *owner, void *port, void *sid, void *ok, void *) {
	auto *h = static_cast<RDNA4PvHost *>(owner);
	const uint32_t p = *static_cast<uint32_t *>(port);

	const uint64_t from = nowNs();
	*static_cast<bool *>(ok) = h->presentFrame(p, *static_cast<uint32_t *>(sid), 0);
	const uint64_t copied = nowNs();

	// The copy in the gfx ring is not waited for (debug.rdna4_presentwait=1: it is): WindowServer's next draws into the surface come after
	// it on the same ring. Waited for here, each transaction held the pipe's work loop about 4 ms, and with Mixxx playing WindowServer
	// composed a display 45 times a second in some runs (2026-12-01). The flip follows the copy's fence (flipDone, on the host's tick).
	// rdna4-presentasync's copy on SDMA1 or scaling on a compute queue is not in the ring's order: done before the transaction is.
	if (p < kScanoutPorts && (h->mScanout[p].copySeq || h->mScanout[p].scaleFence))
		h->waitCopy(h->mScanout[p]);
	else if (gPresentWait && p < kScanoutPorts && h->mScanout[p].fence)
		h->waitFor(h->mScanout[p].fence);

	// (diagnostic, typing felt slow on our accelerator) per port: presents, the time in presentFrame and in the copy's wait, a line every 10 s
	static uint64_t windowAt;
	static struct { uint64_t count, frameNs, waitNs, worst, last; uint32_t gap[4], early; } stat[kScanoutPorts];
	const uint64_t now = nowNs();
	if (p < kScanoutPorts) {
		// the time since the port's present before, in the head's frames: under 3/4, about one, up to 7/4, more (a frame shown
		// twice or longer); and presents whose flip is asked for while the frame before was asked for but not yet shown (it never is)
		// (the display host measures no period, vblDue is the guest's: the head's mode says it)
		const uint32_t milliHz = h->mPortPeriodNs[p] ? 0 : PvScanout::refreshMilliHz(p);
		const uint64_t period = h->mPortPeriodNs[p] ? h->mPortPeriodNs[p] : milliHz ? 1000000000000ull / milliHz : 16666667;
		const uint64_t gap = stat[p].last ? from - stat[p].last : period;
		uint64_t requested = 0, inUse = 0;

		stat[p].gap[gap * 4 < period * 3 ? 0 : gap * 4 < period * 5 ? 1 : gap * 4 < period * 7 ? 2 : 3]++;
		stat[p].last = from;

		// (its copy done: a frame that waits in its buffer for the one before to be shown, flipDone)
		if (h->mScanout[p].flips && gCompute->rtScanoutShown(h->mScanout[p].hubp, requested, inUse) && requested != inUse)
			stat[p].early++;

		stat[p].count++;
		stat[p].frameNs += copied - from;
		stat[p].waitNs += now - copied;
		stat[p].worst = now - from > stat[p].worst ? now - from : stat[p].worst;
	}
	if (now - windowAt >= 10000000000ull) {
		for (uint32_t i = 0; windowAt && i < kScanoutPorts; i++)
			if (stat[i].count)
				pvlog("host: present: port %u: %llu in %llu s, %llu us building the copy and %llu us waiting for it on average, the longest %llu us; "
				      "after under 3/4, about 1, up to 7/4 and more frames: %u/%u/%u/%u; %u waited for the one before, %u replaced unseen",
				      i, stat[i].count, (now - windowAt) / 1000000000ull, stat[i].frameNs / stat[i].count / 1000,
				      stat[i].waitNs / stat[i].count / 1000, stat[i].worst / 1000, stat[i].gap[0], stat[i].gap[1], stat[i].gap[2],
				      stat[i].gap[3], stat[i].early, h->mScanout[i].replaced);
		if (windowAt && (h->mPresentFromVram || h->mPresentFromCard || h->mPresentMapped))
			pvlog("host: present: frames from VRAM %llu, on the card %llu, mapped from memory %llu (%llu us each); the frame before's copy waited "
			      "for %llu us, room for it %llu us on average; %llu ring submits, %llu us each (busy %llu ms, not ready %llu ms in all)",
			      h->mPresentFromVram, h->mPresentFromCard, h->mPresentMapped, h->mPresentMapped ? h->mPresentMapNs / h->mPresentMapped / 1000 : 0,
			      h->mPresentFenceWaitCalls ? h->mPresentFenceWaitNs / h->mPresentFenceWaitCalls / 1000 : 0,
			      h->mPresentCapacityCalls ? h->mPresentCapacityNs / h->mPresentCapacityCalls / 1000 : 0, h->mSubmitCalls,
			      h->mSubmitCalls ? h->mSubmitNs / h->mSubmitCalls / 1000 : 0, h->mSubmitBusyWaitNs / 1000000, h->mSubmitNotReadyWaitNs / 1000000);
		h->mSubmitCalls = h->mSubmitNs = h->mSubmitBusyWaitNs = h->mSubmitNotReadyWaitNs = 0;

		h->mPresentFromVram = h->mPresentFromCard = h->mPresentMapped = h->mPresentMapNs = 0;
		h->mPresentFenceWaitNs = h->mPresentFenceWaitCalls = h->mPresentCapacityNs = h->mPresentCapacityCalls = 0;
		for (uint32_t i = 0; i < kScanoutPorts; i++)
			h->mScanout[i].replaced = 0;

		windowAt = now;
		memset(stat, 0, sizeof(stat));
	}

	h->flipDone();   // shown at the next vblank
	h->mTimer->setTimeoutUS(250);   // the runtime opened
	return kIOReturnSuccess;
}

void RDNA4PvHost::sleepHook(void *ctx) {
	auto *h = static_cast<RDNA4PvHost *>(ctx);
	if (h && h->mLoop)
		h->mLoop->runAction(forgetAction, h);   // on the host's work loop: never beside a tick
}

IOReturn RDNA4PvHost::forgetAction(OSObject *owner, void *, void *, void *, void *) {
	static_cast<RDNA4PvHost *>(owner)->forgetRuntime();
	return kIOReturnSuccess;
}

void RDNA4PvHost::forgetRuntime() {
	IOLockLock(gSourceLock);   // the present sources' mappings go with the runtime: made again when presented
	ensureSourcesInitLocked();
	for (int16_t idx = gSourceActiveHead; idx >= 0; idx = gSourceListNext[idx])
		gSources[idx].handle = gSources[idx].gpu = gSources[idx].mc = 0;
	while (gSourceDeadHead >= 0) {
		const int16_t idx = gSourceDeadHead;
		gSourceDeadHead = gSourceListNext[idx];
		gSources[idx] = {};
		gSourceListNext[idx] = gSourceFreeHead;
		gSourceFreeHead = idx;
	}
	IOLockUnlock(gSourceLock);
	// VRAM does not survive the sleep: what lives only on the card (held targets, kept surfaces) is written back to the guest
	// first, while the card still takes submissions, so the guest's copies are current after the wake.
	const uint32_t backs = mCardBacks, flushes = mCardFlushes;

	if (mRtOpen) {
		flushHeld();
		for (CardSurface &c : mCardSurface)
			if (c.surface && c.loaded)
				cardToMemory(c.surface);
		waitDraws();
		completeLate();
	}
	// What is still in flight (a failed wait above) is not waited for: the guest is told what it waits for (its stamps), and
	// the waits in the drops below return at once. The fences start again with the ring the wake's bring-up makes anew.
	for (uint32_t i = 0; i < mLateCount; i++)
		completeStamp(mLate[i].index, mLate[i].value);
	mLateCount = 0;
	mBatchDraws = mBatchDwords = 0;
	mPending = mFlightAt = 0;
	memset(mFlight, 0, sizeof(mFlight));
	mSubmits = mLastFence = 0;
	memset(mSubmitFence, 0, sizeof(mSubmitFence));
	memset(mSlotSubmit, 0, sizeof(mSlotSubmit));
	memset(mPoolChunkSubmit, 0, sizeof(mPoolChunkSubmit));
	mSlot = mBatchSlot = mDmaSlot = 0;
	mRingWriteCount = 0;
	mPoolUsed = 0;
	mUsedMapCount = mUsedShadowCount = 0;
	for (HeldTarget &h : mHelds)   // written back above; their shadows go below
		h = HeldTarget {};
	mHeld = nullptr;

	for (Mapping &m : mMap)
		dropMapping(m);
	for (Shadow &s : mShadows)
		freeShadow(s);
	for (CardSurface &c : mCardSurface)
		dropCardSurface(c);
	for (ScanoutMap &sm : mScanout)
		dropScanout(sm);
	for (StencilBuf &b : mStencil) {
		if (b.handle)
			gCompute->rtFree(this, b.handle);
		b = StencilBuf {};
	}
	for (MsaaSurface &m : mMsaa) {
		if (m.handle)
			gCompute->rtFree(this, m.handle);
		m = MsaaSurface {};
	}
	GfxBuffers *const buffers[] = {&mGfxCode, &mGfxRings, &mGfxMisc, &mGfxIb, &mGfxSpare, &mPresentIb, &mFillCode, &mDmaIb,
	                               &mBatchIb, &mDispatchArgs, &mTimes, &mIdle, &mGfxPool};
	for (GfxBuffers *g : buffers) {
		if (g->handle)
			gCompute->rtFree(this, g->handle);
		*g = GfxBuffers {};
	}
	if (mHeldCopy.handle)
		gCompute->rtFree(this, mHeldCopy.handle);
	mHeldCopy = {};
	if (mGrab.handle)
		gCompute->rtFree(this, mGrab.handle);
	mGrab = FrameGrab {};
	if (mScale.code)
		gCompute->rtUnload(this, mScale.code);
	if (mScale.argsHandle)
		gCompute->rtFree(this, mScale.argsHandle);
	mScale = ScaleKernel {};
	for (CodeSlot &c : mCode)   // the shader pairs placed in mGfxCode, which is gone
		c.valid = false;
	uint32_t programs = 0;
	for (uint32_t i = 0; i < mJits; i++) {   // the kernels loaded into the runtime: translated and loaded again on use
		Jit &j = mJit[i];
		if (!j.program)
			continue;
		gCompute->rtUnload(this, j.program);
		programs++;
		if (j.gfx)
			IOFree(j.gfx, j.gfxLen);
		j = Jit {};
	}
	gCompute->rtRelease(this);   // what is left of ours, and the client itself: rtOpen makes a new one after the wake
	mRtOpen = false;
	mRtAway = true;
	mRtAwayGen = gCompute->rtGeneration;
	pvstat("host: system sleep: %u kept surface(s) and %u held target(s) written back, everything of the runtime given back "
	      "(%u kernels to load again); made again on use after the wake", mCardBacks - backs, mCardFlushes - flushes, programs);
}

bool RDNA4PvHost::openRuntime() {
	if (mRtOpen)
		return true;
	if (mRtAway && gCompute->rtGeneration == mRtAwayGen)   // the sleep's runtime: a client opened now would be lost at the wake
		return false;
	mRtAway = false;
	gCompute->rtPreferCpuTables(this);
	gCompute->rtFreesWhenIdle(this);
	mRtOpen = gCompute->rtOpen(this) == kIOReturnSuccess;   // ponytail: closed only at a sleep, the host lives as long as the boot
	return mRtOpen;
}

void RDNA4PvHost::dropIrqBits() {
	if (mIrqBits && !mNub->interruptBusy(0)) {
		if (volatile uint32_t *c = mNub->ctrl())
			c[kRegIntrStatusGpu / 4] &= ~mIrqBits;
		mIrqBits = 0;
	}
}

void RDNA4PvHost::tick() {
	if (!mNub) {   // the display host (startDisplay)
		displayTick();
		return;
	}
	const uint64_t tickAt = nowNs();
	if (mTickDeadlineNs) {
		const uint64_t lateNs = tickAt > mTickDeadlineNs ? tickAt - mTickDeadlineNs : 0;
		mTickLateCalls++;
		mTickLateNs += lateNs;
		mTickLateMaxNs = lateNs > mTickLateMaxNs ? lateNs : mTickLateMaxNs;
		if (lateNs >= 250000)
			mTickLateOver250us++;
		if (lateNs >= 1000000)
			mTickLateOver1ms++;
		if (lateNs >= 2000000)
			mTickLateOver2ms++;
	}
	if (mTickLastAt) {
		const uint64_t gapNs = tickAt - mTickLastAt;
		mTickGapCalls++;
		mTickGapNs += gapNs;
		mTickGapMaxNs = gapNs > mTickGapMaxNs ? gapNs : mTickGapMaxNs;
		if (gapNs >= 500000)
			mTickGapOver500us++;
		if (gapNs >= 1000000)
			mTickGapOver1ms++;
		if (gapNs >= 2000000)
			mTickGapOver2ms++;
	}
	mTickLastAt = tickAt;
	if (mTicks++ < 3)
		pvlog("host: tick %llu", mTicks);
	if (mTicks == 1)
		dmaSelfTest();
	// The real register clears on read; RAM cannot, so the bits we raised are dropped once the driver is done with them: its event source keeps
	// the line disabled from the interrupt until its work loop has read the status. Dropped a tick after the raise, a raise that came while the
	// line was disabled reached the driver with no bits left, and it only saw its stamps and VBLs after IOAccelEventMachine2::waitForStamp's 1 s
	// timed wait (most raises of a session: animations stood still, frames came late).
	uint64_t phaseAt = nowNs();
	auto recordSubphase = [this](uint32_t phase, uint64_t from) {
		const uint64_t elapsed = nowNs() - from;
		mTickSubphaseNs[phase] += elapsed;
		mTickSubphaseMaxNs[phase] = elapsed > mTickSubphaseMaxNs[phase] ? elapsed : mTickSubphaseMaxNs[phase];
	};
	dropIrqBits();
	const uint32_t cmds = mCmds;
	// a tick that came 100 ms or more late: logged (the pointer stood at times, 2026-11-20)
	if (mTickAt && tickAt - mTickAt >= 100000000)
		pvstat("host: tick %llu ms after the one before (%u commands since)", (tickAt - mTickAt) / 1000000, cmds - mCmdsAtTick);
	mTickAt = tickAt;
	mCmdsAtTick = cmds;

	// The runtime opened here, on the tick's own shallow stack, once the guest is talking (then once a second until it opens): opened first from
	// runDraw, 10 KB down the command walk, IOLog's os_log path ran the timer thread's 16 KB kernel stack out (double fault panic, 2026-11-20).
	if (gCompute && !mRtOpen && mCmds && (!mRtTried || mTicks - mRtTried >= 1000)) {
		mRtTried = mTicks;
		(void)openRuntime();
	}
	completeLate();
	uint64_t phaseNs = nowNs() - phaseAt;
	mTickPhaseNs[0] += phaseNs;
	mTickPhaseMaxNs[0] = phaseNs > mTickPhaseMaxNs[0] ? phaseNs : mTickPhaseMaxNs[0];

	phaseAt = nowNs();
	uint64_t subphaseAt = phaseAt;
	pollRegisters();
	recordSubphase(0, subphaseAt);
	subphaseAt = nowNs();
	mapRoot();
	recordSubphase(1, subphaseAt);
	subphaseAt = nowNs();
	pollFifo();
	recordSubphase(2, subphaseAt);
	phaseNs = nowNs() - phaseAt;
	mTickPhaseNs[1] += phaseNs;
	mTickPhaseMaxNs[1] = phaseNs > mTickPhaseMaxNs[1] ? phaseNs : mTickPhaseMaxNs[1];

	phaseAt = nowNs();
	scanPipelines();   // before the command buffers that may draw with them
	phaseNs = nowNs() - phaseAt;
	mTickPhaseNs[2] += phaseNs;
	mTickPhaseMaxNs[2] = phaseNs > mTickPhaseMaxNs[2] ? phaseNs : mTickPhaseMaxNs[2];

	phaseAt = nowNs();
	subphaseAt = phaseAt;
	pollChannels();
	recordSubphase(3, subphaseAt);
	subphaseAt = nowNs();
	flushBatch();   // what the commands drew, on the card while the host waits for more
	recordSubphase(4, subphaseAt);
	phaseNs = nowNs() - phaseAt;
	mTickPhaseNs[3] += phaseNs;
	mTickPhaseMaxNs[3] = phaseNs > mTickPhaseMaxNs[3] ? phaseNs : mTickPhaseMaxNs[3];

	phaseAt = nowNs();
	subphaseAt = phaseAt;
	flipDone();
	recordSubphase(5, subphaseAt);
	subphaseAt = nowNs();
	pollDisplay();
	recordSubphase(6, subphaseAt);
	phaseNs = nowNs() - phaseAt;
	mTickPhaseNs[4] += phaseNs;
	mTickPhaseMaxNs[4] = phaseNs > mTickPhaseMaxNs[4] ? phaseNs : mTickPhaseMaxNs[4];

	phaseAt = nowNs();
	if (mLevel >= 2)
		selfTest();
	completeLate();   // what finished meanwhile: its stamps now, not a tick later
	phaseNs = nowNs() - phaseAt;
	mTickPhaseNs[5] += phaseNs;
	mTickPhaseMaxNs[5] = phaseNs > mTickPhaseMaxNs[5] ? phaseNs : mTickPhaseMaxNs[5];

	// While the guest is busy, every 250 us: each command waited for the next tick and each stamp for the one after, up to 10 ms a frame at
	// 5 ms (two displays did not get past 35 frames a second each). Idle again after kBusyNs.
	static constexpr uint64_t kBusyNs = 200000000;
	const uint64_t now = nowNs();

	if (mCmds != cmds || mLateCount || mPending)
		mBusySince = now;

	auto recordTick = [this, tickAt]() {
		const uint64_t tickNs = nowNs() - tickAt;
		mTickCalls++;
		mTickNs += tickNs;
		mTickMaxNs = tickNs > mTickMaxNs ? tickNs : mTickMaxNs;
		if (tickNs >= 250000)
			mTickOver250us++;
		if (tickNs >= 1000000)
			mTickOver1ms++;
	};

	if (!mTimer) {
		recordTick();
		return;
	}

	// Idle every 1 ms: the first frame of an animation started up to a 5 ms tick late, its VBL events as late (they are set by the tick).
	if (now - mBusySince < kBusyNs) {
		mTimer->setTimeoutUS(250);
		mTickDeadlineNs = nowNs() + 250000ull;
	} else {
		mTimer->setTimeoutMS(1);
		mTickDeadlineNs = nowNs() + 1000000ull;
	}

	// Include submission waits in the callback measurement: this is the time other work-loop events cannot run.
	recordTick();
}

// A texture whose heap slot the guest freed before the host read the draw that samples it, and that no scan kept (the icon service on Tahoe
// creates, draws with and releases a legacy icon's bitmap within one tick: the icon came out an empty tile). Freeing overwrites the 12-byte
// record only; the descriptor stays in the task's descriptor area (from 0xd000, after the records) until reused, and names its texture
// ({..., 0x2c, id, format << 16 | usage} at dwords 19-21, later for mipmaps). Its record made again: {(116 << 8) | 2, its address}.
// ponytail: the last plausible match from a linear search of up to 512 KiB; an older descriptor of a reused id can win if its pages
// are still mapped.
bool RDNA4PvHost::findFreedTexture(uint32_t task, uint32_t id, uint32_t rec[3])
{
	static constexpr uint64_t kFrom = 0xd000, kMax = 512 * 1024;
	static struct { uint32_t task, id; uint64_t ns; } misses[16];   // not searched again for a second
	static uint32_t missAt;
	const uint64_t now = nowNs();

	for (const auto &m : misses)
		if (m.ns && m.task == task && m.id == id && now - m.ns < 1000000000)
			return false;

	auto *d = static_cast<uint32_t *>(IOMalloc(kMax));
	uint64_t got = 0;
	bool found = false;

	if (!d)
		return false;
	while (got < kMax && readGuest(task, kFrom + got, reinterpret_cast<uint8_t *>(d) + got, 4096))
		got += 4096;

	for (uint32_t p = 20; p + 1 < got / 4; p++) {
		if (d[p - 1] != 0x2c || d[p] != id)
			continue;
		for (uint32_t k = 0; k <= 48 && k + 20 <= p; k++) {   // the start: 20 dwords before the id, more for a mipmapped texture's levels
			const uint32_t *s = d + p - 20 - k;
			const uint64_t len = s[0] | static_cast<uint64_t>(s[1]) << 32, va = static_cast<uint64_t>(s[2]) << 12;

			if (!len || len > (1ull << 30) || !va || !s[15] || !s[16] || s[15] > 16384 || s[16] > 16384 || s[13] < s[15] || !guestPfn(task, va))
				continue;
			const uint64_t at = kFrom + 4ull * (p - 20 - k);

			rec[0] = (4 * (20 + k + 9)) << 8 | 2;
			rec[1] = static_cast<uint32_t>(at);
			rec[2] = static_cast<uint32_t>(at >> 32);
			found = true;
			break;
		}
	}
	IOFree(d, kMax);
	if (!found)
		misses[missAt++ % 16] = {task, id, now};

	static uint32_t lines;
	if (lines++ < 16)
		pvstat("host: task %u texture %u: freed in the guest's heap before the draw was read, not kept: %s", task, id,
		       found ? "its descriptor found again" : "its descriptor not found (the spare texel instead)");
	return found;
}

void RDNA4PvHost::keepResource(uint32_t task, uint32_t id, const uint32_t rec[3])
{
	if (!mRes && !(mRes = static_cast<ResShadow *>(IOMallocZero(kResShadows * sizeof(ResShadow)))))   // kept for the boot, as the host is
		return;

	ResShadow *slot = nullptr;

	for (uint32_t k = 0; k < kResShadows && !slot; k++)
		if (mRes[k].valid && mRes[k].task == task && mRes[k].id == id)
			slot = &mRes[k];
	if (!slot)
		slot = &mRes[mResAt++ % kResShadows];

	const uint32_t n = (rec[0] >> 8) < sizeof(slot->desc) ? rec[0] >> 8 : sizeof(slot->desc);

	slot->valid = false;
	if (!n || !readGuest(task, rec[1] | static_cast<uint64_t>(rec[2]) << 32, slot->desc, n))
		return;
	slot->task = task;
	slot->id = id;
	memcpy(slot->rec, rec, sizeof(slot->rec));
	slot->descBytes = n;
	slot->valid = true;
}

void RDNA4PvHost::keepFunction(uint32_t task, uint32_t id)
{
	FnInfo f {};

	if (!functionName(task, id, f.name, sizeof(f.name), f.hash, &f.lib))
		return;

	f.task = task;
	f.id = id;
	f.valid = true;

	FnInfo *slot = nullptr;

	for (FnInfo &o : mFns)
		if (o.valid && o.task == task && o.id == id)
			slot = &o;

	*(slot ? slot : &mFns[mFnsAt++ % 512]) = f;
	(void)translated(task, f.lib, f.name, f.hash);   // now, while the library is the app's
}

const RDNA4PvHost::FnInfo *RDNA4PvHost::keptFunction(uint32_t task, uint32_t id) const
{
	for (const FnInfo &f : mFns)
		if (f.valid && f.task == (task & 63) && f.id == id)
			return &f;

	return nullptr;
}

void RDNA4PvHost::dropResource(uint32_t task, uint32_t id)
{
	for (FnInfo &f : mFns)
		if (f.valid && f.task == task && f.id == id)
			f.valid = false;
	for (uint32_t k = 0; mRes && k < kResShadows; k++)
		if (mRes[k].valid && mRes[k].task == task && mRes[k].id == id)
			mRes[k].valid = false;
}

// A resource's heap record: the guest's, or for a free slot ({0, ~0, ~0}) the copy keepResource made while it was valid.
bool RDNA4PvHost::readRec(uint32_t task, uint32_t id, uint32_t rec[3])
{
	mLastShadow = nullptr;

	if (!id || id > 0x10000 || !readGuest(task, heapRecord(task, id), reinterpret_cast<uint8_t *>(rec), 12))
		return false;

	if (rec[0] || rec[1] != 0xffffffffu || rec[2] != 0xffffffffu || !mRes)
		return true;

	for (uint32_t k = 0; k < kResShadows; k++) {
		if (!mRes[k].valid || mRes[k].task != (task & 63) || mRes[k].id != id)
			continue;

		static uint32_t keptLines;

		if (keptLines++ < 8)
			pvstat("host: task %u resource %u (type %u): freed in the guest's heap, not deleted yet: as read before", task, id, mRes[k].rec[0] & 0xff);
		memcpy(rec, mRes[k].rec, 12);
		mLastShadow = &mRes[k];

		return true;
	}

	return true;   // the free slot itself: no resource
}

// The first `bytes` of the descriptor of the record readRec just gave: from its copy when it came from one (if that holds as many), else the
// guest's memory.
bool RDNA4PvHost::readDesc(uint32_t task, const uint32_t rec[3], void *dst, uint32_t bytes)
{
	if (mLastShadow && !memcmp(mLastShadow->rec, rec, 12) && bytes <= mLastShadow->descBytes) {
		memcpy(dst, mLastShadow->desc, bytes);

		return true;
	}

	return readGuest(task, rec[1] | static_cast<uint64_t>(rec[2]) << 32, static_cast<uint8_t *>(dst), bytes);
}

// Render pipelines have no creation command, and an app's unretained command buffer can free one in its heap before the host reads the draw
// (CoreGraphics on Tahoe): each tick the records of the tasks that were busy in the last 2 s are compared with their last reading, and those
// that became a pipeline are read into pipelineInfo's cache while valid. It keeps them until DeleteHostResourceID or DefineHostTask.
void RDNA4PvHost::scanPipelines() {
	static constexpr uint64_t kActiveNs = 2000000000;
	static uint32_t rec[kScanIds * 3];   // ponytail: one host, its work loop only
	const uint64_t now = nowNs();

	if (!mSeenRec && !(mSeenRec = static_cast<uint32_t *>(IOMallocZero(64 * kScanIds * 12))))   // kept for the boot, as the host is
		return;

	// Outside any command buffer: while the helper translates what this finds (keepFunction's kernels, the pipelines' functions), the
	// display channels go on (translated), so that no present outlasts Apple's 300 ms.
	mServeDisplay = true;

	for (uint32_t t = 0; t < 64; t++) {
		if (!mTaskRoot[t] || now - mTaskActiveNs[t] > kActiveNs || !readGuest(t, heapRecord(t, 0), reinterpret_cast<uint8_t *>(rec), sizeof(rec)))
			continue;

		uint32_t *seen = mSeenRec + t * kScanIds * 3;

		for (uint32_t id = 1; id < kScanIds; id++) {
			const uint32_t *r = rec + id * 3;

			if (!memcmp(r, seen + id * 3, 12))
				continue;

			memcpy(seen + id * 3, r, 12);

			const uint32_t type = r[0] & 0xff;

			if (type == 1 || type == 2 || type == 3 || type == 5 || type == 6)
				keepResource(t, id, r);
			if (type == 6)
				keepFunction(t, id);

			uint64_t tva = 0, tlen = 0;

			if ((r[0] & 0xff) == 2 && textureRange(t, id, &tva, &tlen)) {   // a texture's range while valid (the page-lifetime diagnostic)
				TexSnap *slot = nullptr;

				for (TexSnap &s : mTexSnap)
					if (s.valid && s.task == t && s.id == id)
						slot = &s;
				if (!slot)
					slot = &mTexSnap[mTexSnapAt++ % 512];
				*slot = { t, id, tva, tlen, now, true };
			}

			if ((r[0] & 0xff) != 7)
				continue;

			translatePipeline(t, id);   // now too, while its functions' libraries are still the app's (a draw may come after they are freed)
		}
	}
	mServeDisplay = false;
}

// A render pipeline's vertex and fragment functions translated (translated keeps them).
void RDNA4PvHost::translatePipeline(uint32_t task, uint32_t pipeline)
{
	const PipelineInfo &p = pipelineInfo(task, pipeline);

	for (unsigned k = 1; k <= 2; k++)
		if (p.named[k])
			(void)translated(task, p.lib[k], p.name[k], p.hash[k]);
}

// A draw's target whose record is a free slot: was the texture deleted or unmapped yet, and are its pages still in the task's page table?
void RDNA4PvHost::logFreedTexture(uint32_t task, uint32_t id)
{
	static uint32_t lines;

	if (lines >= 24)
		return;

	const TexSnap *snap = nullptr;

	for (const TexSnap &s : mTexSnap)
		if (s.valid && s.task == (task & 63) && s.id == id && (!snap || s.at > snap->at))
			snap = &s;

	const uint64_t now = nowNs();

	if (!snap) {
		lines++;
		pvstat("host: render: freed target: task %u texture %u was never seen valid by the scan", task, id);

		return;
	}

	uint64_t deleted = 0, released = 0;

	for (const Deleted &d : mDeleted)
		if (d.task == (task & 63) && d.id == id && d.at > snap->at && d.at > deleted)
			deleted = d.at;
	for (const Released &r : mReleased)
		if (r.task == (task & 63) && r.at > snap->at && r.va < snap->va + snap->len && snap->va < r.va + r.len && r.at > released)
			released = r.at;

	const uint32_t first = guestPfn(task, snap->va), last = guestPfn(task, snap->va + snap->len - 1);

	lines++;
	pvstat("host: render: freed target: task %u texture %u (0x%llx, 0x%llx bytes, seen %llu ms ago): %s, %s; its first and last pages %s (0x%x, 0x%x)",
	       task, id, snap->va, snap->len, (now - snap->at) / 1000000, deleted ? "DELETED" : "not deleted", released ? "UNMAPPED" : "not unmapped",
	       first && last ? "still mapped" : "NOT mapped", first, last);
}

void RDNA4PvHost::pollRegisters() {
	volatile uint32_t *c = mNub->ctrl();
	if (!c)
		return;
	for (unsigned i = 0; i < 24; i++) {
		// FIFO_WRITTEN / FIFO_READ move with every command: they are reported through the packet log, not as register changes.
		if (i == kRegFifoWritten / 4 || i == kRegFifoRead / 4 || i == kRegIntrStatusGpu / 4 || i == kRegIntrStatusDisp / 4)
			continue;
		const uint32_t v = c[i];
		if (v != mPrev[i]) {
			if (mRegLines++ < 60)
				pvlog("host: ctrl+0x%03x 0x%08x -> 0x%08x", i * 4, mPrev[i], v);
			mPrev[i] = v;
		}
	}
}

void RDNA4PvHost::unmapFifo() {
	OSSafeReleaseNULL(mFifoMap);
	OSSafeReleaseNULL(mFifoDesc);
	mFifoPfn = 0;
	mFifoLen = 0;
}

void RDNA4PvHost::pollFifo() {
	volatile uint32_t *c = mNub->ctrl();
	if (!c)
		return;
	const uint32_t pfn = c[kRegFifoBasePage / 4], len = c[kRegFifoLength / 4], enabled = c[kRegControlFifo / 4];
	if (!pfn || !len || !enabled) {
		if (mFifoMap) {
			dropChannels();
			unmapFifo();
		}
		return;
	}
	if (pfn != mFifoPfn || len != mFifoLen) {
		unmapFifo();
		if (len < 0x2000 || len > 0x100000) {
			pvlog("host: FIFO length 0x%x refused", len);
			return;
		}
		// The FIFO is guest RAM: the driver announces its physical page number. Map it (an alias of the driver's own mapping).
		mFifoDesc = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(pfn) << 12, len, kIODirectionInOut);
		mFifoMap = mFifoDesc ? mFifoDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
		if (!mFifoMap) {
			pvlog("host: cannot map FIFO page 0x%x (+0x%x)", pfn, len);
			unmapFifo();
			return;
		}
		mFifoPfn = pfn;
		mFifoLen = len;
		mConsumed = c[kRegFifoRead / 4];
		pvlog("host: FIFO announced: page 0x%x (phys 0x%llx), length 0x%x, ring start 0x%x, root page 0x%x, version %u",
		      pfn, static_cast<unsigned long long>(pfn) << 12, len, c[kRegFifoStart / 4], c[kRegRootPage / 4], c[kRegVersion / 4]);
	}
	const uint32_t start = c[kRegFifoStart / 4];
	if (start >= len)
		return;
	const uint32_t ringLen = len - start;
	const uint32_t written = c[kRegFifoWritten / 4], read = c[kRegFifoRead / 4];
	if (written == read)
		return;
	const uint32_t n = written - read;           // counters are monotonic bytes modulo 2^32; the ring position is counter % ringLen
	const uint8_t *ring = reinterpret_cast<const uint8_t *>(mFifoMap->getVirtualAddress()) + start;
	if (n > ringLen) {
		pvlog("host: guest claims %u bytes pending in a %u byte ring (read 0x%x, written 0x%x): resynchronising", n, ringLen, read, written);
		c[kRegFifoRead / 4] = written;
		return;
	}
	consume(CmdSource { "fifo", ring, ringLen, 0, 0 }, read, n);
	mConsumed += n;
	c[kRegFifoRead / 4] = written;   // acknowledge everything: AppleParavirtAccelerator::writeFifo spins until the host has read enough
}

// A command's barriers, {u32 stamp index, u32 value} each (AppleParavirtCommandAllocator::addBarrier): it may run once every named stamp reached its
// value. A present's transaction waits so for the render that drew its surface on another channel; run before that render, it showed the
// surface's older frame (windows and the cursor jumped back and forth). A barrier still unmet after kBarrierWait is logged and let go.
bool RDNA4PvHost::barriersMet(const CmdSource &src, const uint8_t *cmd, const pvstream::FifoCommand &c) {
	// A display command (a present) runs past its barriers sooner: its transaction must be complete within 300 ms, or Apple's display pipe
	// resets the GPU (a present of the surface as it is instead: the frame before, at worst).
	static constexpr uint64_t kBarrierWait = 1000000000, kDisplayBarrierWait = 150000000;   // ns
	const uint64_t wait = src.channel && src.channel <= kMaxChannels && mCh[src.channel].display ? kDisplayBarrierWait : kBarrierWait;
	const volatile uint32_t *stamps = reinterpret_cast<const volatile uint32_t *>(mFifoMap->getVirtualAddress());
	uint64_t &since = mBarrierSince[src.channel];
	uint64_t now;

	for (uint32_t i = 0; i < c.barriers; i++) {
		uint32_t b[2];

		memcpy(b, cmd + pvstream::kFifoHeaderBytes + 8 * i, sizeof(b));
		if (b[0] >= 0x1000 / 4 || static_cast<int32_t>(stamps[b[0]] - b[1]) >= 0)
			continue;

		absolutetime_to_nanoseconds(mach_absolute_time(), &now);
		if (!since)
			since = now;

		if (now - since < wait)
			return false;

		pvlog("host: %s: cmd 0x%02x waited %llu ms for stamp[%u] to reach %u (it is %u): run anyway", src.tag, c.id, (now - since) / 1000000,
		      b[0], b[1], stamps[b[0]]);
		break;
	}

	since = 0;

	return true;
}

// The bytes of commands handled, from `read`: all n, or up to a command whose barriers are not met yet (it is seen again on a later tick).
uint32_t RDNA4PvHost::consume(const CmdSource &src, uint32_t read, uint32_t n) {
	// Decode what the guest wrote as FIFO commands ({u16 id, u16 barriers, u32 length, u32 signal, ...}, pvstream.hpp), log each by name and size.
	uint32_t at = 0, lastSignal = 0;
	bool haveSignal = false;
	while (at < n) {
		auto copy = [&](uint32_t from, uint8_t *dst, uint32_t count) {
			for (uint32_t i = 0; i < count; i++)
				dst[i] = src.ring[(read + from + i) % src.ringLen];
		};
		const uint32_t left = n - at;
		pvstream::FifoCommand c;
		uint8_t head[pvstream::kFifoHeaderBytes];
		bool ok = left >= pvstream::kFifoHeaderBytes;
		if (ok) {
			copy(at, head, sizeof(head));
			ok = pvstream::fifoHeader(head, sizeof(head), &c, src.ringLen) && c.length <= left;
		}
		if (!ok) {
			// Not a command boundary (or a command split across guest writes): show the bytes once and give up on this batch.
			if (mBadHeaders++ < 12) {
				uint8_t raw[32];
				const uint32_t take = left < sizeof(raw) ? left : static_cast<uint32_t>(sizeof(raw));
				copy(at, raw, take);
				char hex[sizeof(raw) * 2 + 1];
				for (uint32_t i = 0; i < take; i++)
					snprintf(hex + i * 2, 3, "%02x", raw[i]);
				pvlog("host: %s +%u bytes at ring offset 0x%x do not start with a command header: %s%s", src.tag, left, (read + at) % src.ringLen, hex, left > take ? "..." : "");
			}
			at = n;   // skipped, as before: nothing later in it can be framed
			break;
		}

		const bool display = c.id == 0x02 || (c.id >= 0x04 && c.id <= 0x07) || c.id == 0x1e;   // the display pipe's commands keep being shown
		if (mInDisplayPoll && !display && c.id != 0x01)
			break;   // from inside a translation's wait (serveDisplay): the rest when the channels are polled next

		if (c.barriers && src.channel && c.payloadOffset <= sizeof(mWin)) {
			uint32_t b[2];

			copy(at, mWin, c.payloadOffset);
			memcpy(b, mWin + pvstream::kFifoHeaderBytes, sizeof(b));

			if (mBarrierLines < 16 || gTalk) {
				mBarrierLines++;
				pvlog("host: %s: cmd 0x%02x has %u barrier(s), the first {%u, %u}", src.tag, c.id, c.barriers, b[0], b[1]);
			}

			if (!barriersMet(src, mWin, c))
				break;
		}

		mCmds++;
		if ((display || c.id == 0x01) && src.channel && src.channel <= kMaxChannels)
			mCh[src.channel].display = true;
		if (mCmds <= kLoggedCmds || (display && (mDispCmdLines++ < 60 || gTalk))) {
			char line[200];
			if (c.length <= sizeof(mWin)) {
				copy(at, mWin, c.length);
				pvstream::describeFifo(mWin, c, line, sizeof(line));
			} else {
				snprintf(line, sizeof(line), "cmd 0x%02x %s, %u bytes (too large to decode here)", c.id, pvstream::fifoName(c.id) ? pvstream::fifoName(c.id) : "?", c.length);
			}
			pvlog("host: %s @0x%x: %s", src.tag, (read + at) % src.ringLen, line);
		}
		// M1: the payloads of the commands whose layout is still being worked out.
		// DeleteHostResourceID {u32 task, u32 id}, run after the command buffers that use it (its barriers): from now on the resource is gone.
		// Until then a pipeline the guest already freed in its heap (an app's unretained command buffer, CoreGraphics') is drawn from the copy
		// pipelineInfo keeps.
		if (c.id == 0x25 && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 8) {
			uint32_t d[2];

			copy(at, mWin, c.length);
			memcpy(d, mWin + c.payloadOffset, sizeof(d));
			for (PipelineInfo &e : mPipelines)
				if (e.valid && e.task == d[0] && e.pipeline == d[1])
					e.valid = false;
			dropResource(d[0], d[1]);
			mDeleted[mDeletedAt++ % 256] = { d[0], d[1], nowNs() };
		}
		// ReleaseFromGPUPageTable {u32 task, u64 gpu address, u64 length} as CommitIntoGPUPageTable (docs/m1-stream.md): when a range was unmapped
		if (c.id == 0x22 && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 20) {
			static uint32_t releaseLines;
			uint32_t rt;
			uint64_t rva, rlen;

			copy(at, mWin, c.length);
			memcpy(&rt, mWin + c.payloadOffset, 4);
			memcpy(&rva, mWin + c.payloadOffset + 4, 8);
			memcpy(&rlen, mWin + c.payloadOffset + 12, 8);
			mReleased[mReleasedAt++ % 512] = { rt, rva, rlen, nowNs() };
			if (releaseLines++ < 4)
				pvstat("host: %s: ReleaseFromGPUPageTable task %u, gpu va 0x%llx, length 0x%llx", src.tag, rt, rva, rlen);
		}
		// which task the guest frees, and when (an empty resource record's log)
		if (c.id == 0x20 && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 4) {
			static uint32_t freeLines;
			uint32_t task;

			copy(at, mWin, c.length);
			memcpy(&task, mWin + c.payloadOffset, 4);
			uint32_t b[2] = {};

			if (c.barriers)
				memcpy(b, mWin + pvstream::kFifoHeaderBytes, sizeof(b));
			if (freeLines++ < 40)
				pvstat("host: %s: FreeTask payload 0x%x; %u barrier(s), the first stamp[%u] >= %u (it is %u)", src.tag, task, c.barriers, b[0], b[1],
				       b[0] < 0x1000 / 4 && mFifoMap ? reinterpret_cast<volatile uint32_t *>(mFifoMap->getVirtualAddress())[b[0]] : 0);
		}
		if (c.length <= sizeof(mWin) && (c.id == 0x33 || c.id == 0x37 || c.id == 0x3b || c.id == 0x25 || c.id == 0x28 || c.id == 0x22 || c.id == 0x38) &&
		    mDumped[c.id] < 40) {
			mDumped[c.id]++;
			copy(at, mWin, c.length);
			dumpPayload(src.tag, c, mWin);
		}
		// SetResourceHeap {u32 task, u32 heap GPU page, u32 bytes}: each task's first is 1 MiB at page 1. A process that fills it gets a
		// larger heap elsewhere (Maps panned and zoomed for a while): its records are read there from then on.
		if (c.id == 0x33 && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 12) {
			static uint32_t heapLines;
			uint32_t h[3];

			copy(at, mWin, c.length);
			memcpy(h, mWin + c.payloadOffset, sizeof(h));
			if (h[1] != (mHeapPage[h[0] & 63] ? mHeapPage[h[0] & 63] : 1) && heapLines++ < 64)
				pvstat("host: %s: SetResourceHeap task %u: page 0x%x (was 0x%x), %u bytes", src.tag, h[0], h[1], mHeapPage[h[0] & 63], h[2]);
			mHeapPage[h[0] & 63] = h[1];
		}
		if (c.id == 0x38 && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 16) {
			copy(at, mWin, c.length);
			uint32_t task;
			memcpy(&task, mWin + c.payloadOffset, 4);   // DefineHostTask {u32 task << 1, u64 space size, u32 page-table root PFN}
			memcpy(&mTaskRoot[(task >> 1) & 63], mWin + c.payloadOffset + 12, 4);
			mDrawLines[(task >> 1) & 63] = 0;
			mListed[(task >> 1) & 63] = 0;
			// a process that starts after the boot's log budget is used up: 2000 lines for its first draws and command buffers
			if (__atomic_load_n(&gLogLines, __ATOMIC_RELAXED) >= kMaxLogLines)
				__atomic_store_n(&gLogLines, kMaxLogLines - 2000, __ATOMIC_RELAXED);
			mTaskDefs[(task >> 1) & 63]++;
			mTaskDefinedNs[(task >> 1) & 63] = mTaskActiveNs[(task >> 1) & 63] = nowNs();
			if (mSeenRec)   // a new process: its records are read anew
				memset(mSeenRec + ((task >> 1) & 63) * kScanIds * 3, 0, kScanIds * 12);
			for (uint32_t k = 0; mRes && k < kResShadows; k++)
				if (mRes[k].valid && mRes[k].task == ((task >> 1) & 63))
					mRes[k].valid = false;
			for (FnInfo &f : mFns)
				if (f.valid && f.task == ((task >> 1) & 63))
					f.valid = false;
			// A new process in a task number another had: its pipelines may sit at the same addresses with the same ids, so the cached
			// ones are not its (mtlprobe's processes drew with each other's shaders, 2026-11-10)
			for (PipelineInfo &e : mPipelines)
				if (e.task == task >> 1)
					e.valid = false;
			// The same for its textures' shadows, found by task and guest address: the earlier process's pixels must not be sampled
			// as the new one's. Those of IOSurfaces are found by the surface and stay.
			for (Shadow &sh : mShadows)
				if (!sh.surface && sh.task == task >> 1 && !isHeld(sh))
					sh.valid = false;
		}
		// The guest changed a task's page table: the mappings found by that task's VAs are found by their pages again. A release's layout is
		// not known: all tasks then.
		const bool commit = c.id == 0x39 && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 4;

		if (commit) {
			uint32_t task;

			copy(at, mWin, c.length);
			memcpy(&task, mWin + c.payloadOffset, 4);   // CommitIntoGPUPageTable {u32 task, u64 gpu address, u64 length}
			mPtGen[task & 63]++;
		}

		if (c.id == 0x22 || c.id == 0x38 || (c.id == 0x39 && !commit)) {
			for (uint64_t &gen : mPtGen)
				gen++;
		}

		if (c.id == 0x37 && c.length > sizeof(mWin) && mBigCmdLines++ < 8)
			pvstat("host: %s: ExecIndirect of %u bytes does not fit the %zu-byte window: its command buffer is NOT run", src.tag, c.length,
			       sizeof(mWin));

		if (c.id == 0x37 && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 4) {
			copy(at, mWin, c.length);
			uint32_t task;
			memcpy(&task, mWin + c.payloadOffset, 4);
			// ExecIndirect {u32 task, u32 invalidates, u32 chunks, invalidates x 24 bytes, chunks x {u64 gpu va, u64 length}}
			// (AppleParavirtCommandQueue::processExecIndirect, Tahoe 26.6.2): a command buffer the guest's AppleParavirtCommandBuffer split
			// ("adding another exec": kitty's, 2026-11-12) comes in several chunks, decoded in order as one. If the counts do not
			// account for the payload, the last two qwords, as measured with one chunk on 2026-10-21.
			const uint32_t plen = c.length - c.payloadOffset;
			if (plen >= 24) {
				static constexpr uint32_t kMaxChunks = 64;
				uint32_t counts[2] = {};
				uint64_t chunks[kMaxChunks][2];
				uint32_t n = 0;

				memcpy(counts, mWin + c.payloadOffset + 4, 8);
				if (counts[1] && counts[1] <= kMaxChunks && counts[0] <= 1024 && 12 + 24ull * counts[0] + 16ull * counts[1] == plen) {
					memcpy(chunks, mWin + c.payloadOffset + 12 + 24 * counts[0], 16 * counts[1]);
					n = counts[1];
				} else {
					memcpy(chunks[0], mWin + c.payloadOffset + plen - 16, 16);
					n = 1;
				}
				if (gTalk && n > 1)
					pvlog("host: %s: command buffer of task %u in %u chunks", src.tag, task, n);

				if (gTalk)
					pvlog("host: %s: command buffer of task %u, signal %u", src.tag, task, c.signal);

				mTaskActiveNs[task & 63] = nowNs();
				mExecSignal = c.signal;   // an empty resource record's log: had the guest been told this one was done?
				mExecStampIndex = src.stampIndex;
				mExecTag = src.tag;
				mExecPayloadDwords = plen / 4 < 128 ? plen / 4 : 128;
				memcpy(mExecPayload, mWin + c.payloadOffset, mExecPayloadDwords * 4);
				decodeExec(task, chunks, n);
			}
		}
		if (c.id == 0x39 && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 4 && mDumped[0x39] < 16) {
			mDumped[0x39]++;
			copy(at, mWin, c.length);
			uint32_t task;
			memcpy(&task, mWin + c.payloadOffset, 4);                 // {u32 task, u64 gpu address, u64 length}
			dumpPayload(src.tag, c, mWin);
			dumpPage("task page-table root after a commit", mTaskRoot[task & 63]);
		}
		if ((c.id == 0x30 || c.id == 0x31) && src.channel == 0 && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 4) {
			if (mCmds > kLoggedCmds)
				copy(at, mWin, c.length);
			uint32_t n32;
			memcpy(&n32, mWin + c.payloadOffset, 4);
			if (c.id == 0x30)
				defineChannel(n32);
			else
				freeChannel(n32);
		}
		if (c.id == 0x3b && c.length <= sizeof(mWin) && c.length - c.payloadOffset >= 24) {
			copy(at, mWin, c.length);
			answerComputePipeline(c, mWin);
		}
		if (c.id == 0x3a && c.length <= sizeof(mWin)) {
			if (mCmds > kLoggedCmds)
				copy(at, mWin, c.length);   // logged commands already sit in mWin
			answerDeviceInfo(c, mWin);
		}
		if (c.id == 0x01 && c.length <= sizeof(mWin)) {
			if (mCmds > kLoggedCmds)
				copy(at, mWin, c.length);
			answerDisplaySharedState(c, mWin, src.channel);
		}
		if (c.id == 0x02 && c.length <= sizeof(mWin)) {
			copy(at, mWin, c.length);
			answerDisplayOnline(c, mWin);
		}
		if ((c.id == 0x06 || c.id == 0x07) && PvScanout::enabled() && c.length <= sizeof(mWin)) {
			copy(at, mWin, c.length);
			presentTransaction(c, mWin);
		}
		if (c.id == 0x06 || c.id == 0x07)
			mTransactions++;   // completion is the generic stamp below: the pipe's fence waits for the command's signal (docs/m1-stream.md s.1b)
		else if (c.id == 0x04 || c.id == 0x05)
			mCursorCmds++;
		else if (c.id == 0x1e)
			mFlushes++;
		if (c.id == 0x04 && c.length <= sizeof(mWin)) {
			copy(at, mWin, c.length);
			updateCursorGlyph(c, mWin);
		}
		if (c.signal) {
			// the command asks for a stamp when it completes (AppleParavirtCommandAllocator::addSignal): remember the last value of this batch
			lastSignal = c.signal;
			haveSignal = true;
		}
		at += c.length;

		// A VBL due while a long run of commands is worked through raised now, not after them (Safari's live resize: some 30 a second
		// came 2 to 5 ms late)
		if (mVblSoonest && nowNs() >= mVblSoonest)
			pollDisplay();
	}
	if (haveSignal && gTalk)
		pvlog("host: %s: the batch signals stamp[%u] = %u", src.tag, src.stampIndex, lastSignal);

	if (haveSignal)
		stampLater(src.stampIndex, lastSignal);   // the guest takes the stamp for its command buffers being done

	return at;
}

// One kernel mapping of guest physical memory, read-only unless asked (the map keeps the descriptor); nullptr when it cannot be made.
static IOMemoryMap *mapPhys(IOPhysicalAddress pa, IOByteCount len, bool writable = false) {
	IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(pa, len, writable ? kIODirectionInOut : kIODirectionIn);
	IOMemoryMap *m = d ? d->createMappingInTask(kernel_task, 0, kIOMapAnywhere | (writable ? 0 : kIOMapReadOnly)) : nullptr;
	OSSafeReleaseNULL(d);
	return m;
}

// `bytes` of physical memory at `pa` for the CPU: through the physmap, else through a mapping of their own (`map`, the caller releases it).
static uint8_t *physBytes(uint64_t pa, uint64_t bytes, bool writable, IOMemoryMap *&map)
{
	map = nullptr;

	if (uint8_t *p = physPtr(pa, bytes))
		return p;

	map = mapPhys(pa, bytes, writable);

	return map ? reinterpret_cast<uint8_t *>(map->getVirtualAddress()) : nullptr;
}

// The u32 at index `i` of the page-table page `pfn`; 0 if it cannot be read.
static uint32_t tableEntry(uint32_t pfn, unsigned i)
{
	IOMemoryMap *map;
	const uint8_t *page;
	uint32_t v = 0;

	if (!pfn || pfn >= (1u << 28))
		return 0;

	page = physBytes(static_cast<uint64_t>(pfn) << 12, 0x1000, false, map);
	if (page)
		v = reinterpret_cast<const volatile uint32_t *>(page)[i];

	OSSafeReleaseNULL(map);

	return v;
}

// CreateComputePipeline {u32 task, u32 pipeline's heap index, u32, u32, u64 address}: the pipeline's reflection at the address, up to six
// pairs {u32 key, u32 value} (docs/m0-pvgpu.md): 1 maxTotalThreadsPerThreadgroup, 3 threadExecutionWidth (a wave of 32). Unanswered both
// were 0, and MetalPerformanceShaders divided by the width: WindowServer died in its first desktop blur after login (SIGFPE in MPSImage).
void RDNA4PvHost::answerComputePipeline(const pvstream::FifoCommand &c, const uint8_t *cmd)
{
	uint32_t reply[12] = {1, 1024, 3, 32};
	uint32_t task;
	uint64_t address;

	memcpy(&task, cmd + c.payloadOffset, 4);
	memcpy(&address, cmd + c.payloadOffset + 16, 8);
	if (!copyGuest(task, address, reinterpret_cast<uint8_t *>(reply), sizeof(reply), true))
		pvlog("host: CreateComputePipeline: task %u: no reflection written at 0x%llx", task, address);
}

// The draw's IB submitted, waiting up to kGfxWait while the ring is not ready: WindowServer's first draws come while the kernel still
// brings the ring up, and a draw left out is not drawn again until its region changes.
IOReturn RDNA4PvHost::submitGfx(uint64_t ib, uint32_t dwords, uint64_t &fence)
{
	if (!mFlushing)
		flushBatch();   // the draws put together go first: the ring runs in order

	static constexpr uint32_t kGfxWait = 10000;   // ms
	static constexpr uint32_t kGfxPoll = 20;      // ms
	static constexpr uint32_t kBusyPolls = 20000; // of 10 us: preserve the existing retry window until submissions can be deferred safely
	const uint64_t submitAt = nowNs();
	uint32_t busyRetries = 0, notReadyWaited = 0;
	auto submitOnce = [this, ib, dwords, &fence]() {
		const uint64_t at = nowNs();
		const IOReturn result = gCompute->rtSubmitGfxIb(this, ib, dwords, 0, fence);
		const uint64_t elapsed = nowNs() - at;
		mSubmitRuntimeCalls++;
		mSubmitRuntimeNs += elapsed;
		mSubmitRuntimeMaxNs = elapsed > mSubmitRuntimeMaxNs ? elapsed : mSubmitRuntimeMaxNs;
		if (elapsed >= 250000) mSubmitRuntimeOver250us++;
		if (elapsed >= 1000000) mSubmitRuntimeOver1ms++;
		return result;
	};
	IOReturn r = submitOnce();

	const uint64_t busyWaitAt = nowNs();
	while (r == kIOReturnBusy && busyRetries < kBusyPolls) {
		busyRetries++;
		IODelay(10);
		r = submitOnce();
	}
	const uint64_t busyWaitNs = nowNs() - busyWaitAt;

	const uint64_t notReadyWaitAt = nowNs();
	while (r == kIOReturnNotReady && notReadyWaited < kGfxWait) {
		notReadyWaited += kGfxPoll;
		IOSleep(kGfxPoll);
		r = submitOnce();
	}
	const uint64_t notReadyWaitNs = nowNs() - notReadyWaitAt;

	// Aggregate rather than logging each submit: this path shares the display work loop, and
	// per-submit logging would add noise to the very latency being measured.
	const uint64_t elapsed = nowNs() - submitAt;
	mSubmitCalls++;
	mSubmitNs += elapsed;
	mSubmitMaxNs = elapsed > mSubmitMaxNs ? elapsed : mSubmitMaxNs;
	mSubmitBusyRetries += busyRetries;
	mSubmitNotReadyMs += notReadyWaited;
	mSubmitBusyWaitNs += busyWaitNs;
	mSubmitNotReadyWaitNs += notReadyWaitNs;
	mSubmitBusyWaitMaxNs = busyWaitNs > mSubmitBusyWaitMaxNs ? busyWaitNs : mSubmitBusyWaitMaxNs;
	mSubmitNotReadyWaitMaxNs = notReadyWaitNs > mSubmitNotReadyWaitMaxNs ? notReadyWaitNs : mSubmitNotReadyWaitMaxNs;
	mSubmitBusyMaxRetries = busyRetries > mSubmitBusyMaxRetries ? busyRetries : mSubmitBusyMaxRetries;
	mSubmitNotReadyMaxMs = notReadyWaited > mSubmitNotReadyMaxMs ? notReadyWaited : mSubmitNotReadyMaxMs;
	if (r == kIOReturnBusy)
		mSubmitBusyExhausted++;
	else if (r == kIOReturnNotReady)
		mSubmitNotReadyExhausted++;
	else if (r != kIOReturnSuccess)
		mSubmitFailed++;
	if (elapsed >= 2000000)
		mSubmitSlow++;

	return r;
}

// The draws in flight waited for: what they read and write is the guest's again, their slots and the pool free once readyDraws runs.
void RDNA4PvHost::waitDraws(uint32_t line)
{
	mRingWriteCount = 0;   // waited for below (a failed wait too: ponytail)
	flushBatch();

	static constexpr uint32_t kBatchWait = 50;    // ms: a draw takes the card 6 ms at most
	uint64_t ns = 0;

	if (!mPending)
		return;

	const uint64_t from = nowNs();
	const IOReturn r = waitFence(mLastFence, kBatchWait, ns);
	const uint64_t waited = nowNs() - from;
	mFenceWaitCalls++;
	mFenceWaitNs += waited;
	mFenceBatchWaitNs += waited;
	mFenceWaitMaxNs = waited > mFenceWaitMaxNs ? waited : mFenceWaitMaxNs;
	if (r != kIOReturnSuccess)
		mFenceWaitFailures++;

	noteWait(line);
	mPhaseNs[2] += waited;

	if (r != kIOReturnSuccess && mGfxHangLines++ < 12) {
		pvstat("host: render: %u draws in flight did not finish (fence %llu): 0x%x; the last ones submitted:", mPending,
		       static_cast<unsigned long long>(mLastFence), r);

		for (uint32_t i = 0; i < kRecent; i++)
			if (mRecent[(mRecentAt + i) % kRecent][0])
				pvstat("host: render:   %s", mRecent[(mRecentAt + i) % kRecent]);
	}

	mPending = 0;
	mDirtyCount = 0;
	addTimes();
	completeLate();
}

void RDNA4PvHost::noteWait(uint32_t line)
{
	mWaits++;

	for (WaitSite &w : mWaitSites) {
		if (w.line == line || !w.line) {
			w.line = line;
			w.count++;
			break;
		}
	}
}

// A submit without a wait: in flight from now on.
void RDNA4PvHost::flying(uint64_t fence, const char *what)
{
	mSubmitFence[++mSubmits % kSubmitFences] = fence;
	strlcpy(mSubmitName[mSubmits % kSubmitFences], what, sizeof(mSubmitName[0]));
	mFlight[(mFlightAt + mPending) % kInFlight] = fence;
	mPending++;
	mLastFence = fence;
}

// The submits in flight that are done no longer counted, in order; the targets only they drew into no longer dirty.
void RDNA4PvHost::landed()
{
	while (mPending && gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(mFlight[mFlightAt]))) {
		mFlightAt = (mFlightAt + 1) % kInFlight;
		mPending--;
	}

	addTimes();

	if (!mPending) {
		mDirtyCount = 0;
		return;
	}

	const uint32_t oldest = static_cast<uint32_t>(mFlight[mFlightAt]);
	uint32_t kept = 0;

	for (uint32_t i = 0; i < mDirtyCount; i++)
		if (static_cast<int32_t>(static_cast<uint32_t>(mDirty[i].fence) - oldest) >= 0)
			mDirty[kept++] = mDirty[i];

	mDirtyCount = kept;
}

// Before a submit: below kInFlight in flight, by waiting for the oldest only.
void RDNA4PvHost::roomForDraw(uint32_t line)
{
	if (mPending < kInFlight)
		return;

	landed();
	if (mPending < kInFlight)
		return;

	waitFor(mFlight[mFlightAt], line);
}

// Fence `fence` waited for in short turns with the cursor and the VBL events served between them (pollDisplay): one wait of the host's
// for the card, behind WindowServer's frames, left the cursor standing and the VBLs up to 16 ms late (2026-11-20). Past `ms` the runtime's
// wait, which tells and ends a hang.
IOReturn RDNA4PvHost::waitFence(uint64_t fence, uint32_t ms, uint64_t &ns)
{
	const uint64_t from = nowNs();
	uint64_t polled = from;

	for (uint32_t turns = 0;; turns++) {
		if (gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(fence))) {
			ns = nowNs() - from;
			return kIOReturnSuccess;
		}

		const uint64_t now = nowNs();

		if (now - from > static_cast<uint64_t>(ms) * 1000000)
			return gCompute->rtWaitGfxFence(this, static_cast<uint32_t>(fence), ms, ns);

		if (now - polled > 1000000 && !mInDisplayPoll) {
			polled = now;
			mInDisplayPoll = true;
			pollDisplay();
			mInDisplayPoll = false;
		}

		if (turns < 200)
			IODelay(10);
		else
			IOSleep(1);
	}
}

// The submits up to the one with `fence` waited for (and those before it: in order), not the ones after it.
void RDNA4PvHost::waitFor(uint64_t fence, uint32_t line)
{
	static constexpr uint32_t kOldestWait = 50;   // ms
	uint64_t ns = 0;
	const uint64_t from = nowNs();
	const IOReturn r = waitFence(fence, kOldestWait, ns);
	const uint64_t waited = nowNs() - from;
	mFenceWaitCalls++;
	mFenceWaitNs += waited;
	mFenceOldestWaitNs += waited;
	mFenceWaitMaxNs = waited > mFenceWaitMaxNs ? waited : mFenceWaitMaxNs;
	if (r != kIOReturnSuccess)
		mFenceWaitFailures++;

	noteWait(line);
	mPhaseNs[2] += waited;

	if (r != kIOReturnSuccess) {   // a hang: ended (and told) by waiting for all of them
		waitDraws(line);
		return;
	}

	landed();
}

// Whether submits are timed (rdna4_pvprofile), their slots made.
bool RDNA4PvHost::profiling()
{
	uint64_t cpu = 0;

	if (gProfile && !mTimes.handle && gCompute->rtAllocHost(this, kernel_task, kSubmitFences * 16, 0, mTimes.handle, mTimes.gpu, cpu) == kIOReturnSuccess)
		mTimes.cpu = reinterpret_cast<uint8_t *>(cpu);

	return gProfile && mTimes.cpu;
}

// A RELEASE_MEM of the GPU's clock into the next submit's slot, at its start or end: written when the work before it is done. 8 dwords.
uint32_t RDNA4PvHost::timeStamp(uint32_t *out, bool end)
{
	const uint64_t at = mTimes.gpu + ((mSubmits + 1) % kSubmitFences) * 16 + (end ? 8 : 0);
	const uint32_t n = Pm4::releaseMem(out, at, 0);

	out[1] = 0x28 | Pm4::kReleaseEventIndex5;   // BOTTOM_OF_PIPE_TS, no cache action
	out[2] = 3u << 29;                          // DATA_SEL 3: the 64-bit GPU clock

	return n;
}

// The times of the submits done since added up by name.
void RDNA4PvHost::addTimes()
{
	const uint64_t done = mSubmits - mPending;

	for (uint64_t s = mTimedTo + 1; mTimes.cpu && s <= done; s++) {
		auto *t = reinterpret_cast<volatile uint64_t *>(mTimes.cpu + (s % kSubmitFences) * 16);
		const char *name = mSubmitName[s % kSubmitFences];
		GpuTime *slot = nullptr;

		if (done - s >= kSubmitFences || !t[0] || t[1] < t[0])
			continue;

		for (GpuTime &g : mGpuTimes) {   // its entry, else a free one
			if (!strcmp(g.name, name)) {
				slot = &g;
				break;
			}
			slot = !slot && !g.name[0] ? &g : slot;
		}

		if (slot) {
			if (!slot->name[0])
				strlcpy(slot->name, name, sizeof(slot->name));
			slot->ticks += t[1] - t[0];
			slot->count++;
		}

		t[0] = t[1] = 0;
	}

	mTimedTo = done;
}

// Submit number `submit` (of flying()'s count) done: waited for when it may be in flight, alone (and those before it); everything when it
// is the one being put together.
void RDNA4PvHost::waitSubmit(uint64_t submit, uint32_t line)
{
	if (submit > mSubmits) {
		waitDraws(line);
		return;
	}

	// never more than kInFlight in flight, in order: one that many submits back is done
	if (!mPending || mSubmits - submit >= kInFlight)
		return;

	if (!gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(mSubmitFence[submit % kSubmitFences])))
		waitFor(mSubmitFence[submit % kSubmitFences], line);
}

// Target `id` drawn into by the submit with `fence`: dirty until it is done.
void RDNA4PvHost::dirtied(uint32_t task, uint32_t id, uint64_t fence)
{
	const uint32_t key = task << 16 | (id & 0xffff);

	for (uint32_t i = 0; i < mDirtyCount; i++) {   // dirty already: until this later submit is done
		if (mDirty[i].key == key) {
			mDirty[i].fence = fence;
			return;
		}
	}

	if (mDirtyCount == 32)
		landed();

	if (mDirtyCount == 32) {
		waitDraws();
		return;
	}

	mDirty[mDirtyCount++] = { key, fence };
}

void RDNA4PvHost::stampLater(uint32_t index, uint32_t value)
{
	flushBatch();   // the stamp comes after its command buffer's draws

	if (!mPending && !mLateCount) {
		completeStamp(index, value);
		return;
	}

	if (mLateCount == kLateStamps)
		waitDraws();

	if (!mLateCount)
		mLateSince = nowNs();

	mLate[mLateCount++] = { index, value, mPending ? mLastFence : 0, nowNs() };   // 0: nothing of it in flight
	completeLate();
}

// The queued stamps whose draws are done, in order; all of them after waitDraws (nothing in flight then).
void RDNA4PvHost::completeLate()
{
	static constexpr uint64_t kLateWait = 50000000;   // ns: then waited for, and a hang ended
	uint32_t done = 0;

	landed();

	while (done < mLateCount) {
		const LateStamp &l = mLate[done];

		if (mPending && l.fence && !gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(l.fence)))
			break;

		const uint64_t waited = nowNs() - l.at;

		mLateNs += waited;
		mLateMaxNs = waited > mLateMaxNs ? waited : mLateMaxNs;
		mLateDone++;

		completeStamp(l.index, l.value);
		done++;
	}

	for (uint32_t i = done; i < mLateCount; i++)
		mLate[i - done] = mLate[i];

	mLateCount -= done;

	if (done && mLateCount)
		mLateSince = nowNs();

	if (mLateCount && nowNs() - mLateSince > kLateWait)
		waitDraws();
}

// Before a draw or dispatch is put together: the slots from the start again at their end.
void RDNA4PvHost::readyDraws()
{
	if (mSlot >= kSlots)   // a ring: takeSlot waits for the submit that used a slot last
		mSlot = 0;
}

// Whether a draw in flight draws into texture `id`: the CPU must not read it before they are done.
bool RDNA4PvHost::drawing(uint32_t task, uint32_t id) const
{
	const uint32_t key = task << 16 | (id & 0xffff);

	for (uint32_t i = 0; i < mDirtyCount; i++)
		if (mDirty[i].key == key)
			return true;

	return drawnInBatch(task, id);   // put together, not submitted yet: waitDraws submits them first
}

// Whether a draw put together in the open batch (not submitted yet) draws into texture `id`.
bool RDNA4PvHost::drawnInBatch(uint32_t task, uint32_t id) const
{
	const uint32_t key = task << 16 | (id & 0xffff);

	for (uint32_t i = 0; i < mBatchDraws; i++)
		if (mBatchDirty[i] == key)
			return true;

	return false;
}

// A mapping the draw being put together uses.
void RDNA4PvHost::noteUsed(Mapping *m)
{
	if (mBuilding && mUsedMapCount < kUsedMax)
		mUsedMaps[mUsedMapCount++] = m;
}

// What the draw put together used, noted with the submit and serial it went out with (only ever later than noted while it was built).
void RDNA4PvHost::markUsed(uint64_t submit, uint64_t serial)
{
	for (uint32_t i = 0; i < mUsedMapCount; i++)
		mUsedMaps[i]->submit = mUsedMaps[i]->submit > submit ? mUsedMaps[i]->submit : submit;

	for (uint32_t i = 0; i < mUsedShadowCount; i++)
		if (mUsedShadows[i]->serial != ~0ull && mUsedShadows[i]->serial < serial)
			mUsedShadows[i]->serial = serial;

	if (mBuildSlot < kSlots && mSlotSubmit[mBuildSlot] < submit)
		mSlotSubmit[mBuildSlot] = submit;

	for (uint32_t i = 0; i < kPoolChunks; i++)
		if ((mUsedChunks & 1u << i) && mPoolChunkSubmit[i] < submit)
			mPoolChunkSubmit[i] = submit;

	mBuilding = false;
}

// A misc and IB slot for a submit: in turn, and once the submit that used it last is done.
uint32_t RDNA4PvHost::takeSlot()
{
	readyDraws();

	const uint32_t slot = mSlot++;

	waitSubmit(mSlotSubmit[slot]);
	mSlotSubmit[slot] = nextSubmit();

	return slot;
}

// A draw's, clear's or copy's stream added to the batch (false: submit it alone). Its target is dirty from now on (drawing()); a copy
// (task and target 0) has none.
bool RDNA4PvHost::batchDraw(const uint32_t *ib, uint32_t dwords, uint32_t task, uint32_t target)
{
	uint64_t cpu = 0;

	if ((gInPlace & 512) || profiling() || dwords * 4 > kBatchBytes)
		return false;

	if (!mBatchIb.handle && gCompute->rtAllocHost(this, kernel_task, kBatchBytes * kBatchSlots, RDNA4_HOST_EXECUTABLE, mBatchIb.handle, mBatchIb.gpu,
	                                              cpu) == kIOReturnSuccess)
		mBatchIb.cpu = reinterpret_cast<uint8_t *>(cpu);

	if (!mBatchIb.cpu)
		return false;

	if (mBatchDraws == kBatchDraws || (mBatchDwords + dwords) * 4 > kBatchBytes)
		flushBatch();

	const uint32_t slot = mBatchSlot % kBatchSlots;

	if (!mBatchDraws && mBatchFence[slot] && !gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(mBatchFence[slot])))
		waitFor(mBatchFence[slot]);   // the slot's IB still read by the card

	mBatchedAt = mBatchIb.gpu + static_cast<uint64_t>(slot) * kBatchBytes + mBatchDwords * 4;
	memcpy(mBatchIb.cpu + static_cast<uint64_t>(slot) * kBatchBytes + mBatchDwords * 4, ib, dwords * 4);
	mBatchDwords += dwords;
	mBatchDirty[mBatchDraws++] = task << 16 | (target & 0xffff);

	return true;
}

// The draws put together submitted as one IB, left in flight; their targets dirty until it is done.
void RDNA4PvHost::flushBatch()
{
	const uint32_t slot = mBatchSlot % kBatchSlots, draws = mBatchDraws, dwords = mBatchDwords;
	uint32_t dirty[kBatchDraws];
	uint64_t fence = 0;

	if (!draws || mFlushing)
		return;

	// closed before anything below can wait (and so flush again)
	memcpy(dirty, mBatchDirty, draws * 4);
	mBatchSlot++;
	mBatchDwords = 0;
	mBatchDraws = 0;
	mFlushing = true;
	__sync_synchronize();   // seen by the card (snooped) before the submit
	roomForDraw();

	const IOReturn r = submitGfx(mBatchIb.gpu + static_cast<uint64_t>(slot) * kBatchBytes, dwords, fence);

	mFlushing = false;

	if (r != kIOReturnSuccess) {
		if (mGfxHangLines++ < 12)
			pvstat("host: render: a batch of %u draws not submitted (0x%x)", draws, r);
		return;
	}

	mDrawSerial++;
	flying(fence, "batch");
	mBatchFence[slot] = fence;

	for (uint32_t i = 0; i < draws; i++)
		if (dirty[i])   // not a copy's
			dirtied(dirty[i] >> 16, dirty[i] & 0xffff, fence);
}

// GCR_CNTL: GLK, GLV and GL1 invalidated (ACQUIRE_MEM): what the card wrote outside a shader's caches read fresh by the work after it.
static constexpr uint32_t kGcrShaderCaches = 1u << 7 | 1u << 8 | 1u << 9;

// A dispatch of a translated kernel put into the batch (false: the runtime's own dispatch takes it). After it the compute work is waited
// for and the shader caches dropped, so that the draws after it read what it wrote (GL's fixed indices).
bool RDNA4PvHost::batchDispatch(const Jit &j, const uint8_t *args, uint32_t argBytes, const uint32_t groups[3], const uint32_t groupSize[3])
{
	static constexpr uint32_t kMaxDwords = 64;
	static constexpr uint32_t kCsPartialFlush = 7 | 4u << 8;   // EVENT_WRITE CS_PARTIAL_FLUSH, EVENT_INDEX 4
	const uint64_t *l = j.launch;
	const uint32_t rsrc2 = static_cast<uint32_t>(l[4]);
	const uint32_t bytes = (static_cast<uint32_t>(l[1] > argBytes ? l[1] : argBytes) + 3) & ~3u;
	uint64_t cpu = 0;

	// what only the runtime's dispatch does goes to it: scratch (RSRC2 bit 0), user SGPRs other than the kernarg pointer, LDS beyond a group's
	if ((gInPlace & 512) || profiling() || !mBatchIb.cpu || !l[8] || (rsrc2 & 1) || (rsrc2 >> 1 & 31) != 2 || bytes > kDispatchArgs || l[7] > 65536)
		return false;

	if (!mDispatchArgs.handle && gCompute->rtAllocHost(this, kernel_task, kDispatchArgs * kBatchDraws * kBatchSlots, 0, mDispatchArgs.handle,
	                                                   mDispatchArgs.gpu, cpu) == kIOReturnSuccess)
		mDispatchArgs.cpu = reinterpret_cast<uint8_t *>(cpu);

	if (!mDispatchArgs.cpu)
		return false;

	if (mBatchDraws == kBatchDraws || (mBatchDwords + kMaxDwords) * 4 > kBatchBytes)
		flushBatch();

	const uint32_t slot = mBatchSlot % kBatchSlots;

	if (!mBatchDraws && mBatchFence[slot] && !gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(mBatchFence[slot])))
		waitFor(mBatchFence[slot]);   // the slot's IB and kernargs still read by the card

	const uint64_t at = static_cast<uint64_t>(slot * kBatchDraws + mBatchDraws) * kDispatchArgs;

	memset(mDispatchArgs.cpu + at, 0, bytes);   // zero up to the kernel's size (hidden arguments), as the runtime's dispatch
	memcpy(mDispatchArgs.cpu + at, args, argBytes);

	const uint64_t argsGpu = mDispatchArgs.gpu + at;
	const uint32_t zero = 0, all[2] = {0xffffffffu, 0xffffffffu}, none4[4] = {}, start[3] = {};
	const uint32_t pgm[2] = {static_cast<uint32_t>(l[8] >> 8), static_cast<uint32_t>(l[8] >> 40)};
	const uint32_t rsrc[3] = {static_cast<uint32_t>(l[3]), (rsrc2 & ~GfxReg::kRsrc2LdsMask) | GfxReg::ldsSizeField(static_cast<uint32_t>(l[7])),
	                          static_cast<uint32_t>(l[5])};
	const uint32_t user[2] = {static_cast<uint32_t>(argsGpu), static_cast<uint32_t>(argsGpu >> 32)};
	uint32_t ib[kMaxDwords], n = 0;

	// as scaleFrame's (the runtime's launch's), with its end
	n += Pm4::acquireMem(ib + n, Pm4::kGcrMemSync);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_PGM_LO, pgm, 2);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_PGM_RSRC1, rsrc, 2);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_PGM_RSRC3, &rsrc[2], 1);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_RESOURCE_LIM, &zero, 1);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_TMPRING, &zero, 1);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_THREAD_SE0, all, 2);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_THREAD_SE2, all, 2);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_THREAD_SE4, none4, 4);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_START_X, start, 3);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_NUM_THREAD_X, groupSize, 3);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_USER_DATA0, user, 2);
	n += Pm4::dispatchDirect(ib + n, groups[0], groups[1], groups[2],
	                         Pm4::kDispatchShaderEn | Pm4::kDispatchForceStart0 | (l[6] & (1u << 10) ? Pm4::kDispatchWave32 : 0));
	n += Pm4::eventWrite(ib + n, kCsPartialFlush);
	n += Pm4::acquireMem(ib + n, kGcrShaderCaches);

	return batchDraw(ib, n, 0, 0);
}

// A range a dispatch in the batch writes (a buffer whole: GL's index ring is written at another offset by each). A full list drops the
// ranges whose batch is done first. With 32 and emptied only by waiting for all draws, kitty's scrolling waited 3158 times in 5 s for it
// (each of GL's draws a new index buffer), three quarters of the host's waits (2026-11-14).
void RDNA4PvHost::noteRingWrite(uint32_t task, uint64_t va, uint64_t len)
{
	const uint64_t submit = mSubmits + 1;
	auto widen = [this](uint64_t at, uint64_t bytes, bool first) {   // the span ringWritten checks first
		mRingLo = first || at < mRingLo ? at : mRingLo;
		mRingHi = first || at + bytes > mRingHi ? at + bytes : mRingHi;
	};

	for (uint32_t i = 0; i < mRingWriteCount; i++)
		if (mRingWrites[i].task == task && mRingWrites[i].va == va && mRingWrites[i].len == len) {
			mRingWrites[i].submit = submit;
			return;
		}

	if (mRingWriteCount == kRingWrites) {
		uint32_t kept = 0;

		for (uint32_t i = 0; i < mRingWriteCount; i++) {
			const RingWrite &w = mRingWrites[i];
			const bool done = w.submit <= mSubmits && (!mPending || mSubmits - w.submit >= kInFlight ||
			                                           gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(mSubmitFence[w.submit % kSubmitFences])));

			if (done)
				continue;

			widen(w.va, w.len, !kept);
			mRingWrites[kept++] = w;
		}

		mRingWriteCount = kept;
	}

	if (mRingWriteCount == kRingWrites)
		waitDraws();   // clears them

	widen(va, len, !mRingWriteCount);
	mRingWrites[mRingWriteCount++] = {task, va, len, submit};
}

bool RDNA4PvHost::ringWritten(uint32_t task, uint64_t va, uint64_t len) const
{
	if (va >= mRingHi || va + len <= mRingLo)
		return false;

	for (uint32_t i = 0; i < mRingWriteCount; i++)
		if (mRingWrites[i].task == task && va < mRingWrites[i].va + mRingWrites[i].len && mRingWrites[i].va < va + len)
			return true;

	return false;
}

// M1: a command's payload as dwords (up to 32), to work its layout out against what the guest asked for (tools/metal/m1/mtlprobe.m).
void RDNA4PvHost::dumpPayload(const char *tag, const pvstream::FifoCommand &c, const uint8_t *cmd) {
	const uint32_t bytes = c.length - c.payloadOffset, words = bytes / 4 < 32 ? bytes / 4 : 32;
	char line[32 * 9 + 1];
	for (uint32_t i = 0; i < words; i++) {
		uint32_t w;
		memcpy(&w, cmd + c.payloadOffset + i * 4, 4);
		snprintf(line + i * 9, 10, " %08x", w);
	}
	line[words * 9] = 0;
	pvlog("host: %s cmd 0x%02x payload (%u bytes):%s%s", tag, c.id, bytes, line, bytes / 4 > words ? " ..." : "");
}

// M1: the non-zero qwords of one guest page (read-only), for pages the protocol names as RAM (a task's page-table root).
void RDNA4PvHost::dumpPage(const char *what, uint32_t pfn) {
	if (!pfn || pfn >= (1u << 28))   // 1 TiB of physical address space at most
		return;
	IOMemoryMap *m = mapPhys(static_cast<IOPhysicalAddress>(pfn) << 12, 0x1000);
	if (!m) {
		pvlog("host: %s page 0x%x: cannot map", what, pfn);
		return;
	}
	const volatile uint64_t *q = reinterpret_cast<const volatile uint64_t *>(m->getVirtualAddress());
	char line[220];
	int len = 0;
	unsigned nonzero = 0;
	for (unsigned i = 0; i < 512; i++) {
		const uint64_t v = q[i];
		if (!v)
			continue;
		if (nonzero++ < 8 && len < 180)
			len += snprintf(line + len, sizeof(line) - static_cast<size_t>(len), " [%u]=%llx", i, v);
	}
	line[len < static_cast<int>(sizeof(line)) ? len : static_cast<int>(sizeof(line)) - 1] = 0;
	pvlog("host: %s page 0x%x: %u non-zero qwords%s", what, pfn, nonzero, nonzero ? line : "");
	m->release();
}

// A task's GPU page table (measured on the rig, 2026-10-21; DefineHostTask names the root): the root page is a header whose first dword is the page
// number of the top table (then 3, ..., the dword at +0x18 = 4, the top table's entry count for the 16 GiB space); below it three tables of dwords:
// top [va >> 32], middle [(va >> 22) & 1023], leaf [(va >> 12) & 1023]. A leaf entry is the data page's number, | 0x80000000 if the GPU
// may write the page: WindowServer's read-only textures (resource type 3) have entries without it (2026-11-04); the upper two levels hold
// bare page numbers. 0 = not mapped. With `write` only writable pages.
uint32_t RDNA4PvHost::guestPfn(uint32_t task, uint64_t va, bool write) {
	const unsigned index[4] = {0, static_cast<unsigned>(va >> 32) & 1023, static_cast<unsigned>(va >> 22) & 1023, static_cast<unsigned>(va >> 12) & 1023};
	uint32_t pfn = mTaskRoot[task & 63];
	for (unsigned level = 0; level < 4 && pfn; level++)
		pfn = tableEntry(pfn, index[level]);
	return !write || (pfn & 0x80000000u) ? pfn & 0x0fffffffu : 0;
}

// The physical addresses of `count` pages of a task's GPU space from `va` (page-aligned) as guestPfn finds them for reading, each leaf table
// walked to once for all of its pages (a page each would map 4 table pages: 32768 mappings for a 4K target); false if one is not mapped.
// `writable`: whether the table lets the GPU write all of them (bit 31, as guestPfn checks for a write).
bool RDNA4PvHost::guestPages(uint32_t task, uint64_t va, uint64_t count, uint64_t *pages, bool *writable) {
	if (writable)
		*writable = true;

	for (uint64_t i = 0; i < count;) {
		const uint64_t at = va + (i << 12);
		const unsigned index[3] = {0, static_cast<unsigned>(at >> 32) & 1023, static_cast<unsigned>(at >> 22) & 1023};
		uint32_t pfn = mTaskRoot[task & 63];

		for (unsigned level = 0; level < 3 && pfn; level++)
			pfn = tableEntry(pfn, index[level]);

		if (!pfn || pfn >= (1u << 28))
			return false;

		IOMemoryMap *map;
		const uint8_t *leaf = physBytes(static_cast<uint64_t>(pfn) << 12, 0x1000, false, map);
		const volatile uint32_t *entry = reinterpret_cast<const volatile uint32_t *>(leaf);
		bool ok = leaf != nullptr;

		for (uint32_t e = static_cast<uint32_t>(at >> 12) & 1023; e < 1024 && i < count && ok; e++, i++) {
			const uint32_t pte = entry[e];

			pages[i] = static_cast<uint64_t>(pte & 0x0fffffffu) << 12;   // a 28-bit page number: 1 TiB of physical memory
			ok = pages[i] != 0;

			if (writable && !(pte & 0x80000000u))
				*writable = false;
		}

		OSSafeReleaseNULL(map);

		if (!ok)
			return false;
	}

	return true;
}

// M1: `len` bytes (<= 256) of a task's GPU address space, as dwords, 16 per line.
void RDNA4PvHost::dumpGuest(uint32_t task, uint64_t va, uint32_t len) {
	uint32_t w[64];
	len = len < sizeof(w) ? len : static_cast<uint32_t>(sizeof(w));
	if (!readGuest(task, va, reinterpret_cast<uint8_t *>(w), len)) {
		pvlog("host: task %u gpu va 0x%llx (%u bytes) is not mapped", task, va, len);
		return;
	}
	pvlog("host: task %u gpu va 0x%llx, %u bytes:", task, va, len);
	for (uint32_t i = 0; i < len / 4; i += 16) {
		char line[16 * 9 + 1];
		uint32_t n = 0;
		for (uint32_t k = i; k < i + 16 && k < len / 4; k++, n++)
			snprintf(line + n * 9, 10, " %08x", w[k]);
		line[n * 9] = 0;
		pvlog("host:   +0x%03x:%s", i * 4, line);
	}
}

// M1: [va, va + len) of a task's GPU address space, page by page through its page table, copied out (or, for writeGuest, in); false at the first
// page that is not mapped.
bool RDNA4PvHost::copyGuest(uint32_t task, uint64_t va, uint8_t *buf, uint32_t len, bool toGuest) {
	if (mRingWriteCount && ringWritten(task, va, len))   // a dispatch in the batch writes it: done first
		waitDraws();

	while (len) {
		const uint32_t off = static_cast<uint32_t>(va & 0xfff);
		const uint32_t take = len < 0x1000 - off ? len : 0x1000 - off;
		const uint32_t pfn = guestPfn(task, va, toGuest);
		IOMemoryMap *map = nullptr;
		uint8_t *at = pfn ? physBytes((static_cast<uint64_t>(pfn) << 12) + off, take, toGuest, map) : nullptr;

		if (!at)
			return false;

		if (toGuest)
			memcpy(at, buf, take);
		else
			memcpy(buf, at, take);

		OSSafeReleaseNULL(map);
		buf += take;
		va += take;
		len -= take;
	}

	return true;
}

namespace {
struct ExecTally {
	const char *segment;
	uint32_t commands, unknown, lines;
	bool listing;                       // every command logged (the first command buffers of a task)
	RDNA4PvHost *host;
	uint32_t task;
	uint32_t pipeline;                  // Compute.setComputePipelineState
	uint32_t target, renderPipeline;    // Render: colour attachment 0's texture (writeDescriptor), setRenderPipelineState
	uint32_t attachments[8];            // Render: all eight colour attachments' textures (writeDescriptor; 0 = none)
	uint32_t resolve[8][2];             // Render: {texture, resolve texture} the pass resolves at its end (writeDescriptor; 0 = none)
	uint32_t resolvable[8][2];          // the same for each attachment with a resolve texture, whatever its store action (setColorStoreAction)
	RDNA4PvHost::Bindings stage[2];     // Render.setVertexBuffers, setFragmentBuffers
	uint32_t blendColor[4];             // Render.setBlendColorRed: four floats' bits
	uint64_t viewport[6];               // Render.setViewport: originX, originY, width, height, znear, zfar as doubles' bits
	bool viewportSet;                   // since the encoder began (writeDescriptor); else the whole target
	uint64_t scissor[4];                // Render.setScissorRect: x, y, width, height in pixels
	bool scissorSet;                    // as viewportSet
	uint32_t stencil, stencilState, stencilRef[2];   // Render: the pass's stencil texture, setDepthStencilState, setStencilFrontReferenceValue
	uint32_t depth;                     // Render: the pass's depth texture
	RDNA4PvHost::Bindings compute;      // Compute.setBuffers
};
// The bytes of the draws execSink runs, by command (0: not a draw it runs).
uint32_t drawBytes(uint32_t id) {
	switch (id) {
	case 0x001: case 0x003: return 8;
	case 0x005: case 0x007: return 12;
	case 0x009: return 16;
	case 0x000: case 0x00b: case 0x01d: return 20;
	case 0x006: return 24;
	case 0x002: case 0x011: return 28;
	case 0x008: return 32;
	case 0x004: return 36;
	case 0x00a: case 0x01c: return 48;
	default: return 0;
	}
}

void execSink(void *user, uint32_t id, const char *name, const uint8_t *payload, uint32_t bytes, size_t offset) {
	auto *t = static_cast<ExecTally *>(user);
	t->commands++;
	if (!name)
		t->unknown++;
	if (t->listing) {
		uint32_t w[4] = {};
		memcpy(w, payload, bytes < sizeof(w) ? bytes : sizeof(w));
		pvlog("host:   stream: task %u %s cmd 0x%03x %s, %u bytes: %08x %08x %08x %08x", t->task, t->segment, id, name ? name : "?", bytes, w[0], w[1], w[2], w[3]);
	}
	if (id == 0x132 || id == 0x13e || (id >= 0x12c && id <= 0x12f))
		t->host->runBlit(t->task, id, payload, bytes);
	else if (id == 0x01a) {
		t->target = t->host->runRenderPass(t->task, payload, bytes);
		// {u32 texture, u32 resolve texture, u16 level, slice, depth plane, resolve level, resolve slice, resolve depth plane, u16 load
		// action, u16 store action, u16 store options, double clear colour[4]} 0x3c apart from 0x4c (AppleParavirtGPUMetal's writeDescriptor,
		// Tahoe 26.6.2); a plain view's own texture
		for (uint32_t k = 0; k < 8; k++)
			if (0x4c + 0x3c * k + 0x18 <= bytes) {
				const uint8_t *a = payload + 0x4c + 0x3c * k;
				uint16_t level, resolveLevel, store;
				uint32_t resolve;
				memcpy(&t->attachments[k], a, 4);
				memcpy(&resolve, a + 4, 4);
				memcpy(&level, a + 8, 2);
				memcpy(&resolveLevel, a + 0xe, 2);
				memcpy(&store, a + 0x16, 2);
				// MTLStoreActionMultisampleResolve, StoreAndMultisampleResolve: the multisampled texture is drawn as one sample, so its
				// resolve is a copy (level 0, as Blit.copyFromTexture's); the Sequoia and Macintosh wallpapers' drawables were never written (black)
				const bool resolvable = resolve && !level && !resolveLevel, resolves = (store == 2 || store == 3) && resolvable;
				t->resolve[k][0] = resolves ? t->attachments[k] : 0;
				t->resolve[k][1] = resolves ? resolve : 0;
				t->resolvable[k][0] = resolvable ? t->attachments[k] : 0;
				t->resolvable[k][1] = resolvable ? resolve : 0;
				t->attachments[k] = t->host->viewParent(t->task, t->attachments[k]);
				if (level > 15)   // a level past 15: no attachment (its draws refused)
					t->attachments[k] = 0;
				else if (t->attachments[k])   // its mip level as bits 24-27 (kTargetId)
					t->attachments[k] |= static_cast<uint32_t>(level) << 24;
			} else {
				t->attachments[k] = 0;
				t->resolve[k][0] = t->resolve[k][1] = 0;
				t->resolvable[k][0] = t->resolvable[k][1] = 0;
			}
		if (t->target == (t->attachments[0] & kTargetId))
			t->target = t->attachments[0];
		t->viewportSet = false;
		t->scissorSet = false;

		// the stencil attachment {u32 texture at +0x28, u16 load action at +0x3c, u32 clear value at +0x44} (AppleParavirtGPUMetal's
		// PGSerializerRenderCommandEncoder, Tahoe 26.6.2), the depth attachment the same from +0 with a double clear value
		uint16_t load = 0, depthLoad = 0;
		uint32_t clear = 0;
		uint64_t depthClear = 0;
		t->stencil = t->depth = 0;
		if (bytes >= 0x48) {
			memcpy(&t->depth, payload, 4);
			memcpy(&depthLoad, payload + 0x14, 2);
			memcpy(&depthClear, payload + 0x1c, 8);
			memcpy(&t->stencil, payload + 0x28, 4);
			memcpy(&load, payload + 0x3c, 2);
			memcpy(&clear, payload + 0x44, 4);
		}
		// a view's own texture: the buffers on the card are the texture's, which a shader may sample (MoltenVK draws vkQuake's depth
		// through a view, 291, and its kernels and passes read the texture, 293)
		t->depth = t->depth ? t->host->viewedTexture(t->task, t->depth) : 0;
		t->stencil = t->stencil ? t->host->viewedTexture(t->task, t->stencil) : 0;
		t->stencilState = 0;
		t->stencilRef[0] = t->stencilRef[1] = 0;
		if (t->stencil)
			t->host->stencilPass(t->task, t->stencil, 1, load, (clear & 0xff) * 0x01010101u);
		if (t->depth)
			t->host->stencilPass(t->task, t->depth, 4, depthLoad, doubleAsFloat(depthClear));

		static uint32_t depthLines;

		if (t->depth && depthLines++ < 8)
			pvstat("host: render: task %u: a pass with depth texture %u, load action %u, clear 0x%08x", t->task, t->depth, depthLoad,
			       doubleAsFloat(depthClear));
	}
	else if (id == 0x066 && bytes >= 8) {
		// Render.setColorStoreAction {u32 action, u32 index}: a store action given at the pass's end (MoltenVK starts its passes with an
		// unknown one: vkQuake's world was never resolved into the texture its frame is made from, the world black); a resolve (2, 3) of an
		// attachment with a resolve texture as writeDescriptor's, anything else none
		uint32_t action, index;
		memcpy(&action, payload, 4);
		memcpy(&index, payload + 4, 4);
		if (index < 8) {
			const bool resolves = (action == 2 || action == 3) && t->resolvable[index][0];
			t->resolve[index][0] = resolves ? t->resolvable[index][0] : 0;
			t->resolve[index][1] = resolves ? t->resolvable[index][1] : 0;
		}
	}
	else if (id == 0x068 && bytes >= 4)   // Render.setDepthStencilState {u32 state id}
		memcpy(&t->stencilState, payload, 4);
	else if (id == 0x077 && bytes >= 8)   // Render.setStencilFrontReferenceValue {u32 front, u32 back}
		memcpy(t->stencilRef, payload, 8);
	else if (id == 0x074 && bytes >= 4) {   // Render.setRenderPipelineState {u32 pipeline id}
		memcpy(&t->renderPipeline, payload, 4);
		t->host->describeRenderPipeline(t->task, t->renderPipeline);
	} else if (drawBytes(id) && bytes >= drawBytes(id)) {
		// The draws (measured, docs/m1-stream.md s.5b; rdna4-mtlindexed 2026-11-05; the rest from AppleParavirtGPUMetal's
		// PGSerializerRenderCommandEncoder, Tahoe 26.6.2, 2026-11-11). drawPrimitives: 0x001 {u32 type, u16 start, u16 count}, 0x000 {u32 type,
		// u64 start, u64 count}; with instances 0x003 {u16 start, count, instances, type}, 0x002 {u64 start, count, instances, u16 type}; with
		// a base instance 0x005 {u16 start, count, instances, base instance, u16 type, u16 not read}, 0x004 {u64 start, count, instances, base instance,
		// u16 type}. drawIndexedPrimitives {u16 type, u16 index type (1: 32-bit), u32 index buffer, ...}: 0x007 {u16 count, u16 offset}, 0x006
		// {u64 count, u64 offset}; with instances 0x009 {u16 count, offset, instances}, 0x008 {u64 count, offset, instances}; with a base vertex
		// and base instance 0x00b and 0x01d {u16 offset, count, instances, i16 base vertex, u16 base instance}, 0x00a and 0x01c {u64 offset,
		// count, instances, i64 base vertex, u64 base instance}. The offsets include the index buffer's offset in its parent resource.
		uint64_t wide = 0;   // the upper halves of the 64-bit fields
		auto field = [&](uint32_t at, uint32_t size) {
			uint64_t v = 0;
			memcpy(&v, payload + at, size);
			wide |= v >> 32;
			return static_cast<uint32_t>(v);
		};
		auto signedField = [&](uint32_t at, uint32_t size) {   // the base vertex: within 32 bits as a signed value
			int64_t v = 0;
			memcpy(&v, payload + at, size);
			if (size == 2)
				v = static_cast<int16_t>(v);
			wide |= v < INT32_MIN || v > INT32_MAX;
			return static_cast<uint32_t>(v);
		};
		RDNA4PvHost::Draw d = {};
		d.instances = 1;
		bool culled = false;   // an indirect draw its arguments leave empty: nothing to draw, not a draw refused
		if (id <= 0x005) {
			const uint32_t w = id & 1 ? 2 : 8;   // the odd ones carry u16 fields
			if (id <= 0x001) {
				d.type = field(0, 4);
				d.start = field(4, w);
				d.count = field(4 + w, w);
			} else {
				d.start = field(0, w);
				d.count = field(w, w);
				d.instances = field(2 * w, w);
				if (id >= 0x004)
					d.baseInstance = field(3 * w, w);
				// a u16 also in 0x005: vkQuake's draws through MoltenVK carry 0x0004 or 0x010a above it (Tahoe 26.6.2)
				d.type = field((id >= 0x004 ? 4 : 3) * w, 2);
			}
		} else {
			d.type = field(0, 2);
			d.indexBytes = field(2, 2) ? 4 : 2;
			d.indexBuffer = field(4, 4);
			if (id == 0x011) {
				// drawIndexedPrimitives:indexType:indexBuffer:indexBufferOffset:indirectBuffer:indirectBufferOffset: {u16 type, u16 index type,
				// u32 index buffer, u32 indirect buffer, u64 index buffer offset, u64 indirect offset} (vkQuake's world, Tahoe 26.6.2); its
				// arguments from the indirect buffer, which kernels before it wrote (none read: no vertices, not run)
				uint32_t a[5] = {};

				if (t->host->indirectArgs(t->task, field(8, 4), field(20, 8), a)) {
					d.count = a[0];
					d.instances = a[1];
					d.indexOffset = field(12, 8) + a[2] * d.indexBytes;
					d.start = a[3];   // the base vertex, signed as 0x00a's
					d.baseInstance = a[4];
					culled = !a[0] || !a[1];
				} else {
					d.count = 0;
				}
			} else if (id == 0x00b || id == 0x01d || id == 0x00a || id == 0x01c) {
				const uint32_t w = id == 0x00b || id == 0x01d ? 2 : 8;
				d.indexOffset = field(8, w);
				d.count = field(8 + w, w);
				d.instances = field(8 + 2 * w, w);
				d.start = signedField(8 + 3 * w, w);
				d.baseInstance = field(8 + 4 * w, w);
			} else {
				const uint32_t w = id & 1 ? 2 : 8;
				d.count = field(8, w);
				d.indexOffset = field(8 + w, w);
				if (id >= 0x008)
					d.instances = field(8 + 2 * w, w);
			}

			// 0x009's instances are a u16 as 0x003's and 0x005's: RenderBox's plane draws on Tahoe carry 0x0202 above them (0x02020001), and
			// taken whole 33685505 instances of a quad held the ring until it was given up (2026-11-10). What the upper half is: logged.
			static uint32_t upperLines;

			if (id == 0x009 && field(14, 2) && upperLines++ < 8)
				pvstat("host: render: task %u pipeline %u: drawIndexedPrimitives with 0x%04x above its %u instance(s)", t->task,
				       t->renderPipeline, field(14, 2), d.instances);
		}
		if (wide)
			d.type = ~0u;   // beyond 32 bits: refused as an unknown primitive

		static uint32_t typeLines;   // diag: what the "unknown primitive type" draws carry

		if (d.type > 4 && typeLines++ < 12) {
			uint32_t w[12] = {};
			memcpy(w, payload, drawBytes(id) < sizeof(w) ? drawBytes(id) : sizeof(w));
			pvstat("host: render: task %u pipeline %u: draw 0x%03x (%u bytes, wide %d) type 0x%x: %08x %08x %08x %08x %08x %08x %08x %08x %08x",
			       t->task, t->renderPipeline, id, bytes, wide != 0, d.type, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8]);
		}
		memcpy(d.blendColor, t->blendColor, sizeof(d.blendColor));
		memcpy(d.attachments, t->attachments, sizeof(d.attachments));
		memcpy(d.viewport, t->viewport, sizeof(d.viewport));
		d.viewportSet = t->viewportSet;
		memcpy(d.scissor, t->scissor, sizeof(d.scissor));
		d.scissorSet = t->scissorSet;
		d.stencil = t->stencil;
		d.stencilState = t->stencilState;
		d.depth = t->depth;
		memcpy(d.stencilRef, t->stencilRef, sizeof(d.stencilRef));
		const uint64_t start = nowNs();
		if (!culled)
			t->host->runDraw(t->task, t->target, t->renderPipeline, d, t->stage);
		t->host->noteDraw(nowNs() - start);
	} else if ((id == 0x0cb || id == 0x07d || id == 0x06e) && bytes >= 8) {
		// Compute.setBuffers, Render.setVertexBuffers, setFragmentBuffers {u32 first index, u32 count, count x {u32 resource id, u64 offset}}
		// (measured, docs/m1-stream.md s.5b; setBytes is setBuffers on a driver buffer)
		RDNA4PvHost::Bindings &g = id == 0x0cb ? t->compute : t->stage[id == 0x06e];
		uint32_t first, count;
		memcpy(&first, payload, 4);
		memcpy(&count, payload + 4, 4);
		for (uint32_t k = 0; k < count && first + k < RDNA4_MTLC_MAX_BUFFERS && 8 + 12 * (k + 1) <= bytes; k++) {
			memcpy(&g.buffer[first + k], payload + 8 + 12 * k, 4);
			memcpy(&g.offset[first + k], payload + 12 + 12 * k, 8);
		}
	} else if ((id == 0x082 && bytes >= 48) || (id == 0x083 && bytes >= 4 + 48 && payload[0])) {
		// Render.setViewport {double originX, originY, width, height, znear, zfar}; setViewports {u32 count, count x the same}: its first
		// (AppleMetalOpenGLRenderer's, height negative: GL's y up)
		memcpy(t->viewport, payload + (id == 0x083 ? 4 : 0), sizeof(t->viewport));
		t->viewportSet = true;
	} else if ((id == 0x075 && bytes >= 32) || (id == 0x076 && bytes >= 8 + 32 && payload[0])) {
		// Render.setScissorRect {u64 x, y, width, height}; setScissorRects {u64 count, count x the same}: its first
		memcpy(t->scissor, payload + (id == 0x076 ? 8 : 0), sizeof(t->scissor));
		t->scissorSet = true;
	} else if (id == 0x065 && bytes >= 16) {   // Render.setBlendColorRed {float red, green, blue, alpha}
		memcpy(t->blendColor, payload, 16);
	} else if ((id == 0x072 || id == 0x070 || id == 0x081 || id == 0x07f || id == 0x0ce || id == 0x0cc) && bytes >= 8) {
		// Render.setFragmentTextures / setFragmentSamplerStates {u32 first index, u32 count, count x u32 resource id} (measured), and
		// setVertexTextures / setVertexSamplerStates (the same layout assumed, not measured: the rig is down, 2026-10-26), and
		// Compute.setTextures / setSamplerStates (the same layout, seen in the rig's log on 2026-10-22)
		uint32_t first, count;
		memcpy(&first, payload, 4);
		memcpy(&count, payload + 4, 4);
		const bool compute = id == 0x0ce || id == 0x0cc;
		RDNA4PvHost::Bindings &g = compute ? t->compute : t->stage[id == 0x072 || id == 0x070];
		const bool textures = id == 0x072 || id == 0x081 || id == 0x0ce;
		uint32_t *to = textures ? g.texture : g.sampler;
		for (uint32_t k = 0; k < count && first + k < (textures ? RDNA4_MTLC_TEXTURES : 16) && 8 + 4 * (k + 1) <= bytes; k++)
			memcpy(&to[first + k], payload + 8 + 4 * k, 4);
	} else if ((id == 0x0cf || id == 0x07e || id == 0x06f) && bytes >= 12) {   // the set...BufferOffset of each: {u32 index, u64 offset}
		RDNA4PvHost::Bindings &g = id == 0x0cf ? t->compute : t->stage[id == 0x06f];
		uint32_t index;
		memcpy(&index, payload, 4);
		if (index < RDNA4_MTLC_MAX_BUFFERS)
			memcpy(&g.offset[index], payload + 4, 8);
	} else if (id == 0x0d0 && bytes >= 4) {
		memcpy(&t->pipeline, payload, 4);
	} else if ((id == 0x0ca || id == 0x0c8) && bytes >= 48) {
		// Compute.dispatchThreads {u64 threads[3], u64 per group[3]}; dispatchThreadgroups {u64 groups[3], u64 per group[3]}: whole groups
		uint64_t size[6];
		memcpy(size, payload, sizeof(size));
		for (unsigned d = 0; d < 3 && id == 0x0c8; d++)
			size[d] *= size[d + 3];
		t->host->runCompute(t->task, t->pipeline, t->compute, size);
	}
	if (t->lines++ >= 80)
		return;
	char hex[6 * 9 + 1];
	uint32_t n = 0;
	for (; n < 6 && n * 4 + 4 <= bytes; n++) {
		uint32_t w;
		memcpy(&w, payload + n * 4, 4);
		snprintf(hex + n * 9, 10, " %08x", w);
	}
	hex[n * 9] = 0;
	pvlog("host:   stream %s +0x%zx: 0x%03x %s (%u bytes)%s%s", t->segment, offset, id, name ? name : "UNKNOWN", bytes, hex, bytes > 24 ? " ..." : "");
}

// The multisample resolves a render pass asked for (ExecTally::resolve), at its end.
void resolvePass(ExecTally &t)
{
	for (auto &r : t.resolve) {
		if (!r[0])
			continue;

		t.host->flushHeld();   // what the pass drew, out of its held target first

		static uint32_t lines;
		t.host->resolveMsaa(t.task, r[0]);   // a multisampled attachment's samples into its texture first (none: drawn there as one sample)
		const bool ok = t.host->copyWholeTexture(t.task, r[0], r[1]);

		if (!ok || lines++ < 4)
			pvstat("host: render: task %u: texture %u resolved into %u: %s", t.task, r[0], r[1], ok ? "done" : "NOT done");

		r[0] = r[1] = 0;
	}
}
} // namespace

// M1: one command buffer of an ExecIndirect, decoded: segments {u32 length, u8 type, u8 continuation, u8 flags, u8 0}, in them stream commands
// {u32 id, u32 size} + payload (docs/m1-stream.md section 4; the framing and the ids measured against tools/metal/m1/mtlprobe.m on the rig, 2026-10-21).
void RDNA4PvHost::decodeExec(uint32_t task, const uint64_t (*chunks)[2], uint32_t count) {
	ExecTally t {};   // one for all the chunks: an encoder may go on in the next
	t.host = this;
	t.task = task;
	t.listing = mListed[task & 63] < 2 && ++mListed[task & 63];
	for (uint32_t c = 0; c < count; c++) {
		const uint64_t va = chunks[c][0], len = chunks[c][1];
		static constexpr uint32_t kMaxRead = 1u << 20;   // 64 KiB dropped one of Maps' command buffers (72 KiB) whole
		const uint32_t n = len < kMaxRead ? static_cast<uint32_t>(len) : kMaxRead;
		auto *buf = static_cast<uint8_t *>(IOMalloc(n ? n : 1));
		if (!buf)
			return;
		if (!readGuest(task, va, buf, n)) {
			pvlog("host: stream: task %u command buffer at 0x%llx (%llu bytes) is not mapped", task, va, len);
			IOFree(buf, n ? n : 1);
			return;
		}
		uint32_t at = 0, segments = 0, undecoded = 0;
		while (at + 8 <= n) {
			uint32_t slen;
			memcpy(&slen, buf + at, 4);
			const uint8_t type = buf[at + 4];
			if (slen < 8 || slen > n - at) {
				undecoded = n - at;
				pvlog("host:   stream: segment framing breaks at +0x%x (length %u)", at, slen);
				break;
			}
			segments++;
			t.segment = pvstream::segmentTypeName(type);
			if (type != 5) {   // 5: the protection-options envelope, a raw u64
				const size_t ok = pvstream::walkCommands(buf + at + 8, slen - 8, false,
				    [](void *user, uint32_t id, const char *name, const uint8_t *p, uint32_t bytes, size_t offset) {
					    execSink(user, id, name, p, bytes, offset);
					    RDNA4PvHost *host = static_cast<ExecTally *>(user)->host;
					    // a VBL due while a long command buffer is worked through raised now, as between FIFO commands (consume): kitty's
					    // ran 50 ms, and the VBLs came 11 ms late on average while it scrolled, WindowServer's frames with them
					    if (host->mVblSoonest && nowNs() >= host->mVblSoonest)
						    host->pollDisplay();
				    }, &t);
				undecoded += slen - 8 - static_cast<uint32_t>(ok);
			}
			if (type == 0 && !buf[at + 5])   // a render encoder's last segment (no continuation): its resolves, after its draws
				resolvePass(t);
			at += slen;
		}
		pvlog("host: stream: task %u command buffer at 0x%llx, %llu bytes: %u segment(s), %u command(s), %u unknown, %u byte(s) undecoded%s", task, va, len,
		      segments, t.commands, t.unknown, undecoded, len > n ? " (only the first 1 MiB read)" : "");
		IOFree(buf, n ? n : 1);
	}
	flushHeld();   // the guest reads what the command buffer drew once its stamp completes
}

// M2: a buffer's GPU range, from the task's resource heap (SetResourceHeap: first 1 MiB at VA 0x1000; measured on the rig, 2026-10-21): 12-byte records
// indexed by resource id, {u32 (descriptor bytes << 8) | type, u32 descriptor address, u32 0}; a buffer (type 1) has a 16-byte descriptor
// {u64 length, u64 page number of its start} (mtlprobe's two 4 KiB buffers: {0x1000, 0x101}, {0x1000, 0x102}).
// An indirect draw's MTLDrawIndexedPrimitivesIndirectArguments {u32 index count, instance count, first index, i32 base vertex, u32 base
// instance} at offset of a buffer, read from the guest's memory: copyGuest waits for the batch first when a dispatch in it writes them
// (vkQuake's culling kernels; a dispatch run alone is done when it returns). Waiting at each, its world drew at 31 frames a second, 2200 of
// the host's 2700 waits in 5 s (2026-11-18). ponytail: a draw's own writes to the buffer are not seen (none so far); DRAW_INDEX_INDIRECT
// from the buffer on the card when the frame's one wait is too slow.
bool RDNA4PvHost::indirectArgs(uint32_t task, uint32_t buffer, uint64_t offset, uint32_t (&args)[5]) {
	uint64_t va = 0, len = 0;

	if (!bufferRange(task, buffer, &va, &len) || offset > len || len - offset < sizeof(args))
		return false;

	const bool ok = readGuest(task, va + offset, reinterpret_cast<uint8_t *>(args), sizeof(args));
	static uint32_t lines;   // diag: what the first indirect draws of a boot read

	if (lines++ < 12 || gTalk)
		pvstat("host: render: indirect draw: buffer %u +0x%llx (%llu bytes at 0x%llx): %s %u indices x %u from %u, base vertex %d, base instance %u",
		       buffer, static_cast<unsigned long long>(offset), static_cast<unsigned long long>(len), static_cast<unsigned long long>(va),
		       ok ? "read" : "NOT read", args[0], args[1], args[2], static_cast<int32_t>(args[3]), args[4]);

	return ok;
}

bool RDNA4PvHost::bufferRange(uint32_t task, uint32_t id, uint64_t *va, uint64_t *len) {
	uint32_t rec[3];
	uint64_t desc[2];
	if (!readRec(task, id, rec) || (rec[0] & 0xff) != 1 || !readDesc(task, rec, desc, sizeof(desc))) {
		pvlog("host: blit: task %u resource %u: no buffer", task, id);
		return false;
	}
	*len = desc[0];
	*va = desc[1] << 12;
	return desc[0] && desc[1] < (1ull << 36) && guestPfn(task, *va);
}

// M2: a texture's GPU range: a type-2 resource with a 116-byte descriptor, dwords {u64 size in bytes, u32 page number of its start, ...,
// [13] bytes per row, [15] width, ...} (mtlprobe's 64x64 BGRA8 render target: 0x4000 bytes at page 0x101, 0x100 per row: linear; measured
// 2026-10-21). Where the pixel format is (0x04010101 at [8]?) is still open; the first descriptors of a boot are logged.
bool RDNA4PvHost::textureRange(uint32_t task, uint32_t id, uint64_t *va, uint64_t *len, uint32_t *bytesPerRow, uint32_t *width, uint32_t *height,
                               uint32_t *format, uint32_t *storage, uint32_t level) {
	if (level)
		return levelRange(task, id, level, va, len, bytesPerRow, width, height, format, storage);
	uint32_t rec[3] = {}, desc[29];
	if (!readRec(task, id, rec) || ((rec[0] & 0xff) != 2 && (rec[0] & 0xff) != 3) || (rec[0] >> 8) < sizeof(desc) ||
	    !readDesc(task, rec, desc, sizeof(desc))) {
		if (mRenderLines++ < 24)
			pvlog("host: task %u resource %u: no texture (heap record %08x)", task, id, rec[0]);
		return false;
	}
	// a mipmapped texture's format comes after its levels, past these 29 dwords: textureSource reads them all (level 0 of an RGBA8 one
	// was drawn as BGRA8, its red and blue swapped)
	if ((desc[3] & 0xffff) > 1)
		return levelRange(task, id, 0, va, len, bytesPerRow, width, height, format, storage);
	if (mRenderLines++ < 24)
		pvlog("host: task %u texture %u: descriptor %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", task, id, desc[0],
	      desc[1], desc[2], desc[3], desc[4], desc[5], desc[6], desc[7], desc[8], desc[9], desc[10], desc[11], desc[12], desc[13], desc[14], desc[15]);
	*len = desc[0] | static_cast<uint64_t>(desc[1]) << 32;
	*va = static_cast<uint64_t>(desc[2]) << 12;

	// where in its allocation the texture starts (dwords 4-5; 0x100 for CoreAnimation's text images, measured 2026-11-05)
	const uint64_t start = desc[4] | static_cast<uint64_t>(desc[5]) << 32;

	if (start >= *len)
		return false;

	*va += start;
	*len -= start;

	if (bytesPerRow)
		*bytesPerRow = desc[13];
	if (width)
		*width = desc[15];
	if (height)
		*height = desc[16];
	if (storage)   // Metal's storage mode: 0 shared, 1 managed, 2 private (rdna4/probes/storage.swift, 2026-11-06)
		*storage = desc[25] >> 20 & 3;
	if (format) {   // {..., 0x2c, its own id, (Metal pixel format << 16) | usage} (0: not found)
		*format = 0;
		for (uint32_t j = 19; j + 1 < 29; j++)
			if (desc[j - 1] == 0x2c && desc[j] == id)
				*format = desc[j + 1] >> 16;
	}
	return *len && *len <= (1ull << 30) && guestPfn(task, *va);
}

// M4: an IOSurface-backed texture (resource type 5, 56 bytes: dword 0 the IOSurface id, dword 5 the Metal pixel format << 16 | ?, dwords 6
// and 7 width and height; apps' drawables, iTerm2's measured 2026-10-22). The host is the guest's own kernel, so the surface is found by id:
// IOSurfaceRoot::lookupSurface(root, id, task) returns it retained (IOSurface::tryRetain), but only for the surface's owner task (find_surface),
// which is read from the root's id table first. ponytail: that table is Tahoe 25G83's private layout (root +0xd0 table, +0xd8 count;
// surface +0x10 id, +0x170 owner task), read without IOSurfaceRoot's lock, and checked against the id twice; an OS update can move it (the
// draw is then refused).
struct RDNA4PvHost::Surface {
	OSObject *surface = nullptr;
	IOMemoryDescriptor *memory = nullptr;   // prepared while held
	uint64_t base = 0;
	uint32_t bytesPerRow = 0, width = 0, height = 0, format = 0;   // format: Metal's
	~Surface() {
		if (memory)
			memory->complete();
		if (surface)
			surface->release();
	}
};

// The IOSurface with id `sid`, retained, or nullptr (the root's table; the layout above, the same on Sequoia 24H232: its find_surface reads the
// owner at +0x170 too). Looked up as its owner, not as the app that draws: the ids come from resource records the guest's kernel writes
// (AppleParavirtResource::allocateRefTextureHandle puts IOSurface::getSurfaceID() of the resource's own surface first, after IOGPUFamily
// checked the app may use it) into a heap no process maps, so an app cannot name another app's surface here.
static void *retainSurface(uint32_t sid) {
	static IOService *root;   // ponytail: kept for the boot
	if (!gSurfaceFns.lookup || !sid)
		return nullptr;
	if (!root) {
		OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
		root = match ? IOService::copyMatchingService(match) : nullptr;
		OSSafeReleaseNULL(match);
	}
	const auto *r = reinterpret_cast<const uint8_t *>(root);
	const void *entry = r && sid < *reinterpret_cast<const uint32_t *>(r + 0xd8) ? (*reinterpret_cast<void *const *const *>(r + 0xd0))[sid] : nullptr;
	if (!entry || *reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(entry) + 0x10) != sid)
		return nullptr;
	return gSurfaceFns.lookup(root, sid, *reinterpret_cast<task_t const *>(static_cast<const uint8_t *>(entry) + 0x170));
}

// The paravirtual displays' frames (pvscanout.hpp): at most height rows of at most width pixels of IOSurface `sid` into `dst`, as much as both have.
bool PvScanout::copySurface(uint32_t sid, uint8_t *dst, uint32_t pitch, uint32_t width, uint32_t height) {
	void *s = retainSurface(sid);
	IOMemoryDescriptor *md = s ? gSurfaceFns.memory(s) : nullptr;
	bool ok = false;
	if (md) {
		const uint64_t base = gSurfaceFns.baseOffset(s), bpr = gSurfaceFns.bytesPerRow(s);
		if (bpr) {
			width = width < bpr / 4 ? width : static_cast<uint32_t>(bpr / 4);
			height = height < gSurfaceFns.height(s) ? height : gSurfaceFns.height(s);
		}
		if (bpr && width && height && base + bpr * height <= md->getLength() && md->prepare() == kIOReturnSuccess) {
			ok = true;
			for (uint32_t y = 0; y < height && ok; y++)
				ok = md->readBytes(base + bpr * y, dst + static_cast<uint64_t>(pitch) * y, 4ull * width) == 4ull * width;
			md->complete();
		}
	}
	if (s)
		static_cast<OSObject *>(s)->release();
	return ok;
}

// Metal pixel format -> gfx12 image format, its DST_SEL x, y, z, w (4 X .. 7 W, 0 zero, 1 one), bytes per pixel
// A texture's IOSurface: any format of textureFormat() for sampling (CoreAnimation's layers come as RGBA16Float too), the colour targets
// check for BGRA8 themselves. Dword 13 of the descriptor is the plane: a texture of a biplanar surface's second plane (CoreAnimation's RG8
// masks beside their colour, behind vibrancy) has that plane's offset, rows and size; taken as the whole surface's it was refused, and
// what it masked never drawn (2026-11-05).
bool RDNA4PvHost::surfaceRange(uint32_t task, uint32_t id, Surface &out) {
	uint32_t rec[3], d[14];
	static uint32_t refused;

	if (!gSurfaceFns.lookup || !readRec(task, id, rec) || (rec[0] & 0xff) != 5 || (rec[0] >> 8) < sizeof(d) || !readDesc(task, rec, d, sizeof(d)))
		return false;   // not a type-5 texture (or no IOSurface functions)

	const TextureFormat *fm = textureFormat(d[5] >> 16);

	if (!fm) {
		if (refused++ < 16)
			pvlog("host: render: IOSurface %u (resource %u): Metal format %u, %ux%u: not supported yet", d[0], id, d[5] >> 16, d[6], d[7]);
		return false;
	}

	const uint32_t sid = d[0];
	void *s = retainSurface(sid);
	if (!s) {
		if (refused++ < 16)
			pvlog("host: render: IOSurface %u (resource %u, %ux%u): not found", sid, id, d[6], d[7]);
		return false;
	}
	const uint32_t plane = d[13];
	const bool planar = gSurfaceFns.planeCount(s) > 1;

	out.surface = static_cast<OSObject *>(s);
	out.memory = gSurfaceFns.memory(s);
	out.base = gSurfaceFns.baseOffset(s);
	out.bytesPerRow = gSurfaceFns.bytesPerRow(s);
	out.width = gSurfaceFns.width(s);
	out.height = gSurfaceFns.height(s);
	out.format = d[5] >> 16;

	if (planar && plane < gSurfaceFns.planeCount(s)) {
		out.base += gSurfaceFns.planeOffset(s, plane);
		out.bytesPerRow = gSurfaceFns.planeBytesPerRow(s, plane);
		out.width = gSurfaceFns.planeWidth(s, plane);
		out.height = gSurfaceFns.planeHeight(s, plane);
	}

	// The texture may cover only the top left of its surface: CoreImage renders into surfaces from a pool, larger than the image
	// (582x1174 in 640x1216, RGhA). Its size is the texture's then.
	const bool bgra = out.format != 80 || planar || gSurfaceFns.pixelFormat(s) == 0x42475241;   // 'BGRA'
	const bool same = gSurfaceFns.surfaceId(s) == sid && bgra && d[6] && d[7] && d[6] <= out.width && d[7] <= out.height;

	out.width = same ? d[6] : out.width;
	out.height = same ? d[7] : out.height;

	const uint64_t used = out.base + static_cast<uint64_t>(out.bytesPerRow) * out.height;
	const bool fits = out.memory && out.bytesPerRow >= out.width * fm->bpp && used <= out.memory->getLength();
	const bool ok = same && fits && out.memory->prepare() == kIOReturnSuccess;

	if (!ok) {
		if (refused++ < 16)
			pvlog("host: render: IOSurface %u (resource %u): id %u, format 0x%08x, %ux%u (Metal's %ux%u), %u bytes per row: not as expected", sid, id,
			      gSurfaceFns.surfaceId(s), gSurfaceFns.pixelFormat(s), out.width, out.height, d[6], d[7], out.bytesPerRow);
		out.memory = nullptr;   // not prepared: nothing to complete
	}

	return ok;
}

// M2: a render pass with nothing drawn: Render.writeDescriptor (584 bytes) carries colour attachment 0 as {u32 texture at +0x4c, u32 (store action
// << 16) | load action at +0x60, double clear colour[4] at +0x68} (mtlprobe: texture 1, 0x00010002 = clear and store, 0.25 0.5 0.75 1; measured
// 2026-10-21). A clear is a draw over the texture, or a fill of its memory with the colour as a pixel of its format (BGRA8 when the descriptor
// names none). Nothing else of a pass is carried out here (its draws come as their own commands).
// A render pass descriptor's non-zero dwords, as offset:value (with debug.rdna4_pvtalk). Its colour attachments are 0x3c apart from
// 0x4c, eight of them, each {u32 texture, ..., u32 (store << 16) | load at +0x14, double clear colour[4] at +0x1c} (WindowServer's passes,
// 2026-11-05).
static void logPassDescriptor(const uint8_t *p, uint32_t bytes)
{
	char line[200];
	size_t at = 0;

	for (uint32_t i = 0; i + 4 <= bytes; i += 4) {
		uint32_t v;

		memcpy(&v, p + i, 4);
		if (!v)
			continue;

		at += static_cast<size_t>(snprintf(line + at, sizeof(line) - at, " %03x:%08x", i, v));
		if (at > sizeof(line) - 16) {
			pvlog("host: render: pass descriptor%s", line);
			at = 0;
		}
	}

	if (at)
		pvlog("host: render: pass descriptor%s", line);
}

// A render target that is a plain view of another texture (a heap type 8 or 27 record of kind 8, textureSource: level 0, slice 0, no
// swizzle, the format its texture has): that texture, which the draws and clears then write; else the target itself. AppleMetalOpenGLRenderer
// draws into a BGRA8 view of its drawable's IOSurface (Mixxx's waveforms, 2026-11-12). (viewedTexture: any view's texture.)
uint32_t RDNA4PvHost::viewParent(uint32_t task, uint32_t id) {
	uint32_t rec[3], v[11] = {}, prec[3], d[14] = {};

	if (!id || !readRec(task, id, rec) || ((rec[0] & 0xff) != 8 && (rec[0] & 0xff) != 27) || (rec[0] >> 8) < sizeof(v) ||
	    !readDesc(task, rec, v, sizeof(v)) || v[0] != 8 || v[5] || v[6] || v[9] || v[10] || !v[3] || v[3] == id || !readRec(task, v[3], prec))
		return id;

	const uint32_t parent = v[3], format = v[4] & 0xffff;
	uint32_t parentFormat = 0;

	if ((prec[0] & 0xff) == 5 && (prec[0] >> 8) >= sizeof(d) && readDesc(task, prec, d, sizeof(d)))
		parentFormat = d[5] >> 16;
	else if ((prec[0] & 0xff) == 2 || (prec[0] & 0xff) == 3) {
		uint64_t va = 0, len = 0;
		uint32_t bpr = 0, w = 0, h = 0;

		(void)textureRange(task, parent, &va, &len, &bpr, &w, &h, &parentFormat);
	}

	// the same bytes: the format itself, or BGRA8 over its sRGB form (80, 81)
	const bool same = format && (format == parentFormat || (format == 80 && parentFormat == 81) || (format == 81 && parentFormat == 80));

	if (!same && gTalk) {
		static uint32_t lines;

		if (lines++ < 8)
			pvlog("host: render: target %u, a view of %u (format %u): its texture is of type %u, %u bytes, format %u: not drawn into", id, parent,
			      format, prec[0] & 0xff, prec[0] >> 8, parentFormat);
	}
	return same ? parent : id;
}

// One colour attachment of a pass (p: the descriptor, offset by 0x3c per attachment): its load action carried out. Its texture (a plain
// view's own: viewParent).
uint32_t RDNA4PvHost::clearAttachment(uint32_t task, const uint8_t *p) {
	if (!gCompute)
		return 0;
	uint32_t tex, actions;
	uint64_t rgba[4];   // the clear colour as IEEE-754 doubles, converted with integers only (no floating point in the kernel)
	uint32_t level;   // the attachment's mip level (as the pass's draws: kTargetId)
	memcpy(&tex, p + 0x4c, 4);
	memcpy(&level, p + 0x54, 4);
	tex = viewParent(task, tex);
	memcpy(&actions, p + 0x60, 4);
	memcpy(rgba, p + 0x68, sizeof(rgba));

	if ((actions & 0xffff) != 2 || !tex || level > 15)   // MTLLoadActionClear
		return tex;

	const uint32_t r = unorm8(rgba[0]), g = unorm8(rgba[1]), b = unorm8(rgba[2]), a = unorm8(rgba[3]);
	uint64_t va, len;
	uint32_t bpr = 0, w = 0, h = 0, format = 0;
	const bool found = textureRange(task, tex, &va, &len, &bpr, &w, &h, &format, nullptr, level) && !(len & 3);
	const uint32_t key = tex | level << 24;   // as the pass's draws hold it (kTargetId)
	// the colour as a pixel of its format, filled across the texture where it is not drawn (a 32-bit pattern; RGBA16Float to zero only:
	// four halves do not fit). RenderBox clears its distance fields (RG16Float) to other values than 0: left as they were, the next pass's
	// glyphs were drawn over a box of old rows (Tahoe's App Store and Font Book icons, 2026-11-10).
	uint32_t pattern = 0;
	bool ok = found && clearPattern(format, rgba, pattern);
	const uint32_t pixel = b | g << 8 | r << 16 | a << 24;   // BGRA8, for the log and a BGRA8 IOSurface
	uint64_t handle = 0, gpu = 0;
	Surface surface;

	mMapFloor = mMapClock;

	// On the card in the graphics ring, after the draws before: the host does not wait for them (the clears of WindowServer's passes were
	// most of its waits with two displays). By a draw when the colour block can write the texture (its rows 128 bytes apart: any colour of
	// RGBA16Float too), else by CP DMA.
	const TextureFormat *fm = textureFormat(format);
	const uint32_t tp = fm ? fm->bpp : 4;
	const bool drawable = found && bpr && !(bpr % tp) && h && static_cast<uint64_t>(bpr) * h <= len &&
	                      (format == 70 || format == 71 || format == 80 || format == 81 || format == 115 || format == 110 || format == 65 || format == 10 ||
	                       format == 25 || format == 90 || (!format && w * 4 == bpr));
	const bool swap = format != 70 && format != 71;   // BGRA8 (and of unknown format, as before)
	const bool byHeld = drawable && (bpr % 128);   // cleared in a held shadow: the texture's own held target stays, cleared

	// a multisampled attachment: its samples on the card (msaaTarget), one value everywhere (the tiling does not matter)
	if (MsaaSurface *ms = ok && !level ? msaaTarget(task, tex, w, h, bpr, tp) : nullptr)
		if (clearOnCard(task, key, ms->gpu, ms->bytes, pattern))
			return tex;

	// Held targets over the cleared memory written back first: their write-back would otherwise go over the clear.
	if (found)
		flushHeldIn(nullptr, task, va, len, byHeld ? heldFor(task, key) : nullptr);

	if (drawable && mapGuest(task, va, len, handle, gpu, true) && clearByDraw(task, key, gpu, bpr / tp, w, h, format, swap, rgba)) {
		dropShadows(nullptr, task, va);

		return tex;
	}

	if (byHeld && clearHeld(task, key, va, w, h, bpr, format, swap, rgba))
		return tex;

	if (found)
		flushHeldIn(nullptr, task, va, len);   // its own held target too: cleared in the guest's memory from here on

	if (ok && mapGuest(task, va, len, handle, gpu, true) && clearOnCard(task, key, gpu, len, pattern)) {
		clearShadows(nullptr, task, va, key, pattern);

		return tex;
	}

	if (!found && !level && surfaceRange(task, tex, surface) && (surface.format == 80 || surface.format == 81) && surface.width <= 16384) {
		const uint64_t bytes = static_cast<uint64_t>(surface.bytesPerRow) * surface.height;

		flushHeldIn(surface.surface, task, surface.base, bytes);

		const bool mapped = onCard(surface, bytes, gpu) || mapMemory(surface.memory, surface.base, bytes, handle, gpu);

		if (mapped && !(surface.bytesPerRow % 4) &&
		    clearByDraw(task, tex, gpu, surface.bytesPerRow / 4, surface.width, surface.height, 80, true, rgba)) {
			dropShadows(surface.surface, task, surface.base);

			return tex;
		}

		if (mapped && clearOnCard(task, tex, gpu, bytes, pixel)) {
			clearShadows(surface.surface, task, surface.base, tex, pixel);

			return tex;
		}
	}

	flushHeld();
	waitDraws();   // cleared with SDMA or the CPU, after the draws before
	ok = ok && dmaGuest(task, va, 0, pattern, len);
	if (found)
		dropShadows(nullptr, task, va);

	// an IOSurface, row by row, as its format's pattern (RenderBox's RGBA16Float targets on Tahoe: transparent black)
	const TextureFormat *sf = !ok && !level && (surface.memory || surfaceRange(task, tex, surface)) ? textureFormat(surface.format) : nullptr;
	uint32_t surfacePattern = 0;
	if (sf && clearPattern(surface.format, rgba, surfacePattern) && surface.width <= 16384) {
		const uint32_t rowBytes = surface.width * sf->bpp;

		cardToMemory(surface.surface);
		dropShadows(surface.surface, task, surface.base);
		auto *line = static_cast<uint8_t *>(IOMallocZero(rowBytes));
		ok = line;
		for (uint32_t x = 0; line && x < rowBytes; x++)   // the pattern's bytes in turn: pixels of 1, 2 or 4 bytes repeat in it
			line[x] = static_cast<uint8_t>(surfacePattern >> (8 * (x & 3)));
		for (uint32_t y = 0; ok && y < surface.height; y++)
			ok = surface.memory->writeBytes(surface.base + static_cast<uint64_t>(y) * surface.bytesPerRow, line, rowBytes) == rowBytes;
		if (line)
			IOFree(line, rowBytes);
	}
	if (mDrawLines[task & 63] < 40 && ++mDrawLines[task & 63])
		pvlog("host: render: clear texture %u to RGBA8 (%u, %u, %u, %u) = BGRA8 pixel 0x%08x on the card: %s", tex, r, g, b, a, pixel, ok ? "done" : "NOT done");
	return tex;
}

// A render pass: each colour attachment's load action (attachment 1 is CoreGraphics' path coverage, which its shaders draw into alone), and
// attachment 0's texture, the target of the pass's draws unless their shader writes another.
uint32_t RDNA4PvHost::runRenderPass(uint32_t task, const uint8_t *p, uint32_t bytes) {
	if (!gCompute || bytes < 0x88)
		return 0;

	if (gTalk)
		logPassDescriptor(p, bytes);

	const uint32_t tex = clearAttachment(task, p);

	for (uint32_t k = 1; k < 8 && 0x88 + 0x3c * k <= bytes; k++)
		(void)clearAttachment(task, p + 0x3c * k);

	return tex;
}

// PKT3 DMA_DATA filling `bytes` at `dst` with the dword `pattern` (SRC_SEL DATA), through the L2.
static uint32_t dmaFill(uint32_t *out, uint32_t pattern, uint64_t dst, uint32_t bytes, bool sync)
{
	out[0] = 0xc0055000u;                                   // PKT3(DMA_DATA, 5)
	out[1] = 3u << 20 | 2u << 29 | (sync ? 1u << 31 : 0);    // DST_SEL DST_ADDR_TC_L2, SRC_SEL DATA; CP_SYNC
	out[2] = pattern;
	out[3] = 0;
	out[4] = static_cast<uint32_t>(dst);
	out[5] = static_cast<uint32_t>(dst >> 32);
	out[6] = bytes & 0x3ffffff;                             // BYTE_COUNT
	return 7;
}

// Packets that hold the CP until the work before them is done and its caches written back: a RELEASE_MEM (end of pipe, caches flushed)
// to a dword of ours, then WAIT_REG_MEM for it. CP DMA runs beside the draws otherwise: a copy could read a frame, or a fill write a
// texture, while draws before it in the ring were still at it. 0 dwords when the dword is not made.
uint32_t RDNA4PvHost::idleBarrier(uint32_t *out)
{
	uint64_t cpu = 0;

	if (!mIdle.handle && gCompute->rtAllocHost(this, kernel_task, 0x1000, 0, mIdle.handle, mIdle.gpu, cpu) == kIOReturnSuccess)
		mIdle.cpu = reinterpret_cast<uint8_t *>(cpu);

	if (!mIdle.cpu)
		return 0;

	const uint32_t seq = ++mIdleSeq ? mIdleSeq : ++mIdleSeq;
	uint32_t n = Pm4::releaseMem(out, mIdle.gpu, seq);

	out[n++] = 0xc0053c00u;                       // PKT3(WAIT_REG_MEM, 5)
	out[n++] = 3u | 1u << 4 | 1u << 8;              // FUNCTION equal, MEM_SPACE memory, ENGINE_SEL PFP
	out[n++] = static_cast<uint32_t>(mIdle.gpu);
	out[n++] = static_cast<uint32_t>(mIdle.gpu >> 32);
	out[n++] = seq;
	out[n++] = 0xffffffffu;
	out[n++] = 4;                                 // poll interval

	return n;
}

// A texture's `bytes` at `gpu` filled with `pattern` by the card, left in flight like a draw into it (task << 16 | tex among the draws
// in flight: a CPU copy of it waits). False if the IB does not hold it or the buffers are not made yet.
// A render pass with a stencil or depth attachment: its load action (0 don't care, 1 load, 2 clear) noted for its buffer on the card, filled
// with the clear value's pattern before the pass's first draw (stencilFor: its size is the target's, known then). Don't care: 0 as well.
void RDNA4PvHost::stencilPass(uint32_t task, uint32_t tex, uint32_t bpp, uint32_t load, uint32_t pattern) {
	if (load != 1)
		stencilSlot(task, tex, bpp).clear = load == 2 ? pattern : 0;
}

// A task's texture's slot: its own, else the least used given up for it, without memory until a draw gives it a size, to be cleared to 0
// (what a pass that loads finds in a buffer it never had).
RDNA4PvHost::StencilBuf &RDNA4PvHost::stencilSlot(uint32_t task, uint32_t tex, uint32_t bpp) {
	StencilBuf *slot = &mStencil[0];

	for (StencilBuf &s : mStencil)
		if (s.task == task && s.tex == tex && s.bpp == bpp && (s.handle || s.clear >= 0))
			return s;
	for (StencilBuf &s : mStencil)
		slot = s.used < slot->used ? &s : slot;
	if (slot->handle) {
		waitDraws();   // draws in flight may use it
		gCompute->rtFree(this, slot->handle);
	}
	*slot = {task, tex, bpp, 0, 0, 0, 0, 0, ++mStencilClock, 0};

	return *slot;
}

// The stencil or depth buffer of a task's texture for a target of width x height: made (or remade larger) on the card, its pending clear
// done.
// A multisampled attachment's samples (MsaaSurface), made (zeroed) when the texture has none of this shape; the least recently used one
// goes for it when all are taken.
RDNA4PvHost::MsaaSurface *RDNA4PvHost::msaaSurface(uint32_t task, uint32_t tex, uint32_t width, uint32_t height, uint32_t samples, uint32_t bpp)
{
	MsaaSurface *same = nullptr, *empty = nullptr, *oldest = nullptr;

	for (MsaaSurface &m : mMsaa)
		if (m.handle && m.task == task && m.tex == tex)
			same = &m;
		else if (!m.handle)
			empty = empty ? empty : &m;
		else if (!oldest || m.used < oldest->used)
			oldest = &m;

	if (same && same->width == width && same->height == height && same->samples == samples && same->bpp == bpp) {
		same->used = ++mMsaaClock;
		return same;
	}

	MsaaSurface *slot = same ? same : empty ? empty : oldest;

	if (slot->handle) {
		waitDraws();   // its draws, before its memory goes
		gCompute->rtFree(this, slot->handle);
	}

	*slot = {task, tex, width, height, samples, bpp, 0, 0, static_cast<uint64_t>((width + 127) & ~127u) * ((height + 127) & ~127u) * bpp * samples, ++mMsaaClock};

	if (gCompute->rtAlloc(this, slot->bytes, slot->handle, slot->gpu) != kIOReturnSuccess || !clearOnCard(task, tex, slot->gpu, slot->bytes, 0)) {
		if (slot->handle)
			gCompute->rtFree(this, slot->handle);
		*slot = {};
		return nullptr;
	}

	return slot;
}

const RDNA4PvHost::StencilBuf *RDNA4PvHost::stencilFor(uint32_t task, uint32_t tex, uint32_t bpp, uint32_t width, uint32_t height, uint32_t samples) {
	StencilBuf *slot = &stencilSlot(task, tex, bpp);

	slot->used = ++mStencilClock;

	if (!slot->handle || width > slot->width || height > slot->height || samples != slot->samples) {
		if (slot->handle) {
			waitDraws();
			gCompute->rtFree(this, slot->handle);
			slot->clear = slot->clear >= 0 ? slot->clear : 0;   // its contents are lost with it
		}
		slot->width = width > slot->width ? width : slot->width;
		slot->height = height > slot->height ? height : slot->height;
		slot->samples = samples;
		slot->bytes = static_cast<uint64_t>((slot->width + 255) & ~255u) * ((slot->height + 255) & ~255u) * bpp * samples;   // whole 256x256 pixels
		slot->handle = 0;
		if (gCompute->rtAlloc(this, slot->bytes, slot->handle, slot->gpu) != kIOReturnSuccess) {
			*slot = {};
			return nullptr;
		}
	}
	if (slot->clear >= 0) {   // one value everywhere: the tiling does not matter
		if (!clearOnCard(task, tex, slot->gpu, slot->bytes, static_cast<uint32_t>(slot->clear)))
			return nullptr;
		slot->clear = -1;
	}

	return slot;
}

bool RDNA4PvHost::clearOnCard(uint32_t task, uint32_t tex, uint64_t gpu, uint64_t bytes, uint32_t pattern)
{
	// DMA_DATA's BYTE_COUNT holds 26 bits. With 1 MiB a packet the page held some 144 MiB: a 4K RGBA16Float surface of 4 samples (255 MiB, the
	// animated wallpapers') was never cleared, its memory made and freed again by every draw, 48 ms each (2026-11-17).
	static constexpr uint32_t kChunk = 1u << 25;
	static uint32_t ib[RDNA4_TRIRUN_PAGE / 4];   // ponytail: one host, draws run one at a time on its work loop
	uint32_t n = 0;
	uint64_t at = 0;

	if (!mGfxIb.cpu || !bytes || (bytes & 3))
		return false;

	// By the colour block, as a linear R32Uint image of 64 KiB rows: one value everywhere does not see the tiling, and the buffers on the
	// card are whole such rows. CP DMA below fills about 80 GB/s: vkQuake's 4K multisampled depth and colour, cleared some 4.6 times a
	// frame, took 681 ms of each 5 s on the card, 211 ms so; its timedemo 37-39 frames a second for 41 (2026-11-18).
	const uint32_t fill[4] = {pattern, pattern, pattern, pattern};

	if (!(bytes & 0xffff) && !(gpu & 0xff) && bytes >> 16 <= 16384 && clearByDraw(task, tex, gpu, 16384, 16384, static_cast<uint32_t>(bytes >> 16), 53, false, nullptr, fill))
		return true;

	if (!(n = idleBarrier(ib)))
		return false;

	const bool timed = profiling();

	n += timed ? timeStamp(ib + n, false) : 0;

	while (at < bytes && n + 7 + 8 <= RDNA4_TRIRUN_PAGE / 4) {
		const uint32_t len = static_cast<uint32_t>(bytes - at < kChunk ? bytes - at : kChunk);

		at += len;
		n += dmaFill(ib + n, pattern, gpu + at - len, len, at >= bytes);
	}

	if (at < bytes)
		return false;

	n += timed ? timeStamp(ib + n, true) : 0;

	const uint64_t slotAt = static_cast<uint64_t>(takeSlot()) * RDNA4_TRIRUN_PAGE;
	uint64_t fence = 0;

	memcpy(mGfxIb.cpu + slotAt, ib, n * 4);
	__sync_synchronize();   // seen by the card (snooped) before the submit

	roomForDraw();

	if (submitGfx(mGfxIb.gpu + slotAt, n, fence) != kIOReturnSuccess)
		return false;

	mDrawSerial++;
	mClearBytes += bytes;
	flying(fence, "clear");
	dirtied(task, tex, fence);

	return true;
}

static uint32_t dmaData(uint32_t *out, uint64_t src, uint64_t dst, uint32_t bytes, bool sync);
static uint32_t *streamReg(uint32_t *ib, uint32_t n, uint32_t opcode, uint32_t reg);

// A clear by the 3D pipeline: one triangle over the whole target (`width` x `height`, rows `pitch` pixels apart, at `gpu`) in the stream of
// the host's draws, drawn by nggfill.s and psfill.s with the colour (Metal's doubles, as floats) in the pixel shader's user SGPRs, the colour
// block converting it to the target's format. CP DMA filled 23 GB/s, and WindowServer clears each frame's 4K target and its intermediate
// textures: 9.8 GB in five seconds of a window drag. Left in flight like a draw. False when the target is not one the colour block writes.
// With `fill` (clearOnCard's): its four 32-bit values exported as they are (an integer target writes them unchanged; rgba unused), between
// idle barriers: after the work before it with its caches written back (the depth block's lines of the buffer would land on the fill), and
// done with the colour block's written back before the draws after it (the depth block reads it).
bool RDNA4PvHost::clearByDraw(uint32_t task, uint32_t tex, uint64_t gpu, uint32_t pitch, uint32_t width, uint32_t height, uint32_t format,
                              bool swap, const uint64_t rgba[4], const uint32_t *fill)
{
	static uint32_t ib[RDNA4_TRIRUN_PAGE / 4];   // ponytail: one host, draws run one at a time on its work loop
	const TextureFormat *fm = textureFormat(format);
	const uint32_t bpp = fm ? fm->bpp : 4;   // of unknown format: 32-bit

	if ((gInPlace & 256) || !mGfxIb.cpu || !mGfxMisc.cpu || !mGfxRings.handle || !width || !height || width > 16384 || height > 16384 ||
	    pitch < width || (gpu & 0xff) || (pitch * bpp) % 128)
		return false;

	if (!mFillCode.handle) {   // the pair, each padded with s_code_end for the SQ's prefetch
		static uint32_t code[RDNA4_TRI_SHADER_PAD];
		IOReturn r = gCompute->rtAlloc(this, RDNA4_TRI_CODE_BYTES, mFillCode.handle, mFillCode.gpu);

		for (unsigned k = 0; k < 2 && r == kIOReturnSuccess; k++) {
			const uint32_t *kernel = k ? kPsfillKernel : kNggfillKernel;
			const uint32_t dwords = k ? sizeof(kPsfillKernel) / 4 : sizeof(kNggfillKernel) / 4;

			for (uint32_t i = 0; i < RDNA4_TRI_SHADER_PAD; i++)
				code[i] = i < dwords ? kernel[i] : Isa::kSCodeEnd;

			r = gCompute->rtCopy(this, mFillCode.handle, k ? RDNA4_TRI_PS_OFFSET : 0, kernel_task, reinterpret_cast<mach_vm_address_t>(code), sizeof(code), true);
		}

		if (r != kIOReturnSuccess) {
			if (mFillCode.handle)
				gCompute->rtFree(this, mFillCode.handle);
			mFillCode = {};
			return false;
		}
	}

	const uint32_t clearSlot = takeSlot();
	const uint64_t slotAt = static_cast<uint64_t>(clearSlot) * RDNA4_TRIRUN_PAGE;
	const rdna4_tri_va where = {mFillCode.gpu, gpu, rdna4_trirun_rings_va(mGfxRings.gpu), mGfxMisc.gpu + static_cast<uint64_t>(clearSlot) * kMiscPage};
	uint32_t n = rdna4_tri_record(ib, &where);
	uint64_t fence = 0;

	struct Patch { uint32_t opcode, reg, value; } patch[] = {
		{0x69, 0x31e, (pitch - 1) << 16 | (height - 1)},                     // CB_COLOR0_ATTRIB2: MIP0_WIDTH (the pitch), MIP0_HEIGHT
		{0x69, 0x3b0, colourInfo(format, swap)},                         // CB_COLOR0_INFO by the target's format
		{0x69, 0x82, (width - 1) | (height - 1) << 16},                     // PA_SC_WINDOW_SCISSOR_BR: inclusive on gfx12
		{0x69, 0x94, 0},                                                    // PA_SC_VPORT_SCISSOR_0_TL, _BR: the whole target
		{0x69, 0x95, (width - 1) | (height - 1) << 16},
		{0x69, 0x10f, halfAsFloat(width, false)},                           // PA_CL_VPORT_XSCALE, XOFFSET, YSCALE, YOFFSET: the whole target
		{0x69, 0x110, halfAsFloat(width, false)},
		{0x69, 0x111, halfAsFloat(height, true)},
		{0x69, 0x112, halfAsFloat(height, false)},
		{0x69, 0x1e0, 0},                                                   // CB_BLEND0_CONTROL: off
		{0x69, 0x1d8, 0x06000600u},                                         // SX_MRT0_BLEND_OPT: BLEND_DISABLED
		{0x69, 0x214, 0xf},                                                 // CB_TARGET_MASK
		{0x69, 0x195, 9u},                                                  // SPI_SHADER_COL_FORMAT: 32_ABGR
	};
	for (const Patch &pt : patch) {
		uint32_t *d = n ? streamReg(ib, n, pt.opcode, pt.reg) : nullptr;

		if (!d)
			return false;

		*d = pt.value;
	}

	uint32_t *rsrc2 = streamReg(ib, n, 0x76, 0x0b);   // SPI_SHADER_PGM_RSRC2_PS: USER_SGPR [5:1] = 4, the colour

	if (!rsrc2)
		return false;

	*rsrc2 = (*rsrc2 & ~0x3eu) | 4u << 1;

	// SPI_SHADER_USER_DATA_PS_0..3: the colour, before the draw
	bool coloured = false;

	for (uint32_t i = 0; i + 3 <= n && !coloured; i++) {
		if (ib[i] != 0xc0012d00u)   // DRAW_INDEX_AUTO
			continue;

		if (n + 6 + 16 > sizeof(ib) / 4)
			return false;

		memmove(&ib[i + 6], &ib[i], (n - i) * 4);
		ib[i] = 0xc0047600u;
		ib[i + 1] = 0x0c;
		for (uint32_t c = 0; c < 4; c++)
			ib[i + 2 + c] = fill ? fill[c] : doubleAsFloat(rgba[c]);
		n += 6;
		coloured = true;
	}

	if (!coloured)
		return false;

	if (fill) {
		uint32_t idle[16];
		const uint32_t m = idleBarrier(idle);

		if (!m || m > sizeof(idle) / 4 || n + 2 * m > sizeof(ib) / 4)
			return false;

		memmove(ib + m, ib, n * 4);
		memcpy(ib, idle, m * 4);
		n += m;
		n += idleBarrier(ib + n);
	}

	if (profiling()) {   // timed: its start and end
		memmove(ib + 8, ib, n * 4);
		timeStamp(ib, false);
		n += 8;
		n += timeStamp(ib + n, true);
	}

	mClearBytes += static_cast<uint64_t>(pitch) * bpp * height;

	// With the draws put together: alone, each of WindowServer's clears closed a batch (some 400 a second). Its slot and the target's
	// mapping are noted with a submit no earlier than the batch's.
	if (batchDraw(ib, n, task, tex))
		return true;

	memcpy(mGfxIb.cpu + slotAt, ib, n * 4);
	__sync_synchronize();   // seen by the card (snooped) before the submit

	roomForDraw();

	if (submitGfx(mGfxIb.gpu + slotAt, n, fence) != kIOReturnSuccess)
		return false;

	mDrawSerial++;
	flying(fence, "clear by draw");
	dirtied(task, tex, fence);

	return true;
}


// `rows` rows of `rowLen` bytes from `src`, `srcPitch` apart, to `dst`, `dstPitch` apart, copied by the card in the graphics ring after
// the work before them, left in flight; in chunks of 1 MiB when both pitches are the row's. False when the IB does not hold them.
bool RDNA4PvHost::rowsOnCard(uint64_t src, uint32_t srcPitch, uint64_t dst, uint32_t dstPitch, uint32_t rowLen, uint32_t rows)
{
	static constexpr uint32_t kChunk = 1u << 20;
	const bool whole = srcPitch == rowLen && dstPitch == rowLen;
	const uint64_t total = whole ? static_cast<uint64_t>(rowLen) * rows : rows;
	uint64_t cpu = 0, fence = 0;

	if (!rowLen || !rows || (!whole && rows > kDmaRows))
		return false;

	if (!mDmaIb.handle && gCompute->rtAllocHost(this, kernel_task, kDmaIbBytes * kDmaSlots, RDNA4_HOST_EXECUTABLE, mDmaIb.handle, mDmaIb.gpu,
	                                            cpu) == kIOReturnSuccess)
		mDmaIb.cpu = reinterpret_cast<uint8_t *>(cpu);

	if (!mDmaIb.cpu)
		return false;

	const uint32_t slot = mDmaSlot++ % kDmaSlots;

	if (mDmaFence[slot] && !gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(mDmaFence[slot])))
		waitFor(mDmaFence[slot]);   // its IB still read by the card

	auto *ib = reinterpret_cast<uint32_t *>(mDmaIb.cpu + static_cast<uint64_t>(slot) * kDmaIbBytes);
	uint32_t n = idleBarrier(ib);
	const bool timed = n && profiling();

	n += timed ? timeStamp(ib + n, false) : 0;

	for (uint64_t i = 0; n && i < total && n + 7 + 8 <= kDmaIbBytes / 4;) {
		const uint64_t from = whole ? i : i * srcPitch, to = whole ? i : i * dstPitch;
		const uint32_t len = whole ? static_cast<uint32_t>(total - i < kChunk ? total - i : kChunk) : rowLen;

		i += whole ? len : 1;
		n += dmaData(ib + n, src + from, dst + to, len, i >= total);
	}

	if (!n || n + 7 + 8 > kDmaIbBytes / 4)
		return false;

	n += timed ? timeStamp(ib + n, true) : 0;

	// With the draws put together, as clears are: alone, each shadow's fill and write-back closed a batch.
	if (batchDraw(ib, n, 0, 0))
		return true;

	__sync_synchronize();   // seen by the card (snooped) before the submit
	roomForDraw();

	if (submitGfx(mDmaIb.gpu + static_cast<uint64_t>(slot) * kDmaIbBytes, n, fence) != kIOReturnSuccess)
		return false;

	mDrawSerial++;
	flying(fence, "copy");
	mDmaFence[slot] = fence;

	return true;
}

RDNA4PvHost::CardSurface *RDNA4PvHost::cardSurface(const void *surface)
{
	for (CardSurface &c : mCardSurface)
		if (surface && c.surface == surface)
			return &c;

	return nullptr;
}

// A surface just presented kept on the card from its next use on: a frame of a display, drawn and presented again and again.
void RDNA4PvHost::keepOnCard(void *surface)
{
	CardSurface *slot = nullptr;
	IOMemoryDescriptor *md = surface ? gSurfaceFns.memory(surface) : nullptr;
	const uint64_t bpr = md ? gSurfaceFns.bytesPerRow(surface) : 0, bytes = bpr * (md ? gSurfaceFns.height(surface) : 0);

	if ((gInPlace & 32) || !md || cardSurface(surface) || gSurfaceFns.planeCount(surface) > 1 || (bpr % 128) || (gSurfaceFns.baseOffset(surface) & 0xff) || !bytes ||
	    gSurfaceFns.baseOffset(surface) + bytes > md->getLength())
		return;

	dropReleasedSurfaces();

	for (CardSurface &c : mCardSurface)   // a free one, else the least recently used
		slot = !c.surface ? &c : slot && (!slot->surface || slot->used <= c.used) ? slot : &c;

	if (slot->surface) {
		cardToMemory(slot->surface);
		dropCardSurface(*slot);
	}

	static_cast<OSObject *>(surface)->retain();
	*slot = {static_cast<OSObject *>(surface), md, gSurfaceFns.baseOffset(surface), bytes, 0, 0, ++mCardClock, false};
}

// Surface `s` on the card (its VRAM copy at `gpu`) when it is kept there; made and loaded with what the guest's memory has on first use.
// Not again when its lock seeds move: a frame's do with every one WindowServer draws, and the CPU does not write frames.
bool RDNA4PvHost::onCard(const Surface &s, uint64_t bytes, uint64_t &gpu)
{
	CardSurface *c = cardSurface(s.surface);
	uint64_t handle = 0, src = 0;

	if (c && (gInPlace & 32))   // switched off: back to the guest's memory
		cardToMemory(c->surface);

	if (!c || (gInPlace & 32) || s.base != c->base || bytes > c->bytes)
		return false;

	if (!c->handle && gCompute->rtAlloc(this, c->bytes, c->handle, c->gpu) != kIOReturnSuccess) {
		c->handle = 0;
		return false;
	}

	if (!c->loaded) {
		if (c->memory->prepare() != kIOReturnSuccess)
			return false;

		const bool ok = mapMemory(c->memory, c->base, c->bytes, handle, src) && rowsOnCard(src, static_cast<uint32_t>(c->bytes), c->gpu,
		                                                                                    static_cast<uint32_t>(c->bytes), static_cast<uint32_t>(c->bytes), 1);

		c->memory->complete();

		if (!ok)
			return false;

		c->loaded = true;
		mCardLoads++;
	}

	c->used = ++mCardClock;
	gpu = c->gpu;

	return true;
}

// What the card drew into a surface it keeps written back into the guest's memory, before the CPU reads or writes it there; the surface
// is then the guest's memory's again until it is presented anew.
void RDNA4PvHost::cardToMemory(const void *surface)
{
	CardSurface *c = cardSurface(surface);
	uint64_t handle = 0, dst = 0;

	if (!c)
		return;

	if (c->loaded && c->memory->prepare() == kIOReturnSuccess) {
		const uint32_t bytes = static_cast<uint32_t>(c->bytes);

		if (mapMemory(c->memory, c->base, c->bytes, handle, dst) && rowsOnCard(c->gpu, bytes, dst, bytes, bytes, 1))
			mCardBacks++;

		c->memory->complete();
	}

	waitDraws();
	dropCardSurface(*c);
}

// A kept surface given up: its VRAM freed (after the draws that use it), the surface released.
void RDNA4PvHost::dropCardSurface(CardSurface &c)
{
	if (c.handle) {
		waitDraws();
		gCompute->rtFree(this, c.handle);
	}

	if (c.surface)
		c.surface->release();

	c = {};
}

// The kept surfaces only the host still holds (the guest freed them) given up, without writing them back.
void RDNA4PvHost::dropReleasedSurfaces()
{
	for (CardSurface &c : mCardSurface)
		if (c.surface && c.surface->getRetainCount() <= 1)
			dropCardSurface(c);
}

// M4: the value dword of register `reg` (offset as in the packet: context from 0xa000, SH from 0x2c00, uconfig from 0xc000) in a stream's
// SET_*_REG packet `opcode` (0x69 context, 0x76 SH, 0x79 uconfig), or null.
static uint32_t *streamReg(uint32_t *ib, uint32_t n, uint32_t opcode, uint32_t reg) {
	for (uint32_t i = 0; i + 1 < n;) {
		const uint32_t h = ib[i], count = ((h >> 16) & 0x3fff) + 1;   // PM4 type 3: dwords after the header
		if ((h >> 30) != 3)
			return nullptr;
		if (((h >> 8) & 0xff) == opcode && reg >= ib[i + 1] && reg - ib[i + 1] < count - 1 && i + 2 + (reg - ib[i + 1]) < n)
			return &ib[i + 2 + (reg - ib[i + 1])];
		i += 1 + count;
	}
	return nullptr;
}


// A texture a shader samples or reads, as the guest has it: a Metal texture's memory (resource type 2, or 3 read-only, with the same
// descriptor: 29 dwords with one mip level, its format record {0x2c, its own id, (Metal pixel format << 16) | usage} from dword 18), or an
// IOSurface (type 5: surfaceRange, BGRA8 only).
struct RDNA4PvHost::TextureSource {
	uint32_t type = 0, format = 0, usage = 0, width = 0, height = 0, depth = 1, rowBytes = 0;
	uint64_t va = 0, length = 0, imageBytes = 0;   // imageBytes: a 3D texture's slices apart
	uint32_t slices = 1;                            // an array's, sliceBytes apart
	uint64_t sliceBytes = 0;
	uint32_t swizzle = 0;                           // a view's MTLTextureSwizzleChannels (red .. alpha a byte each), 0: none
	uint32_t samples = 1;                           // a multisampled texture's (2, 4 or 8): its memory holds them side by side in a row
	uint32_t texture = 0;                           // the texture itself: a view's (MoltenVK's views of a depth attachment), else its own id
	Surface surface;
};

bool RDNA4PvHost::textureSource(uint32_t task, uint32_t id, TextureSource &out, uint32_t level)
{
	uint32_t rec[3], td[160] = {};   // a mipmapped texture's levels come before its format (6 levels: 29 dwords more)

	if (!readRec(task, id, rec))
		return false;
	if (!rec[0] && rec[1] == 0xffffffffu && rec[2] == 0xffffffffu && findFreedTexture(task, id, rec)) {   // freed, kept from now on
		keepResource(task, id, rec);
		if (!readRec(task, id, rec))
			return false;
	}

	out.type = rec[0] & 0xff;
	out.texture = id;   // a view's parent sets it again below

	// Textures of another's memory (heap types 8 and 27; AppleParavirtGPUMetal's PGSerializer, Tahoe 26.6.2), by their record's kind (its
	// first dword). Legacy icons' bitmaps reach the icon service's shader as the first.
	if (out.type == 8 || out.type == 27) {
		static uint32_t nesting;   // ponytail: one host, its work loop only
		uint32_t v[18] = {};
		const uint32_t have = (rec[0] >> 8) < sizeof(v) ? rec[0] >> 8 : sizeof(v);
		const bool read = have >= 52 && readDesc(task, rec, v, have);
		const bool view = read && (v[0] == 8 || v[0] == 0x1b);

		// Kind 9, made from a buffer (newTextureWithBuffer:descriptor:offset:bytesPerRow:): {9, 64, id, the buffer's id, u64 offset, u64 bytes
		// per row, then serializeTextureDescriptor's {u32 type 0-3 | flags 4-6 | pixel format 16-31, u32 width, height, depth, ...}}; 0x37
		// has serializeTextureDescriptor2's layout, not handled yet: logged.
		if (read && (v[0] == 9 || v[0] == 0x37)) {
			uint64_t bva = 0, blen = 0;
			const uint64_t offset = v[4] | static_cast<uint64_t>(v[5]) << 32, bpr = v[6] | static_cast<uint64_t>(v[7]) << 32;
			static uint32_t bufLines;

			if (v[0] == 0x37 || !bufferRange(task, v[3], &bva, &blen) || offset >= blen || !bpr || bpr > 0xffffffffu) {
				if (bufLines++ < 8)
					pvstat("host: render: texture %u from buffer %u (kind 0x%x, offset %llu, %llu bytes per row, %08x %u x %u): not handled", id, v[3],
					       v[0], static_cast<unsigned long long>(offset), static_cast<unsigned long long>(bpr), v[8], v[9], v[10]);
				return false;
			}
			out.type = 2;
			out.format = v[8] >> 16;
			out.width = v[9];
			out.height = v[10];
			out.depth = 1;
			out.rowBytes = static_cast<uint32_t>(bpr);
			out.va = bva + offset;
			out.length = blen - offset;
			out.imageBytes = out.length;

			return true;
		}
		// Kind 8, a view (newTextureViewWithPixelFormat:textureType:levels:slices:[swizzle:]baseTexture:): {8 (0x1b with a swizzle), size, id,
		// the texture's id, u16 pixel format, u16 texture type, u64 level, u64 levels, u64 slice, u64 slices[, u8 swizzle x 4]}. Its texture
		// with the view's format (as many bytes a pixel), first level, first slice and swizzle.
		const uint32_t parent = v[3], format = v[4] & 0xffff;
		const uint64_t first = v[5] | static_cast<uint64_t>(v[6]) << 32, slice = v[9] | static_cast<uint64_t>(v[10]) << 32;
		const uint32_t swizzle = v[0] == 0x1b && have >= 56 ? v[13] : 0;

		if (!view || !parent || parent == id || first + level > 15 || nesting > 1)
			return false;
		nesting++;
		const bool ok = textureSource(task, parent, out, level + static_cast<uint32_t>(first));
		nesting--;
		const TextureFormat *was = textureFormat(out.format), *now = textureFormat(format);
		if (!ok || (format && format != out.format && (!was || !now || was->bpp != now->bpp)) || slice >= out.slices)
			return false;
		if (format)
			out.format = format;
		out.va += slice * out.sliceBytes;
		out.length -= slice * out.sliceBytes;
		out.slices -= static_cast<uint32_t>(slice);
		out.swizzle = swizzle;

		return true;
	}
	if (out.type == 5) {
		if (!surfaceRange(task, id, out.surface))
			return false;

		out.format = out.surface.format;
		out.width = out.surface.width;
		out.height = out.surface.height;
		out.rowBytes = out.surface.bytesPerRow;
		out.length = static_cast<uint64_t>(out.rowBytes) * out.height;

		return true;
	}

	const uint32_t bytes = (rec[0] >> 8) < sizeof(td) ? rec[0] >> 8 : sizeof(td);
	const bool read = readDesc(task, rec, td, bytes);
	static uint32_t dumped[16];

	if (read && out.type != 2 && dumped[out.type & 15]++ < 4)
		pvlog("host: render: texture %u of type %u, %u bytes: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x "
		      "%08x %08x %08x %08x %08x %08x %08x", id, out.type, rec[0] >> 8, td[0], td[1], td[2], td[3], td[4], td[5], td[6], td[7], td[8], td[9],
		      td[10], td[11], td[12], td[13], td[14], td[15], td[16], td[17], td[18], td[19], td[20], td[21], td[22], td[23]);

	if ((out.type != 2 && out.type != 3) || bytes < 4 * 29 || !read)
		return false;

	// {0x2c, id, format << 16 | usage, width, height, depth, samples << 16 | ...} after the levels (Sequoia's 4x attachment: 0x00040001,
	// a plain texture's 0x00010001)
	for (uint32_t j = 19; j + 1 < bytes / 4; j++)
		if (td[j - 1] == 0x2c && td[j] == id) {
			out.format = td[j + 1] >> 16;
			out.usage = td[j + 1] & 0xffff;
			const uint32_t samples = j + 5 < bytes / 4 ? td[j + 5] >> 16 : 1;
			out.samples = samples == 2 || samples == 4 || samples == 8 ? samples : 1;
		}

	// the level's {u64 offset, u64 bytes, u64 bytes per row, u32 width, height, depth} (dword 3's low half: the levels; a 64x64 RGBA8 texture's
	// level 1 at +0x4000 of 0x1000 bytes, 0x80 per row, texprobe 2026-11-11); its offset from the texture's start, as level 0's is 0 there
	const uint32_t *lv = td + 9 + 9 * level;

	if ((level && level >= (td[3] & 0xffff)) || 9 + 9 * (level + 1) > bytes / 4)
		return false;
	out.width = lv[6];
	out.height = lv[7];
	out.depth = lv[8] > 1 ? lv[8] : 1;
	out.rowBytes = lv[4];
	out.va = static_cast<uint64_t>(td[2]) << 12;
	out.length = td[0] | static_cast<uint64_t>(td[1]) << 32;
	out.imageBytes = (lv[2] | static_cast<uint64_t>(lv[3]) << 32) / out.depth;

	// Where in its allocation the texture starts: dwords 4-5 (CoreAnimation's text images start 0x100 into theirs). Read from the
	// allocation's start, text came out shifted by a row and a bit, its end at its start (rdna4_pvtex, 2026-11-05).
	const uint64_t start = (td[4] | static_cast<uint64_t>(td[5]) << 32) + (lv[0] | static_cast<uint64_t>(lv[1]) << 32);

	if (start >= out.length)
		return false;

	out.va += start;
	out.length -= start;
	// an array's slices (WindowServer's 16384x1x3 R32Float: dword 3 0x00030001, dwords 6-7 0x10000; measured 2026-11-05)
	out.slices = td[3] >> 16 ? td[3] >> 16 : 1;
	out.sliceBytes = td[6] | static_cast<uint64_t>(td[7]) << 32;

	static uint32_t volumes;

	if (out.depth > 1 && volumes++ < 8)
		pvlog("host: render: 3D texture %u: %ux%ux%u, level 0 at +%llu, %llu bytes, %u bytes per row, of %llu bytes", id, out.width, out.height,
		      out.depth, td[9] | static_cast<unsigned long long>(td[10]) << 32, td[11] | static_cast<unsigned long long>(td[12]) << 32, out.rowBytes,
		      static_cast<unsigned long long>(out.length));

	return true;
}

// textureRange of a mipmapped texture's level (a pass's attachment level: WindowServer's glass blurs each level from the one before, Tahoe):
// textureSource's level, from its offset to the allocation's end.
bool RDNA4PvHost::levelRange(uint32_t task, uint32_t id, uint32_t level, uint64_t *va, uint64_t *len, uint32_t *bytesPerRow, uint32_t *width,
                             uint32_t *height, uint32_t *format, uint32_t *storage)
{
	TextureSource s;
	if (!textureSource(task, id, s, level) || s.surface.memory || s.depth > 1)
		return false;
	*va = s.va;
	*len = s.length;
	if (bytesPerRow)
		*bytesPerRow = s.rowBytes;
	if (width)
		*width = s.width;
	if (height)
		*height = s.height;
	if (format)
		*format = s.format;
	if (storage)
		*storage = 0;   // ponytail: the stats count a level's draws as shared
	return *len && *len <= (1ull << 30) && guestPfn(task, *va);
}

// A stage's textures' levels 1-7 for a shader that samples at explicit LODs (RDNA4_MTLC_LEVEL_FIRST): each level of the guest's memory in
// place as a level-0 image of its own, into `levels` (level L's T#s at RDNA4_MTLC_LEVEL_STRIDE (L - 1)); a level whose rows are not 128
// bytes apart through its shadow on the card (the held one the pass that drew it left: most sizes' levels, a 200x200 one's all; with the
// level before in their place, WindowServer's glass blurs read level 0 and its tint flickered as a window moved, 2026-11-14). Past its last
// level, or for an IOSurface, an array or a 3D texture, the one before (level 0: the T# stageTextures wrote). The draw's own target level
// is not read by its shader (the glass's blurs read the level before); the others were written back by stageTextures (flushHeldIn over
// the whole texture).
void RDNA4PvHost::levelImages(uint32_t task, const Bindings &bound, const uint32_t *table, uint32_t *levels)
{
	for (uint32_t k = 0; k < 16; k++) {
		const uint32_t *before = table + RDNA4_MTLC_TEXTURE_AT(k) / 4;
		const uint32_t id = bound.texture[k];

		for (uint32_t level = 1; level < RDNA4_MTLC_LEVELS; level++) {
			uint32_t *t = levels + (RDNA4_MTLC_LEVEL_STRIDE * (level - 1) + 32 * k) / 4;
			TextureSource src;
			const TextureFormat *fm = id && textureSource(task, id, src, level) ? textureFormat(src.format) : nullptr;
			const uint64_t bytes = fm ? static_cast<uint64_t>(src.rowBytes) * src.height : 0;
			const bool plain = fm && !src.surface.memory && src.depth == 1 && src.slices == 1 && src.width && src.height && bytes <= src.length;
			uint64_t handle = 0, gpu = 0;
			uint32_t pitch = 0;

			const bool inPlace = plain && !(src.rowBytes % 128) && !(src.rowBytes % fm->bpp) && !(src.va & 0xff) &&
			                     mapGuest(task, src.va, bytes, handle, gpu);

			if (inPlace)
				pitch = src.rowBytes;

			if (inPlace || (plain && !(gInPlace & 16) && shadowTexture(task, id, src, fm->bpp, gpu, pitch))) {
				linearImage(t, gpu, fm->gfx, viewSel(fm->sel, src.swizzle), src.width, src.height, pitch / fm->bpp);
				before = t;
				continue;
			}

			memcpy(t, before, 32);
		}
	}
}

// The samples of a texture drawn into as a multisampled attachment (2x or 4x, 4 or 8 bytes a pixel, its rows at least two pixels' bytes a
// pixel apart: the guest keeps the samples side by side), else nullptr: drawn as one sample, as before.
RDNA4PvHost::MsaaSurface *RDNA4PvHost::msaaTarget(uint32_t task, uint32_t tex, uint32_t width, uint32_t height, uint32_t bpr, uint32_t bpp)
{
	TextureSource ts;

	if (!mRtOpen || (bpp != 4 && bpp != 8) || bpr < 2 * width * bpp || !textureSource(task, tex, ts) || ts.surface.memory ||
	    (ts.samples != 2 && ts.samples != 4))
		return nullptr;

	return msaaSurface(task, tex, width, height, ts.samples, bpp);
}

// A pass's multisampled attachment resolved: rdna4_resolve (tools/metal/m3/kernels.metal) averages its samples into the texture's memory as
// one sample, where draws went before multisampling (copyWholeTexture copies it into the resolve texture after). Run on the compute queue
// once the draws into the samples are done; an sRGB texture's (RGBA8 or BGRA8 sRGB) by rdna4_resolve_srgb, in linear light.
bool RDNA4PvHost::resolveMsaa(uint32_t task, uint32_t tex)
{
	MsaaSurface *ms = nullptr;
	TextureSource ts;

	for (MsaaSurface &m : mMsaa)
		if (m.handle && m.task == task && m.tex == tex)
			ms = &m;

	const uint64_t bytes = ms && textureSource(task, tex, ts) ? static_cast<uint64_t>(ts.rowBytes) * ts.height : 0;
	const char *kernel = ts.format == 71 || ts.format == 81 ? "rdna4_resolve_srgb" : "rdna4_resolve";
	uint32_t prog = 0;

	for (unsigned i = 0; bytes && i < kMtlKernelCount && !prog; i++)
		if (!strcmp(kMtlKernels[i].name, kernel))
			prog = program(i);

	uint64_t handle = 0, gpu = 0, tableHandle = 0, tableGpu = 0, micros = 0;

	if (!prog || !bytes || bytes > ts.length || ts.width != ms->width || ts.height != ms->height ||
	    !mapGuest(task, ts.va, bytes, handle, gpu, true))
		return false;

	static uint32_t table[0x400 / 4];   // ponytail: one host, its work loop only
	// 16_16_16_16 float or 8_8_8_8 unorm, as stored; 10_10_10_2 unorm for RGB10A2 and BGR10A2 (vkQuake's scene: averaged as 8-bit
	// channels its bit fields were mixed)
	const TextureFormat *fm = textureFormat(ts.format);
	const uint32_t raw = fm && fm->gfx == 36 ? 36 : ms->bpp == 8 ? 57 : 42, sel = 4 | 5 << 3 | 6 << 6 | 7 << 9;

	memset(table, 0, sizeof(table));
	msaaImage(table + RDNA4_MTLC_TABLE_TEXTURES / 4, ms->gpu, raw, sel, ms->width, ms->height, ms->samples == 4 ? 2 : 1);
	linearImage(table + (RDNA4_MTLC_TABLE_TEXTURES + 32) / 4, gpu, raw, sel, ts.width, ts.height, ts.rowBytes / ms->bpp);

	if (gCompute->rtAlloc(this, sizeof(table), tableHandle, tableGpu) != kIOReturnSuccess)
		return false;

	bool ok = gCompute->rtCopy(this, tableHandle, 0, kernel_task, reinterpret_cast<mach_vm_address_t>(table), sizeof(table), true) == kIOReturnSuccess;
	RDNA4Dispatch d {};
	const uint32_t dims[6] = {8, 8, 1, ts.width, ts.height, 1};   // threads per threadgroup, threads in the grid (air2amdgpu.cpp's kernargs)

	d.program = prog;
	for (unsigned i = 0; i < 3; i++) {
		d.groupSize[i] = dims[i];
		d.groups[i] = (dims[i + 3] + dims[i] - 1) / dims[i];
	}
	memcpy(d.kernargs, dims, sizeof(dims));
	memcpy(d.kernargs + sizeof(dims), &tableGpu, 8);
	d.kernargBytes = sizeof(dims) + 8;

	waitDraws();   // the compute queue does not wait for the draws into the samples
	ok = ok && gCompute->rtDispatch(this, d, micros) == kIOReturnSuccess;
	gCompute->rtFree(this, tableHandle);
	dropShadows(nullptr, task, ts.va);

	return ok;
}

// The texture any view is made from, else the id itself: what a depth or stencil buffer on the card is kept by, which a shader may sample
// through another view (viewParent takes plain views of the same format only: the draws go into their parent). Also of a view textureSource
// refuses (a depth-only view of Depth32Float_Stencil8 has another pixel size), which notes its texture before it does.
uint32_t RDNA4PvHost::viewedTexture(uint32_t task, uint32_t id) {
	TextureSource src;

	(void)textureSource(task, id, src);

	return src.texture ? src.texture : id;
}

// Row y's first `bytes` bytes of a texture textureSource found; of a 3D texture, row y % height of slice y / height.
bool RDNA4PvHost::readTextureRow(uint32_t task, const TextureSource &src, uint32_t y, uint8_t *dst, uint32_t bytes)
{
	const uint64_t at = static_cast<uint64_t>(y / src.height) * src.imageBytes + static_cast<uint64_t>(y % src.height) * src.rowBytes;

	if (src.surface.memory) {
		cardToMemory(src.surface.surface);

		return src.surface.memory->readBytes(src.surface.base + at, dst, bytes) == bytes;
	}

	return readGuest(task, src.va + at, dst, bytes);
}

// M4: a stage's (or a kernel's) textures 0-15 and samplers 0-15: each texture's mip level 0 staged into the runtime at a pitch of a multiple
// of 128 bytes (gfx12's linear images), and the T#s and S#s written into `table` (its layout in include/rdna4mtlc.h, shared with
// air2amdgpu.cpp). A texture resource (measured, docs/m1-stream.md s.5b):
// {u64 bytes, u32 start page, u32 (array << 16) | mips, ..., from dword 9 per level {u64 offset, u64 bytes, u64 bytes per row, u32 width,
// height, depth}, then ..., 0x2c, its own id, (Metal pixel format << 16) | usage}. A sampler resource (type 7, tag 3, 36 bytes) packs at
// dword 3: mag [1:0], min [3:2], address s [10:8], t [14:12], r [18:16], mip [25:24], anisotropy [30:26], normalized [31].
// The bytes of a small texture's rows that are not 0 (-1: too large or not read): an image the guest has not filled yet reads all 0.
int RDNA4PvHost::inkedBytes(uint32_t task, const TextureSource &src, uint32_t bpp)
{
	static uint8_t row[1024];
	const uint32_t bytes = src.width * bpp;
	int inked = 0;

	if (src.height > 256 || !bytes || bytes > sizeof(row))
		return -1;

	for (uint32_t y = 0; y < src.height; y++) {
		if (!readTextureRow(task, src, y, row, bytes))
			return -1;

		for (uint32_t i = 0; i < bytes; i++)
			inked += row[i] != 0;
	}

	return inked;
}

// `writes`: the shader may write its textures (a kernel, or a fragment shader without a colour output); those with
// MTLTextureUsageShaderWrite are then copied back after it. CoreAnimation makes its textures with that usage and draws only read them.
bool RDNA4PvHost::stageTextures(uint32_t task, const Bindings &bound, uint32_t *table, StagedTexture (&out)[RDNA4_MTLC_TEXTURES], bool talk, const char *stageName,
                                bool writes, uint32_t texturesWritten, unsigned textures) {
	bool ok = true;
	for (unsigned k = 0; k < textures && ok; k++) {   // textures: the table's (a kernel's has 0-15)
		const uint32_t id = bound.texture[k];
		TextureSource src;
		if (!id) {   // a 1x1 texel of the spare buffer: an image instruction on an all-zero T# can stall the texture unit
			linearImage(table + RDNA4_MTLC_TEXTURE_AT(k) / 4, mGfxSpare.gpu, 42, 4 | 5 << 3 | 6 << 6 | 7 << 9, 1, 1, RDNA4_MTLC_SPARE_PITCH);
			continue;
		}
		bool earlier = false;   // the same texture in an earlier slot: its T#
		for (unsigned j = 0; j < k && !earlier; j++)
			if ((earlier = bound.texture[j] == id))
				memcpy(table + RDNA4_MTLC_TEXTURE_AT(k) / 4, table + RDNA4_MTLC_TEXTURE_AT(j) / 4, 32);
		if (earlier)
			continue;

		ok = textureSource(task, id, src);

		mReadsBatched |= id && drawnInBatch(task, id);   // (copies are in the batch as task and target 0)

		// Over a held target's memory: what was drawn into it written back first. The draw's own held target is read from a copy instead
		// (copyHeld).
		if (ok)
			flushHeldIn(src.surface.surface, task, src.surface.memory ? src.surface.base : src.va,
			            src.surface.memory ? static_cast<uint64_t>(src.rowBytes) * src.height : src.length, heldFor(task, mDrawTarget));

		// Not a texture at all: a binding left from an earlier encoder whose id was used again (Xgc's slot 3 named a function), which the
		// shader does not sample. The spare texel as for no binding; refused, it took the whole draw with it.
		if (!ok && src.type != 2 && src.type != 3 && src.type != 5) {
			linearImage(table + RDNA4_MTLC_TEXTURE_AT(k) / 4, mGfxSpare.gpu, 42, 4 | 5 << 3 | 6 << 6 | 7 << 9, 1, 1, RDNA4_MTLC_SPARE_PITCH);
			ok = true;
			continue;
		}

		// A 1D array (WindowServer's colour lookup tables) staged as a 3D image's slices are, sampled through a 1D-array T#; a 2D array
		// (kitty's glyph atlas, through AppleMetalOpenGLRenderer) the same way through a 2D-array T#.
		const bool array1d = ok && src.slices > 1 && src.depth == 1 && src.height == 1 && src.sliceBytes;
		const bool array2d = ok && src.slices > 1 && src.depth == 1 && src.height > 1 && src.sliceBytes;

		if (array1d || array2d) {
			src.depth = src.slices;
			src.imageBytes = src.sliceBytes;
		}

		const uint32_t format = src.format, usage = src.usage;
		const TextureFormat *fm = textureFormat(format);
		const uint32_t w = src.width, h = src.height, depth = src.depth, rowBytes = src.rowBytes;
		// A depth texture (Depth32Float, Depth32Float_Stencil8: vkQuake's scene depth, which its depth pyramid and ambient-occlusion pass
		// read): on the card only (mStencil, kept by the texture a pass's view is of), so read there as the depth block wrote it: 64KB_2D at
		// the target's size, Z_32_FLOAT as 32_FLOAT with the depth in x, after the draws into it (their caches flushed). One no draw has used
		// yet is made, with its pass's clear (refused, the pyramid culled every surface). textureSource refuses such a private texture, with
		// no guest memory to read, after noting its format, size and samples.
		const bool depthTexture = (format == 252 || format == 260) && src.type == 2 && w && h && src.texture;
		const StencilBuf *zb = nullptr;
		if (depthTexture)
			for (const StencilBuf &b : mStencil)
				if (b.handle && b.task == task && b.tex == src.texture && b.bpp == 4 && w <= b.width && h <= b.height)
					zb = &b;
		if (depthTexture && !zb)
			zb = stencilFor(task, src.texture, 4, w, h, src.samples);
		static uint32_t depthLines;   // diag: why a depth texture is not read from the card
		if ((format == 252 || format == 260) && !zb && depthLines++ < 8) {
			uint32_t held = 0;
			for (const StencilBuf &b : mStencil)
				held += b.handle && b.task == task ? 1 : 0;
			pvstat("host: render: %s texture %u (resource %u, the texture %u, type %u): depth %ux%u x%u not on the card (textureSource %s, %u of "
			       "the task's depth and stencil buffers there)", stageName, k, id, src.texture, src.type, w, h, src.samples, ok ? "ok" : "refused", held);
		}
		if (zb) {
			ok = true;
			waitDraws();
			msaaImage(table + RDNA4_MTLC_TEXTURE_AT(k) / 4, zb->gpu, 22, 4 | 1u << 9, w, h, static_cast<uint32_t>(__builtin_ctz(zb->samples)));
			continue;
		}
		if (talk)
			pvlog("host: render:   %s texture %u: resource %u (type %u), format %u, %ux%ux%u, %u bytes per row, %d bytes not 0", stageName, k, id,
			      src.type, format, w, h, depth, rowBytes, ok && fm ? inkedBytes(task, src, fm->bpp) : -1);
		// A single row wider than a T# holds (16384 texels): a texture buffer (Sublime Text's through AppleMetalOpenGLRenderer, 24576 RGBA32Float
		// texels from a GL buffer texture), which the translator reads as rows of 16384 (air2amdgpu.cpp read_texture_buffer_1d): given as
		// such rows, the linear row exactly.
		const bool wideRow = h == 1 && depth == 1 && w > 16384 && !array1d && !array2d;
		auto image = [&](uint32_t *t, uint64_t at, uint32_t pitchPx) {
			if (wideRow)
				linearImage(t, at, fm->gfx, viewSel(fm->sel, src.swizzle), 16384, (w + 16383) / 16384, 16384);
			else
				linearImage(t, at, fm->gfx, viewSel(fm->sel, src.swizzle), w, h, pitchPx);
		};
		ok = ok && fm && w && h && (w <= 16384 || (wideRow && w <= 16384u * 16384u)) && h <= 16384 && rowBytes >= w * fm->bpp &&
		     static_cast<uint64_t>(rowBytes) * h <= src.length;
		ok = ok && (depth == 1 || (depth <= 2048 && src.imageBytes >= static_cast<uint64_t>(rowBytes) * h && src.imageBytes * depth <= src.length));
		if (!ok) {
			if (talk || mTexLines++ < 2)   // per stats period
				pvstat("host: render: %s texture %u (resource %u, type %u): format %u, %ux%ux%u, %u bytes per row: not supported yet", stageName, k,
				      id, src.type, format, w, h, depth, rowBytes);
			break;
		}
		// In place when the hardware can read the texture as the guest has it: 2D, its rows a multiple of 128 bytes apart (the rig's linear pitch),
		// or a single row, and its start 256-byte aligned (a T#'s base has no lower bits: a texture off it was read shifted, the end of each
		// row at the start of the next; mapMemory refuses an IOSurface's).
		const uint64_t used = static_cast<uint64_t>(rowBytes) * h;
		uint64_t gpu = 0;

		const bool pitched = h == 1 || (!(rowBytes % 128) && !(rowBytes % fm->bpp));
		const bool based = src.surface.memory || !(src.va & 0xff);
		const bool kind = src.surface.memory ? !(gInPlace & 4) : !(gInPlace & 8);
		const bool shaderWrites = writes && (usage & 2) && src.type == 2;
		// An IOSurface the kernel writes (texturesWritten, from the helper) where it cannot be in place, a plane off a 256-byte boundary
		// (a 420v pixel buffer's at +0x20: VideoToolbox's conversions came out all 0): copied, and its rows written back after.
		const bool surfaceWrites = writes && src.type == 5 && (texturesWritten & (1u << k)) && depth == 1;
		uint32_t shadowPitch = 0;
		// a large read-only texture through a shadow on the card first (read across the bus each draw in place), in place when it gets none
		const bool large = src.type == 3 && used >= (4u << 20) && used <= kShadowMax && !(gInPlace & 1024);
		// The draw's own target in the guest's memory, read by its shader (CoreAnimation's backdrop materials read what the draws before
		// left through a texture of the target): a copy as those draws left it, made after them (on the card, in the ring), not the memory
		// the draw writes. Read in place while the draw wrote it, the ring hung now and then on the lock screen: no fault, SPI, SC and DB
		// busy (2026-11-07). A surface on the card is read in place as before (hours of the desktop's vibrancy so; copied, each such draw
		// wrote it back and loaded it again).
		const CardSurface *card = src.surface.memory ? cardSurface(src.surface.surface) : nullptr;
		const bool feedback = mDrawTarget && id == mDrawTarget && depth == 1 && used <= kShadowMax && !(card && card->loaded);
		// The held target itself: its shadow on the card holds what the draws before wrote, part of it still in the colour block's caches.
		// Sampled in place it read what was not written back yet: CoreAnimation's menus came up opaque and turned translucent a part
		// at a time (2026-11-10). A copy made after them instead, as for any other feedback read.
		const HeldTarget *own = feedback ? heldFor(task, id) : nullptr;
		const bool heldCopy = own && !(gInPlace & 16) && copyHeld(*own, w, h, fm->bpp, gpu, shadowPitch);
		const bool shadowed = heldCopy || ((large || feedback) && !(gInPlace & 16) && shadowTexture(task, id, src, fm->bpp, gpu, shadowPitch));
		const bool inPlace = !shadowed && !feedback && (gInPlace & 1) && kind && depth == 1 && pitched && based;   // a copy at least

		if (inPlace && (src.surface.memory ? onCard(src.surface, used, gpu) || mapMemory(src.surface.memory, src.surface.base, used, out[k].handle, gpu)
		                                   : mapGuest(task, src.va, used, out[k].handle, gpu, shaderWrites))) {
			out[k].va = 0;   // nothing to copy back: the card writes the guest's memory itself
			out[k].writable = false;
			image(table + RDNA4_MTLC_TEXTURE_AT(k) / 4, gpu, h == 1 ? w : rowBytes / fm->bpp);
			mInPlace++;
			continue;
		}

		// Through a shadow; not one the shader writes (copied back after the draw as before).
		if (shadowed || (!shaderWrites && !surfaceWrites && !(gInPlace & 16) && !large && shadowTexture(task, id, src, fm->bpp, gpu, shadowPitch))) {
			uint32_t *t = table + RDNA4_MTLC_TEXTURE_AT(k) / 4;

			if (array1d)
				linearArray1d(t, gpu, fm->gfx, viewSel(fm->sel, src.swizzle), w, depth);
			else if (array2d)
				linearArray2d(t, gpu, fm->gfx, viewSel(fm->sel, src.swizzle), w, h, depth);
			else if (depth > 1)
				linearVolume(t, gpu, fm->gfx, viewSel(fm->sel, src.swizzle), w, h, depth);
			else
				image(t, gpu, shadowPitch / fm->bpp);

			mCopied++;
			continue;
		}

		mCopied++;
		if (mStagedLines++ < 4)
			pvstat("host: render: %s texture %u (resource %u, type %u): format %u, usage 0x%x, %ux%ux%u, %u bytes per row: copied for the draw%s",
			       stageName, k, id, src.type, format, usage, w, h, depth, rowBytes, shaderWrites ? " (the shader writes it)" : "");

		const uint32_t texPitch = (w * fm->bpp + 127) & ~127u;   // bytes
		// a 3D image's slices: height rows of the row's bytes aligned to 256, not to the pitch's 128 (rdna4-mtltex3d, 2026-11-04)
		const uint64_t slice = depth > 1 ? static_cast<uint64_t>((w * fm->bpp + 255) & ~255u) * h : static_cast<uint64_t>(texPitch) * h;
		const uint64_t bytes = slice * depth;
		uint8_t *pooled = nullptr;
		const bool inPool = poolTake(bytes, gpu, pooled);
		auto *copy = inPool ? pooled : static_cast<uint8_t *>(IOMalloc(bytes));
		const char *step = "staging memory";
		uint32_t y = 0;

		ok = copy != nullptr;
		if (ok && depth > 1)
			memset(copy, 0, bytes);

		if (drawing(task, id))   // copied by the CPU: what draws in flight put into it first
			waitDraws();

		const uint64_t copyFrom = nowNs();

		for (; y < h * depth && ok; y++)
			ok = readTextureRow(task, src, y, copy + (y / h) * slice + static_cast<uint64_t>(y % h) * texPitch, w * fm->bpp);

		mCopyNs += nowNs() - copyFrom;
		mCopiedBytes += static_cast<uint64_t>(w) * fm->bpp * h * depth;

		if (!ok && copy)
			step = "its rows";

		if (ok && !inPool) {   // not in the pool: a runtime buffer of its own
			step = "runtime allocation";
			ok = gCompute->rtAlloc(this, bytes, out[k].handle, gpu) == kIOReturnSuccess;
		}

		if (ok && !inPool) {
			step = "copy into the runtime";
			ok = gCompute->rtCopy(this, out[k].handle, 0, kernel_task, reinterpret_cast<mach_vm_address_t>(copy), bytes, true) == kIOReturnSuccess;
		}

		out[k].cpu = inPool ? pooled : nullptr;
		if (copy && !inPool)
			IOFree(copy, bytes);

		if (!ok) {
			if (talk || mTexLines++ < 2)
				pvstat("host: render: %s texture %u (resource %u, type %u): format %u, %ux%ux%u, %llu bytes at 0x%llx of %llu: %s failed (row %u)",
				      stageName, k, id, src.type, format, w, h, depth, static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(src.va),
				      static_cast<unsigned long long>(src.length), step, y ? y - 1 : 0);
			break;
		}
		const uint32_t pitchPx = texPitch / fm->bpp;
		out[k].va = src.va;
		out[k].rowBytes = rowBytes;
		out[k].pitch = texPitch;
		out[k].rowLen = w * fm->bpp;
		out[k].height = h;
		out[k].writable = (writes && (usage & 2) && src.type == 2 && depth == 1) || surfaceWrites;   // MTLTextureUsageShaderWrite; not read-only (type 3) or 3D

		if (surfaceWrites && talk)
			pvlog("host: render:   %s texture %u: IOSurface written by the kernel, not in place: copied, its rows written back after", stageName, k);

		if (surfaceWrites && src.surface.memory->prepare() == kIOReturnSuccess) {   // held past src: written back by releaseTextures
			src.surface.surface->retain();
			src.surface.memory->retain();
			out[k].surface = src.surface.surface;
			out[k].memory = src.surface.memory;
			out[k].base = src.surface.base;
		} else if (surfaceWrites) {
			out[k].writable = false;
		}
		if (array1d)
			linearArray1d(table + RDNA4_MTLC_TEXTURE_AT(k) / 4, gpu, fm->gfx, viewSel(fm->sel, src.swizzle), w, depth);
		else if (array2d)
			linearArray2d(table + RDNA4_MTLC_TEXTURE_AT(k) / 4, gpu, fm->gfx, viewSel(fm->sel, src.swizzle), w, h, depth);
		else if (depth > 1)
			linearVolume(table + RDNA4_MTLC_TEXTURE_AT(k) / 4, gpu, fm->gfx, viewSel(fm->sel, src.swizzle), w, h, depth);
		else
			image(table + RDNA4_MTLC_TEXTURE_AT(k) / 4, gpu, pitchPx);
	}
	for (unsigned k = 0; k < 16 && ok; k++) {
		const uint32_t id = bound.sampler[k];
		uint32_t rec[3] = {}, sd[9] = {};
		if (!id)
			continue;
		ok = readGuest(task, heapRecord(task, id), reinterpret_cast<uint8_t *>(rec), sizeof(rec)) && (rec[0] & 0xff) == 7 && (rec[0] >> 8) >= 16 &&
		     readGuest(task, rec[1], reinterpret_cast<uint8_t *>(sd), 16) && sd[0] == 3;
		if (!ok) {
			if (talk || mTexLines++ < 2)
				pvstat("host: render: %s sampler %u (resource %u): record %08x %08x, descriptor %08x %08x %08x %08x: not supported yet", stageName,
				      k, id, rec[0], rec[1], sd[0], sd[1], sd[2], sd[3]);
			break;
		}

		const uint32_t d = sd[3];
		static const uint32_t clamp[8] = {2, 3, 0, 1, 6, 6, 2, 2};   // Metal: edge, mirror-clamp-to-edge, repeat, mirror, zero, border
		uint32_t *sm = table + (RDNA4_MTLC_TABLE_SAMPLERS + 16 * k) / 4;   // SQ_IMG_SAMP_WORD0-3; ponytail: no anisotropy, LOD unclamped, border transparent black
		sm[0] = clamp[(d >> 8) & 7] | clamp[(d >> 12) & 7] << 3 | clamp[(d >> 16) & 7] << 6 | (d >> 31 ? 0 : 1u << 15);
		sm[1] = 0xfffu << 13;
		sm[2] = (d & 3) << 20 | ((d >> 2) & 3) << 22 | ((d >> 24) & 3) << 26;
		sm[3] = 0;
	}
	return ok;
}

// The shadow of a texture with this key, or nullptr.
RDNA4PvHost::Shadow *RDNA4PvHost::findShadow(const ShadowKey &k)
{
	for (Shadow &s : mShadows) {
		const bool same = s.handle && s.surface == k.surface && (k.surface || s.task == k.task) && s.at == k.at && s.rowBytes == k.rowBytes &&
		                  s.width == k.width && s.height == k.height && s.depth == k.depth && s.bpp == k.bpp && s.imageBytes == k.imageBytes;

		if (same)
			return &s;
	}

	return nullptr;
}

// Whether a shadow still holds what the guest has: not written since by anyone but the card through it, the surface's lock seeds where it
// has them, and not older than kShadowAge (a write the host does not see: a guest texture the CPU wrote, a surface written without a lock).
bool RDNA4PvHost::shadowCurrent(const Shadow &s) const
{
	if (isHeld(s))
		return true;

	const bool locked = s.surface && (gSurfaceFns.lockSeed(s.surface) != s.lockSeed || gSurfaceFns.unlockSeed(s.surface) != s.unlockSeed);
	const int stale = !s.valid ? 0 : nowNs() - s.when >= (s.readOnly ? kShadowAgeReadOnly : kShadowAge) ? 1 : locked ? 2 : -1;

	if (stale >= 0)
		const_cast<uint32_t &>(mStale[stale])++;

	return stale < 0;
}

// A shadow for this key in place of the least recently used one, its buffer `pitch` bytes a row; nothing in it yet (valid false).
RDNA4PvHost::Shadow *RDNA4PvHost::makeShadow(const ShadowKey &k)
{
	// as the card reads them: rows 128 bytes apart; a 3D image's or an array's slices `height` rows of the row's bytes aligned to 256
	// (rdna4-mtltex3d, 2026-11-04)
	const uint32_t pitch = (k.width * k.bpp + 127) & ~127u;
	const uint64_t slice = k.depth > 1 ? static_cast<uint64_t>((k.width * k.bpp + 255) & ~255u) * k.height : static_cast<uint64_t>(pitch) * k.height;
	const uint64_t bytes = slice * k.depth;
	Shadow *s = nullptr;

	if (bytes > kShadowMax)
		return nullptr;

	for (Shadow &e : mShadows) {
		if (shadowBusy(e))
			continue;

		s = !s || e.used < s->used ? &e : s;
	}

	if (!s)
		return nullptr;

	// on the card when the card can fill it and write it back (a 2D texture, a DMA packet a row), else in host memory for the CPU
	const bool contiguous = pitch == k.rowBytes && pitch == k.width * k.bpp;   // copied in 1 MiB pieces, not a packet a row
	const bool onCard = k.depth == 1 && (k.height <= kDmaRows || contiguous) && !(gInPlace & 64);

	if (s->handle && (s->bytes < bytes || onCard != !s->cpu))
		freeShadow(*s);

	// within the budget: the least recently used ones' memory given back
	while (mShadowBytes + (s->handle ? 0 : bytes) > kShadowBudget) {
		Shadow *old = nullptr;

		for (Shadow &e : mShadows)
			if (e.handle && &e != s && !shadowBusy(e))
				old = !old || e.used < old->used ? &e : old;

		if (!old)
			break;

		freeShadow(*old);
	}

	if (s->handle && !shadowIdle(*s))
		waitDraws();   // draws in flight may read it

	if (!s->handle) {
		uint64_t cpu = 0;
		const IOReturn r = onCard ? gCompute->rtAlloc(this, bytes, s->handle, s->gpu)
		                          : gCompute->rtAllocHost(this, kernel_task, bytes, 0, s->handle, s->gpu, cpu);

		if (r != kIOReturnSuccess) {
			s->handle = 0;

			return nullptr;
		}

		s->cpu = reinterpret_cast<uint8_t *>(cpu);
		s->bytes = bytes;
		mShadowBytes += bytes;
	}

	if (k.surface)
		k.surface->retain();

	if (s->surface)
		s->surface->release();

	s->surface = k.surface;
	s->task = k.task;
	s->at = k.at;
	s->rowBytes = k.rowBytes;
	s->width = k.width;
	s->height = k.height;
	s->depth = k.depth;
	s->bpp = k.bpp;
	s->imageBytes = k.imageBytes;
	s->pitch = pitch;
	s->slice = slice;
	s->valid = false;
	s->used = ++mShadowClock;
	mShadowsMade++;

	return s;
}

// The guest's rows copied into the shadow (after the draws in flight: one may write them); its seeds and time noted.
bool RDNA4PvHost::fillShadow(Shadow &s, IOMemoryDescriptor *memory, bool written)
{
	const uint64_t from = nowNs();
	const uint32_t rowLen = s.width * s.bpp;
	bool ok = true;

	cardToMemory(s.surface);

	if (!s.cpu)
		return fillShadowOnCard(s, memory);

	if (written || !shadowIdle(s))
		waitDraws();   // a draw in flight writes the texture, or reads the shadow

	if (s.surface) {
		s.lockSeed = gSurfaceFns.lockSeed(s.surface);
		s.unlockSeed = gSurfaceFns.unlockSeed(s.surface);
	}

	for (uint32_t y = 0; y < s.height * s.depth && ok; y++) {
		uint8_t *row = s.cpu + (y / s.height) * s.slice + static_cast<uint64_t>(y % s.height) * s.pitch;
		const uint64_t at = s.at + (y / s.height) * s.imageBytes + static_cast<uint64_t>(y % s.height) * s.rowBytes;

		ok = memory ? memory->readBytes(at, row, rowLen) == rowLen : readGuest(s.task, at, row, rowLen);
	}

	__sync_synchronize();   // seen by the card (snooped) before the submit
	mCopyNs += nowNs() - from;
	mCopiedBytes += static_cast<uint64_t>(rowLen) * s.height * s.depth;

	CopiedTop *slot = nullptr;
	for (CopiedTop &t : mCopiedTop) {   // the textures copied most: this one's entry, else the one copied least
		if (t.at == s.at && t.task == s.task) {
			slot = &t;
			break;
		}
		slot = !slot || t.bytes < slot->bytes ? &t : slot;
	}
	if (slot->at != s.at || slot->task != s.task)
		*slot = {s.at, 0, s.task, s.width, s.height, s.rowBytes, 0, s.surface != nullptr};
	slot->bytes += static_cast<uint64_t>(rowLen) * s.height * s.depth;
	slot->times++;

	s.valid = ok;
	s.when = nowNs();
	memset(s.dirty, 0, sizeof(s.dirty));

	return ok;
}

// A shadow on the card filled by the card: the guest's rows copied into it in the graphics ring, after the draws before (which may write
// the texture, or read the shadow), before the draws after; the CPU neither copies nor waits.
bool RDNA4PvHost::fillShadowOnCard(Shadow &s, IOMemoryDescriptor *memory)
{
	const uint64_t span = static_cast<uint64_t>(s.rowBytes) * (s.height - 1) + s.width * s.bpp;
	uint64_t handle = 0, src = 0;
	bool ok = memory ? memory->prepare() == kIOReturnSuccess : true;

	if (ok) {   // a surface's memory mapped from 256 bytes below (mapMemory's alignment)
		ok = (memory ? mapMemory(memory, s.at & ~0xffull, span + (s.at & 0xff), handle, src) : mapGuest(s.task, s.at, span, handle, src)) &&
		     rowsOnCard(src + (memory ? s.at & 0xff : 0), s.rowBytes, s.gpu, s.pitch, s.width * s.bpp, s.height);

		if (memory)
			memory->complete();
	}

	if (s.surface) {
		s.lockSeed = gSurfaceFns.lockSeed(s.surface);
		s.unlockSeed = gSurfaceFns.unlockSeed(s.surface);
	}

	mCopiedBytes += static_cast<uint64_t>(s.width) * s.bpp * s.height;
	mCardFills++;
	s.valid = ok;
	s.when = nowNs();
	s.serial = mDrawSerial;   // the fill in flight writes it
	memset(s.dirty, 0, sizeof(s.dirty));

	return ok;
}

// What draws since the fill drew into a shadow's texture (dirty) copied into it, on the card after them; true when it holds what the
// texture has (nothing was drawn, or the rows came), false when it must be filled whole. A draw into a texture dropped its shadows, and
// each was filled whole again for the next draw that read it: a 4K target 33 MB for a draw that touched a corner.
bool RDNA4PvHost::refreshShadow(Shadow &s, IOMemoryDescriptor *memory)
{
	const uint32_t x0 = s.dirty[0], y0 = s.dirty[1], x1 = s.dirty[2], y1 = s.dirty[3];
	const uint64_t span = static_cast<uint64_t>(s.rowBytes) * (s.height - 1) + s.width * s.bpp;
	uint64_t handle = 0, src = 0;

	if (x1 <= x0 || y1 <= y0)
		return true;

	// An IOSurface kept on the card: the draws went into its card copy and its memory has what it had before them, so the rows come from
	// that copy (from its memory they were the old pixels: squares flickering over Safari's hovered tab, 2026-11-17).
	const CardSurface *card = s.surface ? cardSurface(s.surface) : nullptr;
	const bool fromCard = card && card->loaded && s.at >= card->base && s.at + span <= card->base + card->bytes;

	if (s.depth > 1 || x1 > s.width || y1 > s.height || (!fromCard && memory && memory->prepare() != kIOReturnSuccess))
		return false;

	bool ok = fromCard || (memory ? mapMemory(memory, s.at & ~0xffull, span + (s.at & 0xff), handle, src) : mapGuest(s.task, s.at, span, handle, src));

	if (!fromCard && memory)
		memory->complete();

	src = fromCard ? card->gpu + (s.at - card->base) : src + (memory ? s.at & 0xff : 0);
	ok = ok && rowsOnCard(src + static_cast<uint64_t>(y0) * s.rowBytes + x0 * s.bpp, s.rowBytes,
	                      s.gpu + static_cast<uint64_t>(y0) * s.pitch + x0 * s.bpp, s.pitch, (x1 - x0) * s.bpp, y1 - y0);

	if (ok) {
		memset(s.dirty, 0, sizeof(s.dirty));
		s.serial = mDrawSerial;   // the copy in flight writes it
		mCardFills++;
	}

	return ok;
}

// A draw into a target (its scissor, else all of it): the shadows of the target keep what they hold elsewhere and are refreshed where it
// drew before they are read again (refreshShadow). One of another size or pixel (a view of it) is dropped as before.
void RDNA4PvHost::drewInto(const OSObject *surface, uint32_t task, uint64_t at, const Draw &draw, uint32_t width, uint32_t height,
                           uint32_t bpp)
{
	uint32_t x0 = 0, y0 = 0, x1 = width, y1 = height;

	if (draw.scissorSet) {
		x0 = draw.scissor[0] < width ? static_cast<uint32_t>(draw.scissor[0]) : width;
		y0 = draw.scissor[1] < height ? static_cast<uint32_t>(draw.scissor[1]) : height;
		x1 = draw.scissor[2] < width - x0 ? x0 + static_cast<uint32_t>(draw.scissor[2]) : width;
		y1 = draw.scissor[3] < height - y0 ? y0 + static_cast<uint32_t>(draw.scissor[3]) : height;
	}

	for (Shadow &s : mShadows) {
		if (s.surface != surface || (!surface && s.task != task) || s.at != at || isHeld(s))
			continue;

		if (!s.valid || s.width != width || s.height != height || s.bpp != bpp || s.depth > 1) {
			s.valid = false;
			continue;
		}

		const bool none = s.dirty[2] <= s.dirty[0] || s.dirty[3] <= s.dirty[1];

		s.dirty[0] = none || x0 < s.dirty[0] ? x0 : s.dirty[0];
		s.dirty[1] = none || y0 < s.dirty[1] ? y0 : s.dirty[1];
		s.dirty[2] = none || x1 > s.dirty[2] ? x1 : s.dirty[2];
		s.dirty[3] = none || y1 > s.dirty[3] ? y1 : s.dirty[3];
	}
}

// The held target as the draws before left it, for a draw that samples it: copied from its shadow by the card in the ring after them
// (the idle barrier writes their colour caches back) into a buffer of the card's. Only the card writes that buffer, after the draws
// that read the copy before: the host never waits for it. In the staging pool instead, each piece taken waited for the card: a
// window dragged translucent across the displays' edge spent 3 s of every 5 waiting (2026-11-10). False when the target is not of
// that size and pixel, or larger than a shadow may be: the held shadow is then read in place, as before.
bool RDNA4PvHost::copyHeld(const HeldTarget &h, uint32_t width, uint32_t height, uint32_t bpp, uint64_t &gpu, uint32_t &pitch)
{
	const Shadow &s = *h.shadow;
	const uint64_t bytes = static_cast<uint64_t>(s.pitch) * s.height;

	if (s.width != width || s.height != height || s.bpp != bpp || s.depth > 1 || bytes > kShadowMax)
		return false;

	if (bytes > mHeldCopy.bytes) {   // grown: the smaller one may still be read by draws in flight
		if (mHeldCopy.handle) {
			waitDraws();
			gCompute->rtFree(this, mHeldCopy.handle);
			mHeldCopy = {};
		}

		if (gCompute->rtAlloc(this, bytes, mHeldCopy.handle, mHeldCopy.gpu) != kIOReturnSuccess) {
			mHeldCopy = {};
			return false;
		}

		mHeldCopy.bytes = bytes;
	}

	// The whole target: a draw may sample it anywhere, not only where it draws. Tahoe's Liquid Glass reads the backdrop around its
	// shape (blur, refraction): with only the pixels the draw could write (and 16 more) copied, the rest of the copy was an earlier
	// draw's, and Finder's toolbar buttons and sidebar showed stale blocks with hard edges (2026-11-12). Sequoia draws no such glass.
	if (!rowsOnCard(s.gpu, s.pitch, mHeldCopy.gpu, s.pitch, s.pitch, s.height))
		return false;

	gpu = mHeldCopy.gpu;
	pitch = s.pitch;

	return true;
}

// A texture the card cannot read in place, read from its shadow: the one kept while it holds what the guest has, else filled anew.
bool RDNA4PvHost::shadowTexture(uint32_t task, uint32_t id, const TextureSource &src, uint32_t bpp, uint64_t &gpu, uint32_t &pitch)
{
	const Surface &sf = src.surface;
	const uint32_t depth = src.depth > 1 ? src.depth : 1;
	const ShadowKey key = {sf.surface, task, sf.memory ? sf.base : src.va, src.rowBytes, src.width, src.height, depth, bpp,
	                       depth > 1 ? src.imageBytes : static_cast<uint64_t>(src.rowBytes) * src.height};
	const bool readOnly = !sf.surface && src.type == 3;
	const uint64_t print = readOnly ? texturePrint(task, src, bpp) : 0;
	Shadow *s = findShadow(key);

	const bool current = s && shadowCurrent(*s);

	if (current && s->readOnly && s->print != print)
		mStale[3]++;

	if (current && (!s->readOnly || s->print == print) && refreshShadow(*s, sf.memory)) {
		mCopiesReused++;
	} else {
		s = s ? s : makeShadow(key);

		if (!s || !fillShadow(*s, sf.memory, drawing(task, id)))
			return false;
	}

	s->used = ++mShadowClock;
	s->serial = nextSerial();
	s->readOnly = readOnly;
	s->print = print;

	if (mBuilding && mUsedShadowCount < kUsedMax)
		mUsedShadows[mUsedShadowCount++] = s;
	gpu = s->gpu;
	pitch = s->pitch;

	return true;
}

// A guest texture's fingerprint: three of its rows (the first 4 KiB of each) hashed. WindowServer frees a texture and writes the next one of
// the same size at the same address with the CPU, which the host does not see: the icons of a Finder window moved to the other display
// came out as other apps' icons from the read-only shadows of the textures before (2026-11-06).
uint64_t RDNA4PvHost::texturePrint(uint32_t task, const TextureSource &src, uint32_t bpp)
{
	const uint32_t len = src.width * bpp < 4096 ? src.width * bpp : 4096;
	uint64_t hash = 0xcbf29ce484222325ull;   // FNV-1a
	uint8_t chunk[256];

	for (uint32_t k = 1; k <= 3; k++) {
		const uint64_t row = src.va + static_cast<uint64_t>(src.height * k / 4) * src.rowBytes;

		for (uint32_t off = 0; off < len; off += sizeof(chunk)) {
			const uint32_t n = len - off < sizeof(chunk) ? len - off : sizeof(chunk);

			if (!readGuest(task, row + off, chunk, n))
				return 0;

			for (uint32_t i = 0; i < n; i++)
				hash = (hash ^ chunk[i]) * 0x100000001b3ull;
		}
	}

	return hash;
}

// Shadows of what the guest's memory now holds differently: of this surface or task's texture at `at` (any when `all`).
void RDNA4PvHost::dropShadows(const OSObject *surface, uint32_t task, uint64_t at, bool all)
{
	for (Shadow &s : mShadows) {
		if (isHeld(s))
			continue;

		if (all || (s.surface == surface && (surface || s.task == task) && s.at == at))
			s.valid = false;
	}
}

// The shadows on the card of a texture just cleared on the card cleared with it (they hold what the guest has then without being filled
// anew; a view of other than 4 bytes a pixel only when cleared to 0); the others dropped.
void RDNA4PvHost::clearShadows(const OSObject *surface, uint32_t task, uint64_t at, uint32_t tex, uint32_t pattern)
{
	for (Shadow &s : mShadows) {
		if (s.surface != surface || (!surface && s.task != task) || s.at != at || isHeld(s))
			continue;

		s.valid = s.handle && !s.cpu && (!pattern || s.bpp == 4) && clearOnCard(task, tex, s.gpu, s.bytes, pattern);
		s.when = nowNs();
	}
}

// Guest textures' shadows within [va, va + bytes) of a task's memory, written by a blit or a dispatch.
void RDNA4PvHost::dropShadowRange(uint32_t task, uint64_t va, uint64_t bytes)
{
	for (Shadow &s : mShadows) {
		const uint64_t end = s.at + s.imageBytes * s.depth;

		if (!s.surface && s.task == task && s.at < va + bytes && va < end && !isHeld(s))
			s.valid = false;
	}
}

// Whether no draw in flight reads the shadow: none since it was last read, or more than kInFlight since (all of those were waited for
// on the way: never more than kInFlight are in flight).
bool RDNA4PvHost::shadowIdle(const Shadow &s) const
{
	return (!mPending && !mBatchDraws) || (s.serial <= mDrawSerial && mDrawSerial - s.serial >= kInFlight);
}

// A shadow's memory given back (after the draws that read it).
void RDNA4PvHost::freeShadow(Shadow &s)
{
	if (!s.handle)
		return;

	if (!shadowIdle(s))
		waitDraws();

	gCompute->rtFree(this, s.handle);
	mShadowBytes -= s.bytes;
	mShadowsFreed++;
	s.handle = 0;
	s.cpu = nullptr;
	s.bytes = 0;
	s.valid = false;
}

// The target held for this draw (true, mHeld): its shadow, filled when it does not hold what the guest has. Held targets over the same
// memory are written back first, and the least recently used one when all are taken.
bool RDNA4PvHost::holdTarget(uint32_t task, uint32_t target, uint64_t va, const Surface &surface, uint32_t width, uint32_t height,
                             uint32_t bpr, uint32_t tp)
{
	const uint64_t at = surface.memory ? surface.base : va;

	const ShadowKey key = {surface.surface, task, at, bpr, width, height, 1, tp, static_cast<uint64_t>(bpr) * height};
	HeldTarget *held = heldFor(task, target);

	if (held && held->shadow == findShadow(key)) {
		held->used = ++mHeldClock;
		mHeld = held;

		return true;
	}

	flushHeldIn(surface.surface, task, at, static_cast<uint64_t>(bpr) * height);

	HeldTarget &h = heldSlot();

	cardToMemory(surface.surface);

	Shadow *s = findShadow(key);

	if (!s || !shadowCurrent(*s)) {
		s = s ? s : makeShadow(key);

		static uint32_t refusedLines;

		if (!s || !fillShadow(*s, surface.memory, drawing(task, target))) {
			if (refusedLines++ < 12)
				pvstat("host: render: target %u of task %u (%ux%u, %u bytes a pixel, %u per row) not held: %s", target, task, width, height, tp, bpr,
				       s ? "its shadow not filled" : "no shadow (larger than kShadowMax, or all busy)");
			return false;
		}
	}

	if (surface.memory && surface.memory->prepare() != kIOReturnSuccess)
		return false;

	if (surface.memory)
		surface.memory->retain();

	s->used = ++mShadowClock;
	s->serial = ~0ull;   // read and written by draws until written back
	h = {true, task, target, s, surface.memory, height, 0, ++mHeldClock};
	mHeld = &h;

	return true;
}

// A guest texture the colour block cannot write in place (rows not 128 bytes apart) cleared in its shadow on the card by a draw, and held: the
// pass's draws go into it after, and its rows are written back once, at the end of the command buffer. Its memory filled across the bus by
// CP DMA and its shadow with it took a 1588x1200 backdrop of WindowServer's twice the time of a frame's draws.
bool RDNA4PvHost::clearHeld(uint32_t task, uint32_t tex, uint64_t va, uint32_t width, uint32_t height, uint32_t bpr, uint32_t format, bool swap,
                            const uint64_t rgba[4])
{
	const TextureFormat *fm = textureFormat(format);
	const uint32_t tp = fm ? fm->bpp : 4;
	const ShadowKey key = {nullptr, task, va, bpr, width, height, 1, tp, static_cast<uint64_t>(bpr) * height};

	if ((gInPlace & (16 | 256)) || !mRtOpen)
		return false;

	Shadow *s = findShadow(key);
	HeldTarget *held = heldFor(task, tex);

	if (held && held->shadow != s) {   // held as another view
		flushHeld(*held);
		held = nullptr;
	}

	flushHeldIn(nullptr, task, va, static_cast<uint64_t>(bpr) * height, held);   // the others over its memory

	HeldTarget &h = held ? *held : heldSlot();   // held already: cleared whole, it is written back whole

	s = s ? s : makeShadow(key);

	if (!s || s->cpu || !clearByDraw(task, tex, s->gpu, s->pitch / tp, width, height, format, swap, rgba))
		return false;

	s->valid = true;
	s->when = nowNs();
	s->used = ++mShadowClock;
	s->serial = ~0ull;   // read and written by draws until written back
	h = {true, task, tex, s, nullptr, 0, height, ++mHeldClock};
	mHeld = &h;
	dropShadows(nullptr, task, va);   // other views of it (the held one stays)

	return true;
}

// The held target that draws into `target` of `task` go to, or nullptr.
RDNA4PvHost::HeldTarget *RDNA4PvHost::heldFor(uint32_t task, uint32_t target)
{
	for (HeldTarget &h : mHelds)
		if (h.active && h.task == task && h.target == target)
			return &h;

	return nullptr;
}

// A slot for a target to hold: a free one, else the least recently used one written back.
RDNA4PvHost::HeldTarget &RDNA4PvHost::heldSlot()
{
	HeldTarget *lru = &mHelds[0];

	for (HeldTarget &h : mHelds) {
		if (!h.active)
			return h;

		lru = h.used < lru->used ? &h : lru;
	}

	flushHeld(*lru);

	return *lru;
}

// Every held target written back (the command buffer's end, a blit, a dispatch).
void RDNA4PvHost::flushHeld()
{
	for (HeldTarget &h : mHelds)
		flushHeld(h);
}

// The held targets over [at, at + bytes) of this surface (or of this task's memory) written back, but `except`.
void RDNA4PvHost::flushHeldIn(const OSObject *surface, uint32_t task, uint64_t at, uint64_t bytes, const HeldTarget *except)
{
	for (HeldTarget &h : mHelds) {
		if (!h.active || &h == except)
			continue;

		const Shadow &s = *h.shadow;
		const uint64_t end = s.at + static_cast<uint64_t>(s.rowBytes) * s.height;

		if (s.surface == surface && (surface || s.task == task) && at < end && s.at < at + bytes)
			flushHeld(h);
	}
}

// The held target's drawn rows written back, after the draws into it; its shadow then holds what the guest has, and it is held no longer.
void RDNA4PvHost::flushHeld(HeldTarget &h)
{
	if (!h.active)
		return;

	Shadow &s = *h.shadow;
	const uint32_t rowLen = s.width * s.bpp;

	h.active = false;

	if (h.top < h.bottom && !s.cpu) {   // on the card: written back by it, left in flight before the batch's stamp
		const uint64_t span = static_cast<uint64_t>(s.rowBytes) * (h.bottom - h.top - 1) + rowLen, at = s.at + static_cast<uint64_t>(h.top) * s.rowBytes;
		uint64_t handle = 0, dst = 0;

		if (!(h.memory ? mapMemory(h.memory, at & ~0xffull, span + (at & 0xff), handle, dst) : mapGuest(s.task, at, span, handle, dst, true)) ||
		    !rowsOnCard(s.gpu + static_cast<uint64_t>(h.top) * s.pitch, s.pitch, dst + (h.memory ? at & 0xff : 0), s.rowBytes, rowLen,
		                h.bottom - h.top))
			pvstat("host: render: a held target of %ux%u not written back", s.width, s.height);

		mCardFlushes++;
		h.top = h.bottom;
	}

	if (h.top < h.bottom)
		waitDraws();

	for (uint32_t y = h.top; y < h.bottom; y++) {
		const uint8_t *row = s.cpu + static_cast<uint64_t>(y) * s.pitch;
		const uint64_t at = s.at + static_cast<uint64_t>(y) * s.rowBytes;

		if (h.memory)
			h.memory->writeBytes(at, row, rowLen);
		else
			copyGuest(s.task, at, const_cast<uint8_t *>(row), rowLen, true);
	}

	if (h.memory) {
		h.memory->complete();
		h.memory->release();
	}

	h.memory = nullptr;
	s.valid = true;
	s.when = nowNs();
	s.serial = mDrawSerial;

	if (s.surface) {   // as they are now: written back by the host, not by a lock
		s.lockSeed = gSurfaceFns.lockSeed(s.surface);
		s.unlockSeed = gSurfaceFns.unlockSeed(s.surface);
	}
}

// `bytes` of a task's GPU address space from `va` at a GPU VA of the host's runtime client, in place (the guest's pages are the card's to read:
// no IOMMU on the rig, bus = physical). The GPU address is `va`'s within its page.
// With `write`, only a range the guest's table lets the GPU write: the card writes what is mapped so (a render target, a clear), and an
// app could otherwise have it write a file it may only read, mapped into a buffer without a copy.
bool RDNA4PvHost::mapGuest(uint32_t task, uint64_t va, uint64_t bytes, uint64_t &handle, uint64_t &gpu, bool write) {
	// A small buffer found in the mapping of its 2 MiB window of the guest's space, made once for all buffers in it (mapWindow): GL gives
	// each of kitty's draws an index buffer of its own, 4 KiB at a new address, and those were 91000 new mappings in 5 s of scrolling,
	// the cache (256) finding none of them again.
	static constexpr uint64_t kWindow = 2ull << 20;
	const uint64_t window = va & ~(kWindow - 1);

	if (va > ~0ull - 0xfff || bytes > ~0ull - 0xfff - va)
		return false;   // va + bytes, rounded up to a page, would wrap (the page count below with it)

	if (bytes && bytes <= kWindow / 4 && va + bytes <= window + kWindow) {
		Mapping *m = keyedMapping(nullptr, task, window, kWindow >> 12);

		if (!m)
			m = mapWindow(task, window);

		bool covered = m != nullptr;

		for (uint64_t p = (va - window) >> 12; covered && p <= (va + bytes - 1 - window) >> 12; p++)
			covered = m->window ? (m->present[p / 64] >> (p % 64) & 1) && (!write || (m->writes[p / 64] >> (p % 64) & 1))
			                    : !write || m->writable;

		if (covered) {
			handle = 0;
			gpu = m->gpu + (va - window);
			return true;
		}
	}

	const uint64_t first = va & ~0xfffull;

	if (!mapGuestPages(task, first, (va + bytes + 0xfff - first) >> 12, write, handle, gpu))
		return false;

	gpu += va & 0xfff;
	return true;
}

// The 512 pages of a task's 2 MiB window mapped and cached, those the guest's table does not hold mapped to a spare page; which are the
// guest's (and writable) noted. A page that comes later is a change of the table: the mapping is not found again then (mPtGen).
RDNA4PvHost::Mapping *RDNA4PvHost::mapWindow(uint32_t task, uint64_t window)
{
	static constexpr uint32_t kPages = 512;

	if (!mHolePage) {   // ponytail: kept for the boot, as the host
		mHolePage = IOBufferMemoryDescriptor::withCapacity(4096, kIODirectionInOut, true);
		if (mHolePage && mHolePage->prepare() == kIOReturnSuccess)
			mHolePhys = mHolePage->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
	}

	// a window lies in one leaf table (1024 pages: 4 MiB)
	const unsigned index[3] = {0, static_cast<unsigned>(window >> 32) & 1023, static_cast<unsigned>(window >> 22) & 1023};
	uint32_t pfn = mTaskRoot[task & 63];

	for (unsigned level = 0; level < 3 && pfn; level++)
		pfn = tableEntry(pfn, index[level]);

	if (!mHolePhys || !pfn || pfn >= (1u << 28))
		return nullptr;

	IOMemoryMap *map;
	const auto *entry = reinterpret_cast<const volatile uint32_t *>(physBytes(static_cast<uint64_t>(pfn) << 12, 0x1000, false, map));
	uint64_t present[8] = {}, writes[8] = {};
	uint32_t there = 0;

	for (uint32_t i = 0; entry && i < kPages; i++) {
		const uint32_t pte = entry[((window >> 12) & 1023) + i];
		const uint64_t page = static_cast<uint64_t>(pte & 0x0fffffffu) << 12;

		mWindowPages[i] = page ? page : mHolePhys;
		present[i / 64] |= static_cast<uint64_t>(page != 0) << (i % 64);
		writes[i / 64] |= static_cast<uint64_t>(page && (pte & 0x80000000u)) << (i % 64);
		there += page != 0;
	}

	OSSafeReleaseNULL(map);

	uint64_t handle = 0, gpu = 0;
	Mapping *m = nullptr;

	if (!there || !mapPages(mWindowPages, kPages, handle, gpu, &m) || !m)
		return nullptr;

	keyMapping(m, nullptr, task, window);
	m->window = true;
	memcpy(m->present, present, sizeof(present));
	memcpy(m->writes, writes, sizeof(writes));

	return m->keyed ? m : nullptr;
}

// `count` pages of a task's space from `first`, from the cache or mapped and cached; `gpu` the first page's address.
bool RDNA4PvHost::mapGuestPages(uint32_t task, uint64_t first, uint64_t count, bool write, uint64_t &handle, uint64_t &gpu) {
	if (const Mapping *m = keyedMapping(nullptr, task, first, count)) {
		handle = 0;
		gpu = m->gpu;

		return !write || m->writable;
	}

	auto *pages = count && count <= (256u << 8) ? static_cast<uint64_t *>(IOMalloc(count * 8)) : nullptr;
	bool ok = pages != nullptr, writable = false;
	Mapping *entry = nullptr;

	ok = ok && guestPages(task, first, count, pages, &writable) && (!write || writable) && mapPages(pages, count, handle, gpu, &entry);
	if (ok)
		keyMapping(entry, nullptr, task, first);
	if (ok && entry)
		entry->writable = writable;
	if (pages)
		IOFree(pages, count * 8);

	return ok;
}

// The same for `bytes` of a prepared memory descriptor (an IOSurface's) from `offset`, which must be 256-byte aligned (an image's base).
bool RDNA4PvHost::mapMemory(IOMemoryDescriptor *memory, uint64_t offset, uint64_t bytes, uint64_t &handle, uint64_t &gpu) {
	if (offset > ~0ull - 0xfff || bytes > ~0ull - 0xfff - offset)
		return false;   // offset + bytes, rounded up to a page, would wrap
	const uint64_t first = offset & ~0xfffull, count = (offset + bytes + 0xfff - first) >> 12;

	if (const Mapping *m = !(offset & 0xff) ? keyedMapping(memory, 0, first, count) : nullptr) {
		handle = 0;
		gpu = m->gpu + (offset & 0xfff);

		return true;
	}

	Mapping *entry = nullptr;
	auto *pages = !(offset & 0xff) && count && count <= (256u << 8) ? static_cast<uint64_t *>(IOMalloc(count * 8)) : nullptr;
	bool ok = pages != nullptr;

	// A segment at a time: a call a page was 3600 calls for a 2560x1440 target, each draw that wrote or read it.
	for (uint64_t i = 0; i < count && ok;) {
		IOByteCount length = 0;
		const addr64_t phys = memory->getPhysicalSegment(first + (i << 12), &length, kIOMemoryMapperNone);

		ok = phys && !(phys & 0xfff) && length;

		// physical memory breaks only at page boundaries: a segment ending inside a page ends where the descriptor does
		for (uint64_t p = 0; ok && p < (length + 0xfff) >> 12 && i < count; p++, i++)
			pages[i] = phys + (p << 12);
	}

	ok = ok && mapPages(pages, count, handle, gpu, &entry);
	if (ok)
		keyMapping(entry, memory, 0, first);
	if (pages)
		IOFree(pages, count * 8);
	gpu += ok ? offset & 0xfff : 0;

	return ok;
}

// `count` pages at a GPU VA, from the cache of mappings when the same pages are mapped already (`handle` then 0: the cache keeps the mapping),
// else mapped anew in place of the least recently used one (`handle` 0 too: the cache owns every mapping it hands out).
bool RDNA4PvHost::mapPages(const uint64_t *pages, uint64_t count, uint64_t &handle, uint64_t &gpu, Mapping **entry) {
	Mapping *lru = &mMap[0];

	handle = 0;
	gpu = 0;
	mMapClock++;
	for (Mapping &m : mMap) {
		if (m.count == count && !memcmp(m.pages, pages, count * 8)) {
			m.used = mMapClock;
			m.submit = nextSubmit();
			noteUsed(&m);
			gpu = m.gpu;
			if (entry)
				*entry = &m;
			return true;
		}
		lru = m.used < lru->used ? &m : lru;
	}

	const uint64_t from = nowNs();
	auto *copy = static_cast<uint64_t *>(IOMalloc(count * 8));
	uint64_t h = 0;
	bool ok = copy && gCompute->rtMapPages(this, pages, count, h, gpu) == kIOReturnSuccess;

	// The cache holds the client's GPU VA (rtMapPages fails when it is full): make room by dropping the least recently used mappings.
	for (uint32_t tries = 0; copy && !ok && tries < kMappings; tries++) {
		Mapping *oldest = nullptr;

		for (Mapping &m : mMap)
			oldest = m.handle && m.used <= mMapFloor && (!oldest || m.used < oldest->used) ? &m : oldest;
		if (!oldest)
			break;
		waitSubmit(oldest->submit);   // a draw in flight may use it
		dropMapping(*oldest);
		ok = gCompute->rtMapPages(this, pages, count, h, gpu) == kIOReturnSuccess;
	}

	// Then the shadows least recently used, which share the VA: a mapping a draw needs now counts more than a copy kept for later (Mission
	// Control's desktop picture was not drawn: no VA left to sample it in place).
	for (uint32_t tries = 0; copy && !ok && tries < kShadows; tries++) {
		Shadow *oldest = nullptr;

		for (Shadow &e : mShadows)
			oldest = e.handle && !shadowBusy(e) && (!oldest || e.used < oldest->used) ? &e : oldest;
		if (!oldest)
			break;
		freeShadow(*oldest);
		ok = gCompute->rtMapPages(this, pages, count, h, gpu) == kIOReturnSuccess;
	}

	mMapNs += nowNs() - from;
	mMapMisses++;
	mMapPages += count;
	if (!ok) {
		if (copy)
			IOFree(copy, count * 8);
		return false;
	}

	for (Mapping &m : mMap)   // the slot to fill: an empty one (the loop above may have emptied some), else the least recently used
		lru = !m.handle ? &m : lru->handle && m.used < lru->used ? &m : lru;
	if (lru->handle && lru->used > mMapFloor) {   // all in use by this draw: no room
		gCompute->rtFree(this, h);
		IOFree(copy, count * 8);
		gpu = 0;

		return false;
	}
	if (lru->handle)
		waitSubmit(lru->submit);   // a draw in flight may use it
	dropMapping(*lru);
	memcpy(copy, pages, count * 8);
	*lru = {copy, count, h, gpu, mMapClock, nextSubmit()};
	noteUsed(lru);
	if (entry)
		*entry = lru;

	return true;
}

void RDNA4PvHost::dropMapping(Mapping &m) {
	if (m.handle)
		gCompute->rtFree(this, m.handle);
	if (m.pages)
		IOFree(m.pages, m.count * 8);
	if (m.memory) {
		m.memory->complete();
		m.memory->release();
	}
	m = {};
}

// The cached mapping with this key and current generation, or nullptr. `memory` keys an IOSurface's pages, else `task` with its VA.
RDNA4PvHost::Mapping *RDNA4PvHost::keyedMapping(const void *memory, uint32_t task, uint64_t first, uint64_t count)
{
	const uint64_t gen = memory ? 0 : mPtGen[task & 63];

	for (Mapping &m : mMap) {
		if (!m.keyed || m.memory != memory || m.first != first || m.count != count)
			continue;

		if (memory || (m.task == task && m.gen == gen)) {
			m.used = ++mMapClock;
			m.submit = nextSubmit();
			noteUsed(&m);

			return &m;
		}
	}

	return nullptr;
}

void RDNA4PvHost::keyMapping(Mapping *m, IOMemoryDescriptor *memory, uint32_t task, uint64_t first)
{
	if (!m)
		return;

	// Prepared while cached: the GPU keeps reaching the pages through the mapping, so they must stay wired where they are. Not
	// kept (nor found again) when that fails.
	const bool wired = !memory || memory->prepare() == kIOReturnSuccess;

	if (memory && wired)
		memory->retain();

	if (m->memory) {
		m->memory->complete();
		m->memory->release();
	}

	if (!wired) {
		m->memory = nullptr;
		m->keyed = false;

		return;
	}

	m->memory = memory;
	m->task = task;
	m->first = first;
	m->gen = memory ? 0 : mPtGen[task & 63];
	m->keyed = true;
}

// The textures stageTextures put in the runtime freed; with copyBack, the writable ones (MTLTextureUsageShaderWrite) first copied back into the
// guest's texture, row by row. False if a copy back failed.
bool RDNA4PvHost::releaseTextures(uint32_t task, StagedTexture (&staged)[RDNA4_MTLC_TEXTURES], bool copyBack) {
	bool all = true;
	for (StagedTexture &st : staged) {
		if (!st.handle && !st.cpu)
			continue;
		if (copyBack && st.writable) {
			const uint64_t bytes = static_cast<uint64_t>(st.pitch) * st.height;
			auto *copy = st.cpu ? st.cpu : static_cast<uint8_t *>(IOMalloc(bytes));
			bool ok = copy != nullptr;

			if (ok && !st.cpu)
				ok = gCompute->rtCopy(this, st.handle, 0, kernel_task, reinterpret_cast<mach_vm_address_t>(copy), bytes, false) == kIOReturnSuccess;

			for (uint32_t y = 0; y < st.height && ok; y++) {
				const uint64_t at = static_cast<uint64_t>(y) * st.rowBytes;
				uint8_t *row = copy + static_cast<uint64_t>(y) * st.pitch;

				ok = st.memory ? st.memory->writeBytes(st.base + at, row, st.rowLen) == st.rowLen : copyGuest(task, st.va + at, row, st.rowLen, true);
			}

			if (st.memory)   // the plane's shadows hold what it held before (the next kernel read its 420v planes so)
				dropShadows(st.surface, 0, st.base, false);
			else
				dropShadowRange(task, st.va, static_cast<uint64_t>(st.rowBytes) * st.height);
			if (copy && !st.cpu)
				IOFree(copy, bytes);

			all &= ok;
		}

		if (st.handle)
			gCompute->rtFree(this, st.handle);

		if (st.memory) {
			st.memory->complete();
			st.memory->release();
		}

		if (st.surface)
			st.surface->release();

		st = {};
	}
	return all;
}

namespace {

// A vertex shader's ring descriptor literals (nggcol.s) with the attribute ring at `rings`, `outs` values a vertex.
uint32_t ringLiteral(uint32_t dw, uint64_t rings, uint32_t outs)
{
	if (dw == 0xc01a0001u)
		return static_cast<uint32_t>(rings);

	if (dw == 0xc01a0002u)
		return static_cast<uint32_t>((rings >> 32) & 0xffff) | 0xc0000000u | 16u * outs << 16;   // swizzle 3, stride 16 bytes per value (RADV)

	if (dw == 0xc01a0003u)
		return static_cast<uint32_t>(Gfx12DrawCol::kColAttrRingBytes);

	return dw;
}

// The misc page's qword for stage `st`'s buffer `k`: the vertex stage's table at +0x400, the fragment stage's at +0x800 (include/rdna4mtlc.h).
uint32_t bufferSlot(unsigned st, unsigned k)
{
	const uint32_t at = k >= 28 ? RDNA4_MTLC_HIGH_BUFFERS + 0x20 * st + 8 * (k - 28)
	                            : 0x400 + 0x400 * st + (k < 8 ? 8 * k : RDNA4_MTLC_TABLE_MORE_BUFFERS + 8 * (k - 8));

	return at / 8;
}

} // namespace

bool RDNA4PvHost::poolTake(uint64_t bytes, uint64_t &gpu, uint8_t *&cpu)
{
	static constexpr uint64_t kChunk = kPoolBytes / kPoolChunks;
	uint64_t at = (mPoolUsed + 0xff) & ~0xffull, user = 0;

	if (!mGfxPool.handle && gCompute->rtAllocHost(this, kernel_task, kPoolBytes, 0, mGfxPool.handle, mGfxPool.gpu, user) == kIOReturnSuccess)
		mGfxPool.cpu = reinterpret_cast<uint8_t *>(user);

	if (!mGfxPool.cpu || !bytes || bytes > kChunk)
		return false;

	if (at >= kPoolBytes || at / kChunk != (at + bytes - 1) / kChunk) {   // into the next piece, from its start
		const uint32_t next = at >= kPoolBytes ? 0 : static_cast<uint32_t>((at / kChunk + 1) % kPoolChunks);

		at = next * kChunk;
		waitSubmit(mPoolChunkSubmit[next]);   // a draw in flight may read it
	}

	mPoolChunkSubmit[at / kChunk] = nextSubmit();

	if (mBuilding)
		mUsedChunks |= 1u << (at / kChunk);

	mPoolUsed = at + bytes;
	gpu = mGfxPool.gpu + at;
	cpu = mGfxPool.cpu + at;

	return true;
}

// The spare buffer the stages' unbound buffer slots point at, zeroed once made: a shader's load through an unbound slot would otherwise
// go to address 0, a page fault that hangs the graphics ring. Stores into it are lost.
bool RDNA4PvHost::makeSpare(GfxBuffers &g)
{
	static constexpr uint64_t kSpareBytes = 64 * 1024;

	if (g.handle)
		return true;

	auto *zeros = static_cast<uint8_t *>(IOMalloc(kSpareBytes));

	if (zeros)
		memset(zeros, 0, kSpareBytes);

	bool ok = zeros && gCompute->rtAlloc(this, kSpareBytes, g.handle, g.gpu) == kIOReturnSuccess &&
	          gCompute->rtCopy(this, g.handle, 0, kernel_task, reinterpret_cast<mach_vm_address_t>(zeros), kSpareBytes, true) == kIOReturnSuccess;

	if (zeros)
		IOFree(zeros, kSpareBytes);

	if (!ok && g.handle) {
		gCompute->rtFree(this, g.handle);
		g = {};
	}

	return ok;
}

// A draw whose IB did not finish: its shaders, its addresses and the packets it put in place of the template's draw.
void RDNA4PvHost::logHang(const char (*name)[64], const Draw &draw, const Bindings *bound, uint32_t count, uint64_t indexGpu,
                          const uint64_t table[2], const uint32_t *seq, uint32_t m)
{
	pvstat("host: render: hung: \"%s\" and \"%s\", type %u, %u %s from %u, %u instance(s) from %u; index buffer 0x%llx (+%u), tables 0x%llx "
	      "0x%llx, code 0x%llx, spare 0x%llx", name[1], name[2], draw.type, count, draw.indexBytes ? "indices" : "vertices", draw.start,
	      draw.instances, draw.baseInstance, indexGpu, draw.indexOffset, table[0], table[1], mGfxCode.gpu, mGfxSpare.gpu);

	for (unsigned st = 0; st < 2; st++) {
		const uint32_t *b = bound[st].buffer, *t = bound[st].texture, *sm = bound[st].sampler;

		pvstat("host: render: hung: %s buffers %u %u %u %u %u %u %u %u, textures %u %u %u %u %u %u, samplers %u %u %u %u", st ? "fragment" : "vertex",
		      b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], t[0], t[1], t[2], t[3], t[4], t[5], sm[0], sm[1], sm[2], sm[3]);
	}

	for (uint32_t i = 0; i < m; i += 8)
		pvlog("host: render: hung: packets +%u: %08x %08x %08x %08x %08x %08x %08x %08x", i, seq[i], i + 1 < m ? seq[i + 1] : 0,
		      i + 2 < m ? seq[i + 2] : 0, i + 3 < m ? seq[i + 3] : 0, i + 4 < m ? seq[i + 4] : 0, i + 5 < m ? seq[i + 5] : 0,
		      i + 6 < m ? seq[i + 6] : 0, i + 7 < m ? seq[i + 7] : 0);
}

// The shaders' code as the draw stream finds it: VS at +0, PS at +RDNA4_TRI_PS_OFFSET, each slot padded with s_code_end for the SQ's
// prefetch; the vertex shader's ring literals patched when it has values for the fragment shader.
void RDNA4PvHost::placeShaders(uint32_t *code, const Jit *const shader[3], uint64_t rings, uint32_t outs)
{
	for (uint32_t i = 0; i < RDNA4_TRI_CODE_BYTES / 4; i++)
		code[i] = Isa::kSCodeEnd;

	for (unsigned k = 1; k <= 2; k++)
		memcpy(reinterpret_cast<uint8_t *>(code) + (k == 1 ? 0 : RDNA4_TRI_PS_OFFSET), shader[k]->gfx + 32,
		       reinterpret_cast<const uint32_t *>(shader[k]->gfx)[2]);

	for (uint32_t i = 0; outs && i < RDNA4_TRI_PS_OFFSET / 4; i++)
		code[i] = ringLiteral(code[i], rings, outs);
}

// M4: Render.drawPrimitives on the card: the pipeline's vertex and fragment functions translated by the helper (air2amdgpu.cpp
// translateShader), drawn with the stream of src/gfx12_draw.h (the triangle every gfx test of the kext draws, proven on the card) with the
// translated shaders in place of its own and the target, viewport, blending and draw patched; the colour attachment (a BGRA8 or RGBA8
// texture or a BGRA8 IOSurface) staged through a linear RGBA8 target, BGRA8 swapped on the way in and out. Triangle lists and strips, a first vertex, instances
// (NUM_INSTANCES), 16-bit indexed draws. With values from the vertex to the fragment shader the stream is the colour triangle's
// (src/gfx12_draw_col.h: the attribute ring), whose descriptor literals in the vertex shader the host patches as for nggcol.s. Each stage's
// bound buffers are staged into the runtime (read-only: nothing is copied back) and their addresses put in a table per stage in the misc
// page, which the shaders find in their two user SGPRs (SPI_SHADER_USER_DATA_GS_0/1, _PS_0/1, set by a packet added before the draw).
// The slot of a shader pair: the one holding it, else the least recently used one, `fresh` (to be filled; it holds nothing until then).
uint32_t RDNA4PvHost::codeSlot(const uint8_t *vs, const uint8_t *ps, bool &fresh)
{
	uint32_t lru = 0;

	mCodeClock++;

	for (uint32_t i = 0; i < kCodeSlots; i++) {
		CodeSlot &c = mCode[i];

		if (c.valid && !memcmp(c.hash[0], vs, 32) && !memcmp(c.hash[1], ps, 32)) {
			c.used = mCodeClock;
			fresh = false;

			return i;
		}

		if (!c.valid ? mCode[lru].valid : c.used < mCode[lru].used)
			lru = i;
	}

	CodeSlot &c = mCode[lru];

	memcpy(c.hash[0], vs, 32);
	memcpy(c.hash[1], ps, 32);
	c.used = mCodeClock;
	c.valid = false;
	fresh = true;

	return lru;
}

// Whether a draw's staging leaves the CPU work after the card: a texture to copy back, or memory of its own to free.
static bool ownsMemory(const RDNA4PvHost::StagedTexture (&staged)[2][RDNA4_MTLC_TEXTURES], const uint64_t (&handle)[2][RDNA4_MTLC_MAX_BUFFERS])
{
	for (unsigned st = 0; st < 2; st++) {
		for (const auto &t : staged[st])
			if (t.handle || t.writable)
				return true;

		for (uint64_t h : handle[st])
			if (h)
				return true;
	}

	return false;
}

const RDNA4PvHost::PipelineInfo &RDNA4PvHost::pipelineInfo(uint32_t task, uint32_t pipeline)
{
	uint32_t rec[3] = {}, fnRec[3][3] = {};
	uint64_t pd[8] = {};
	uint32_t pbytes = 0, fn[3] = {};

	const bool recOk = readGuest(task, heapRecord(task, pipeline), reinterpret_cast<uint8_t *>(rec), sizeof(rec));

	// A free slot ({0, ~0, ~0}) the guest has not deleted yet (DeleteHostResourceID drops the copy): the pipeline as it was read before.
	if (!rec[0] && rec[1] == 0xffffffffu && rec[2] == 0xffffffffu) {
		for (PipelineInfo &e : mPipelines) {
			if (!e.valid || e.task != task || e.pipeline != pipeline)
				continue;

			static uint32_t keptLines;

			if (keptLines++ < 8)
				pvstat("host: render: task %u pipeline %u: freed in the guest's heap, not deleted yet: drawn as read before", task, pipeline);
			e.used = ++mPipelineClock;

			return e;
		}
	}

	// The whole descriptor (its first 64 bytes, pd, are part of the key): {16-byte header, u8 n, n x {u8 key, u8 size, value}}, key 1 the
	// vertex function, key 2 the fragment function (pipelineKeys). Read from the first 64 bytes only, a pipeline with more entries before
	// them had none (Tahoe's WindowServer, 2026-11-10).
	static uint8_t pb[1024];   // ponytail: one host, draws run one at a time on its work loop
	const uint32_t len = rec[0] >> 8;
	const bool isPipeline = resourceType(task, pipeline, pd, &pbytes) == 7;
	const uint32_t got = isPipeline && len >= 17 && len <= sizeof(pb) &&
	                     readGuest(task, rec[1] | static_cast<uint64_t>(rec[2]) << 32, pb, len) ? len : 0;
	uint32_t top[16];

	pipelineKeys(pb, got, top);
	fn[1] = top[1];
	fn[2] = top[2];

	for (unsigned k = 1; k <= 2; k++)
		if (fn[k] && fn[k] <= 0x10000)
			readGuest(task, heapRecord(task, fn[k]), reinterpret_cast<uint8_t *>(fnRec[k]), sizeof(fnRec[k]));

	PipelineInfo *lru = &mPipelines[0];

	for (PipelineInfo &e : mPipelines) {
		const bool same = e.valid && e.task == task && e.pipeline == pipeline && !memcmp(e.rec, rec, sizeof(rec)) && !memcmp(e.pd, pd, sizeof(pd)) &&
		                  !memcmp(e.fnRec, fnRec, sizeof(fnRec));

		if (same) {
			e.used = ++mPipelineClock;

			// a function not named when the pipeline was first read looked for again once the task's page table has changed: kitty's
			// first (Op.newFunctionWithIR's metallib) was not mapped yet when its first draw came, and every draw of the pipeline after
			// was refused, the window dark until others drew over it
			if (e.gen != mPtGen[task & 63]) {
				for (unsigned k = 1; k <= 2; k++)
					if (e.fn[k] && !e.named[k] && functionName(task, e.fn[k], e.name[k], sizeof(e.name[k]), e.hash[k], &e.lib[k])) {
						e.named[k] = true;
						pvstat("host: render: task %u pipeline %u's %s function %u named on a later look: \"%s\"", task, pipeline,
						       k == 1 ? "vertex" : "fragment", e.fn[k], e.name[k]);
					}

				e.gen = mPtGen[task & 63];
			}
			return e;
		}

		lru = e.used < lru->used ? &e : lru;
	}

	// one entry per pipeline: a slot the guest reused holds a new one, and the fallback above must not find the old
	for (PipelineInfo &o : mPipelines)
		if (o.valid && o.task == task && o.pipeline == pipeline)
			o.valid = false;

	PipelineInfo &e = *lru;

	e = {};
	e.task = task;
	e.pipeline = pipeline;
	memcpy(e.rec, rec, sizeof(rec));
	memcpy(e.pd, pd, sizeof(pd));
	memcpy(e.fnRec, fnRec, sizeof(fnRec));
	memcpy(e.fn, fn, sizeof(fn));
	e.gen = mPtGen[task & 63];

	static uint32_t keyLines;

	if ((!fn[1] || !fn[2]) && keyLines++ < 24) {
		const uint64_t recVa = heapRecord(task, pipeline);

		pvstat("host: render: task %u pipeline %u: type %u, %u-byte descriptor (%u read): %u entries, keys 0-3 0x%x 0x%x 0x%x 0x%x, 8 0x%x: "
		       "no %s function", task, pipeline, rec[0] & 0xff, len, got, got ? pb[16] : 0, top[0], top[1], top[2], top[3], top[8],
		       fn[1] ? "fragment" : "vertex");
		for (uint32_t i = 0; i < got && i < 64; i += 32) {   // the descriptor itself (the short ones: Tahoe's RenderBox)
			char line[120];
			size_t lat = 0;

			for (uint32_t j = i; j < i + 32 && j < got; j += 4)
				lat += static_cast<size_t>(snprintf(line + lat, sizeof(line) - lat, " %08x", static_cast<uint32_t>(pb[j] | pb[j + 1] << 8 | pb[j + 2] << 16) | static_cast<uint32_t>(pb[j + 3]) << 24));
			pvstat("host: render:   descriptor +%u:%s", i, line);
		}
		pvstat("host: render:   its record at 0x%llx %s: %08x %08x %08x; root page 0x%x, the record's page 0x%x; the task defined %u time(s), "
		       "the last %llu ms ago", recVa, recOk ? "read" : "NOT read (not mapped)", rec[0], rec[1], rec[2], mTaskRoot[task & 63],
		       guestPfn(task, recVa, false), mTaskDefs[task & 63], (nowNs() - mTaskDefinedNs[task & 63]) / 1000000);

		const uint32_t seen = mFifoMap && mExecStampIndex < 0x1000 / 4
		                      ? reinterpret_cast<volatile uint32_t *>(mFifoMap->getVirtualAddress())[mExecStampIndex] : 0;

		pvstat("host: render:   in a command buffer from %s with signal %u; stamp[%u] the guest sees is %u: %s; %u draws in flight, %u stamps "
		       "held back", mExecTag, mExecSignal, mExecStampIndex, seen,
		       static_cast<int32_t>(seen - mExecSignal) >= 0 ? "ALREADY told it is done" : "not told it is done yet", mPending, mLateCount);

		// whose heap has a pipeline (type 7) at this id: another task's, if any
		char others[160] = "";
		size_t at = 0;

		for (uint32_t t = 0; t < 64 && at + 24 < sizeof(others); t++) {
			uint32_t r[3] = {};

			if (t != (task & 63) && mTaskRoot[t] && readGuest(t, recVa, reinterpret_cast<uint8_t *>(r), sizeof(r)) && (r[0] & 0xff) == 7)
				at += snprintf(others + at, sizeof(others) - at, " %u (%u bytes)", t, r[0] >> 8);
		}

		pvstat("host: render:   pipeline %u as a type-7 record in the heaps of tasks:%s", pipeline, at ? others : " none");

		// the ExecIndirect's whole payload {task, n, n resource entries, u64 command buffer, u64 length}, 8 dwords a line, and where the pipeline's
		// id appears in it
		static uint32_t payloadDumps;

		if (payloadDumps++ < 6) {
			for (uint32_t i = 0; i < mExecPayloadDwords; i += 8) {
				char line[120];
				size_t lat = 0;

				for (uint32_t j = i; j < i + 8 && j < mExecPayloadDwords; j++)
					lat += snprintf(line + lat, sizeof(line) - lat, " %08x", mExecPayload[j]);
				pvstat("host: render:   payload +%u:%s", i * 4, line);
			}
		}

		char where[80] = "";
		size_t wat = 0;

		for (uint32_t j = 2; j < mExecPayloadDwords && wat + 8 < sizeof(where); j++)
			if (mExecPayload[j] == pipeline)
				wat += snprintf(where + wat, sizeof(where) - wat, " +%u", j * 4);
		pvstat("host: render:   pipeline %u in its command buffer's payload (%u dwords) at:%s", pipeline, mExecPayloadDwords, wat ? where : " nowhere");

		uint64_t deletedAt = 0;

		for (const Deleted &d : mDeleted)
			if (d.task == (task & 63) && d.id == pipeline && d.at > deletedAt)
				deletedAt = d.at;
		if (deletedAt)
			pvstat("host: render:   pipeline %u of task %u was deleted %llu ms ago (DeleteHostResourceID)", pipeline, task, (nowNs() - deletedAt) / 1000000);
		else
			pvstat("host: render:   pipeline %u of task %u: no DeleteHostResourceID for it among the last 256 (never read while valid?)", pipeline, task);
	}

	// The colour attachments' blend states, from the pipeline's descriptor (readBlendStates, pvdraw.hpp), and its vertex descriptor as the
	// vertex stage's attribute records (pvdraw.hpp, include/rdna4mtlc.h).
	readBlendStates(pb, got, e.blend);
	e.attributesKnown = readVertexDescriptor(pb, got, e.attributes, e.skipped);

	for (unsigned k = 1; k <= 2; k++) {
		e.named[k] = fn[k] && functionName(task, fn[k], e.name[k], sizeof(e.name[k]), e.hash[k], &e.lib[k]);

		const FnInfo *kept = !e.named[k] && fn[k] ? keptFunction(task, fn[k]) : nullptr;

		if (kept) {   // its library already freed: as the scan read it
			memcpy(e.name[k], kept->name, sizeof(e.name[k]));
			memcpy(e.hash[k], kept->hash, sizeof(e.hash[k]));
			e.lib[k] = kept->lib;
			e.named[k] = true;
		}
	}

	e.valid = true;
	e.used = ++mPipelineClock;

	return e;
}

void RDNA4PvHost::runDraw(uint32_t task, uint32_t target, uint32_t pipeline, const Draw &draw, const Bindings *bound) {
	// A draw takes the card 6 ms at most; any of WindowServer's draws hangs it now and then (about every 8 s, any shader, also with clock
	// gating off; cause open), and each held all drawing until the wait gave up and the ring was reset: 2 s, then 250 ms were visible stalls.
	static constexpr uint32_t kDrawWait = 50;   // ms
	const uint64_t drawFrom = nowNs();

	mServeDisplay = true;   // its functions translated before any of it is built, the display served meanwhile (the lookups below find them)
	translatePipeline(task, pipeline);
	mServeDisplay = false;

	mMapFloor = mMapClock;
	mBuilding = true;
	mUsedMapCount = mUsedShadowCount = 0;
	mUsedChunks = 0;
	mBuildSlot = ~0u;

	const uint32_t count = draw.count;
	const bool talk = (mDrawLines[task & 63] < 40 && ++mDrawLines[task & 63]) || gTalk;
	const PipelineInfo &pi = pipelineInfo(task, pipeline);
	const uint32_t (&fn)[3] = pi.fn;
	uint32_t attributes[RDNA4_MTLC_MAX_ATTRIBUTES][4];
	const uint32_t (&skippedAttributes)[RDNA4_MTLC_MAX_ATTRIBUTES] = pi.skipped;
	const bool attributesKnown = pi.attributesKnown;

	memcpy(attributes, pi.attributes, sizeof(attributes));

	// A pipeline without a fragment function (Metal's stencil-only passes: RenderBox's path fills on Tahoe) draws with an empty one:
	// air2amdgpu's `fragment void f() {}` for gfx1201, a null export and s_endpgm, writing no colour (RGFX header bit 31).
	static uint32_t nullPsBlob[8 + 64];
	static Jit nullPs;

	if (!nullPs.gfx) {
		const uint32_t head[8] = {0x58464752, 2, 64 * 4, 0x020f0000, 0, 1, 1, 0x80000000u}, code[3] = {0xf8000800, 0, Isa::kSEndpgm};

		memcpy(nullPsBlob, head, sizeof(head));
		for (uint32_t i = 0; i < 64; i++)
			nullPsBlob[8 + i] = i < 3 ? code[i] : Isa::kSCodeEnd;
		nullPs.gfx = reinterpret_cast<uint8_t *>(nullPsBlob);
		nullPs.gfxLen = sizeof(nullPsBlob);
	}
	const char *why = !fn[1] ? "the pipeline has no vertex function"
	                : !attributesKnown ? "the pipeline's vertex descriptor is not understood"
	                : draw.type > 4 ? "an unknown primitive type"
	                : !draw.instances ? "no instances"
	                : !count ? "no vertices"
	                // GE_MAX_VTX_INDX is 0xffffffff: 2^24 is what 64 MiB of staged 32-bit indices hold (65535 was the first triangle's)
	                : count > (1u << 24) ? "more than 2^24 vertices"
	                // as many vertices over all instances: more holds the ring until the wait gives it up, and a gfx ring here cannot be reset
	                : static_cast<uint64_t>(count) * draw.instances > (1u << 24) ? "more than 2^24 vertices over its instances" : nullptr;
	const Jit *shader[3] = {};
	char name[3][64] = {};
	for (unsigned k = 1; k <= 2 && !why; k++) {
		memcpy(name[k], pi.name[k], sizeof(name[k]));
		shader[k] = k == 2 && !fn[2] ? &nullPs : pi.named[k] ? translated(task, pi.lib[k], name[k], pi.hash[k]) : nullptr;
		// The RGFX header: {"RGFX", u32 stage, u32 code bytes, ...}; the code must fit its slot with room for the prefetch.
		const auto *head = shader[k] && shader[k]->gfx && shader[k]->gfxLen >= 32 ? reinterpret_cast<const uint32_t *>(shader[k]->gfx) : nullptr;
		const uint32_t room = (k == 1 ? RDNA4_TRI_PS_OFFSET : RDNA4_TRI_CODE_BYTES - RDNA4_TRI_PS_OFFSET) - 4 * RDNA4_TRI_SHADER_PAD;

		if (!head || head[1] != k || head[2] > room || head[2] + 32 > shader[k]->gfxLen) {
			why = k == 1 ? "no translated vertex shader" : "no translated fragment shader";

			if (mShaderLines++ < 32 || gTalk)   // also while every draw is logged (debug.rdna4_pvtalk): the boot's 32 go early
			{
				uint64_t fd[8] = {};
				uint32_t fbytes = 0;
				const uint32_t ftype = pi.named[k] ? 6 : resourceType(task, fn[k], fd, &fbytes);   // unnamed: what its resource is
				// Apple's host (ParavirtualizedGraphics, PGResourceManager::createObject<MTLFunction>) reads a function's record as {u64 data
				// address, u32 bytes, operation header {u32 0xf, u32 size}, ...} and makes a library of the data (newLibraryWithData): what is there
				uint32_t w[8] = {};
				const uint32_t len = static_cast<uint32_t>(fd[1]);
				const bool read = !pi.named[k] && readGuest(task, fd[0], reinterpret_cast<uint8_t *>(w), sizeof(w));

				if (!pi.named[k])
					pvstat("host: render:   its data at 0x%llx, %u bytes: %s %08x %08x %08x %08x %08x %08x %08x %08x; pages %x %x", static_cast<unsigned long long>(fd[0]),
					       len, read ? "read" : "NOT readable", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], guestPfn(task, fd[0]), guestPfn(task, fd[0] + len - 1));

				pvstat("host: render: task %u pipeline %u's %s function \"%s\" (named %u, hash %02x%02x%02x%02x; resource %u of type %u, %u bytes: "
				       "%016llx %016llx %016llx %016llx): %s", task, pipeline, k == 1 ? "vertex" : "fragment", name[k], pi.named[k], pi.hash[k][0],
				       pi.hash[k][1], pi.hash[k][2], pi.hash[k][3], fn[k], ftype, fbytes, static_cast<unsigned long long>(fd[0]),
				       static_cast<unsigned long long>(fd[1]), static_cast<unsigned long long>(fd[2]), static_cast<unsigned long long>(fd[3]),
				       !shader[k] ? "no translation" : !head ? "a kernel, not a shader" : "its RGFX header does not fit");
			}
		}
	}
	// The values between the stages: after each shader's code its table {u32 name hash, u32 flags (bit 0 flat)}, the vertex function's
	// outputs by ring slot, the fragment function's inputs by hardware input; input k reads the slot with its name (SPI_PS_INPUT_CNTL_k).
	// The point's coordinate (flags bit 1) has no name: the SPI makes it (PT_SPRITE_TEX, with SPI_INTERP_CONTROL_0's PNT_SPRITE_ENA).
	const uint32_t *vs = why ? nullptr : reinterpret_cast<const uint32_t *>(shader[1]->gfx), *ps = why ? nullptr : reinterpret_cast<const uint32_t *>(shader[2]->gfx);
	const uint32_t outs = vs ? vs[7] : 0, ins = ps ? ps[7] & 0xffff : 0;
	const bool noColour = ps && ps[7] >> 31;   // the fragment shader writes no colour (air2amdgpu.cpp: textures, say)
	// dual-source blending (air2amdgpu.cpp, bit 18: the colour and its [[color(0), index(1)]] to the dual-source targets; Sublime Text's
	// subpixel text blends with Source1Color): both exports in the colour's format and in CB_SHADER_MASK, DISABLE_DUAL_QUAD, no SX blend
	// optimisation (RADV's)
	const bool dualSource = ps && (ps[7] >> 18 & 1) && !noColour;
	const bool depthOut = ps && (ps[7] >> 19 & 1);   // the fragment shader exports its depth (MRTZ)
	const uint32_t dbShader = noColour ? 0x600u : 0x10u;
	// the one attachment other than 0 it writes (air2amdgpu.cpp, bits 28-30: CoreGraphics' path coverage into attachment 1): drawn into
	// that attachment's texture
	// a shader that writes several (bits 20-27): the first of them the pipeline writes (its mask) and the pass has a texture for, told to it
	// in its table (RDNA4_MTLC_TABLE_ATTACHMENT; RenderBox's paint shaders write a colour and a coverage, the pipeline masks one off)
	uint32_t attachment = ps ? (ps[7] >> 28) & 7 : 0;
	const uint32_t writes = ps ? (ps[7] >> 20) & 0xff : 0;

	for (uint32_t k = 0; k < 8; k++)
		if ((writes >> k & 1) && pi.blend[k][9] && draw.attachments[k]) {
			attachment = k;
			break;
		}
	const uint32_t (&blend)[10] = pi.blend[attachment];   // that attachment's blending and write mask (RenderBox's differ per attachment)

	if (attachment)
		target = draw.attachments[attachment];
	uint32_t inputCntl[16] = {};
	bool sprite = false;
	// in 64 bits: the code's length is the helper's, which translated what an app sent (a length near 4 GiB wrapped past the check)
	if (!why && (outs > 16 || ins > 16 || 32ull + vs[2] + 8 * outs > shader[1]->gfxLen || 32ull + ps[2] + 8 * ins > shader[2]->gfxLen))
		why = "more than 16 values between the stages, or a shader without its table of them";
	for (uint32_t k = 0; k < ins && !why; k++) {
		const uint32_t *out = vs + 8 + vs[2] / 4, *in = ps + 8 + ps[2] / 4 + 2 * k;   // the tables after the code (whole instructions)
		uint32_t slot = 0;

		if (in[1] & 2) {
			inputCntl[k] = 1u << 17;   // PT_SPRITE_TEX
			sprite = true;
			continue;
		}

		while (slot < outs && out[2 * slot] != in[0])
			slot++;

		if (slot == outs) {   // not written by the vertex function: (0, 0, 0, 0), OFFSET 0x20 and DEFAULT_VAL 0 (as RADV and radeonsi)
			inputCntl[k] = 0x20;
			continue;
		}

		inputCntl[k] = slot | (in[1] & 1) << 10;   // OFFSET, FLAT_SHADE
	}
	const uint64_t targetAt = nowNs();

	mPhaseNs[4] += targetAt - drawFrom;
	// The colour attachment: a linear texture of a known format, or an IOSurface of one (surfaceRange; its rows bpr apart).
	uint64_t va = 0, len = 0;
	uint32_t bpr = 0, width = 0, height = 0;
	Surface surface;
	// A texture: BGRA8 (its rows may be padded; height from the descriptor), or of unknown format with unpadded 32-bit rows (as before).
	uint32_t targetFormat = 0, texHeight = 0;
	bool bgra = true;   // swapped into and out of the staged RGBA8 target
	// RGBA8 (70, 71) as BGRA8, but already in the staged target's order; RGBA16Float (115: CoreAnimation renders symbols into it) as
	// itself, 8 bytes a pixel.
	// 65: RG16Float; 10: R8Unorm, 25: R16Float, 90: RGB10A2Unorm (CoreAnimation's masks and icons on Tahoe)
	// 110: RGBA16Unorm (kitty's offscreen target through AppleMetalOpenGLRenderer, 2026-11-12)
	// 103, 104: RG32Uint, RG32Sint (WindowServer's brim_init_lpf and brim_jump_lpf on Tahoe: the shader's integers exported as they are)
	// 63: RG16Uint (brim_init_lpf and brim_jump_lpf at 4K, 2026-11-17)
	const auto known = [](uint32_t f) { return f == 10 || f == 25 || f == 63 || f == 65 || f == 70 || f == 71 || f == 80 || f == 81 || f == 90 || f == 103 || f == 104 ||
	                                           f == 110 || f == 115; };
	const auto pixelBytes = [](uint32_t f) { const TextureFormat *fm = textureFormat(f); return fm ? fm->bpp : 4; };
	uint32_t storage = 0;
	const uint32_t targetId = target & kTargetId, targetLevel = target >> 24;   // the texture, the pass's mip level of it
	const bool found = !why && textureRange(task, targetId, &va, &len, &bpr, &width, &texHeight, &targetFormat, &storage, targetLevel) && width;
	const bool fitsKnown = known(targetFormat) && texHeight && static_cast<uint64_t>(bpr) * texHeight <= len;
	// of unknown format: unpadded 32-bit rows, as many as the descriptor says (its allocation may hold mipmaps after them: 1792x128 on
	// Tahoe's Dock), else as many as fill it
	const bool fitsPlain = !targetFormat && bpr == width * 4 && bpr && (texHeight ? static_cast<uint64_t>(bpr) * texHeight <= len : len % bpr == 0);

	if (found && bpr >= width * pixelBytes(targetFormat) && (fitsKnown || fitsPlain)) {
		height = targetFormat || texHeight ? texHeight : static_cast<uint32_t>(len / bpr);
		bgra = !targetFormat || targetFormat == 80 || targetFormat == 81;
	}
	else if (!why && !targetLevel && surfaceRange(task, targetId, surface) && known(surface.format)) {
		// BGRA8 (sRGB as unorm, as a texture of it: CAMetalLayer's drawables of Maps), or as the texture of that format (115:
		// CoreAnimation's extended-range layers on Tahoe; 70: WindowServer's RGBA8 copy of an inactive window's material, Safari's Downloads
		// popover with another app in front: refused, the popover's background stayed empty and its text was drawn over itself, 2026-11-18)
		bpr = surface.bytesPerRow;
		width = surface.width;
		height = surface.height;

		if (surface.format != 80 && surface.format != 81) {
			targetFormat = surface.format;
			bgra = false;
		}
	}
	if (!why && !(width && height && width <= 16384 && height <= 16384)) {
		static uint32_t refusedTargets;

		why = "the colour attachment is neither a linear 32-bit or RGBA16Float texture nor a BGRA8 IOSurface";
		if (!resourceType(task, targetId))
			logFreedTexture(task, targetId);

		// the first of each format (and resource type) always: the boot's first eight are taken by others before an app draws
		static uint32_t seenKinds[16], seenCount;
		const uint32_t kind = targetFormat << 8 | resourceType(task, targetId);
		bool newKind = seenCount < 16;

		for (uint32_t i = 0; i < seenCount && newKind; i++)
			newKind = seenKinds[i] != kind;

		if (newKind)
			seenKinds[seenCount++] = kind;

		if (refusedTargets++ < 8 || gTalk || newKind) {   // the same
			Surface seen;   // its own: surfaceRange retains what it finds, and `surface` may hold one already

			pvstat("host: render: colour attachment %u of task %u (resource type %u, IOSurface format %u) for \"%s\": format %u, %ux%u, %u bytes per "
			      "row, %llu bytes, storage %u: not supported yet", targetId, task, resourceType(task, targetId), surfaceRange(task, targetId, seen) ? seen.format : 0,
			      name[2], targetFormat, width, texHeight, bpr, static_cast<unsigned long long>(len), storage);

			// its whole descriptor, to find what it is (the format is not where textureRange looks)
			uint32_t rec[3] = {}, d[64] = {};
			const uint32_t bytes = readRec(task, targetId, rec) ? (rec[0] >> 8 < sizeof(d) ? rec[0] >> 8 : static_cast<uint32_t>(sizeof(d))) : 0;
			if (bytes && readGuest(task, rec[1] | static_cast<uint64_t>(rec[2]) << 32, reinterpret_cast<uint8_t *>(d), bytes))
				for (uint32_t i = 0; i < bytes / 4; i += 16)
					pvstat("host: render:   its descriptor (%u bytes) +%02x: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
					      bytes, i * 4, d[i], d[i + 1], d[i + 2], d[i + 3], d[i + 4], d[i + 5], d[i + 6], d[i + 7], d[i + 8], d[i + 9], d[i + 10],
					      d[i + 11], d[i + 12], d[i + 13], d[i + 14], d[i + 15]);
		}
	}
	// The viewport: Render.setViewport's, else the whole target (window = origin + (ndc + 1) * size / 2, y down; a negative height flips y).
	// A viewport in fractions of a pixel (vkQuake's through MoltenVK: 7890 draws in a timedemo, 2026-11-19; WindowServer's are whole) checked
	// in whole pixels and set in 1/256 pixel (qx..qh); rounded to whole pixels before, up to half a pixel off.
	int64_t vx = 0, vy = 0, vw = width, vh = height;
	int64_t qx = 0, qy = 0, qw = static_cast<int64_t>(width) << 8, qh = static_cast<int64_t>(height) << 8;
	if (!why && draw.viewportSet &&
	    !(roundedDouble(draw.viewport[0], vx) && roundedDouble(draw.viewport[1], vy) && roundedDouble(draw.viewport[2], vw) &&
	      roundedDouble(draw.viewport[3], vh) && vw > 0 && vh != 0 && vw <= 32768 && vh >= -32768 && vh <= 32768 && vx > -32768 && vx < 32768 &&
	      vy > -32768 && vy < 32768))
		why = "a viewport too large, or empty";
	if (!why && draw.viewportSet && !(roundedDouble(draw.viewport[0], qx, 8) && roundedDouble(draw.viewport[1], qy, 8) &&
	                                  roundedDouble(draw.viewport[2], qw, 8) && roundedDouble(draw.viewport[3], qh, 8)))
		why = "a viewport too large, or empty";
	mFractionalViewports += !why && ((qx | qy | qw | qh) & 0xff) ? 1 : 0;
	if (why) {
		noteNotRun(why, name[2]);
		if (talk)
			pvlog("host: render: draw of %u vertices (type %u) with pipeline %u: %s: not run", count, draw.type, pipeline, why);
		return;
	}
	// The scissor rectangle within the target (the whole target unless set; the hardware's viewport scissor is enabled in the template).
	const auto clampTo = [](uint64_t v, uint32_t limit) { return static_cast<uint32_t>(v < limit ? v : limit); };
	const uint32_t sx = draw.scissorSet ? clampTo(draw.scissor[0], width) : 0, sy = draw.scissorSet ? clampTo(draw.scissor[1], height) : 0;
	const uint32_t sx2 = draw.scissorSet ? clampTo(draw.scissor[0] + draw.scissor[2], width) : width;
	const uint32_t sy2 = draw.scissorSet ? clampTo(draw.scissor[1] + draw.scissor[3], height) : height;
	// The target in place when the colour block can write it as the guest has it (its rows a multiple of 128 bytes apart, its base 256-byte
	// aligned): no staging, no copies, and BGRA8 swapped by the colour block (COMP_SWAP) instead of the CPU. Else held or staged at a pitch
	// of its own.
	const uint32_t tp = pixelBytes(targetFormat);   // bytes a pixel
	// A BGRA8 target drawn with COMP_SWAP ALT gives green the alpha blend constant (card, 2026-11-17: mtlprobe blendx; no order of the
	// CB_BLEND_* registers fixes it, green and alpha both read ALPHA's): a draw whose colour factors use the blend colour, its green and
	// alpha differing, is staged, the swap done by the CPU. ponytail: a multisampled one is not (its samples are drawn with the swap).
	const bool stageBlendColour = bgra && blend[2] && (blend[3] == 11 || blend[3] == 12 || blend[4] == 11 || blend[4] == 12) &&
	                        draw.blendColor[1] != draw.blendColor[3];
	const bool placeable = !stageBlendColour && (gInPlace & 2) && !(bpr % 128) && !((surface.memory ? surface.base : va) & 0xff);

	if (sx2 <= sx || sy2 <= sy) {
		if (talk)
			pvlog("host: render: draw with pipeline %u: an empty scissor rectangle: nothing to draw", pipeline);
		return;
	}

	const uint32_t kind = surface.memory ? (cardSurface(surface.surface) ? 0 : 1) : 2 + storage;

	mTargetDraws[kind]++;
	mTargetBytes[kind] += static_cast<uint64_t>(sx2 - sx) * (sy2 - sy) * tp;

	// The buffers kept for the boot (made by the first draw), and the target for this one.
	auto make = [&](GfxBuffers &g, uint64_t bytes) { return g.handle || gCompute->rtAlloc(this, bytes, g.handle, g.gpu) == kIOReturnSuccess; };
	// The state page and the IB in host memory the CPU writes in place: an SDMA copy each was two of a draw's waits. Else as the others.
	auto makeHost = [&](GfxBuffers &g, uint64_t bytes) {
		uint64_t cpu = 0;

		if (g.handle)
			return true;

		if (gCompute->rtAllocHost(this, kernel_task, bytes, RDNA4_HOST_EXECUTABLE, g.handle, g.gpu, cpu) != kIOReturnSuccess)
			return make(g, bytes);

		g.cpu = reinterpret_cast<uint8_t *>(cpu);

		return true;
	};
	(void)openRuntime();
	GfxBuffers tgt {};
	uint8_t *pooledTarget = nullptr;

	// A texture in the guest's memory (not an IOSurface) held even where it could be drawn in place: in place, each draw went across the bus
	// to the guest's memory, and Maps' (its whole map, blended) kept the card busy at 25 frames a second while it scrolled; held, 50. Its
	// rows are written back once, at the end of the command buffer.
	// A multisampled attachment (2x, 4x): drawn with all its samples into their surface on the card, resolved at the pass's end (resolvePass);
	// drawn as one sample, the Sequoia wallpaper's edges were rough
	MsaaSurface *ms = !targetLevel && !surface.memory ? msaaTarget(task, targetId, width, height, bpr, tp) : nullptr;
	const uint32_t logSamples = !ms ? 0 : ms->samples == 4 ? 2 : 1;
	const bool hold = !stageBlendColour && !ms && mRtOpen && !(gInPlace & 16) && (!placeable || (!surface.memory && !(gInPlace & 8192)));
	const bool held = hold && holdTarget(task, target, va, surface, width, height, bpr, tp);
	const bool inPlace = !ms && placeable && !held;

	if (inPlace || stageBlendColour)   // a target in place (or staged) over a held one's memory: that one written back first
		flushHeldIn(surface.surface, task, surface.memory ? surface.base : va, static_cast<uint64_t>(bpr) * height);

	const uint32_t pitch = ms ? width : inPlace ? bpr / tp : (width * tp + 127) / 128 * 128 / tp;   // pixels; else a multiple of 128 bytes
	const uint64_t targetBytes = static_cast<uint64_t>(pitch) * height * tp;
	// Only the scissor rectangle's rows are staged in and out (WindowServer limits most draws to what changed): nothing outside it is drawn.
	const uint64_t regionAt = static_cast<uint64_t>(pitch) * sy * tp, regionBytes = static_cast<uint64_t>(pitch) * (sy2 - sy) * tp;

	// this draw's state page and IB
	const uint32_t slot = takeSlot();

	mBuildSlot = slot;
	const uint64_t slotAt = static_cast<uint64_t>(slot) * RDNA4_TRIRUN_PAGE;

	const bool staged = !inPlace && !held && !ms;

	mHowDrawn[held ? 0 : inPlace ? 1 : ms ? 3 : 2]++;
	mHoldFailed += hold && !held;
	const bool pooled = staged && mRtOpen && poolTake(targetBytes, tgt.gpu, pooledTarget);
	uint32_t *stage = nullptr;

	if (pooled)
		stage = reinterpret_cast<uint32_t *>(pooledTarget + regionAt);
	else if (staged)
		stage = static_cast<uint32_t *>(IOMalloc(regionBytes));

	if (held)
		tgt.gpu = mHeld->shadow->gpu;
	if (ms)
		tgt.gpu = ms->gpu;

	// The target for the card: the guest's memory mapped (in place), the pool, or a runtime buffer of its own.
	auto placeTarget = [&]() {
		const uint64_t bytes = static_cast<uint64_t>(bpr) * height;

		if (inPlace && surface.memory)
			return onCard(surface, bytes, tgt.gpu) || mapMemory(surface.memory, surface.base, bytes, tgt.handle, tgt.gpu);

		if (inPlace)
			return mapGuest(task, va, bytes, tgt.handle, tgt.gpu, true);

		return ms || held || pooled || gCompute->rtAlloc(this, targetBytes, tgt.handle, tgt.gpu) == kIOReturnSuccess;
	};
	const uint64_t ringBytes = rdna4_tri_ring_bytes() + RDNA4_TRIRUN_RING_SLACK;
	bool ok = mRtOpen && (!staged || stage) && make(mGfxCode, RDNA4_TRI_CODE_BYTES * kCodeSlots) && make(mGfxRings, ringBytes);

	ok = ok && makeHost(mGfxMisc, static_cast<uint64_t>(kMiscPage) * kSlots) && makeHost(mGfxIb, RDNA4_TRIRUN_PAGE * kSlots) && makeSpare(mGfxSpare);
	ok = ok && rdna4_trirun_rings_fit(mGfxRings.gpu, ringBytes, rdna4_tri_ring_bytes()) && placeTarget();
	const bool allocated = ok;

	// The shaders: the pair's slot, uploaded when the pair is not on the card yet.
	static uint32_t code[RDNA4_TRI_CODE_BYTES / 4];   // ponytail: one host, draws run one at a time on its work loop
	const uint64_t rings = rdna4_trirun_rings_va(mGfxRings.gpu);   // attribute ring first
	bool newCode = false;
	const uint32_t pair = ok ? codeSlot(shader[1]->hash, shader[2]->hash, newCode) : 0;
	const uint64_t codeAt = static_cast<uint64_t>(pair) * RDNA4_TRI_CODE_BYTES, codeGpu = mGfxCode.gpu + codeAt;

	if (newCode)
		placeShaders(code, shader, rings, outs);

	// The stream: the triangle's, with this draw's addresses, shaders' registers, target, viewport and vertex count.
	static uint32_t ib[RDNA4_TRIRUN_PAGE / 4];
	const uint64_t miscAt = static_cast<uint64_t>(slot) * kMiscPage, miscGpu = mGfxMisc.gpu + miscAt, ibGpu = mGfxIb.gpu + slotAt;
	const rdna4_tri_va where = {codeGpu, tgt.gpu, rings, miscGpu};
	const rdna4_tricol_va whereCol = {codeGpu, tgt.gpu, rings, miscGpu};
	const uint32_t n = !ok ? 0 : outs ? rdna4_tricol_record(ib, &whereCol) : rdna4_tri_record(ib, &where);
	// Blending: the colour pass, and when alpha's equation differs and both are written, an alpha-only pass after it.
	// ponytail: a colour factor reading destination alpha sees the alpha from before the draw, not from earlier triangles of the same
	// draw; exact unless such a draw overlaps itself.
	const uint32_t mask = (blend[9] >> 3 & 1) | (blend[9] >> 1 & 2) | (blend[9] << 1 & 4) | (blend[9] << 3 & 8);   // Metal's A, B, G, R bits
	const BlendPass rgbPass(blend[3], blend[4], blend[5]), alphaPass(blend[6], blend[7], blend[8]);
	const bool split = blend[2] && rgbPass.control != alphaPass.control && (mask & 7) && (mask & 8);
	const BlendPass &first = mask & 7 ? rgbPass : alphaPass;
	// Metal's point, line, line strip, triangle and triangle strip: DI_PT_POINTLIST .. DI_PT_TRISTRIP, and the NGG stage's output points,
	// lines or triangles (the hardware passes the primitive's vertices to the shader, which exports it as given).
	static const uint32_t kPrimitive[5][2] = {{1, 0}, {2, 1}, {3, 1}, {4, 2}, {6, 2}};
	// CB_COLOR0_INFO (gfx12.json: FORMAT 0-4, NUMBER_TYPE 8-10, COMP_SWAP 11-12, BLEND_CLAMP 15, SIMPLE_FLOAT 17): 8_8_8_8 unorm (COMP_SWAP
	// ALT: BGRA8); else by the target's format, as Mesa's ac_formats.c maps it: 16_16_16_16 float, 16_16 float, 8 unorm, 16 float, 2_10_10_10 unorm
	const uint32_t cbInfo = colourInfo(targetFormat, (inPlace || held || ms) && bgra);
	// Metal's (and D3D's) standard sample positions in 1/16 pixel from the centre, signed 4-bit x, y per sample, the same for the four pixels
	// of a quad, and their centroid order (radeonsi's si_state_msaa.c: 1x, 2x (4, 4) (-4, -4), 4x (-2, -6) (6, -2) (-6, 2) (2, 6))
	// and their largest offset (PA_SC_SAMPLE_PROPERTIES.MAX_SAMPLE_DIST, RADV's defaults: with 0 the rasterizer misses edge samples)
	static const uint32_t kLocs[3] = {0, 0x0000cc44u, 0x622ae6aeu}, kCentroid[3] = {0, 0x10101010u, 0x32103210u}, kMaxDist[3] = {0, 4, 6};
	struct Patch { uint32_t opcode, reg, value; } patch[] = {
		{0x76, 0x8a, vs[3]}, {0x76, 0x8b, vs[4]},                          // SPI_SHADER_PGM_RSRC1_GS, RSRC2_GS: as LLVM compiled the vertex shader
		{0x76, 0x0a, ps[3]}, {0x76, 0x0b, ps[4]},                          // SPI_SHADER_PGM_RSRC1_PS, RSRC2_PS
		{0x69, 0x197, ps[5]}, {0x69, 0x198, ps[6]},                        // SPI_PS_INPUT_ENA, SPI_PS_INPUT_ADDR
		{0x69, 0x31e, (pitch - 1) << 16 | (height - 1)},                    // CB_COLOR0_ATTRIB2: MIP0_WIDTH (the pitch), MIP0_HEIGHT
		{0x69, 0x3b0, cbInfo},                                              // CB_COLOR0_INFO
		{0x69, 0x82, (width - 1) | (height - 1) << 16},                    // PA_SC_WINDOW_SCISSOR_BR: inclusive on gfx12
		{0x69, 0x94, sx | sy << 16},                                       // PA_SC_VPORT_SCISSOR_0_TL, _BR: Metal's scissor rectangle, BR inclusive
		{0x69, 0x95, (sx2 - 1) | (sy2 - 1) << 16},
		{0x69, 0x10f, fixedAsFloat(qw, 9)},                                 // PA_CL_VPORT_XSCALE: width / 2 (1/256 pixel units, halved)
		{0x69, 0x110, fixedAsFloat(2 * qx + qw, 9)},                        // XOFFSET: originX + width / 2
		{0x69, 0x111, fixedAsFloat(-qh, 9)},                                // YSCALE: -height / 2 (Metal's y points up)
		{0x69, 0x112, fixedAsFloat(2 * qy + qh, 9)},                        // YOFFSET: originY + height / 2
		{0x79, 0x242, kPrimitive[draw.type][0]},                           // VGT_PRIMITIVE_TYPE
		{0x79, 0x266, kPrimitive[draw.type][1]},                           // VGT_GS_OUT_PRIM_TYPE
		{0x76, 0x31, outs ? (outs - 1) | ins << 11 : 0x400u},              // SPI_SHADER_GS_OUT_CONFIG_PS: VS_EXPORT_COUNT, NUM_INTERP; NO_PC_EXPORT
		{0x69, 0x207, 0x00000244u},                                        // PA_SU_SC_MODE_CNTL: the template's, without PROVOKING_VTX_LAST (Metal's is the first); FACE: clockwise is the front (Metal's default winding; only front_facing reads it, nothing is culled)
		{0x69, 0x1e0, blend[2] ? first.control : 0},                       // CB_BLEND0_CONTROL
		{0x69, 0x1d8, dualSource ? 0u : blend[2] ? first.opt : 0x06000600u},   // SX_MRT0_BLEND_OPT: else BLEND_DISABLED; NONE for dual source
		{0x69, 0x216, dualSource ? 0x00cc0011u : 0x00cc0010u},             // CB_COLOR_CONTROL: the template's (ROP3 copy, MODE normal), DISABLE_DUAL_QUAD
		{0x69, 0x214, noColour ? 0 : split ? mask & 7 : mask},             // CB_TARGET_MASK
		{0x69, 0x195, noColour ? 0u : dualSource ? 0x99u : 9u},            // SPI_SHADER_COL_FORMAT: 32_ABGR (both sources), or none
		{0x69, 0x215, dualSource ? 0xffu : 0xfu},                          // CB_SHADER_MASK: the exports' channels (ac_get_cb_shader_mask), both sources'
		// DB_SHADER_CONTROL: a shader without a colour writes memory, which runs only with EXEC_ON_HIER_FAIL and EXEC_ON_NOOP, after the depth
		// test (LATE_Z; RADV's for writes_memory, gfx12.json); else the template's EARLY_Z_THEN_LATE_Z
		{0x69, 0x1b, depthOut ? (dbShader & ~0x30u) | 1u : dbShader},
		{0x69, 0x194, depthOut ? 1u : 0u},   // SPI_SHADER_Z_FORMAT: 32_R for the shader's depth (Z_EXPORT_ENABLE, LATE_Z above), else ZERO
		// Multisampling (ms; else the template's values): CB_COLOR0_ATTRIB NUM_FRAGMENTS, ATTRIB3 COLOR_SW_MODE 64KB_2D (its RESOURCE_TYPE 2D
		// kept), PA_SC_AA_CONFIG MSAA_NUM_SAMPLES and MSAA_EXPOSED_SAMPLES, PA_SC_MODE_CNTL_0 MSAA_ENABLE, DB_EQAA MASK_EXPORT_NUM_SAMPLES and
		// ALPHA_TO_MASK_NUM_SAMPLES (radeonsi's gfx12 values), the centroid order and the sample positions of the quad's four pixels
		{0x69, 0x31b, logSamples},
		{0x69, 0x31f, 0x01000000u | (ms ? 3u << 15 : 0u)},
		{0x69, 0x2f8, logSamples | logSamples << 20},
		{0x69, 0x292, 0x22u | (ms ? 1u : 0u)},
		{0x69, 0x1e, 0x00110000u | logSamples << 8 | logSamples << 12},
		{0x69, 0x2fc, kCentroid[logSamples]}, {0x69, 0x2fd, kCentroid[logSamples]},
		{0x69, 0x2fe, kLocs[logSamples]}, {0x69, 0x302, kLocs[logSamples]}, {0x69, 0x306, kLocs[logSamples]}, {0x69, 0x30a, kLocs[logSamples]},
		{0x69, 0x317, kMaxDist[logSamples]},
	};
	// Where each patched register is in the stream: the same for every draw of a template (plain or colour), found once (streamReg walks
	// the stream's packets for each: most of the time a draw's stream took).
	static constexpr uint32_t kPatches = sizeof(patch) / sizeof(patch[0]);
	static uint32_t patchAt[2][kPatches];
	static bool patchFound[2];

	if (n && !patchFound[outs != 0]) {
		for (uint32_t i = 0; i < kPatches; i++) {
			const uint32_t *d = streamReg(ib, n, patch[i].opcode, patch[i].reg);

			patchAt[outs != 0][i] = d ? static_cast<uint32_t>(d - ib) : 0;
		}

		patchFound[outs != 0] = true;
	}

	for (uint32_t i = 0; i < kPatches; i++)
		if (n && patchAt[outs != 0][i])
			ib[patchAt[outs != 0][i]] = patch[i].value;
		else
			ok = false;
	// The stages' buffers, in place (each mapped once a draw, whole), and their tables at +0x400 (vertex) and +0x800 (fragment) of the misc page
	// (the fence at +0).
	static constexpr uint64_t kMaxBuffer = 64ull << 20;
	// The whole state page (too large for the kernel stack): its first page each draw, textures 16-30's T#s (RDNA4_MTLC_TABLE_TEXTURES_HIGH)
	// when a shader samples one; the levels' T#s are a buffer of their own. Sized a page, the T#s of textures 16-30 were written past it
	// into whatever followed: every paravirtual boot froze as WindowServer started drawing (2026-11-21).
	static uint64_t misc[kMiscPage / 8];
	uint64_t handle[2][RDNA4_MTLC_MAX_BUFFERS] = {}, base[2][RDNA4_MTLC_MAX_BUFFERS] = {};
	memset(misc, 0, RDNA4_TRIRUN_PAGE);
	for (unsigned st = 0; st < 2 && ok; st++)
		for (unsigned k = 0; k < RDNA4_MTLC_MAX_BUFFERS && ok; k++) {
			const uint32_t id = bound[st].buffer[k];
			uint64_t bva = 0, blen = 0;

			if (!id) {   // read anyway by shaders whose buffers the host does not know (setVertexBytes, say)
				misc[bufferSlot(st, k)] = mGfxSpare.gpu;
				continue;
			}

			// a buffer the shader may write (device, not const): only memory the guest's table lets the GPU write
			const bool writes = shader[st + 1] && (shader[st + 1]->written >> k & 1);

			ok = bufferRange(task, id, &bva, &blen) && bound[st].offset[k] < blen && blen <= kMaxBuffer;
			for (unsigned s2 = 0; s2 <= st && ok && !base[st][k]; s2++)   // the same buffer in an earlier slot: its mapping
				for (unsigned k2 = 0; k2 < (s2 == st ? k : RDNA4_MTLC_MAX_BUFFERS) && !base[st][k]; k2++)
					base[st][k] = bound[s2].buffer[k2] == id ? base[s2][k2] : 0;
			ok = ok && ((base[st][k] && !writes) || mapGuest(task, bva, blen, handle[st][k], base[st][k], writes));
			if (talk && ok) {   // what the draw reads (the first 8 dwords of each buffer)
				uint32_t w[8] = {};
				readGuest(task, bva + bound[st].offset[k], reinterpret_cast<uint8_t *>(w), blen - bound[st].offset[k] < sizeof(w) ?
				          static_cast<uint32_t>(blen - bound[st].offset[k]) : sizeof(w));
				pvlog("host: render:   %s buffer %u: resource %u + %llu, %llu bytes: %08x %08x %08x %08x %08x %08x %08x %08x", st ? "fragment" : "vertex", k,
				      id, bound[st].offset[k], blen - bound[st].offset[k], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
			}
			misc[bufferSlot(st, k)] = ok ? base[st][k] + bound[st].offset[k] : 0;
		}
	memcpy(&misc[(0x400 + RDNA4_MTLC_TABLE_ATTRIBUTES) / 8], attributes, sizeof(attributes));
	mPhaseNs[5] += nowNs() - targetAt;
	// Off the stack, as misc and levels: at [2][31] runDraw's frame came to 7.9 KB and a log line under it ran off the kernel stack (double
	// fault, 2026-11-21). ponytail: one host, its work loop only.
	static StagedTexture stagedTextures[2][RDNA4_MTLC_TEXTURES];
	memset(stagedTextures, 0, sizeof(stagedTextures));
	// a shader sampling a texture 16-30: its blob's "TXRD" record (after the values) has a bit 16-30 set
	auto readsHigh = [](const Jit *j) {
		const auto *h = reinterpret_cast<const uint32_t *>(j->gfx);
		const uint64_t at = 8 + h[2] / 4 + 2ull * (h[7] & 0xffff);
		return at + 2 <= j->gfxLen / 4 && h[at] == 0x44525854u /* "TXRD" */ && (h[at + 1] >> 16);
	};
	const bool highTextures = ok && (readsHigh(shader[1]) || readsHigh(shader[2]));
	const uint64_t texturesFrom = nowNs();
	mDrawTarget = target;
	mReadsBatched = false;
	// a stage that samples at explicit LODs (its header's bit 16): its textures' levels (levelImages)
	static uint32_t levels[(kMiscPage - kLevelsAt) / 4];   // ponytail: one host, its work loop only
	const uint32_t levelStages = (vs[7] >> 16 & 1) | (ps[7] >> 16 & 1) << 1;
	for (unsigned st = 0; st < 2 && ok; st++) {
		uint32_t *table = reinterpret_cast<uint32_t *>(&misc[(0x400 + 0x400 * st) / 8]);
		ok = stageTextures(task, bound[st], table, stagedTextures[st], talk, st ? "fragment" : "vertex", st && noColour);
		if (ok && (levelStages >> st & 1))
			levelImages(task, bound[st], table, levels + 0x400 * st / 4);
	}
	mDrawTarget = 0;
	mPhaseNs[0] += nowNs() - texturesFrom;

	// Drawn otherwise than held: its shadows are refreshed where it draws before they are read again. Marked after its own textures were
	// staged, so that a copy of it this draw reads (refreshed just now, before the draw in the ring) is refreshed again after it.
	if (!held)
		drewInto(surface.surface, task, surface.memory ? surface.base : va, draw, width, height, tp);

	// The colour attachment bound as a texture too (CoreAnimation reads the layer it draws into): its copy holds the attachment from
	// before the draw. Copied back after the attachment, it put the old pixels over the draw's: the Dock's menus lost their text.
	for (auto &stageTextures : stagedTextures)
		for (StagedTexture &st : stageTextures)
			if (st.writable && !surface.memory && st.va >= va && st.va < va + len)
				st.writable = false;

	// Colour attachment 0 as the draw finds it, for fragment shaders that read it (Metal's [[color(0)]]; RDNA4_MTLC_TABLE_FRAMEBUFFER): a T# of
	// the staged RGBA8 target. ponytail: a pixel the same draw covers twice reads the value from before the draw, not its first write.
	reinterpret_cast<uint32_t *>(misc)[(0x800 + RDNA4_MTLC_TABLE_ATTACHMENT) / 4] = attachment;
	// the target as an image (framebuffer fetch): 8_8_8_8 unorm, RGBA (BGRA8 swapped in place), else as its format
	const TextureFormat *fbFormat = bgra || !targetFormat || targetFormat == 71 ? nullptr : textureFormat(targetFormat);
	linearImage(reinterpret_cast<uint32_t *>(&misc[(0x800 + RDNA4_MTLC_TABLE_FRAMEBUFFER) / 8]), tgt.gpu, fbFormat ? fbFormat->gfx : 42,
	            fbFormat ? fbFormat->sel : (inPlace || held) && bgra ? 6 | 5 << 3 | 4 << 6 | 7 << 9 : 4 | 5 << 3 | 6 << 6 | 7 << 9, width, height, pitch);
	if (!ok && talk)
		pvlog("host: render: draw with pipeline %u: a texture or sampler could not be set up: not run", pipeline);

	for (uint32_t i = 0; talk && i < RDNA4_MTLC_MAX_ATTRIBUTES; i++) {
		if (attributes[i][2])
			pvlog("host: render:   attribute %u: offset %u, stride %u, buffer %u, kind %u x %u", i, attributes[i][0], attributes[i][1],
			      attributes[i][2] & 0xff, attributes[i][2] >> 8 & 15, attributes[i][2] >> 12 & 7);

		if (skippedAttributes[i])
			pvlog("host: render:   attribute %u: Metal vertex format %u (buffer %u) not supported: read as 0", i, skippedAttributes[i] & 0xffff,
			      skippedAttributes[i] >> 16);
	}

	// An indexed draw's indices, staged too.
	uint64_t indexHandle = 0, indexGpu = 0;
	const bool texturesOk = ok;
	if (ok && draw.indexBytes) {
		const uint64_t bytes = static_cast<uint64_t>(count) * draw.indexBytes;
		uint64_t iva = 0, ilen = 0;
		uint8_t *pooledIndices = nullptr;

		// as much as a bound buffer at most: the count is the app's, and a copy of gigabytes took the kernel's memory
		ok = bufferRange(task, draw.indexBuffer, &iva, &ilen) && draw.indexOffset <= ilen && bytes <= ilen - draw.indexOffset &&
		     bytes <= kMaxBuffer;

		// In place: the guest's index buffer read by the card as it is, the whole buffer mapped (and kept) for all draws from it. Staged, a
		// draw whose indices did not fit the pool got a runtime buffer of its own and was waited for: Maps' 12000 indexed draws a second
		// were most of the host's time.
		uint64_t mapped = 0;   // 0 always: the cache owns its mappings
		const bool inPlace = ok && !(gInPlace & 2048) && !((iva + draw.indexOffset) % draw.indexBytes) && mapGuest(task, iva, ilen, mapped, indexGpu);

		indexGpu += inPlace ? draw.indexOffset : 0;

		if (!inPlace && ok && poolTake(bytes, indexGpu, pooledIndices)) {
			ok = readGuest(task, iva + draw.indexOffset, pooledIndices, static_cast<uint32_t>(bytes));
		} else if (!inPlace && ok) {   // a runtime buffer of its own
			auto *copy = static_cast<uint8_t *>(IOMalloc(bytes));

			ok = copy && readGuest(task, iva + draw.indexOffset, copy, static_cast<uint32_t>(bytes)) &&
			     gCompute->rtAlloc(this, bytes, indexHandle, indexGpu) == kIOReturnSuccess &&
			     gCompute->rtCopy(this, indexHandle, 0, kernel_task, reinterpret_cast<mach_vm_address_t>(copy), bytes, true) == kIOReturnSuccess;
			if (copy)
				IOFree(copy, bytes);
		}
	}

	if (texturesOk && !ok && talk)
		pvlog("host: render: draw with pipeline %u: %u indices of %u bytes could not be staged: not run", pipeline, count, draw.indexBytes);

	const bool indicesOk = ok;
	// The draw, in place of the template's DRAW_INDEX_AUTO (3 dwords): the stages' tables (SPI_SHADER_USER_DATA_GS_0/1, _PS_0/1); for an indexed
	// draw VGT_INDEX_TYPE (SET_UCONFIG_REG_INDEX, as RADV on gfx9+); per instance the first vertex and the instance id (USER_DATA_GS_2/3, the
	// vertex shader's s10-s11) and the draw: DRAW_INDEX_AUTO, or DRAW_INDEX_2 from the staged indices (DI_SRC_SEL_DMA).
	const uint64_t table[2] = {miscGpu + 0x400, miscGpu + 0x800};
	uint32_t seq[8 + 6 + 2 + 16 + 3 + 3 + 9 + 2 * 12 + 28 + 11], m = 0;
	auto put = [&](uint32_t v) { seq[m++] = v; };

	// The stencil test: the pass's stencil attachment, the depth-stencil state's front and back {u32 compare | ops, u32 read mask, u32 write
	// mask} (AppleParavirtGPUMetal's PGSerializer newDepthStencilStateWithDescriptor: a type-7 record {4, 40, id, flags: depth compare 0-2,
	// depth write 3, front 4, back 5, front, back}; the dword: compare 0-2, stencil fail 3-5, depth fail 6-8, pass 9-11, as Metal's
	// MTLStencilDescriptor). Metal's compare functions are the hardware's; its operations keep, zero, replace, increment clamp, decrement
	// clamp, invert, increment wrap, decrement wrap are STENCIL_KEEP, ZERO, REPLACE_TEST, ADD_CLAMP, SUB_CLAMP, INVERT, ADD_WRAP, SUB_WRAP
	// (gfx12.json; DB_STENCIL_OPVAL 1 from the template). The depth test: the pass's depth attachment (Depth32Float: Z_32_FLOAT), the
	// state's compare function (ZFUNC, the hardware's too) and write; then Metal's depth range: clip space z in 0..w (DX_CLIP_SPACE_DEF),
	// z = znear + ndc z * (zfar - znear) (the template's is GL's 0.5 + 0.5 z), clamped to 0..1 (PA_SC_VPORT_ZMIN_0, ZMAX_0).
	uint32_t ds[10] = {}, dsRec[3] = {};
	const bool dsKnown = ok && (draw.stencil || draw.depth) && draw.stencilState && readRec(task, draw.stencilState, dsRec) &&
	                     (dsRec[0] & 0xff) == 7 && (dsRec[0] >> 8) >= sizeof(ds) && readDesc(task, dsRec, ds, sizeof(ds)) && ds[0] == 4;
	const bool stencilled = dsKnown && draw.stencil && (ds[3] & 0x30);
	const bool depthTested = dsKnown && draw.depth && ((ds[3] & 7) != 7 || (ds[3] & 8));   // compare always, no write: nothing to do
	const StencilBuf *sb = stencilled ? stencilFor(task, draw.stencil, 1, width, height, 1u << logSamples) : nullptr;
	const StencilBuf *zb = depthTested ? stencilFor(task, draw.depth, 4, width, height, 1u << logSamples) : nullptr;

	if (sb || zb) {
		static const uint8_t kOp[8] = {0, 1, 3, 5, 6, 7, 8, 9};
		const uint32_t keep[3] = {7, 0xff, 0xff};   // a face without a descriptor: always passes, keeps
		const uint32_t *face[2] = {ds[3] & 0x10 ? &ds[4] : keep, ds[3] & 0x20 ? &ds[7] : keep};
		auto ops = [&](uint32_t d) { return kOp[d >> 3 & 7] | kOp[d >> 9 & 7] << 4 | kOp[d >> 6 & 7] << 8; };   // FAIL, ZPASS, ZFAIL

		put(0xc0026900u);   // DB_DEPTH_VIEW, DB_DEPTH_VIEW1: slice 0, mip 0
		put(0x001);
		put(0);
		put(0);
		put(0xc00b6900u);   // DB_DEPTH_SIZE_XY, DB_Z_INFO, DB_STENCIL_INFO, the Z and stencil read and write bases (256-byte units)
		put(0x005);
		put((width - 1) | (height - 1) << 16);
		put((zb ? 3 | 3u << 4 : 0) | logSamples << 2);   // Z_32_FLOAT, SW_64KB_2D (else Z_INVALID), NUM_SAMPLES as the colour's
		put(sb ? 1 | 3u << 4 | 1u << 29 : 0);     // STENCIL_8, SW_64KB_2D, TILE_STENCIL_DISABLE; else STENCIL_INVALID
		const StencilBuf *bases[4] = {zb, zb, sb, sb};   // Z read and write bases, stencil read and write bases
		for (const StencilBuf *b : bases) {
			put(b ? static_cast<uint32_t>(b->gpu >> 8) : 0);
			put(b ? static_cast<uint32_t>(b->gpu >> 40) : 0);
		}
		put(0xc0026900u);   // DB_DEPTH_CONTROL: STENCIL_ENABLE, BACKFACE_ENABLE, the functions, Z_ENABLE, Z_WRITE_ENABLE, ZFUNC; DB_STENCIL_CONTROL
		put(0x01c);
		put((sb ? 1 | 1u << 7 | (face[0][0] & 7) << 8 | (face[1][0] & 7) << 20 : 0) | (zb ? 2u | (ds[3] & 8 ? 4u : 0u) | (ds[3] & 7) << 4 : 0u));
		put(sb ? ops(face[0][0]) | ops(face[1][0]) << 12 : 0u);
		if (sb) {
			put(0xc0046900u);   // DB_STENCIL_REF, DB_STENCIL_OPVAL, DB_STENCIL_READ_MASK, DB_STENCIL_WRITE_MASK: front in 0-7, back in 8-15
			put(0x022);
			put((draw.stencilRef[0] & 0xff) | (draw.stencilRef[1] & 0xff) << 8);
			put(0x101);
			put((face[0][1] & 0xff) | (face[1][1] & 0xff) << 8);
			put((face[0][2] & 0xff) | (face[1][2] & 0xff) << 8);
		}
	}
	if (zb) {
		// znear 0 or zfar 0 (Metal's default 0..1 and its reverse); ponytail: other ranges as 0..1 (no floating point here to subtract)
		const uint64_t zn = draw.viewportSet ? draw.viewport[4] : 0, zf = draw.viewportSet ? draw.viewport[5] : 0x3ff0000000000000ull;
		const bool nearZero = !(zn << 1), farZero = !(zf << 1);

		put(0xc0026900u);   // PA_CL_VPORT_ZSCALE, ZOFFSET
		put(0x113);
		put(nearZero ? doubleAsFloat(zf) : farZero ? doubleAsFloat(zn) ^ 0x80000000u : 0x3f800000u);
		put(nearZero || farZero ? doubleAsFloat(zn) : 0);
		put(0xc0026900u);   // PA_SC_VPORT_ZMIN_0, ZMAX_0
		put(0x115);
		put(0);
		put(0x3f800000u);
		put(0xc0016900u);   // PA_CL_CLIP_CNTL: the template's DX_LINEAR_ATTR_CLIP_ENA, and DX_CLIP_SPACE_DEF
		put(0x204);
		put(1u << 24 | 1u << 19);
	}
	static uint32_t stencilLines, depthLines;
	if (draw.depth && depthLines++ < 12)
		pvstat("host: render: task %u pipeline %u: depth texture %u, state %u (%08x %08x), viewport z 0x%llx 0x%llx: %s", task, pipeline,
		       draw.depth, draw.stencilState, ds[0], ds[3], static_cast<unsigned long long>(draw.viewport[4]),
		       static_cast<unsigned long long>(draw.viewport[5]), zb ? "tested" : depthTested ? "NO depth buffer" : "not tested");
	if (draw.stencil && stencilLines++ < 24)
		pvstat("host: render: task %u pipeline %u: stencil texture %u, state %u (%08x %08x %08x %08x %08x %08x %08x), references %u %u: %s",
		       task, pipeline, draw.stencil, draw.stencilState, ds[0], ds[3], ds[4], ds[5], ds[6], ds[7], ds[8], draw.stencilRef[0],
		       draw.stencilRef[1], sb ? "tested" : stencilled ? "NO stencil buffer" : "not tested (no state, or no stencil in it)");
	put(0xc0046900u);   // CB_BLEND_RED .. ALPHA: Render.setBlendColor's floats
	put(0x105);
	for (uint32_t c : draw.blendColor)
		put(c);
	if (ins) {
		put(0xc0006900u | ins << 16);   // SPI_PS_INPUT_CNTL_0 .. ins - 1
		put(0x199);
		for (uint32_t k = 0; k < ins; k++)
			put(inputCntl[k]);
	}
	put(0xc0016900u);   // SPI_INTERP_CONTROL_0: the template's, with PNT_SPRITE_ENA for the point's coordinate (S, T, 0, 1, top left 0, 0)
	put(0x191);
	put(sprite ? 0x86bu : 0x869u);
	for (unsigned st = 0; st < 2; st++) {
		put(0xc0027600u);
		put(st ? 0x0c : 0x8c);
		put(static_cast<uint32_t>(table[st]));
		put(static_cast<uint32_t>(table[st] >> 32));
	}
	if (draw.indexBytes) {
		put(0xc0017a00u);
		put(0x243 | 2u << 28);                // VGT_INDEX_TYPE, index 2
		put(draw.indexBytes == 4 ? 1 : 0);    // 32- or 16-bit
	}
	// Metal's primitive restart, always on for indexed line and triangle strips: the index of all ones ends a strip (RenderBox's path
	// distance strips on Tahoe; drawn as vertex 65535 they stitched the strips together). GE_MULTI_PRIM_IB_RESET_EN: RESET_EN,
	// DISABLE_FOR_AUTO_INDEX (the template's 4 otherwise, as RADV); VGT_MULTI_PRIM_IB_RESET_INDX: the index (gfx12.json).
	if (draw.indexBytes && (draw.type == 2 || draw.type == 4)) {
		put(0xc0017900u);   // SET_UCONFIG_REG
		put(0x24b);
		put(5);
		put(0xc0016900u);   // SET_CONTEXT_REG
		put(0x103);
		put(draw.indexBytes == 4 ? 0xffffffffu : 0xffffu);
	}
	for (uint32_t pass = 0; pass < (split ? 2u : 1u); pass++) {
		if (pass) {   // the alpha pass
			const uint32_t regs[3][2] = {{0x1e0, alphaPass.control}, {0x1d8, alphaPass.opt}, {0x214, mask & 8}};
			for (const auto &r : regs) {
				put(0xc0016900u);   // SET_CONTEXT_REG
				put(r[0]);
				put(r[1]);
			}
		}
		put(0xc0027600u);
		put(0x8e);                                // SPI_SHADER_USER_DATA_GS_2, _3: the first vertex, the base instance
		put(draw.start);
		put(draw.baseInstance);
		put(0xc0002f00u);                         // NUM_INSTANCES: the shader adds InstanceID (v4) to the base
		put(draw.instances);
		if (draw.indexBytes) {
			put(0xc0042700u);                     // DRAW_INDEX_2 {max indices, address, count, initiator}
			put(count);
			put(static_cast<uint32_t>(indexGpu));
			put(static_cast<uint32_t>(indexGpu >> 32));
			put(count);
			put(0);
		} else {
			put(0xc0012d00u);                     // DRAW_INDEX_AUTO {count, initiator: DI_SRC_SEL_AUTO_INDEX}
			put(count);
			put(2);
		}
	}
	uint32_t total = 0;
	for (uint32_t i = 0; ok && i + 3 <= n; i++)
		if (ib[i] == 0xc0012d00u && n - 3 + m <= sizeof(ib) / 4) {
			memmove(&ib[i + m], &ib[i + 3], (n - i - 3) * 4);
			memcpy(&ib[i], seq, m * 4);
			total = n - 3 + m;
			break;
		}
	ok &= total != 0;
	// SPI_SHADER_PGM_RSRC2_GS, _PS: USER_SGPR [5:1] = 4 and 2 (air2amdgpu.cpp); the GS also ES_VGPR_COMP_CNT [17:16] = 1, so the
	// hardware loads InstanceID into v4 (gfx12, as RADV).
	static const uint32_t rsrc2[2][3] = {{0x8b, 4, 1u << 16}, {0x0b, 2, 0}};
	for (const auto &r : rsrc2)
		if (uint32_t *d = ok ? streamReg(ib, total, 0x76, r[0]) : nullptr)
			*d = (*d & ~0x3003eu) | r[1] << 1 | r[2];
		else
			ok = false;

	if (indicesOk && !ok && talk)
		pvlog("host: render: draw with pipeline %u: the stream does not fit or lacks a register (%u + %u dwords): not run", pipeline, n, m);

	const bool streamOk = ok;
	const char *failedStep = "its colour attachment's rows";   // read before the steps below
	const uint64_t targetFrom = nowNs();
	uint64_t afterFence = 0;
	// The attachment in (BGRA8 rows -> RGBA8 at the target's pitch), the draw, the attachment out; in place only the draw.
	auto swap = [&]() {
		for (uint64_t i = 0; bgra && staged && i < regionBytes / 4; i++)
			stage[i] = (stage[i] & 0xff00ff00u) | (stage[i] >> 16 & 0xff) | (stage[i] & 0xff) << 16;
	};
	auto row = [&](uint32_t y) { return reinterpret_cast<uint8_t *>(stage) + static_cast<uint64_t>(y - sy) * pitch * tp; };
	auto upload = [&](const GfxBuffers &g, const void *from, uint64_t bytes, uint64_t at) {
		if (!g.cpu)
			return gCompute->rtCopy(this, g.handle, at, kernel_task, reinterpret_cast<mach_vm_address_t>(from), bytes, true);

		memcpy(g.cpu + at, from, bytes);
		__sync_synchronize();   // seen by the card (snooped) before the submit

		return kIOReturnSuccess;
	};
	if (ok && staged && drawing(task, target))
		waitDraws();

	if (ok && staged)
		cardToMemory(surface.surface);

	for (uint32_t y = sy; y < sy2 && ok && staged; y++)
		ok = surface.memory ? surface.memory->readBytes(surface.base + static_cast<uint64_t>(y) * bpr, row(y), width * tp) == width * tp
		                    : readGuest(task, va + static_cast<uint64_t>(y) * bpr, row(y), width * tp);
	uint64_t fence = 0, ns = 0;

	if (streamOk && !ok && talk)
		pvlog("host: render: draw with pipeline %u: the colour attachment could not be read: not run", pipeline);

	if (ok) {
		swap();
		// each step's result, so that a draw that fails says where
		const char *step = "target in";
		uint64_t t[6] = {nowNs()};
		IOReturn r = !staged || pooled ? kIOReturnSuccess
		                               : gCompute->rtCopy(this, tgt.handle, regionAt, kernel_task, reinterpret_cast<mach_vm_address_t>(stage), regionBytes, true);
		t[1] = nowNs();

		if (r == kIOReturnSuccess && newCode) {
			waitDraws();   // a draw in flight may run the pair this slot held
			step = "code in";
			mCodeIns++;

			// Only what each shader takes, with its pad of s_code_end: the rest of the slot is never run (the shaders end in s_endpgm). It
			// was the whole slot, 640 KiB through the bounce buffer, for a few KiB of code.
			for (unsigned k = 1; k <= 2 && r == kIOReturnSuccess; k++) {
				const uint32_t at = k == 1 ? 0 : RDNA4_TRI_PS_OFFSET;
				const uint32_t bytes = (reinterpret_cast<const uint32_t *>(shader[k]->gfx)[2] + 4 * RDNA4_TRI_SHADER_PAD + 255) & ~255u;

				r = gCompute->rtCopy(this, mGfxCode.handle, codeAt + at, kernel_task, reinterpret_cast<mach_vm_address_t>(code) + at, bytes, true);
			}

			mCode[pair].valid = r == kIOReturnSuccess;
		}

		t[2] = nowNs();

		// No address 0 in the stages' tables: a shader reading through one faulted the address space, and the ring stopped for good (the
		// lock screen's first CoreAnimation shaders, 2026-11-06). The spare buffer in its place, and the draw named.
		static uint32_t zeroLines;

		for (unsigned st = 0; st < 2; st++) {
			for (unsigned k = 0; k < RDNA4_MTLC_MAX_BUFFERS; k++) {
				uint64_t &at = misc[bufferSlot(st, k)];

				if (at)
					continue;

				if (zeroLines++ < 16)
					pvstat("host: render: \"%s\" / \"%s\": %s buffer %u (resource %u) at address 0: the spare buffer instead", name[1], name[2],
					       st ? "fragment" : "vertex", k, bound[st].buffer[k]);

				at = mGfxSpare.gpu;
			}

			for (unsigned k = 0; k < 16; k++) {
				auto *t = reinterpret_cast<uint32_t *>(&misc[(0x400 + 0x400 * st + RDNA4_MTLC_TABLE_TEXTURES + 32 * k) / 8]);

				if (t[0] || (t[1] & 0xff))
					continue;

				if (zeroLines++ < 16)
					pvstat("host: render: \"%s\" / \"%s\": %s texture %u (resource %u) at address 0: the spare texel instead", name[1], name[2],
					       st ? "fragment" : "vertex", k, bound[st].texture[k]);

				linearImage(t, mGfxSpare.gpu, 42, 4 | 5 << 3 | 6 << 6 | 7 << 9, 1, 1, RDNA4_MTLC_SPARE_PITCH);
			}
		}

		if (r == kIOReturnSuccess) {
			step = "state in";
			r = upload(mGfxMisc, misc, RDNA4_TRIRUN_PAGE, miscAt);

		if (r == kIOReturnSuccess && highTextures)   // the vertex stage's T#s of textures 16-30 to the fragment stage's
			r = upload(mGfxMisc, &misc[(0x400 + RDNA4_MTLC_TABLE_TEXTURES_HIGH) / 8], 0x400 + 32 * (RDNA4_MTLC_TEXTURES - 16),
			           miscAt + 0x400 + RDNA4_MTLC_TABLE_TEXTURES_HIGH);

		if (r == kIOReturnSuccess && levelStages)   // the levels' T#s, for a shader that reads them
			r = upload(mGfxMisc, levels, sizeof(levels), miscAt + kLevelsAt);
		}

		// A texture a draw before it in the open batch drew into, sampled (in place: a display's frame on the card, which Tahoe's glass reads
		// around the pointer): those draws done and the colour block's caches written back first, the shader caches dropped. Else it read
		// pixels from before them (old pixels flickering in Safari's tab bar while the pointer moved near it, gone with each draw submitted
		// alone, 2026-11-18). A batch's end does the same for the batches after it.
		if (r == kIOReturnSuccess && mReadsBatched) {
			uint32_t idle[16];
			const uint32_t m = idleBarrier(idle);

			if (m && m <= sizeof(idle) / 4 && total + m + 8 <= sizeof(ib) / 4) {
				memmove(ib + m + 8, ib, total * 4);
				memcpy(ib, idle, m * 4);
				Pm4::acquireMem(ib + m, kGcrShaderCaches);
				total += m + 8;
				mBatchedReads++;
			}
		}

		if (profiling() && total + 16 <= sizeof(ib) / 4) {   // timed: its start and end
			memmove(ib + 8, ib, total * 4);
			timeStamp(ib, false);
			total += 8;
			total += timeStamp(ib + total, true);
		}

		// Waited for now when the CPU has to finish the draw (a staged target or texture to copy back, a runtime buffer to free), else left
		// in flight with those before it, put together with the next ones when it can be.
		const bool sync = staged || indexHandle || ownsMemory(stagedTextures, handle) || gDrawSync;
		const bool batched = r == kIOReturnSuccess && !sync && batchDraw(ib, total, task, target);

		if (r == kIOReturnSuccess && !batched) {
			step = "IB in";
			r = upload(mGfxIb, ib, total * 4, slotAt);
		}

		t[3] = nowNs();

		if (r == kIOReturnSuccess && !batched)
			roomForDraw();

		t[4] = nowNs();

		if (r == kIOReturnSuccess && !batched) {
			step = "submit";
			r = submitGfx(ibGpu, total, fence);
			mDrawSerial += r == kIOReturnSuccess;
		}

		t[5] = nowNs();

		static uint32_t slowLines;
		if (t[5] - targetFrom > 30000000 && slowLines++ < 12)
			pvstat("host: render: slow draw: rows %llu, target in %llu, code %llu, state and IB %llu, room %llu, submit %llu us (%s, staged %d, new code %d)",
			       (t[0] - targetFrom) / 1000, (t[1] - t[0]) / 1000, (t[2] - t[1]) / 1000, (t[3] - t[2]) / 1000, (t[4] - t[3]) / 1000, (t[5] - t[4]) / 1000,
			       name[2], staged, newCode);

		if (r == kIOReturnSuccess) {   // described for a hang
			snprintf(mRecent[mRecentAt], sizeof(mRecent[0]), "%s %llx: code %u%s, task %u, target %u (%ux%u, %s), \"%s\" / \"%s\", %u x %u, "
			         "fragment textures %u %u %u %u", batched ? "batched at" : "fence", static_cast<unsigned long long>(batched ? mBatchedAt : fence),
			         pair, newCode ? " (new)" : "", task, target, width, height,
			         inPlace ? "in place" : held ? "held" : "staged", name[1], name[2], count, draw.instances, bound[1].texture[0],
			         bound[1].texture[1], bound[1].texture[2], bound[1].texture[3]);
			mRecentAt = (mRecentAt + 1) % kRecent;
		}

		if (r == kIOReturnSuccess && !sync) {
			mPhaseNs[1] += nowNs() - targetFrom;

			// in the open batch, or the submit just made: either way the next of flying()'s count; the serial is counted at the submit
			markUsed(mSubmits + 1, batched ? mDrawSerial + 1 : mDrawSerial);

			if (!batched) {
				flying(fence, name[2]);
				dirtied(task, target, fence);
			}
		}

		if (r == kIOReturnSuccess && sync) {
			mPhaseNs[1] += nowNs() - targetFrom;
			step = "fence";
			const uint64_t fenceFrom = nowNs();
			r = waitFence(fence, kDrawWait, ns);
			afterFence = nowNs();
			mPhaseNs[2] += afterFence - fenceFrom;
			mPending = 0;   // in order: those before it are done too
			mDirtyCount = 0;
			addTimes();
		}

		if (r == kIOReturnSuccess && staged && !pooled) {
			step = "target out";
			r = gCompute->rtCopy(this, tgt.handle, regionAt, kernel_task, reinterpret_cast<mach_vm_address_t>(stage), regionBytes, false);
		}

		ok = r == kIOReturnSuccess;
		if (!ok && (talk || mGfxHangLines < 4))
			pvlog("host: render: draw with pipeline %u: %s failed (0x%x)", pipeline, step, r);

		failedStep = ok ? nullptr : step;

		if (!ok && !strcmp(step, "fence") && mGfxHangLines++ < 12) {
			const uint32_t *ft = reinterpret_cast<const uint32_t *>(&misc[(0x800 + RDNA4_MTLC_TABLE_TEXTURES) / 8]);

			logHang(name, draw, bound, count, indexGpu, table, seq, m);
			pvstat("host: render: hung: target %u (%ux%u, %s at 0x%llx, scissor %u,%u-%u,%u); fragment textures' bases 0x%08x 0x%08x 0x%08x 0x%08x",
			      target, width, height, inPlace ? "in place" : pooled ? "pooled" : "staged", tgt.gpu, sx, sy, sx2, sy2, ft[0], ft[8], ft[16], ft[24]);
		}
	} else if (talk && !allocated) {
		pvlog("host: render: draw with pipeline %u: no runtime client, buffers or target staging", pipeline);
	}
	if (ok) {
		swap();
		if (held) {
			mHeld->top = sy < mHeld->top ? sy : mHeld->top;
			mHeld->bottom = sy2 > mHeld->bottom ? sy2 : mHeld->bottom;
		}

		for (uint32_t y = sy; y < sy2 && ok && staged; y++)
			ok = surface.memory ? surface.memory->writeBytes(surface.base + static_cast<uint64_t>(y) * bpr, row(y), width * tp) == width * tp
			                    : copyGuest(task, va + static_cast<uint64_t>(y) * bpr, row(y), width * tp, true);
	}
	if (tgt.handle)
		gCompute->rtFree(this, tgt.handle);
	for (unsigned st = 0; st < 2; st++)
		for (unsigned k = 0; k < RDNA4_MTLC_MAX_BUFFERS; k++)
			if (handle[st][k])
				gCompute->rtFree(this, handle[st][k]);
	if (indexHandle)
		gCompute->rtFree(this, indexHandle);
	for (auto &stageTextures : stagedTextures)
		ok = releaseTextures(task, stageTextures, ok) && ok;   // textures the shaders may write copied back
	if (stage && !pooled)
		IOFree(stage, regionBytes);
	mPhaseNs[3] += nowNs() - (afterFence ? afterFence : targetFrom);
	if (!ok)
		noteNotRun(!allocated ? "no runtime buffers, or its target not mapped" : !texturesOk ? "a texture or sampler not set up"
		           : !indicesOk ? "its indices not staged" : !streamOk ? "its stream does not fit"
		           : failedStep ? failedStep : "its colour attachment's rows", name[2]);
	if (talk)
		pvlog("host: render: draw of %u %s x %u (type %u) into texture %u (%ux%u) with \"%s\" and \"%s\" on the card: %s (%llu us); blending %u, "
		      "colour %u %u %u, alpha %u %u %u, mask 0x%x; attachment %u, the pipeline's masks %x %x %x %x, formats %u %u %u %u", count,
		      draw.indexBytes ? "indices" : "vertices", draw.instances, draw.type, target, width, height, name[1], name[2], ok ? "done" : "NOT done",
		      ns / 1000, blend[2], blend[3], blend[4], blend[5], blend[6], blend[7], blend[8], blend[9], attachment, pi.blend[0][9], pi.blend[1][9],
		      pi.blend[2][9], pi.blend[3][9], pi.blend[0][1], pi.blend[1][1], pi.blend[2][1], pi.blend[3][1]);
}

// M2: an SDMA fill (srcVa 0: `pattern`) or copy (from srcVa) over `bytes` of a task's GPU address space, page by page through its page table, the CPU
// caches flushed before and after each piece (the engine does not snoop them).
bool RDNA4PvHost::dmaGuest(uint32_t task, uint64_t dstVa, uint64_t srcVa, uint32_t pattern, uint64_t bytes) {
	if (mRingWriteCount)   // another engine: not after what dispatches in the batch write
		waitDraws();

	while (bytes) {
		uint64_t n = 0x1000 - (dstVa & 0xfff);
		if (srcVa && 0x1000 - (srcVa & 0xfff) < n)
			n = 0x1000 - (srcVa & 0xfff);
		if (bytes < n)
			n = bytes;
		const uint32_t dp = guestPfn(task, dstVa, true), sp = srcVa ? guestPfn(task, srcVa) : 1;
		if (!dp || !sp)
			return false;
		const uint64_t dst = (static_cast<uint64_t>(dp) << 12) + (dstVa & 0xfff), src = (static_cast<uint64_t>(sp) << 12) + (srcVa & 0xfff);
		IOMemoryDescriptor *dd = IOMemoryDescriptor::withPhysicalAddress(dst, n, kIODirectionInOut);
		IOMemoryDescriptor *sd = srcVa ? IOMemoryDescriptor::withPhysicalAddress(src, n, kIODirectionInOut) : nullptr;
		if (dd)
			dd->performOperation(kIOMemoryIncoherentIOFlush, 0, n);
		if (sd)
			sd->performOperation(kIOMemoryIncoherentIOFlush, 0, n);
		const bool ok = srcVa ? gCompute->sysCopy(src, dst, static_cast<uint32_t>(n)) : gCompute->sysFill(dst, pattern, static_cast<uint32_t>(n));
		if (dd)
			dd->performOperation(kIOMemoryIncoherentIOFlush, 0, n);
		OSSafeReleaseNULL(dd);
		OSSafeReleaseNULL(sd);
		if (!ok)
			return false;
		dstVa += n;
		srcVa += srcVa ? n : 0;
		bytes -= n;
	}
	return true;
}

// A blit's texture region and the buffer's side of it. The texture's part: {u16 slice, u16 level} (rdna4-mtlslices: slice n of an array is
// n, level n of a mipmap n << 16, the dword after it 0; measured 2026-11-05).
struct RDNA4PvHost::BlitRegion {
	uint64_t origin[3], size[3];
	uint64_t offset, bytesPerRow, bytesPerImage;
	uint32_t slice, level;

	void place(const uint8_t *p)
	{
		uint32_t v;

		memcpy(&v, p, 4);
		slice = v & 0xffff;
		level = v >> 16;
	}
};

// M2: Blit.fillBuffer {u32 buffer, u64 offset, u64 length, u32 value} and Blit.copyFromBuffer {u32 source, u32 destination, u64 source offset,
// u64 destination offset, u64 size} (measured against mtlprobe on the rig, 2026-10-21), run on the card.
void RDNA4PvHost::runBlit(uint32_t task, uint32_t id, const uint8_t *p, uint32_t bytes) {
	if (!gCompute)
		return;

	flushHeld();

	if (id != 0x13e)   // the whole-texture copy waits only when the CPU does it
		waitDraws();   // blits read and write with the CPU and SDMA, after the draws before them
	uint64_t va = 0, len = 0, va2 = 0, len2 = 0;
	if (id == 0x132 && bytes >= 24) {
		uint32_t buf, value;
		uint64_t off, n;
		memcpy(&buf, p, 4);
		memcpy(&off, p + 4, 8);
		memcpy(&n, p + 12, 8);
		memcpy(&value, p + 20, 4);
		const bool ok = bufferRange(task, buf, &va, &len) && off <= len && n <= len - off && !(n & 3) && !((va + off) & 3) &&
		                dmaGuest(task, va + off, 0, (value & 0xff) * 0x01010101u, n);

		if (ok)
			dropShadowRange(task, va + off, n);   // a texture made from the buffer
		pvlog("host: blit: fillBuffer buffer %u +0x%llx 0x%llx bytes with 0x%02x on the card: %s", buf, off, n, value & 0xff, ok ? "done" : "NOT done");
	} else if (id == 0x12d && bytes >= 32) {
		uint32_t src, dst;
		uint64_t so, dof, n;
		memcpy(&src, p, 4);
		memcpy(&dst, p + 4, 4);
		memcpy(&so, p + 8, 8);
		memcpy(&dof, p + 16, 8);
		memcpy(&n, p + 24, 8);
		const bool ok = bufferRange(task, src, &va, &len) && bufferRange(task, dst, &va2, &len2) && so <= len && n <= len - so && dof <= len2 &&
		                n <= len2 - dof && dmaGuest(task, va2 + dof, va + so, 0, n);

		if (ok)
			dropShadowRange(task, va2 + dof, n);
		pvlog("host: blit: copyFromBuffer %u +0x%llx -> %u +0x%llx, 0x%llx bytes on the card: %s", src, so, dst, dof, n, ok ? "done" : "NOT done");
	} else if (id == 0x12e && bytes >= 88) {
		// Blit.copyFromTexture {u32 texture, u32 buffer, u64 origin[3], u64 size[3], u64 destination offset, u64 bytes per row, u64 bytes per image,
		// u32 slice, u32 level} (mtlprobe: 64x64x1, 0x100 per row, 0x4000 per image; measured 2026-10-21). Only the whole of a linear texture, copied
		// as bytes: what a texture's memory looks like is not measured yet beyond its size (64x64 BGRA8 = exactly 0x4000).
		uint32_t tex, buf;
		BlitRegion r;
		memcpy(&tex, p, 4);
		memcpy(&buf, p + 4, 4);
		memcpy(r.origin, p + 8, 24);
		memcpy(r.size, p + 32, 24);
		memcpy(&r.offset, p + 56, 8);
		memcpy(&r.bytesPerRow, p + 64, 8);
		memcpy(&r.bytesPerImage, p + 72, 8);
		r.place(p + 80);

		// the whole of a linear 32-bit texture as bytes, on the card; else row by row
		const uint64_t bpi = r.bytesPerImage, dof = r.offset;
		const bool origin = !r.origin[0] && !r.origin[1] && !r.origin[2] && !r.slice && !r.level;
		const bool whole = origin && r.size[2] == 1 && r.bytesPerRow == r.size[0] * 4 && bpi == r.bytesPerRow * r.size[1];
		bool onCard = whole && textureRange(task, tex, &va, &len) && bpi == len && bufferRange(task, buf, &va2, &len2);

		onCard = onCard && dof <= len2 && bpi <= len2 - dof && dmaGuest(task, va2 + dof, va, 0, bpi);

		const bool ok = onCard || copyTextureRegion(task, false, tex, buf, r);
		pvlog("host: blit: copyFromTexture %u (%llux%llux%llu at %llu, %llu, %llu, slice %u, level %u, %llu bytes per row) -> buffer %u +0x%llx %s: %s",
		      tex, r.size[0], r.size[1], r.size[2], r.origin[0], r.origin[1], r.origin[2], r.slice, r.level, r.bytesPerRow, buf, dof,
		      onCard ? "on the card" : "by rows", ok ? "done" : "NOT done");
		if (!ok || gTalk)
			dumpTexture(task, tex);
	} else if (id == 0x12c && bytes >= 88) {
		// Blit.copyFromBuffer into a texture {u32 buffer, u32 texture, u64 source offset, u64 source bytes per row, u64 source bytes per image,
		// u64 size[3], u64 destination origin[3], u32 slice, u32 level} (rdna4-mtlbuftex private, 2026-11-05).
		uint32_t buf, tex;
		BlitRegion r;
		memcpy(&buf, p, 4);
		memcpy(&tex, p + 4, 4);
		memcpy(&r.offset, p + 8, 8);
		memcpy(&r.bytesPerRow, p + 16, 8);
		memcpy(&r.bytesPerImage, p + 24, 8);
		memcpy(r.size, p + 32, 24);
		memcpy(r.origin, p + 56, 24);
		r.place(p + 80);
		const bool ok = copyTextureRegion(task, true, tex, buf, r);

		if (textureRange(task, tex, &va2, &len2))
			dropShadowRange(task, va2, len2);

		pvlog("host: blit: copyFromBuffer %u +0x%llx (%llu bytes per row, %llu per image) -> texture %u (%llux%llux%llu at %llu, %llu, %llu, slice %u, "
		      "level %u) by rows: %s", buf, r.offset, r.bytesPerRow, r.bytesPerImage, tex, r.size[0], r.size[1], r.size[2], r.origin[0], r.origin[1],
		      r.origin[2], r.slice, r.level, ok ? "done" : "NOT done");
		if (!ok || gTalk)
			dumpTexture(task, tex);
	} else if (id == 0x12f && bytes >= 88) {
		// Blit.copyFromTexture into a texture {u32 source, u32 destination, u64 source origin[3], u64 size[3], u64 destination origin[3], u32,
		// u32: 0 for level 0 of 2D textures} (WindowServer's and CoreImage's, read from the rig's log, 2026-11-06). Not carried out, CoreImage's
		// source images stayed empty: Preview showed nothing, or with the race of the shadows other images' pixels.
		uint32_t from, to, rest[2];
		uint64_t at[3], size[3], into[3];

		memcpy(&from, p, 4);
		memcpy(&to, p + 4, 4);
		memcpy(at, p + 8, 24);
		memcpy(size, p + 32, 24);
		memcpy(into, p + 56, 24);
		memcpy(rest, p + 80, 8);

		const bool ok = !rest[0] && !rest[1] && size[2] == 1 && !at[2] && !into[2] && copyTexture(task, from, at, to, into, size);

		pvlog("host: blit: copyFromTexture %u (%llux%llu at %llu, %llu) -> texture %u at %llu, %llu (%08x %08x) by rows: %s", from, size[0], size[1],
		      at[0], at[1], to, into[0], into[1], rest[0], rest[1], ok ? "done" : "NOT done");
	} else if (id == 0x13e && bytes >= 20) {
		// Blit.copyFromTexture:toTexture:, whole textures {u32 source, u32 destination, u32 source slice and level, u32 destination slice and
		// level, u32 slices and levels: u16 each} (Maps copies its map into its CAMetalLayer's drawable, 2026-11-11). One slice of level 0 only.
		uint32_t w[5];
		bool onCard = false;

		memcpy(w, p, sizeof(w));

		const bool ok = !w[2] && !w[3] && w[4] == 0x00010001 && copyWholeTexture(task, w[0], w[1], &onCard);

		pvlog("host: blit: copyFromTexture %u -> texture %u, whole (%08x %08x %08x) %s: %s", w[0], w[1], w[2], w[3], w[4],
		      onCard ? "on the card" : "by rows", ok ? "done" : "NOT done");
	} else {   // not carried out: its bytes in full, once a command, to learn its layout
		static uint32_t told[8];
		uint32_t w[22] = {};

		memcpy(w, p, bytes < sizeof(w) ? bytes : sizeof(w));

		if (told[id & 7]++ < 4)
			pvstat("host: blit: cmd 0x%03x (%u bytes) not carried out: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x "
			       "%08x %08x %08x %08x %08x %08x", id, bytes, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13],
			       w[14], w[15], w[16], w[17], w[18], w[19], w[20], w[21]);
	}
}

// Level 0 of texture `from` into `to`, whole: on the card after the draws before it, else by rows once they are done.
bool RDNA4PvHost::copyWholeTexture(uint32_t task, uint32_t from, uint32_t to, bool *onCard)
{
	TextureSource s, d;

	if (!textureSource(task, from, s))
		return false;

	const bool card = textureSource(task, to, d) && copyTextureOnCard(task, s, d);
	const uint64_t origin[3] = {}, size[3] = {s.width, s.height, 1};

	if (onCard)
		*onCard = card;
	if (card)
		return true;

	waitDraws();

	return copyTexture(task, from, origin, to, origin, size);
}

// A texture's whole heap descriptor, for the blits it failed (the first few of a boot).
void RDNA4PvHost::dumpTexture(uint32_t task, uint32_t id)
{
	static uint32_t dumped;
	uint32_t rec[3] = {}, td[32] = {};

	if (dumped >= 16 || !readGuest(task, heapRecord(task, id), reinterpret_cast<uint8_t *>(rec), sizeof(rec)))
		return;

	dumped++;
	readGuest(task, rec[1], reinterpret_cast<uint8_t *>(td), (rec[0] >> 8) < sizeof(td) ? rec[0] >> 8 : sizeof(td));
	for (uint32_t i = 0; i < 32; i += 8)
		pvlog("host: blit: texture %u (heap record %08x) [%u]: %08x %08x %08x %08x %08x %08x %08x %08x", id, rec[0], i, td[i], td[i + 1], td[i + 2],
		      td[i + 3], td[i + 4], td[i + 5], td[i + 6], td[i + 7]);
}

// Level 0 of texture `s` into `d` of the same size and pixel size, whole, by the card in the graphics ring after the draws before it, left
// in flight. Maps copies its 2048x1536 map into its drawable so each frame: row by row with the CPU, after waiting for the card, that took
// most of a frame. False when it cannot: copyTexture does it then.
bool RDNA4PvHost::copyTextureOnCard(uint32_t task, const TextureSource &s, const TextureSource &d)
{
	const TextureFormat *fs = textureFormat(s.format), *fd = textureFormat(d.format);

	if (!fs || !fd || fs->bpp != fd->bpp || s.width != d.width || s.height != d.height || !s.height || s.depth > 1 || d.depth > 1)
		return false;

	const uint32_t rowLen = s.width * fs->bpp;
	const uint64_t sBytes = static_cast<uint64_t>(s.height - 1) * s.rowBytes + rowLen, dBytes = static_cast<uint64_t>(d.height - 1) * d.rowBytes + rowLen;

	if (s.rowBytes < rowLen || d.rowBytes < rowLen || sBytes > s.length || dBytes > d.length)
		return false;

	if (d.surface.memory)
		flushHeldIn(d.surface.surface, task, d.surface.base, dBytes);
	else
		flushHeldIn(nullptr, task, d.va, dBytes);

	uint64_t handle = 0, src = 0, dst = 0;
	const bool from = s.surface.memory ? onCard(s.surface, sBytes, src) || mapMemory(s.surface.memory, s.surface.base, sBytes, handle, src)
	                                   : mapGuest(task, s.va, sBytes, handle, src);
	const bool to = d.surface.memory ? onCard(d.surface, dBytes, dst) || mapMemory(d.surface.memory, d.surface.base, dBytes, handle, dst)
	                                 : mapGuest(task, d.va, dBytes, handle, dst, true);

	if (!from || !to || !rowsOnCard(src, s.rowBytes, dst, d.rowBytes, rowLen, s.height))
		return false;

	// what shadows of the destination hold is not what it has now
	if (d.surface.memory)
		dropShadows(d.surface.surface, 0, d.surface.base, false);
	else
		dropShadowRange(task, d.va, d.length);

	return true;
}

// A region of level 0 of 2D texture `from` at `at` into texture `to` at `into`, `size` pixels, row by row with the CPU; IOSurfaces through
// their memory. False when the formats' pixels differ in size or the region is not within both.
bool RDNA4PvHost::copyTexture(uint32_t task, uint32_t from, const uint64_t at[3], uint32_t to, const uint64_t into[3], const uint64_t size[3])
{
	TextureSource s, d;

	if (!textureSource(task, from, s) || !textureSource(task, to, d))
		return false;

	const TextureFormat *fs = textureFormat(s.format), *fd = textureFormat(d.format);

	// Each sum checked without forming it: the guest's u64s would wrap around.
	if (!fs || !fd || fs->bpp != fd->bpp || !size[0] || !size[1] || size[0] > s.width || at[0] > s.width - size[0] ||
	    size[1] > s.height || at[1] > s.height - size[1] || size[0] > d.width || into[0] > d.width - size[0] ||
	    size[1] > d.height || into[1] > d.height - size[1] || size[0] * fs->bpp > 0x10000)
		return false;

	const uint32_t n = static_cast<uint32_t>(size[0] * fs->bpp);
	auto *row = static_cast<uint8_t *>(IOMalloc(n));
	bool ok = row != nullptr;

	cardToMemory(s.surface.surface);   // read and written by the CPU
	cardToMemory(d.surface.surface);

	for (uint64_t y = 0; y < size[1] && ok; y++) {
		const uint64_t src = (at[1] + y) * s.rowBytes + at[0] * fs->bpp, dst = (into[1] + y) * d.rowBytes + into[0] * fd->bpp;

		ok = s.surface.memory ? s.surface.memory->readBytes(s.surface.base + src, row, n) == n : readGuest(task, s.va + src, row, n);
		ok = ok && (d.surface.memory ? d.surface.memory->writeBytes(d.surface.base + dst, row, n) == n : copyGuest(task, d.va + dst, row, n, true));
	}

	if (row)
		IOFree(row, n);

	// what shadows of the destination hold is not what it has now
	if (d.surface.memory)
		dropShadows(d.surface.surface, 0, d.surface.base, false);
	else
		dropShadowRange(task, d.va, d.length);

	return ok;
}

// A region of a texture's level from or into a buffer (rows bytesPerRow, images bytesPerImage apart from offset), row by row with the
// CPU: the blits the card does not run yet. A 2D texture, an array's slice or a 3D texture's depth slices; the texture's memory as
// textureSource finds it; not into an IOSurface.
bool RDNA4PvHost::copyTextureRegion(uint32_t task, bool toTexture, uint32_t tex, uint32_t buf, const BlitRegion &r)
{
	TextureSource t;
	uint64_t va, len;

	if (r.level > 15 || !textureSource(task, tex, t, r.level) || (toTexture && t.surface.memory) || !bufferRange(task, buf, &va, &len))
		return false;

	const TextureFormat *fm = textureFormat(t.format);
	const uint64_t images = r.size[2];
	const uint64_t sliceAt = static_cast<uint64_t>(r.slice) * t.sliceBytes;

	if (!fm || !r.size[0] || !r.size[1] || !images)
		return false;

	// within the texture: its rows, depth slices and array slices (the guest's u64s checked without summing them)
	if (r.size[0] > t.width || r.origin[0] > t.width - r.size[0] || r.size[1] > t.height || r.origin[1] > t.height - r.size[1] ||
	    images > t.depth || r.origin[2] > t.depth - images)
		return false;

	const uint64_t rowBytes = r.size[0] * fm->bpp;   // the width is a u32: no wrap

	if (rowBytes > 0x10000)
		return false;

	if (r.slice >= t.slices || (r.slice && !t.sliceBytes))
		return false;

	// within the buffer: the last image's last row ends inside it
	uint64_t inBuffer, rows, end;

	if (r.bytesPerRow < rowBytes || r.offset > len || __builtin_mul_overflow(images - 1, r.bytesPerImage, &inBuffer) ||
	    __builtin_mul_overflow(r.size[1] - 1, r.bytesPerRow, &rows) || __builtin_add_overflow(inBuffer, rows, &end) ||
	    __builtin_add_overflow(end, rowBytes, &end) || end > len - r.offset)
		return false;

	auto *row = static_cast<uint8_t *>(IOMalloc(rowBytes));
	const uint32_t n = static_cast<uint32_t>(rowBytes);
	bool ok = row != nullptr;

	cardToMemory(t.surface.surface);   // read by the CPU

	for (uint64_t z = 0; z < images && ok; z++) {
		for (uint64_t y = 0; y < r.size[1] && ok; y++) {
			const uint64_t at = sliceAt + (r.origin[2] + z) * t.imageBytes + (r.origin[1] + y) * t.rowBytes + r.origin[0] * fm->bpp;
			const uint64_t other = va + r.offset + z * r.bytesPerImage + y * r.bytesPerRow;

			if (toTexture) {
				ok = readGuest(task, other, row, n) && copyGuest(task, t.va + at, row, n, true);
				continue;
			}

			if (t.surface.memory)
				ok = t.surface.memory->readBytes(t.surface.base + at, row, n) == n;
			else
				ok = readGuest(task, t.va + at, row, n);

			ok = ok && copyGuest(task, other, row, n, true);
		}
	}

	if (row)
		IOFree(row, rowBytes);

	return ok;
}

// M2: the task's function: its one type-6 resource (several are not told apart yet), whose 32-byte descriptor starts with the GPU address of a
// metallib ('MTLB', measured 2026-10-21); the function's NAME and HASH tags from that library's first KiB.
// A resource's type from the task's heap (records at heapRecord: {(descriptor bytes << 8) | type, u64 descriptor address}), 0 if
// none; with desc, its descriptor's first 64 bytes (and their count in bytes).
uint32_t RDNA4PvHost::resourceType(uint32_t task, uint32_t id, uint64_t *desc, uint32_t *bytes) {
	uint32_t rec[3];
	if (!readRec(task, id, rec))
		return 0;
	const uint32_t n = (rec[0] >> 8) < 64 ? rec[0] >> 8 : 64;
	if (desc && (!n || !readDesc(task, rec, desc, n)))
		return 0;
	if (bytes)
		*bytes = n;
	return rec[0] & 0xff;
}

// M3: the Metal function a compute pipeline runs: its name and hash from the metallib (tags {char[4], u16 length, bytes} per function, NAME
// then HASH), and the metallib's address. The pipeline's descriptor names the function (measured 2026-10-21, docs/m1-stream.md s.5b):
// {u32 0xb, u32 bytes (24), u32 its own id, u32 7, u32 (function id << 24) | 0x040001, u32 0}; seen with function ids 1 and 3 only, so an id
// above 255 is not known to fit. Else the task's only function. Each function has a metallib of its own (measured); one holding several
// is refused.
bool RDNA4PvHost::functionOf(uint32_t task, uint32_t pipeline, char *name, size_t nameCap, uint8_t hash[32], uint64_t *libOut) {
	const bool talk = mFnLines < 40;
	uint32_t fn = 0;
	const char *rule = "";
	uint64_t desc[8] = {};
	uint32_t bytes = 0;
	if (resourceType(task, pipeline, desc, &bytes) == 7 && bytes >= 20) {
		const auto *dw = reinterpret_cast<const uint32_t *>(desc);
		if (talk)
			pvlog("host: compute: pipeline %u descriptor (%u bytes): %08x %08x %08x %08x %08x %08x", pipeline, bytes, dw[0], dw[1], dw[2], dw[3], dw[4], dw[5]);
		// {16-byte header, u8 n, n x {u8 key, u8 size, value}} as a render pipeline's, then the kernel's name: key 0 its function
		// (WindowServer's sum_rgba_columns: {2: 19, 1: 1, 0: 88}, the function made just before the pipeline). Key 2's value was taken for
		// the function, and a task with more than one function never had its kernels run.
		const auto *pb = reinterpret_cast<const uint8_t *>(desc);
		uint32_t named = 0;

		for (uint32_t k = 0, at = 17; k < pb[16] && at + 2 <= bytes; k++, at += 2 + pb[at + 1])
			if (pb[at] == 0 && pb[at + 1] == 4 && at + 6 <= bytes)
				memcpy(&named, pb + at + 2, 4);

		if (named && named <= 0x10000 && resourceType(task, named) == 6) {
			fn = named;
			rule = "named by the pipeline";
		}
	}
	if (!fn) {
		unsigned found = 0;
		for (uint32_t id = 1; id <= 64; id++)
			if (resourceType(task, id) == 6 && found++ == 0)
				fn = id;
		rule = "the task's only function";
		if (found != 1)
			fn = 0;
	}
	if (!fn || resourceType(task, fn, desc, &bytes) != 6) {
		pvlog("host: compute: task %u pipeline %u: no function found", task, pipeline);
		return false;
	}
	if (talk) {
		mFnLines += 3;
		const auto *dw = reinterpret_cast<const uint32_t *>(desc);
		pvlog("host: compute: pipeline %u -> function %u (%s), descriptor: %08x %08x %08x %08x %08x %08x %08x %08x", pipeline, fn, rule, dw[0], dw[1],
		      dw[2], dw[3], dw[4], dw[5], dw[6], dw[7]);
	}
	return functionName(task, fn, name, nameCap, hash, libOut);
}

// A function resource's name and hash from its metallib (tags {char[4], u16 length, bytes}, NAME then HASH) and the metallib's address.
bool RDNA4PvHost::functionName(uint32_t task, uint32_t fn, char *name, size_t nameCap, uint8_t hash[32], uint64_t *libOut) {
	uint64_t desc[8] = {};
	if (resourceType(task, fn, desc) != 6)
		return false;
	const uint64_t lib = desc[0];
	uint8_t head[1024];
	if (!readGuest(task, lib, head, sizeof(head)) || memcmp(head, "MTLB", 4)) {
		pvlog("host: compute: task %u function %u: no metallib at 0x%llx", task, fn, lib);
		return false;
	}
	unsigned names = 0;
	name[0] = 0;
	memset(hash, 0, 32);
	for (size_t i = 0; i + 6 < sizeof(head); i++) {   // tags: {char[4] tag, u16 length, bytes}
		uint16_t n;
		memcpy(&n, head + i + 4, 2);
		// A name longer than the helper's request holds (CoreImage's stitched kernels: hundreds of characters) is sent empty: the helper
		// then takes the library's only function. The hash tells the functions apart.
		if (!memcmp(head + i, "NAME", 4) && n && i + 6 + n <= sizeof(head) && names++ == 0) {
			const bool fits = n < nameCap;

			if (fits)
				memcpy(name, head + i + 6, n);

			name[fits ? n : 0] = 0;
			i += 5 + n;   // not into the name: it may hold "NAME" or "HASH"
		} else if (!memcmp(head + i, "HASH", 4) && n == 32 && i + 6 + 32 <= sizeof(head) && names == 1) {
			memcpy(hash, head + i + 6, 32);
		}
	}
	if (names != 1) {
		const auto *h = reinterpret_cast<const uint32_t *>(head);
		const auto *d = reinterpret_cast<const uint32_t *>(desc);

		pvstat("host: compute: task %u function %u: the metallib holds %u functions, not one: not run; header %08x %08x %08x %08x %08x %08x %08x "
		       "%08x %08x %08x %08x %08x, function %08x %08x %08x %08x %08x %08x", task, fn, names, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7],
		       h[8], h[9], h[10], h[11], d[0], d[1], d[2], d[3], d[4], d[5]);
		return false;
	}
	*libOut = lib;
	return true;
}

// A code object loaded into the card's runtime: its program, or 0.
uint32_t RDNA4PvHost::load(const uint8_t *elf, uint32_t size, const char *name, uint64_t *launch) {
	if (!gCompute)
		return 0;
	(void)openRuntime();
	uint64_t out[9] = {};
	const bool ok = mRtOpen && gCompute->rtLoad(this, kernel_task, reinterpret_cast<mach_vm_address_t>(elf), size, name, out) == kIOReturnSuccess;
	pvlog("host: compute: %s %s (program 0x%llx)", name, ok ? "loaded into the runtime" : "did NOT load", out[0]);
	if (launch)
		memcpy(launch, out, sizeof(out));
	return ok ? static_cast<uint32_t>(out[0]) : 0;
}

// kMtlKernels[kernel] loaded into the card's runtime (on first use), or 0.
uint32_t RDNA4PvHost::program(unsigned kernel) {
	if (!mProgram[kernel])
		mProgram[kernel] = load(kMtlKernels[kernel].elf, kMtlKernels[kernel].size, kMtlKernels[kernel].name);
	return mProgram[kernel];
}

// The entry for a new translation: a free one, else the least recently used. Not the oldest: a draw asks for its vertex shader, then its
// fragment shader, and the fragment shader's translation must not take the vertex shader's entry (the draw then ran freed code, which
// read through a null address and hung the card).
RDNA4PvHost::Jit &RDNA4PvHost::jitSlot()
{
	uint32_t lru = 0;

	if (mJits < kJits)
		return mJit[mJits++];

	for (uint32_t i = 1; i < kJits; i++)
		if (mJit[i].used < mJit[lru].used)
			lru = i;

	return mJit[lru];
}

// M3: the function translated at run time by the helper (include/rdna4mtlc.h) and loaded into the runtime, cached by its hash (failures too,
// so a function that cannot be translated is asked for once). Null without a helper, or when it did not answer within kTranslateWait (not
// cached): WindowServer's largest shader (Xgc, 440 KB of code) takes the helper 6 s.
const RDNA4PvHost::Jit *RDNA4PvHost::translated(uint32_t task, uint64_t lib, const char *name, const uint8_t hash[32]) {
	mJitClock++;

	for (uint32_t i = 0; i < mJits; i++) {
		Jit &c = mJit[i];

		if (memcmp(c.hash, hash, 32) || strcmp(c.name, name) || (!name[0] && c.lib != lib) || !(c.program || c.gfx || c.helper == gTr.helpers))
			continue;

		c.used = mJitClock;

		return c.program || c.gfx ? &c : nullptr;   // a failure stays one until another helper connects
	}

	if (!gTr.lock || !waitForHelper())
		return nullptr;
	uint64_t size = 0;   // the metallib's file size (header u64 at 0x10)
	auto *bytes = readGuest(task, lib + 0x10, reinterpret_cast<uint8_t *>(&size), 8) && size >= 0x58 && size <= RDNA4_MTLC_MAX_LIB
	              ? static_cast<uint8_t *>(IOMalloc(size)) : nullptr;
	if (!bytes || !readGuest(task, lib, bytes, static_cast<uint32_t>(size))) {
		pvlog("host: compute: \"%s\": metallib of %llu bytes not read", name, size);
		if (bytes)
			IOFree(bytes, size);
		return nullptr;
	}
	mTranslations++;
	const uint64_t askedAt = nowNs();
	IOLockLock(gTr.lock);
	waitForSlot();
	gTr.id = ++gTr.seq ? gTr.seq : ++gTr.seq;   // never 0 (0 = no request)
	gTr.taken = gTr.done = false;
	gTr.lib = bytes;
	gTr.libLen = static_cast<uint32_t>(size);
	strlcpy(gTr.name, name, sizeof(gTr.name));
	IOLockWakeup(gTr.lock, &gTr.id, false);
	static constexpr uint32_t kTranslateWait = 15;   // seconds
	static constexpr uint32_t kSliceMs = 20;           // the display channels served between slices (mServeDisplay)
	uint64_t deadline = 0;
	clock_interval_to_deadline(kTranslateWait, kSecondScale, &deadline);
	if (!mServeDisplay)
		mBlockingTranslations++;
	while (!gTr.done) {
		uint64_t slice = 0, now = mach_absolute_time();
		clock_interval_to_deadline(kSliceMs, kMillisecondScale, &slice);
		if (now >= deadline)
			break;
		const wait_result_t w = IOLockSleepDeadline(gTr.lock, &gTr.done, slice < deadline ? slice : deadline, THREAD_UNINT);
		if (w != THREAD_AWAKENED && w != THREAD_TIMED_OUT)
			break;
		if (!gTr.done && mServeDisplay) {
			IOLockUnlock(gTr.lock);
			serveDisplay();
			IOLockLock(gTr.lock);
		}
	}
	const bool done = gTr.done;
	uint8_t *elf = gTr.elf;
	const uint32_t elfLen = gTr.elfLen, buffers = gTr.buffers, written = gTr.written, texturesWritten = gTr.texturesWritten;
	gTr.id = 0;
	gTr.lib = nullptr;
	gTr.elf = nullptr;
	IOLockWakeup(gTr.lock, &gTr.seq, false);   // the slot is free (waitForSlot)
	IOLockUnlock(gTr.lock);
	IOFree(bytes, size);
	if (!done) {
		pvlog("host: compute: \"%s\": the helper did not translate it within %u s", name, kTranslateWait);
		return nullptr;
	}
	Jit &j = jitSlot();

	if (j.program)
		gCompute->rtUnload(this, j.program);
	if (j.gfx)
		IOFree(j.gfx, j.gfxLen);
	memcpy(j.hash, hash, 32);
	strlcpy(j.name, name, sizeof(j.name));
	j.lib = lib;
	j.helper = gTr.helpers;
	j.used = mJitClock;
	const bool shader = elf && elfLen >= 32 && !memcmp(elf, "RGFX", 4);
	memset(j.launch, 0, sizeof(j.launch));
	j.program = elf && !shader && buffers <= RDNA4_MTLC_MAX_BUFFERS ? load(elf, elfLen, name, j.launch) : 0;   // as runCompute takes them
	j.buffers = buffers;
	j.written = written;
	j.texturesWritten = texturesWritten;
	j.gfx = shader ? elf : nullptr;   // kept: the host places it into its code buffer for each draw
	j.gfxLen = shader ? elfLen : 0;
	if (elf && !shader)
		IOFree(elf, elfLen);
	pvstat("host: \"%s\" %s by the helper in %llu ms (%llu bytes of metallib, %u bytes of %s)", name, elf ? "translated" : "could NOT be translated",
	       (nowNs() - askedAt) / 1000000, size, elfLen, shader ? "shader" : "code");
	return j.program || j.gfx ? &j : nullptr;
}

// M4, first look at render pipelines: the pipeline's resource record and its whole descriptor, and the task's first resources with their
// types (functions with their names). Each (task, pipeline) once, the first 16 of the boot.
void RDNA4PvHost::describeRenderPipeline(uint32_t task, uint32_t pipeline) {
	const uint32_t key = (task << 16) | (pipeline & 0xffff);
	unsigned slot = 0;
	while (slot < 16 && mRenderPipeSeen[slot] && mRenderPipeSeen[slot] != key)
		slot++;
	if (slot == 16 || mRenderPipeSeen[slot] == key)
		return;
	mRenderPipeSeen[slot] = key;
	uint32_t rec[3];
	if (pipeline && pipeline <= 0x10000 && readGuest(task, heapRecord(task, pipeline), reinterpret_cast<uint8_t *>(rec), sizeof(rec))) {
		pvlog("host: render: task %u pipeline %u: type %u, %u-byte descriptor at 0x%x", task, pipeline, rec[0] & 0xff, rec[0] >> 8, rec[1]);
		dumpGuest(task, rec[1], (rec[0] >> 8) < 256 ? rec[0] >> 8 : 256);
	}
	for (uint32_t id = 1; id <= 24; id++) {
		uint64_t desc[8] = {};
		uint32_t bytes = 0;
		const uint32_t type = resourceType(task, id, desc, &bytes);
		if (!type)
			continue;
		const auto *dw = reinterpret_cast<const uint32_t *>(desc);
		char name[48] = "";
		uint8_t head[512];
		if (type == 6 && readGuest(task, desc[0], head, sizeof(head)) && !memcmp(head, "MTLB", 4))
			for (size_t i = 0; i + 6 < sizeof(head); i++)
				if (!memcmp(head + i, "NAME", 4)) {
					uint16_t n;
					memcpy(&n, head + i + 4, 2);
					if (n && n < sizeof(name) && i + 6 + n <= sizeof(head)) {
						memcpy(name, head + i + 6, n);
						name[n] = 0;
					}
					break;
				}
		pvlog("host: render: task %u resource %u: type %u, %u bytes: %08x %08x %08x %08x %08x %08x %08x %08x %s", task, id, type, bytes, dw[0], dw[1], dw[2],
		      dw[3], dw[4], dw[5], dw[6], dw[7], name);
		uint32_t r[3];
		if (type != 6 && type != 7 && readGuest(task, heapRecord(task, id), reinterpret_cast<uint8_t *>(r), sizeof(r)) && (r[0] >> 8) > 32)
			dumpGuest(task, r[1], (r[0] >> 8) < 256 ? r[0] >> 8 : 256);   // M4: textures and samplers in full, to read their formats
	}
}

// M3: Compute.dispatchThreads (size: threads in the grid[3], threads per threadgroup[3]), run on the card with the function translated
// AIR -> gfx1201 (at run time by the helper, or ahead of time into src/mtlkernels.h by tools/metal/m3). Each bound buffer, from its offset
// to its end, is mapped for the card in place (as a draw's: mapGuest, the whole buffer, found again in the cache), the ones it writes only
// where the guest's table lets the GPU write. Copied into runtime buffers and the written ones back, GL's fixIndexBuffer (before nearly every
// draw of kitty's) took 0.17 ms a dispatch; mapped from the offset on, nearly every dispatch made a new mapping.
void RDNA4PvHost::runCompute(uint32_t task, uint32_t pipeline, const Bindings &bound, const uint64_t *size) {
	mMapFloor = mMapClock;

	const uint32_t *buffer = bound.buffer;
	const uint64_t *offset = bound.offset;
	static constexpr uint64_t kMaxBuffer = 64ull << 20;   // as a draw's buffers
	char name[64];
	uint8_t hash[32];
	uint64_t lib = 0;
	if (!functionOf(task, pipeline, name, sizeof(name), hash, &lib))
		return;
	mServeDisplay = true;   // translated before any of it is built, the display channels served meanwhile (runDraw)
	(void)translated(task, lib, name, hash);
	mServeDisplay = false;
	flushHeld();   // the kernel reads and writes the guest's memory
	pvlog("host: compute: task %u dispatches \"%s\" (hash %02x%02x%02x%02x%02x%02x%02x%02x...), %llu x %llu x %llu threads in groups of %llu x %llu x %llu",
	      task, name, hash[0], hash[1], hash[2], hash[3], hash[4], hash[5], hash[6], hash[7], size[0], size[1], size[2], size[3], size[4], size[5]);
	// The kernel: translated now by the helper, else (no helper) from the table of src/mtlkernels.h by name.
	uint32_t prog = 0, nb = 0, written = 0, texturesWritten = 0;
	const char *from = "translated at run time";
	const Jit *j = translated(task, lib, name, hash);
	if (j) {
		prog = j->program;
		nb = j->buffers;
		written = j->written;
		texturesWritten = j->texturesWritten;

		if (texturesWritten)
			pvlog("host: compute: \"%s\" writes textures 0x%x", name, texturesWritten);
		pvlog("host: compute: \"%s\": %u buffers, writes 0x%x", name, nb, written);
	} else {
		for (unsigned i = 0; i < kMtlKernelCount && !prog; i++)
			if (!strcmp(name, kMtlKernels[i].name)) {
				prog = program(i);
				nb = kMtlKernels[i].buffers;
				written = kMtlKernels[i].written;
				from = "from the table";
			}
	}
	// up to buffer 30 as a draw's (MoltenVK's push constants at 28: vkQuake's kernels, which build its world, reported 29 and were refused);
	// past 27 buffers the arguments outgrow a batch's slot (kDispatchArgs): dispatched alone
	bool ok = prog && nb <= RDNA4_MTLC_MAX_BUFFERS && size[3] * size[4] * size[5] <= 1024;
	for (unsigned d = 0; d < 3 && ok; d++)
		ok = size[d] && size[d] < (1ull << 31) && size[d + 3];
	if (!ok) {
		pvlog("host: compute: no kernel for it (or the dispatch is out of range): not run");
		return;
	}
	mBuilding = true;   // the mappings it uses, kept until the batch it may go into is done (markUsed)
	mUsedMapCount = mUsedShadowCount = 0;
	mUsedChunks = 0;
	mBuildSlot = ~0u;
	uint64_t handle[RDNA4_MTLC_MAX_BUFFERS] = {}, gpu[RDNA4_MTLC_MAX_BUFFERS] = {}, va[RDNA4_MTLC_MAX_BUFFERS] = {}, bytes[RDNA4_MTLC_MAX_BUFFERS] = {};
	for (unsigned b = 0; b < nb && ok; b++) {
		uint64_t len = 0;

		// an index below the highest the kernel uses that it does not use (WindowServer's compute_average_luma: buffers 0 and 2): the
		// spare buffer's address, as a draw's unbound buffers have; it was refused, and the dispatch with it
		if (!buffer[b]) {
			gpu[b] = mGfxSpare.gpu;
			continue;
		}
		ok = bufferRange(task, buffer[b], &va[b], &len) && offset[b] < len && len <= kMaxBuffer &&
		     mapGuest(task, va[b], len, handle[b], gpu[b], written >> b & 1);
		va[b] += offset[b];
		gpu[b] += offset[b];
		bytes[b] = len - offset[b];
	}
	// The kernel's textures and samplers in a table of their own (air2amdgpu.cpp: its address follows the dimensions in the kernargs).
	static StagedTexture staged[RDNA4_MTLC_TEXTURES];   // (off the stack, as runDraw's; dispatches run one at a time on the work loop)
	memset(staged, 0, sizeof(staged));
	uint64_t tableHandle = 0, tableGpu = 0;
	bool textures = false;
	for (unsigned k = 0; k < 16; k++)
		textures |= bound.texture[k] || bound.sampler[k];
	if (ok && textures) {
		static uint32_t table[0x400 / 4];   // ponytail: one host, dispatches run one at a time on its work loop
		memset(table, 0, sizeof(table));
		waitDraws();   // dispatches run alone
		readyDraws();
		ok = stageTextures(task, bound, table, staged, true, "kernel", true, texturesWritten, 16) && gCompute->rtAlloc(this, sizeof(table), tableHandle, tableGpu) == kIOReturnSuccess &&
		     gCompute->rtCopy(this, tableHandle, 0, kernel_task, reinterpret_cast<mach_vm_address_t>(table), sizeof(table), true) == kIOReturnSuccess;

		// The shadows the staging filled are filled by the card in the graphics ring (put together with draws, not even submitted yet);
		// the kernel runs on the compute queue, which does not wait for them: it read what the shadows held before (another image's
		// pixels: CoreImage's tiles in Preview, the Finder's thumbnails).
		waitDraws();
	}
	uint64_t micros = 0;
	bool batched = false;

	// A kernel that faulted once is not run again: each fault resets the address space's waves, and the draws after it hung one by one
	// (VideoToolbox's VTMTSComputeFunction for System Settings' thumbnails: the mouse stood still).
	for (uint32_t i = 0; ok && i < mFaultedCount; i++) {
		if (mFaulted[i] != prog)
			continue;

		ok = false;
		pvlog("host: compute: \"%s\" faulted before: not run", name);
	}

	if (ok) {
		RDNA4Dispatch d {};
		d.program = prog;
		uint32_t dims[6];   // the kernargs after the buffers: threads per threadgroup[3], threads in the grid[3] (air2amdgpu.cpp)
		for (unsigned i = 0; i < 3; i++) {
			d.groupSize[i] = dims[i] = static_cast<uint32_t>(size[i + 3]);
			dims[i + 3] = static_cast<uint32_t>(size[i]);
			d.groups[i] = static_cast<uint32_t>((size[i] + size[i + 3] - 1) / size[i + 3]);
		}
		memcpy(d.kernargs, gpu, 8 * nb);
		memcpy(d.kernargs + 8 * nb, dims, sizeof(dims));
		memcpy(d.kernargs + 8 * nb + sizeof(dims), &tableGpu, 8);   // 0 without textures (the table's kernels ignore it)
		d.kernargBytes = 8 * nb + sizeof(dims) + 8;
		batched = !textures && j && batchDispatch(*j, d.kernargs, d.kernargBytes, d.groups, d.groupSize);

		if (batched) {
			markUsed(mSubmits + 1, mDrawSerial + 1);
		} else {
			if (mRingWriteCount)   // the compute queue does not wait for the batch
				waitDraws();
			ok = gCompute->rtDispatch(this, d, micros) == kIOReturnSuccess;
		}

		if (!ok && prog && mFaultedCount < kFaulted) {
			mFaulted[mFaultedCount++] = prog;
			pvstat("host: compute: \"%s\" did not finish: not run again this boot", name);
		}
	}
	if (!batched)
		mBuilding = false;
	for (unsigned b = 0; b < nb && ok; b++)
		if (written >> b & 1 && buffer[b]) {
			if (batched)
				noteRingWrite(task, va[b] - offset[b], bytes[b] + offset[b]);
			dropShadowRange(task, va[b], bytes[b]);
		}
	for (unsigned b = 0; b < nb; b++)
		if (handle[b])
			gCompute->rtFree(this, handle[b]);
	ok = releaseTextures(task, staged, ok) && ok;   // the textures the kernel may write copied back

	// What the kernel wrote in place is not what shadows of those textures hold: no lock changed a surface's seeds, so a draw reading
	// one after (WindowServer compositing a layer CoreImage drew: Preview's tiles) took the old shadow, empty or of an image before.
	for (unsigned k = 0; k < 16; k++) {
		TextureSource src;

		if (!(texturesWritten & (1u << k)) || !bound.texture[k] || !textureSource(task, bound.texture[k], src))
			continue;

		if (src.surface.memory)
			dropShadows(src.surface.surface, 0, src.surface.base, false);
		else
			dropShadowRange(task, src.va, src.length);
	}
	if (tableHandle)
		gCompute->rtFree(this, tableHandle);
	pvlog("host: compute: %s on the card (%s): %s (%llu us)", name, from, ok ? "done" : "NOT done", micros);
}

// M2: can the card write memory like the guest's (system RAM by physical address, through the AGP aperture)? Two kernel pages: SDMA fills the first
// with 0x5a5a5a5a and copies it to the second; the CPU checks both. The caches are flushed around the transfer (without, the CPU read its own
// zeros back: 0/1024 on the rig, 2026-10-21).
void RDNA4PvHost::dmaSelfTest() {
	if (!gCompute) {
		pvlog("host: dma self-test: no runtime (the GPU has not attached)");
		return;
	}
	IOBufferMemoryDescriptor *a = IOBufferMemoryDescriptor::withCapacity(4096, kIODirectionInOut, true);
	IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::withCapacity(4096, kIODirectionInOut, true);
	if (a && b && a->prepare() == kIOReturnSuccess && b->prepare() == kIOReturnSuccess) {
		auto *pa = static_cast<volatile uint32_t *>(a->getBytesNoCopy());
		auto *pb = static_cast<volatile uint32_t *>(b->getBytesNoCopy());
		for (unsigned i = 0; i < 1024; i++)
			pa[i] = pb[i] = 0;
		a->performOperation(kIOMemoryIncoherentIOFlush, 0, 4096);   // the engine does not snoop the CPU's caches (seen on the rig, 2026-10-21)
		b->performOperation(kIOMemoryIncoherentIOFlush, 0, 4096);
		const uint64_t busA = a->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone), busB = b->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
		const bool fill = gCompute->sysFill(busA, 0x5a5a5a5a, 4096);
		const bool copy = fill && gCompute->sysCopy(busA, busB, 4096);
		a->performOperation(kIOMemoryIncoherentIOFlush, 0, 4096);
		b->performOperation(kIOMemoryIncoherentIOFlush, 0, 4096);
		unsigned goodA = 0, goodB = 0;
		for (unsigned i = 0; i < 1024; i++) {
			goodA += pa[i] == 0x5a5a5a5a;
			goodB += pb[i] == 0x5a5a5a5a;
		}
		pvlog("host: dma self-test: pages at 0x%llx and 0x%llx: fill %s, %u/1024 dwords; copy %s, %u/1024 dwords -> %s", busA, busB, fill ? "ran" : "FAILED",
		      goodA, copy ? "ran" : "FAILED", goodB, goodA == 1024 && goodB == 1024 ? "PASS" : "FAIL");
		a->complete();
		b->complete();
	} else {
		pvlog("host: dma self-test: no test pages");
	}
	OSSafeReleaseNULL(a);
	OSSafeReleaseNULL(b);
}

// SubmitTransaction (FIFO 0x06) {u32 port, u32 surface, u32 task}, or SubmitTransaction2 (0x07) {u32 port, u32 task, u32 surface, ..., the gamma
// table}: the frame into the port's head (pvscanout.hpp), before the batch's stamp completes it. The gamma table is not applied.
void RDNA4PvHost::presentTransaction(const pvstream::FifoCommand &c, const uint8_t *cmd) {
	const uint8_t *pl = cmd + c.payloadOffset;
	uint32_t f[3];

	if (c.length - c.payloadOffset < sizeof(f))
		return;

	memcpy(f, pl, sizeof(f));

	const uint32_t port = f[0], surface = c.id == 0x07 ? f[2] : f[1], task = c.id == 0x07 ? f[1] : f[2];
	const bool ok = presentFrame(port, surface, task);

	mPresents += ok;

	if (ok && port < 8)
		timePresent(port, mPortTiming[port]);

	if (gTalk)
		pvlog("host: present: port %u, IOSurface %u (task %u): %s", port, surface, task, ok ? "copied" : "NOT copied");
}

bool RDNA4PvHost::presentFrame(uint32_t port, uint32_t surface, uint32_t task) {
	const uint64_t cardAt = nowNs();
	const bool onCard = gPresentOnCard && presentOnCard(port, surface);
	const uint64_t cardNs = nowNs() - cardAt;
	mPresentCardCalls++;
	mPresentCardNs += cardNs;
	mPresentCardMaxNs = cardNs > mPresentCardMaxNs ? cardNs : mPresentCardMaxNs;
	if (onCard)
		return true;

	if (!mNub && mDisplayMisses++ < 4)   // the display host's frames by the CPU: why
		pvlog("host: display host: port %u: IOSurface %u by the CPU (runtime %s, present IB %s)", port, surface, mRtOpen ? "open" : "not open",
		      mPresentIb.cpu ? "made" : "not made");

	// copied by the CPU from the surface's memory
	void *s = retainSurface(surface);

	if (port < kScanoutPorts && mScanout[port].flips)   // into the head's own surface, which the HUBP must read then
		pauseFlips(mScanout[port]);

	const uint64_t fallbackAt = nowNs();
	cardToMemory(s);
	if (s)
		static_cast<OSObject *>(s)->release();

	const bool ok = PvScanout::present(port, surface, task);
	const uint64_t fallbackNs = nowNs() - fallbackAt;
	mPresentFallbackCalls++;
	mPresentFallbackNs += fallbackNs;
	mPresentFallbackMaxNs = fallbackNs > mPresentFallbackMaxNs ? fallbackNs : mPresentFallbackMaxNs;
	return ok;
}

// PKT3 DMA_DATA {header, control, src lo, hi, dst lo, hi, command} as Mesa's si_cp_dma for gfx9 on: source and destination through the L2,
// the CP waiting for the copy (CP_SYNC) on the last one.
static uint32_t dmaData(uint32_t *out, uint64_t src, uint64_t dst, uint32_t bytes, bool sync)
{
	out[0] = 0xc0055000u;                                   // PKT3(DMA_DATA, 5)
	out[1] = 3u << 20 | 3u << 29 | (sync ? 1u << 31 : 0);    // DST_SEL, SRC_SEL: DST_ADDR_TC_L2, SRC_ADDR_TC_L2; CP_SYNC
	out[2] = static_cast<uint32_t>(src);
	out[3] = static_cast<uint32_t>(src >> 32);
	out[4] = static_cast<uint32_t>(dst);
	out[5] = static_cast<uint32_t>(dst >> 32);
	out[6] = bytes & 0x3ffffff;                             // BYTE_COUNT
	return 7;
}

void RDNA4PvHost::timePresent(uint32_t port, PortTiming &t)
{
	const uint64_t now = nowNs();
	const uint64_t sinceVbl = now - t.vblAt;
	// Use the same per-head period as VBL scheduling. Fixed 60 Hz thresholds misclassify frames
	// on 75/120/144 Hz displays and make the driver's own smoothness counters misleading.
	const uint64_t period = port < 8 && mPortPeriodNs[port] ? mPortPeriodNs[port] : kVblPeriodNs;

	if (t.last && now - t.last > period * 3 / 2 && now - t.last < 4 * period)   // an animation, one frame or more missed
		t.missed++;

	// How smooth an animation was: the time since the last frame in VBLs (rounded), longer gaps an idle display's
	const uint64_t gap = t.last ? (now - t.last + period / 2) / period : 0;

	if (gap >= 1 && gap <= 8)
		t.gaps[gap < 4 ? gap - 1 : 3]++;

	t.last = now;
	t.frames++;

	if (t.vblAt && sinceVbl < 4 * period) {
		t.vblHist[sinceVbl / 4000000 < 4 ? sinceVbl / 4000000 : 4]++;   // in 4 ms steps
		t.vblNs += sinceVbl;
		t.vblMaxNs = sinceVbl > t.vblMaxNs ? sinceVbl : t.vblMaxNs;
	}
}

uint64_t RDNA4PvHost::presentSource(uint32_t sid, uint64_t bytes, uint64_t *mc, const void **owner)
{
	uint64_t gpu = 0;

	if (mc)
		*mc = 0;
	if (owner)
		*owner = nullptr;

	// Reap dead mappings in small batches outside gSourceLock so rtFree(this, ...) never nests rtLock inside gSourceLock.
	for (;;) {
		uint64_t deadHandles[16];
		uint32_t deadCount = 0;
		IOLockLock(gSourceLock);
		ensureSourcesInitLocked();
		while (gSourceDeadHead >= 0 && deadCount < 16) {
			const int16_t idx = gSourceDeadHead;
			gSourceDeadHead = gSourceListNext[idx];
			deadHandles[deadCount++] = gSources[idx].handle;
			gSources[idx] = {};
			gSourceListNext[idx] = gSourceFreeHead;
			gSourceFreeHead = idx;
		}
		if (deadCount == 0)
			break;
		IOLockUnlock(gSourceLock);
		for (uint32_t i = 0; i < deadCount; i++)
			gCompute->rtFree(this, deadHandles[i]);
	}

	int16_t mapIdx = -1;
	const void *mapClient = nullptr;
	uint64_t mapClientHandle = 0;
	uint32_t mapSeed = 0;

	for (int16_t idx = gSourceBuckets[sourceBucket(sid)]; idx >= 0; idx = gSourceHashNext[idx]) {
		const PresentSource &p = gSources[idx];
		if (p.dead || p.sid != sid || p.app)   // (an app's drawable: WindowServer's to read, pvMapSource; the displays show WindowServer's frames)
			continue;
		if (p.handle) {
			gpu = bytes <= p.bytes ? p.gpu : 0;
			if (mc && gpu)
				*mc = p.mc;
			if (owner)
				*owner = gpu ? p.client : nullptr;
		} else {
			mapIdx = idx;
			mapClient = p.client;
			mapClientHandle = p.clientHandle;
			mapSeed = p.seed;
		}
		break;
	}
	IOLockUnlock(gSourceLock);

	if (mapIdx >= 0) {
		uint64_t mappedHandle = 0, mappedGpu = 0, mappedBytes = 0, mappedMc = 0;
		const IOReturn mr = gCompute->rtMapClientVram(this, mapClient, mapClientHandle, mappedHandle, mappedGpu, mappedBytes, &mappedMc);
		bool logFailure = false;
		uint64_t staleHandle = 0;

		IOLockLock(gSourceLock);
		PresentSource &p = gSources[mapIdx];
		const bool stillValid = !p.dead && !p.app && p.sid == sid && p.client == mapClient &&
		                        p.clientHandle == mapClientHandle && p.seed == mapSeed && !p.handle;
		if (mr == kIOReturnSuccess) {
			if (stillValid) {
				p.handle = mappedHandle;
				p.gpu = mappedGpu;
				p.bytes = mappedBytes;
				p.mc = mappedMc;
				gpu = bytes <= p.bytes ? p.gpu : 0;
				if (mc && gpu)
					*mc = p.mc;
				if (owner)
					*owner = gpu ? p.client : nullptr;
			} else {
				staleHandle = mappedHandle;
			}
		} else {
			if (stillValid)
				retireSourceLocked(mapIdx);
			logFailure = true;
		}
		IOLockUnlock(gSourceLock);

		if (staleHandle)
			gCompute->rtFree(this, staleHandle);
		if (logFailure)
			pvlog("host: present: surface %u's frames in the native device's VRAM: its buffer could not be mapped; from its memory", sid);
	}

	return gpu;
}

bool RDNA4PvHost::presentOnCard(uint32_t port, uint32_t sid)
{
	static constexpr uint32_t kChunk = 1u << 20;
	PvScanout::Head h;

	if (port >= kScanoutPorts || !mRtOpen || !PvScanout::head(port, h) || !h.pitch || !h.height)
		return false;

	ScanoutMap &sm = mScanout[port];
	void *s = retainSurface(sid);
	IOMemoryDescriptor *md = s ? gSurfaceFns.memory(s) : nullptr;

	// A frame of another size than the head: macOS was told to use another of its modes. The head goes to it (once a size), or for a
	// size no mode has that is larger than the head's largest (a scaled mode's), to the largest.
	const uint32_t frameW = md ? gSurfaceFns.width(s) : 0, frameH = md ? gSurfaceFns.height(s) : 0;
	const uint32_t format = md ? gSurfaceFns.pixelFormat(s) : 0;

	// The same size in another mode than macOS was told (a boot display the GOP lit at 30 Hz) as well. Once a size. Not for the display
	// host (no guest): there IOFramebuffer sets the modes WindowServer asks for, and a size-chosen one undid its refresh rate.
	if (mNub && frameW && frameH && (frameW != sm.triedW || frameH != sm.triedH) &&
	    (frameW != h.width || frameH != h.height || PvScanout::wantsMode(port, frameW, frameH))) {
		uint32_t bigW = 0, bigH = 0;
		const bool larger = PvScanout::largest(port, bigW, bigH) && frameW > bigW && frameH > bigH;

		sm.triedW = frameW;
		sm.triedH = frameH;

		if (!larger && PvScanout::setMode(port, frameW, frameH) && PvScanout::head(port, h))
			pvlog("host: present: port %u now %ux%u for frames of that size", port, h.width, h.height);
		else if (larger && (h.width != bigW || h.height != bigH || PvScanout::wantsMode(port, bigW, bigH)) &&
		         PvScanout::setMode(port, bigW, bigH) && PvScanout::head(port, h))
			pvlog("host: present: port %u now %ux%u for frames of %ux%u (format 0x%08x), scaled down", port, h.width, h.height, frameW, frameH,
			      format);
	}

	// the scanout at a VA of ours, mapped again when the head moved
	const uint64_t scanBytes = static_cast<uint64_t>(h.pitch) * h.height;

	if (sm.phys != h.phys || sm.bytes != scanBytes || sm.mode != gPresentOnCard) {   // set up again when rdna4_pvpresent changed too
		const uint32_t triedW = sm.triedW, triedH = sm.triedH;

		dropScanout(sm);
		sm.triedW = triedW;
		sm.triedH = triedH;

		if (gCompute->rtMapVram(this, h.phys, scanBytes, sm.handle, sm.gpu) != kIOReturnSuccess) {
			if (s)
				static_cast<OSObject *>(s)->release();

			return false;
		}

		sm.phys = h.phys;
		sm.bytes = scanBytes;
		sm.mode = static_cast<uint8_t>(gPresentOnCard);
		setUpFlips(sm, port);
	}

	if (sm.paused) {   // the frame before went by the CPU: this one is flipped again
		sm.paused = false;
		sm.flips = sm.mc[1] && sm.mc[2];
	}

	const uint64_t base = md ? gSurfaceFns.baseOffset(s) : 0, bpr = md ? gSurfaceFns.bytesPerRow(s) : 0;
	const uint32_t width = bpr && h.width < bpr / 4 ? h.width : static_cast<uint32_t>(bpr / 4);

	// larger than the head both ways: a scaled mode's frame, scaled down into the scanout (else the head's part of it is copied); and
	// smaller in a scaled mode (an HDR twin below the monitor's size, Ndrv::Translator::runFor): scaled up to it
	uint32_t scaledW = 0, scaledH = 0;
	const bool larger = frameW > h.width && frameH > h.height;
	const bool smaller = frameW && frameH && frameW <= h.width && frameH <= h.height && (frameW < h.width || frameH < h.height) &&
	                     PvScanout::scaledFrame(port, scaledW, scaledH) && scaledW == frameW && scaledH == frameH;
	const bool scaled = (larger || smaller) && bpr / 4 >= frameW && scaleKernel();
	if (frameW != sm.loggedW || frameH != sm.loggedH) {
		sm.loggedW = frameW, sm.loggedH = frameH;
		pvlog("host: present: port %u: frames of %ux%u (format 0x%08x, %llu bytes a row) on a %ux%u head (pitch %u); scaled mode %ux%u: %s",
		      port, frameW, frameH, format, bpr, h.width, h.height, h.pitch, scaledW, scaledH,
		      scaled ? (larger ? "scaled down" : "scaled up") : "copied");
	}
	const uint32_t height = scaled ? frameH : md && h.height < gSurfaceFns.height(s) ? h.height : md ? gSurfaceFns.height(s) : 0;
	uint64_t handle = 0, src = 0;
	const CardSurface *card = cardSurface(s);
	bool ok = md && width && height && base + bpr * height <= md->getLength();
	uint64_t srcMc = 0;
	const void *srcOwner = nullptr;
	const uint64_t inVram = ok ? presentSource(sid, base + bpr * height, &srcMc, &srcOwner) : 0;

	const uint64_t mapAt = nowNs();
	if (inVram) {   // the native device's frame, in its VRAM
		src = inVram + base;
		mPresentFromVram++;
	}
	else if (ok && card && card->loaded && card->base == base) {   // the frame on the card already
		src = card->gpu;
		mPresentFromCard++;
	}
	else if (ok && md->prepare() == kIOReturnSuccess) {
		ok = mapMemory(md, base, bpr * height, handle, src);
		md->complete();
		mPresentMapped++;
		mPresentMapNs += nowNs() - mapAt;
	}
	else {
		ok = false;
	}

	if (ok && !inVram && mNub)
		keepOnCard(s);   // its next frame drawn on the card (the guest's draws: none for the display host)

	if (s)
		static_cast<OSObject *>(s)->release();

	uint64_t cpu = 0;

	if (ok && !mPresentIb.handle && gCompute->rtAllocHost(this, kernel_task, kPresentIbBytes * kScanoutPorts, RDNA4_HOST_EXECUTABLE, mPresentIb.handle,
	                                                        mPresentIb.gpu, cpu) == kIOReturnSuccess)
		mPresentIb.cpu = reinterpret_cast<uint8_t *>(cpu);

	if (!ok || !mPresentIb.cpu)
		return false;

	if (sm.fence && !gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(sm.fence))) {
		const uint64_t waitAt = nowNs();
		waitFor(sm.fence);   // the port's IB of the frame before (each port has its own: the other display's frame is not waited for)
		const uint64_t waited = nowNs() - waitAt;
		mPresentFenceWaitCalls++;
		mPresentFenceWaitNs += waited;
		mPresentFenceWaitMaxNs = waited > mPresentFenceWaitMaxNs ? waited : mPresentFenceWaitMaxNs;
	}

	flipDone();   // the frame before asked for, if its copy is done: this one goes into another buffer

	if (sm.flips && sm.queued)
		sm.replaced++;

	if (sm.flips && port < 8 && gCompute->rtScanoutUnderflowed(sm.hubp))
		mPortTiming[port].underflows++;

	const bool atCapacity = mPending >= kInFlight;
	if (atCapacity) {
		const uint64_t capacityAt = nowNs();
		roomForDraw();
		const uint64_t elapsed = nowNs() - capacityAt;
		mPresentCapacityCalls++;
		mPresentCapacityNs += elapsed;
		mPresentCapacityMaxNs = elapsed > mPresentCapacityMaxNs ? elapsed : mPresentCapacityMaxNs;
	} else {
		roomForDraw();
	}

	if (srcOwner) {
		uint64_t syncNs = 0;
		(void)gCompute->rtSyncClientGfx(srcOwner, 50, syncNs);
	}

	// rdna4-presentasync=1: a native frame of the scanout's pitch into a flip buffer by SDMA1, a scaled one by scale.cl on a compute queue;
	// anything else, or either refusing it, below
	if (srcMc && !scaled && bpr == h.pitch && sm.flips && mGrabWant != port + 1 && presentAsync() && gCompute->presentCopyReady() &&
	    presentBySdma(sm, port, srcMc + base, bpr * height))
		return true;

	if (scaled && sm.flips && presentAsync() &&
	    presentByCompute(sm, port, src, static_cast<uint32_t>(bpr / 4), frameW, frameH, h, format == 0x6c313072))   // 'l10r'
		return true;

	// the rows, or the whole frame in chunks when the surface's rows are the scanout's
	const uint64_t ibAt = static_cast<uint64_t>(port) * kPresentIbBytes;
	auto *ib = reinterpret_cast<uint32_t *>(mPresentIb.cpu + ibAt);
	const uint32_t maxDw = kPresentIbBytes / 4;
	const bool whole = bpr == h.pitch;
	const uint64_t total = whole ? bpr * height : height;
	uint32_t n = idleBarrier(ib);   // the frame's draws done, their colour caches written back
	const bool timed = n && profiling();

	if (!n)
		return false;

	n += timed ? timeStamp(ib + n, false) : 0;

	const uint32_t target = sm.flips ? flipTarget(sm) : 0;
	const uint64_t dst = sm.flips ? sm.va[target] : sm.gpu;

	if (scaled) {
		const uint32_t k = scaleFrame(ib + n, port, src, static_cast<uint32_t>(bpr / 4), frameW, frameH, dst, h, format == 0x6c313072);   // 'l10r'
		const uint32_t idle = k ? idleBarrier(ib + n + k) : 0;   // its writes in memory before the flip

		if (!k || !idle)
			return false;

		n += k + idle;
	}

	for (uint64_t i = 0; !scaled && i < total && n + 7 + 8 <= maxDw;) {
		const uint64_t at = whole ? i : i * bpr, to = whole ? i : i * h.pitch;
		const uint32_t len = whole ? static_cast<uint32_t>(total - i < kChunk ? total - i : kChunk) : width * 4;

		i += whole ? len : 1;
		n += dmaData(ib + n, src + at, dst + to, len, i >= total);
	}

	if (n + 7 + 8 > maxDw)   // too many rows for the IB
		return false;

	// debug.rdna4_pvframe: the frame as it is, into host memory too; a scaled one as it went into the scanout
	const uint64_t grabFrom = scaled ? dst : src, grabPitch = scaled ? h.pitch : bpr;
	const uint32_t grabH = scaled ? h.height : height;
	const bool grab = mGrabWant == port + 1 && !mGrabFlying && !mGrabReady && grabBuffer(grabPitch * grabH);

	if (grab) {
		for (uint64_t i = 0, total2 = grabPitch * grabH; i < total2 && n + 7 + 8 <= maxDw;) {
			const uint32_t len = static_cast<uint32_t>(total2 - i < kChunk ? total2 - i : kChunk);

			n += dmaData(ib + n, grabFrom + i, mGrab.gpu + i, len, i + len >= total2);
			i += len;
		}

		mGrab.width = scaled ? h.width : width;
		mGrab.height = grabH;
		mGrab.pitch = static_cast<uint32_t>(grabPitch);
	}

	if (n + 7 + 8 > maxDw)
		return false;

	n += timed ? timeStamp(ib + n, true) : 0;

	__sync_synchronize();   // seen by the card (snooped) before the submit

	uint64_t fence = 0;

	if (submitGfx(mPresentIb.gpu + ibAt, n, fence) != kIOReturnSuccess)
		return false;

	flying(fence, "present");
	sm.fence = fence;

	if (grab) {
		mGrab.fence = fence;
		mGrabFlying = true;
	}

	if (sm.flips) {   // shown once the copy is done (flipDone)
		sm.queued = static_cast<uint8_t>(target + 1);
		sm.flipFence = fence;
	}
	sm.copySeq = 0;
	sm.scaleFence = 0;

	return true;
}

/*
 * rdna4-presentasync=1 (docs/gpu-parallel-plan.md): the frame's copy on SDMA1, not in the gfx ring. In the ring it was an idle barrier (the
 * front end stopped until every IB before it was done) and a CP DMA of the whole frame, and every other client's IB behind them waited: kitty
 * 294 ms in 15 s of a window drag (run 1). Now the ring gets an IB of one NOP, whose fence comes once the frame's draws are done and written
 * back; SDMA1 waits for that fence itself, copies, and fences. False (nothing queued on SDMA) when the ring or SDMA refused it.
 */
bool RDNA4PvHost::presentBySdma(ScanoutMap &sm, uint32_t port, uint64_t srcMc, uint64_t bytes)
{
	const uint32_t target = flipTarget(sm);

	if (!sm.flips)   // (the HUBP showed none of the port's buffers: flipping is off)
		return false;

	const uint64_t ibAt = static_cast<uint64_t>(port) * kPresentIbBytes;
	const uint32_t n = Pm4::nop(reinterpret_cast<uint32_t *>(mPresentIb.cpu + ibAt));
	uint64_t fence = 0;
	uint32_t seq = 0;

	__sync_synchronize();

	if (submitGfx(mPresentIb.gpu + ibAt, n, fence) != kIOReturnSuccess)
		return false;

	flying(fence, "present");
	sm.fence = fence;

	if (gCompute->rtPresentCopy(this, static_cast<uint32_t>(fence), srcMc, sm.mc[target], bytes, seq) != kIOReturnSuccess)
		return false;

	sm.queued = static_cast<uint8_t>(target + 1);
	sm.flipFence = fence;
	sm.copySeq = seq;
	sm.scaleFence = 0;

	return true;
}

/*
 * rdna4-presentasync=1: a scaled mode's frame ("looks like 2560x1440" draws 5120x2880 on a 3840x2160 panel) scaled into its flip buffer by
 * scale.cl on the host's compute queue, not dispatched in its gfx IB behind an idle barrier. The gfx ring gets an IB of one NOP; once its fence
 * says the frame's draws are done (waited for here, on the CPU: a compute queue waiting for it would hold up every other client's compute jobs
 * on that queue), the scaling goes to the compute queue and runs beside the gfx ring. False when the ring or the queue refused it.
 */
bool RDNA4PvHost::presentByCompute(ScanoutMap &sm, uint32_t port, uint64_t src, uint32_t srcPitch, uint32_t srcW, uint32_t srcH,
                                   const PvScanout::Head &h, bool tenBit)
{
	static constexpr uint64_t kComputeIbAt = kPresentIbBytes / 2;   // the port's IB area: the NOP at its start, the scaling half way
	const uint32_t target = flipTarget(sm);

	if (!sm.flips)
		return false;

	const uint64_t ibAt = static_cast<uint64_t>(port) * kPresentIbBytes;
	auto *ib = reinterpret_cast<uint32_t *>(mPresentIb.cpu + ibAt + kComputeIbAt);
	const uint32_t n = Pm4::nop(reinterpret_cast<uint32_t *>(mPresentIb.cpu + ibAt));
	uint64_t fence = 0, scaled = 0;

	__sync_synchronize();

	if (submitGfx(mPresentIb.gpu + ibAt, n, fence) != kIOReturnSuccess)
		return false;

	flying(fence, "present");
	sm.fence = fence;
	waitFor(fence);   // the frame drawn

	if (!gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(fence)))
		return false;   // (not in 50 ms: scaled now, a part of it could be the frame before; the gfx ring keeps the order below)

	const uint32_t k = scaleFrame(ib, port, src, srcPitch, srcW, srcH, sm.va[target], h, tenBit);

	__sync_synchronize();

	if (!k || gCompute->rtSubmitIb(this, mPresentIb.gpu + ibAt + kComputeIbAt, k, 0, scaled) != kIOReturnSuccess)
		return false;

	sm.queued = static_cast<uint8_t>(target + 1);
	sm.flipFence = fence;
	sm.copySeq = 0;
	sm.scaleFence = static_cast<uint32_t>(scaled);

	// debug.rdna4_pvframe: the frame as the scaling left it in the flip buffer, copied once that is done (CP DMA in the gfx ring: grabs are rare)
	const uint64_t grabBytes = static_cast<uint64_t>(h.pitch) * h.height;

	if (mGrabWant == port + 1 && !mGrabFlying && !mGrabReady && grabBuffer(grabBytes)) {
		auto *copy = reinterpret_cast<uint32_t *>(mPresentIb.cpu + ibAt);   // (the NOP's place: its fence came)
		uint32_t m = 0;
		uint64_t grabFence = 0;

		waitCopy(sm);

		constexpr uint32_t kChunk = 1u << 20;   // (as presentOnCard's copies)

		for (uint64_t i = 0; i < grabBytes && m + 7 <= kComputeIbAt / 4;) {
			const uint32_t len = static_cast<uint32_t>(grabBytes - i < kChunk ? grabBytes - i : kChunk);

			m += dmaData(copy + m, sm.va[target] + i, mGrab.gpu + i, len, i + len >= grabBytes);
			i += len;
		}

		__sync_synchronize();

		if (submitGfx(mPresentIb.gpu + ibAt, m, grabFence) == kIOReturnSuccess) {
			mGrab.width = h.width;
			mGrab.height = h.height;
			mGrab.pitch = h.pitch;
			mGrab.fence = grabFence;
			mGrabFlying = true;
		}
	}

	return true;
}

// debug.rdna4_presentasync (from rdna4-presentasync at first): the presents' copies and scaling off the gfx ring (presentBySdma, presentByCompute)
bool RDNA4PvHost::presentAsync()
{
	if (gPresentAsync < 0) {
		uint32_t want = 0;
		gPresentAsync = PE_parse_boot_argn("rdna4-presentasync", &want, sizeof(want)) && want;
	}

	return gPresentAsync > 0;
}

bool RDNA4PvHost::copyDone(const ScanoutMap &sm) const
{
	if (sm.copySeq)
		return gCompute->rtPresentCopyDone(sm.copySeq);

	if (sm.scaleFence)
		return gCompute->rtFenceDone(this, sm.scaleFence);

	return gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(sm.flipFence));
}

void RDNA4PvHost::waitCopy(ScanoutMap &sm)
{
	if (!sm.copySeq && !sm.scaleFence)
		return;

	// polled closely for 2 ms (a 4K copy is well under), then every millisecond
	for (const uint64_t from = nowNs(); !copyDone(sm) && nowNs() - from < 50000000ull;) {
		if (nowNs() - from < 2000000ull)
			IODelay(20);
		else
			IOSleep(1);
	}

	if (!copyDone(sm))
		pvlog("host: present: %s %u not done after 50 ms", sm.copySeq ? "SDMA1's copy" : "the compute queue's scaling",
		      sm.copySeq ? sm.copySeq : sm.scaleFence);
}

// scale.cl loaded into the runtime with a page for its kernargs, once: false (and not tried again) if it could not be.
bool RDNA4PvHost::scaleKernel()
{
	if (mScale.code || mScale.tried)
		return mScale.code != 0;

	mScale.tried = true;

	uint64_t out[9] = {}, cpu = 0;

	if (gCompute->rtLoad(this, kernel_task, reinterpret_cast<mach_vm_address_t>(kScaleCodeObject), sizeof(kScaleCodeObject), "scale", out) !=
	    kIOReturnSuccess || gCompute->rtAllocHost(this, kernel_task, kScaleArgs * kScanoutPorts, 0, mScale.argsHandle, mScale.argsGpu, cpu) !=
	    kIOReturnSuccess) {
		pvlog("host: present: the scale kernel did NOT load: frames of scaled modes are cropped");

		return false;
	}

	mScale.argsCpu = reinterpret_cast<uint8_t *>(cpu);
	mScale.rsrc[0] = static_cast<uint32_t>(out[3]);
	mScale.rsrc[1] = static_cast<uint32_t>(out[4]);
	mScale.rsrc[2] = static_cast<uint32_t>(out[5]);
	mScale.wave32 = out[6] & (1u << 10);
	mScale.code = out[8];

	return true;
}

// The dispatch of scale.cl from `src` (`srcW` x `srcH`, `srcPitch` pixels a row) into the head's scanout at `dst`, into `ib`; its
// kernargs in the port's slot (free: the port's IB before waited for). Returns the dwords written.
uint32_t RDNA4PvHost::scaleFrame(uint32_t *ib, uint32_t port, uint64_t src, uint32_t srcPitch, uint32_t srcW, uint32_t srcH, uint64_t dst,
                                 const PvScanout::Head &h, bool tenBit)
{
	struct Args { uint64_t src, dst; uint32_t srcPitch, dstPitch, srcW, srcH, dstW, dstH, tenBit; } args = {
		src, dst, srcPitch, h.pitch / 4, srcW, srcH, h.width, h.height, tenBit };
	const uint64_t at = mScale.argsGpu + port * kScaleArgs;
	const uint32_t zero = 0, all[2] = {0xffffffffu, 0xffffffffu}, none4[4] = {}, start[3] = {}, threads[3] = {64, 1, 1};
	const uint32_t pgm[2] = {static_cast<uint32_t>(mScale.code >> 8), static_cast<uint32_t>(mScale.code >> 40)};
	const uint32_t user[2] = {static_cast<uint32_t>(at), static_cast<uint32_t>(at >> 32)};
	uint32_t n = 0;

	memcpy(mScale.argsCpu + port * kScaleArgs, &args, sizeof(args));
	__sync_synchronize();

	n += Pm4::acquireMem(ib + n, Pm4::kGcrMemSync);   // the kernargs not the last frame's in the scalar cache
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_PGM_LO, pgm, 2);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_PGM_RSRC1, mScale.rsrc, 2);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_PGM_RSRC3, &mScale.rsrc[2], 1);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_RESOURCE_LIM, &zero, 1);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_TMPRING, &zero, 1);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_THREAD_SE0, all, 2);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_THREAD_SE2, all, 2);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_THREAD_SE4, none4, 4);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_START_X, start, 3);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_NUM_THREAD_X, threads, 3);
	n += Pm4::setShReg(ib + n, RDNA4_PM4_COMPUTE_USER_DATA0, user, 2);
	n += Pm4::dispatchDirect(ib + n, (h.width + 63) / 64, h.height, 1,
	                         Pm4::kDispatchShaderEn | Pm4::kDispatchForceStart0 | (mScale.wave32 ? Pm4::kDispatchWave32 : 0));

	return n;
}

// The port's two buffers of its own for flipping, and the HUBP that reads its scanout; flipping stays off without them.
void RDNA4PvHost::setUpFlips(ScanoutMap &sm, uint32_t port)
{
	uint8_t hubp = 0;
	uint64_t mc = 0;

	if (PvScanout::fixedFrontBuffer(port) || gPresentOnCard != 1 || !gCompute->rtScanoutHubp(sm.phys, hubp, mc))
		return;

	sm.hubp = hubp;
	sm.otg = gCompute->rtScanoutOtg(hubp);
	sm.mc[0] = mc;
	sm.va[0] = sm.gpu;

	for (uint32_t k = 0; k < 2; k++) {
		if (gCompute->rtAlloc(this, sm.bytes, sm.back[k], sm.va[k + 1]) != kIOReturnSuccess) {
			sm.back[k] = 0;
			break;
		}

		sm.mc[k + 1] = gCompute->rtBufferMc(this, sm.back[k]);

		// what the head shows now: a frame smaller than the head leaves the rest as it was
		if (sm.mc[k + 1] && !rowsOnCard(sm.gpu, static_cast<uint32_t>(sm.bytes), sm.va[k + 1], static_cast<uint32_t>(sm.bytes),
		                                 static_cast<uint32_t>(sm.bytes), 1))
			sm.mc[k + 1] = 0;
	}

	// rdna4-rot180 (device.cpp): the runtime keeps the angle every flip has to write. The device's own write at boot is latched
	// away by the mode set that follows it, so it is handed over here, before the first flip.
	{
		uint32_t degrees = 0;

		if (PvScanout::panelRotation(port, degrees))
			gCompute->rtScanoutSetRotation(hubp, degrees);
	}

	sm.flips = sm.mc[1] && sm.mc[2];
	pvlog("host: present: port %u: HUBP%u (OTG%u) reads its scanout at MC 0x%llx; frames %s", port, hubp, sm.otg, mc,
	      sm.flips ? "flipped at vblank between it and two buffers of ours" : "copied into it (no VRAM for flipping)");
}

// The buffer a frame goes into: the one the HUBP neither reads nor was asked to show; the one queued already if a frame's copy into it
// is not done yet (after it in the ring).
uint32_t RDNA4PvHost::flipTarget(ScanoutMap &sm)
{
	uint64_t requested = 0, inUse = 0;

	if (sm.queued)
		return sm.queued - 1u;

	if (!gCompute->rtScanoutShown(sm.hubp, requested, inUse) || (requested != sm.mc[0] && requested != sm.mc[1] && requested != sm.mc[2])) {
		pvlog("host: present: HUBP%u shows 0x%llx, none of the port's buffers: frames copied into the scanout again", sm.hubp, requested);
		sm.flips = false;

		return 0;
	}

	for (uint32_t k = 0; k < 3; k++)
		if (sm.mc[k] != requested && sm.mc[k] != inUse)
			return k;

	return 0;   // not reached: three buffers, two of them taken at most
}

// Host memory for debug.rdna4_pvframe's copy of a frame of `bytes`.
bool RDNA4PvHost::grabBuffer(uint64_t bytes)
{
	uint64_t cpu = 0;

	if (mGrab.handle && mGrab.bytes >= bytes)
		return true;

	if (mGrab.handle) {
		waitDraws();
		gCompute->rtFree(this, mGrab.handle);
	}

	mGrab = {};

	if (gCompute->rtAllocHost(this, kernel_task, bytes, 0, mGrab.handle, mGrab.gpu, cpu) != kIOReturnSuccess) {
		mGrab = {};
		return false;
	}

	mGrab.cpu = reinterpret_cast<uint8_t *>(cpu);
	mGrab.bytes = bytes;

	return true;
}

// debug.rdna4_pvframe: asks the host thread for port `port`'s next frame and waits for it (2 s at most), then writes it at half size.
// One reader at a time: a second one's request had the host thread allocate the buffer anew while the first still copied out of it.
int RDNA4PvHost::grabFrame(uint32_t port, struct sysctl_req *req)
{
	static uint32_t busy;

	if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE))
		return EBUSY;

	const int err = grabFrameOnce(port, req);

	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);

	return err;
}

int RDNA4PvHost::grabFrameOnce(uint32_t port, struct sysctl_req *req)
{
	const uint32_t step = port & 256 ? 1 : 2;   // every pixel, or every other one

	port &= 255;
	mGrabReady = false;
	mGrabWant = port + 1;

	for (uint32_t i = 0; i < 2000 && !mGrabReady; i++)
		IOSleep(1);

	mGrabWant = 0;

	if (!mGrabReady)
		return ETIMEDOUT;

	const uint32_t size[2] = {mGrab.width / step, mGrab.height / step};
	auto *row = static_cast<uint32_t *>(IOMalloc(size[0] * 4));
	int err = row ? SYSCTL_OUT(req, size, sizeof(size)) : ENOMEM;

	for (uint32_t y = 0; y < size[1] && !err; y++) {
		const auto *line = reinterpret_cast<const uint32_t *>(mGrab.cpu + static_cast<uint64_t>(step * y) * mGrab.pitch);

		for (uint32_t x = 0; x < size[0]; x++)
			row[x] = line[step * x];

		err = SYSCTL_OUT(req, row, size[0] * 4);
	}

	if (row)
		IOFree(row, size[0] * 4);

	mGrabReady = false;

	return err;
}

// The frames whose copy is done asked for at the next vblank.
void RDNA4PvHost::flipDone()
{
	if (mGrabFlying && gCompute->rtGfxFenceDone(this, static_cast<uint32_t>(mGrab.fence))) {
		mGrabFlying = false;
		mGrabReady = true;
	}

	for (ScanoutMap &sm : mScanout) {
		uint64_t requested = 0, inUse = 0;

		if (!sm.flips || !sm.queued || !copyDone(sm))
			continue;

		// Not while the frame before is asked for and not yet shown: asked for now, this one would take its place and that one
		// never be seen. WindowServer presents once a vertical blank, about where the HUBP takes a new address: of its 60 frames a
		// second 5 to 11 were replaced unseen, and the one before them shown twice (2026-11-30). It waits for the next blank in
		// its buffer (the host's tick comes back here); a frame after it goes into the same buffer.
		if (gCompute->rtScanoutShown(sm.hubp, requested, inUse) && requested != inUse)
			continue;

		gCompute->rtScanoutFlip(sm.hubp, sm.mc[sm.queued - 1]);
		sm.queued = 0;
	}
}

// The HUBP back on surface `mc` (the head's own) before the CPU writes that or our buffers go: waited for until it reads it.
void RDNA4PvHost::scanoutHome(ScanoutMap &sm, uint64_t mc)
{
	uint64_t requested = 0, inUse = 0;

	if (!sm.flips)
		return;

	if (sm.queued) {
		waitDraws();
		waitCopy(sm);
		sm.queued = 0;
	}

	gCompute->rtScanoutFlip(sm.hubp, mc);

	for (uint32_t i = 0; i < 100 && gCompute->rtScanoutShown(sm.hubp, requested, inUse) && inUse != mc; i++)   // a frame at most
		IOSleep(1);
}

// Flipping stopped while a frame goes by the CPU into the head's own surface: the HUBP reads that again, the mapping and the two buffers
// stay for the next frame on the card. Giving them up here set them up anew for every frame when the two paths alternated (511 times in
// a boot on Tahoe, each with two scanout-sized buffers filled).
void RDNA4PvHost::pauseFlips(ScanoutMap &sm)
{
	PvScanout::Head h;
	uint8_t hubp = 0;
	uint64_t mc = 0;
	const uint32_t port = static_cast<uint32_t>(&sm - mScanout);

	// where the head is now, if it moved: the HUBP the display code set up reads that
	scanoutHome(sm, PvScanout::head(port, h) && gCompute->rtScanoutHubp(h.phys, hubp, mc) ? mc : sm.mc[0]);
	sm.flips = false;
	sm.paused = true;
}

// A port's scanout given up (the head moved): what the HUBP reads is the head's own surface again.
void RDNA4PvHost::dropScanout(ScanoutMap &sm)
{
	PvScanout::Head h;
	uint8_t hubp = 0;
	uint64_t mc = 0;
	const uint32_t port = static_cast<uint32_t>(&sm - mScanout);

	// where the head is now, if it moved: the HUBP the display code set up reads that
	scanoutHome(sm, PvScanout::head(port, h) && gCompute->rtScanoutHubp(h.phys, hubp, mc) ? mc : sm.mc[0]);

	if (sm.handle || sm.back[0] || sm.back[1])
		waitDraws();

	const uint64_t handles[] = {sm.handle, sm.back[0], sm.back[1]};

	for (uint64_t handle : handles)
		if (handle)
			gCompute->rtFree(this, handle);

	// A new physical head or mode starts a new timing epoch. Do not carry a learned refresh period,
	// pending VBL deadline, or frame-gap history across a modeset / scanout remap.
	if (port < 8) {
		mPortVblNs[port] = 0;
		mPortPeriodNs[port] = 0;
		mPortLastLine[port] = mPortLineCount[port] = 0;
		mPortLastWrapNs[port] = 0;
		mPortSawWrap[port] = false;
		mPortTiming[port] = {};
	}

	sm = {};
}

// GetDeviceInfo (FIFO 0x3a): the record 0x2d names the 4 KiB buffer the host fills; the layout and the values are docs/m0-pvgpu.md "The GetDeviceInfo reply".
void RDNA4PvHost::answerDeviceInfo(const pvstream::FifoCommand &c, const uint8_t *cmd) {
	const uint8_t *pl = cmd + c.payloadOffset;
	const uint32_t plen = c.length - c.payloadOffset;
	uint32_t rec[3] = {};
	if (plen >= sizeof(rec))
		memcpy(rec, pl, sizeof(rec));
	const bool known = rec[0] == pvstream::kDeviceInfoRecord || rec[0] == pvstream::kDeviceInfoRecordSequoia;
	if (plen < sizeof(rec) || !known) {
		pvlog("host: GetDeviceInfo without a 0x2d or 0x2a record (%u payload bytes, first word 0x%x): not answered", plen, rec[0]);
		return;
	}
	const uint32_t bytes = rec[1] * 8, page = rec[2];
	if (bytes < 8 || bytes > 0x10000 || !page) {
		pvlog("host: GetDeviceInfo reply buffer refused: page 0x%x, %u bytes", page, bytes);
		return;
	}
	IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(page) << 12, bytes, kIODirectionInOut);
	IOMemoryMap *map = desc ? desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
	if (!map) {
		pvlog("host: cannot map the GetDeviceInfo reply buffer (page 0x%x, %u bytes)", page, bytes);
		OSSafeReleaseNULL(desc);
		return;
	}
	const size_t pairs = pvstream::buildDeviceInfoReply(reinterpret_cast<uint8_t *>(map->getVirtualAddress()), bytes, gGpuCoreCount);
	__sync_synchronize();
	map->release();
	desc->release();
	mReplies++;
	pvlog("host: GetDeviceInfo answered: reply buffer page 0x%x (%u bytes, %u pair slots), %u pairs written, GpuCoreCount %u", page, bytes, bytes / 8,
	      static_cast<unsigned>(pairs), gGpuCoreCount);
}

// DisplaySetupSharedState (FIFO 0x01, AppleParavirtDisplayPipe::setupSharedState): {u32 port, u32 page}. After its wait the driver asserts that the host wrote the
// pipe's port number into the shared state page as a u16 at +0x12 (a mismatch panics the guest kernel: "fSharedState->port == fPort") and copies the u32 at +0x1c
// into the pipe (0 = SubmitTransaction is FIFO 0x06). The page stays mapped: it is where the host's display events go (docs/m1-stream.md s.1b). With the
// online event on, the host also fills the display's info and sets the *online* pending bit: process_online runs when the guest enables the pipe (enable()
// signals its own pending bits) or when the interrupt arrives afterwards.
void RDNA4PvHost::answerDisplaySharedState(const pvstream::FifoCommand &c, const uint8_t *cmd, uint32_t channel) {
	const uint8_t *pl = cmd + c.payloadOffset;
	if (c.length - c.payloadOffset < 8)
		return;
	uint32_t port, page;
	memcpy(&port, pl, 4);
	memcpy(&page, pl + 4, 4);
	if (!page || port >= pvstream::disp::kMaxPorts) {
		pvlog("host: DisplaySetupSharedState refused: port %u, page 0x%x (ports 0..%u)", port, page, pvstream::disp::kMaxPorts - 1);
		return;
	}
	Pipe &p = mPipe[port];
	if (p.live) {
		OSSafeReleaseNULL(p.map);
		OSSafeReleaseNULL(p.desc);
		p = Pipe();
	}
	p.desc = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(page) << 12, 0x1000, kIODirectionInOut);
	p.map = p.desc ? p.desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
	if (!p.map) {
		pvlog("host: cannot map the display shared state page 0x%x", page);
		OSSafeReleaseNULL(p.desc);
		p = Pipe();
		return;
	}
	uint8_t *va = reinterpret_cast<uint8_t *>(p.map->getVirtualAddress());
	p.page = page;
	p.channel = channel;
	if (mDisp & kDispOnline) {
		pvstream::disp::Info info = mDispInfo;
		uint32_t width, height;

		info.id = port + 1;

		// a name of its own for each port: with two the same EDID, CoreDisplay took one display's saved mode for the other (mode 0x0 set on
		// the 4K head, "Failed to obtain mode info") and mirrored and scaled them in ways the windows did not follow
		snprintf(info.name, sizeof(info.name), "AMD RDNA4 PV%u", port + 1);
		if (PvScanout::enabled() && PvScanout::mode(port, width, height) && width <= 0xffff && height <= 0xffff) {
			info.width = info.modes[0].width = static_cast<uint16_t>(width);
			info.height = info.modes[0].height = static_cast<uint16_t>(height);
		}

		// the modes of the monitor its head can run, the one it is lit in first: macOS presents in the one chosen (presentOnCard)
		PvScanout::Mode modes[pvstream::disp::kMaxModes];
		const uint32_t count = PvScanout::enabled() ? PvScanout::modes(port, modes, pvstream::disp::kMaxModes) : 0;

		for (uint32_t i = 0; i < count; i++)
			info.modes[i] = { static_cast<uint16_t>(modes[i].width), static_cast<uint16_t>(modes[i].height),
			                  static_cast<uint32_t>(static_cast<uint64_t>(modes[i].milliHz) * 65536 / 1000) };

		if (count) {
			info.modeCount = count;
			info.width = info.modes[0].width;
			info.height = info.modes[0].height;
		}

		// IOPresentment takes only a plane with gamma, which the guest announces when transactions carry the table (FIFO 0x07)
		if (PvScanout::enabled())
			info.txnProtocol = 1;

		// A hardware cursor where the head has one (PvScanout::cursorReady: port 0 with rdna4-cursor=1): WindowServer then leaves the
		// pointer out of the frames, sends its image (FIFO 0x04) and keeps its position in the page, and the head's cursor plane shows it.
		// Elsewhere none: with one announced and no plane, the pointer was invisible; without, WindowServer draws it into each frame, and
		// redraws only the rectangle around it as it moves (its edges showed over Tahoe's glass, which follows the pointer, 2026-11-18).
		if (PvScanout::enabled())
			info.cursorWidth = info.cursorHeight = PvScanout::cursorReady(port) || PvScanout::cursorReady(0) ? kPvCursorAnnounced : 0;   // all or none:
			// WindowServer takes a hardware cursor only when every display has one, and an extra head may not be lit yet when its page is
		pvstream::disp::fillInfo(va, port, info);
		__sync_synchronize();
		__atomic_fetch_or(reinterpret_cast<uint32_t *>(va + pvstream::disp::kPending), pvstream::disp::kEventOnline, __ATOMIC_SEQ_CST);
		mOnlineEvents++;
		pvlog("host: display shared state page 0x%x: port %u written at +0x12; display info filled (%ux%u, %u mode(s), name \"%s\", transactions via FIFO 0x%02x), "
		      "online event pending (+0x100 bit 2)",
		      page, port, info.width, info.height, info.modeCount, info.name, info.txnProtocol ? 0x07 : 0x06);
	} else {
		const uint16_t port16 = static_cast<uint16_t>(port);
		const uint32_t zero = 0;
		memcpy(va + pvstream::disp::kPort, &port16, 2);
		memcpy(va + pvstream::disp::kTxnProtocol, &zero, 4);
		__sync_synchronize();
		pvlog("host: display shared state page 0x%x: port %u written at +0x12", page, port);
	}
	p.live = true;
	p.lastEnabled = *reinterpret_cast<volatile uint32_t *>(va + pvstream::disp::kEnabled);
	memcpy(&p.cursorPos, va + pvstream::disp::kCursorPos, 4);      // what the guest left there is the baseline for the change log
	p.cursorVisible = va[pvstream::disp::kCursorVisible];
}

// DisplayProcessOnline (FIFO 0x02): the guest ran process_online (connectionChange done) and acknowledges with {port, shared+0x200}.
void RDNA4PvHost::answerDisplayOnline(const pvstream::FifoCommand &c, const uint8_t *cmd) {
	const uint8_t *pl = cmd + c.payloadOffset;
	if (c.length - c.payloadOffset < 8)
		return;
	uint32_t port, cookie;
	memcpy(&port, pl, 4);
	memcpy(&cookie, pl + 4, 4);
	mOnlineAcks++;
	pvlog("host: display pipe %u acknowledged the online event (cookie 0x%x, %s)", port, cookie, cookie == mDispInfo.cookie ? "as filled" : "NOT the filled value");
}

// FIFO 0x04 DisplayUpdateCursorGlyph (AppleParavirtDisplayPipe::updateCursorGlyph's block, Tahoe 26.6.2), 0x2c bytes: {u32 port, u32 task,
// u64 the glyph's address in the task's space, u64 [INFER: its size], u64 bytes per row, u16 width, height, hot spot x, y, u32 status}: rows
// of straight ARGB8888 as AppleParavirtFramebuffer::processCursorImage made them, at most the cursor size the page announced.
void RDNA4PvHost::updateCursorGlyph(const pvstream::FifoCommand &c, const uint8_t *cmd) {
	const uint8_t *pl = cmd + c.payloadOffset;
	static uint32_t pixels[kPvCursorAnnounced * kPvCursorAnnounced];   // ponytail: one host, its work loop only
	static uint32_t lines;
	uint32_t port, task;
	uint64_t va, size, bpr;
	uint16_t w, h, hotX, hotY;

	if (c.length - c.payloadOffset < 0x2c)
		return;
	memcpy(&port, pl, 4);
	memcpy(&task, pl + 4, 4);
	memcpy(&va, pl + 8, 8);
	memcpy(&size, pl + 0x10, 8);
	memcpy(&bpr, pl + 0x18, 8);
	memcpy(&w, pl + 0x20, 2);
	memcpy(&h, pl + 0x22, 2);
	memcpy(&hotX, pl + 0x24, 2);
	memcpy(&hotY, pl + 0x26, 2);

	bool ok = port < pvstream::disp::kMaxPorts && PvScanout::cursorReady(port) && w && h && w <= kPvCursorAnnounced && h <= kPvCursorAnnounced &&
	          bpr >= w * 4u && bpr < (1u << 16);

	for (uint32_t y = 0; ok && y < h; y++)
		ok = readGuest(task, va + y * bpr, reinterpret_cast<uint8_t *>(pixels + y * kPvCursorAnnounced), w * 4u);

	ok = ok && PvScanout::cursorArgb(port, pixels, w, h, kPvCursorAnnounced, hotX, hotY);

	if (ok)
		mPipe[port].cursorPos = ~1u;   // its position again with the new hot spot (pollDisplay)

	if (lines++ < 8 || !ok)
		pvstat("host: display pipe %u cursor glyph: task %u, 0x%llx (0x%llx), %llu bytes a row, %ux%u, hot spot %u,%u: %s",
		       port, task, static_cast<unsigned long long>(va), static_cast<unsigned long long>(size), static_cast<unsigned long long>(bpr), w, h, hotX,
		       hotY, ok ? "on the head's cursor plane" : "NOT shown (larger than the plane's 64x64?)");
}

void RDNA4PvHost::dropPipes() {
	for (Pipe &p : mPipe) {
		OSSafeReleaseNULL(p.map);
		OSSafeReleaseNULL(p.desc);
		p = Pipe();
	}
	if (volatile uint32_t *c = mNub->ctrl())
		c[kRegIntrStatusDisp / 4] &= ~mDispBits;
	mDispBits = 0;
}

// The shared-state page is guest memory the host only borrows: the guest frees it when the pipe goes (teardownSharedState sends nothing), after which the
// physical page can be anything, and the host writes into it every frame. So before every host write the page must still look like the pipe's: the u16 at +0x12
// is the port the host wrote there, and the enabled mask holds only the three event bits the driver ever stores (0xc, 0, 1, 0xd). If not, the pipe is let go and
// never written again. (The check cannot close the race between it and the write; it closes the long window after a teardown.)
bool RDNA4PvHost::pipeStillOurs(uint32_t port) {
	const Pipe &p = mPipe[port];
	if (!p.live || !p.map)
		return false;
	const uint8_t *va = reinterpret_cast<const uint8_t *>(p.map->getVirtualAddress());
	uint16_t seen;
	memcpy(&seen, va + pvstream::disp::kPort, 2);
	const uint32_t enabled = *reinterpret_cast<const volatile uint32_t *>(va + pvstream::disp::kEnabled);
	const uint32_t known = pvstream::disp::kEventVbl | pvstream::disp::kEventOnline | pvstream::disp::kEventOffline;
	if (seen == port && !(enabled & ~known))
		return true;
	pvlog("host: display pipe %u: shared state page 0x%x is no longer ours (port field %u, enabled mask 0x%x): unmapped, no more writes to it", port, p.page, seen, enabled);
	return false;
}

void RDNA4PvHost::dropPipe(uint32_t port, const char *why) {
	Pipe &p = mPipe[port];
	if (!p.live && !p.map)
		return;
	if (why)
		pvlog("host: display pipe %u dropped: %s", port, why);
	OSSafeReleaseNULL(p.map);
	OSSafeReleaseNULL(p.desc);
	p = Pipe();
	if (volatile uint32_t *c = mNub->ctrl())
		c[kRegIntrStatusDisp / 4] &= ~(1u << port);
	mDispBits &= ~(1u << port);
}

// Each tick, for every live pipe: log what the guest enabled and what the cursor does, add a VBL event when a frame is due and the guest enabled VBL, and keep
// INTR_STATUS_DISP bit `port` asserted for as long as an enabled event is pending (the guest's signalDisplay takes the pending bits atomically, which is what
// drops it again). Level-triggered on purpose: the handler reads the register when its work-loop thread gets to it, which can be later than our next tick, and a
// missed *online* event would stall the display for good (a missed stamp costs a timed wait, a missed VBL costs a frame). The interrupt itself is re-raised when
// a bit is new and otherwise at most every 10 ms.
// The time the host spent on draws (staging, the card, copying back), logged every 5 s while there are any: how much of WindowServer's
// frame the host takes.
void RDNA4PvHost::noteDraw(uint64_t ns) {
	const uint64_t now = nowNs();

	if (!mDrawStatSince)
		mDrawStatSince = now;
	mDrawStatCount++;
	mDrawStatNs += ns;
	mDrawStatMaxNs = ns > mDrawStatMaxNs ? ns : mDrawStatMaxNs;
	if (now - mDrawStatSince < 5000000000ull)
		return;

	// two lines: one is cut off at the log's line length
	pvstat("host: render: %u draws, %u frames in the last %llu ms took %llu ms (the longest %llu ms): textures %llu, target in %llu, card %llu, "
	      "out %llu, pipeline %llu, target and buffers %llu ms; %u waits, %u shader pairs in, %u translations", mDrawStatCount, mPresents,
	      (now - mDrawStatSince) / 1000000, mDrawStatNs / 1000000, mDrawStatMaxNs / 1000000, mPhaseNs[0] / 1000000, mPhaseNs[1] / 1000000,
	      mPhaseNs[2] / 1000000, mPhaseNs[3] / 1000000, mPhaseNs[4] / 1000000, mPhaseNs[5] / 1000000, mWaits, mCodeIns, mTranslations);
	if (mSubmitCalls)
		pvstat("host: render:   GPU submits %llu, slow (>=2 ms) %llu, average %llu us, max %llu us, busy retries %llu (max %u), not-ready requested %llu ms (max %u ms)",
		       mSubmitCalls, mSubmitSlow, mSubmitNs / mSubmitCalls / 1000, mSubmitMaxNs / 1000, mSubmitBusyRetries,
		       mSubmitBusyMaxRetries, mSubmitNotReadyMs, mSubmitNotReadyMaxMs);
	if (mSubmitCalls) {
		pvstat("host: render:   submit wait actual: busy %llu ms (max %llu us), ring-not-ready %llu ms (max %llu us)",
		       mSubmitBusyWaitNs / 1000000, mSubmitBusyWaitMaxNs / 1000,
		       mSubmitNotReadyWaitNs / 1000000, mSubmitNotReadyWaitMaxNs / 1000);
	}
	if (mSubmitRuntimeCalls)
		pvstat("host: render:   runtime submit calls %llu, average %llu us, max %llu us, >=250 us %llu, >=1 ms %llu",
		       mSubmitRuntimeCalls, mSubmitRuntimeNs / mSubmitRuntimeCalls / 1000, mSubmitRuntimeMaxNs / 1000,
		       mSubmitRuntimeOver250us, mSubmitRuntimeOver1ms);
	if (mFenceWaitCalls)
		pvstat("host: render:   fence waits %llu, average %llu us, max %llu us, failures %llu (batch %llu ms, oldest %llu ms)",
		       mFenceWaitCalls, mFenceWaitNs / mFenceWaitCalls / 1000, mFenceWaitMaxNs / 1000, mFenceWaitFailures,
		       mFenceBatchWaitNs / 1000000, mFenceOldestWaitNs / 1000000);
	if (mPresentCardCalls)
		pvstat("host: present:   card path %llu calls, average %llu us, max %llu us",
		       mPresentCardCalls, mPresentCardNs / mPresentCardCalls / 1000, mPresentCardMaxNs / 1000);
	if (mPresentFallbackCalls)
		pvstat("host: present:   CPU fallback %llu calls, average %llu us, max %llu us",
		       mPresentFallbackCalls, mPresentFallbackNs / mPresentFallbackCalls / 1000, mPresentFallbackMaxNs / 1000);
	if (mPresentFenceWaitCalls)
		pvstat("host: present:   previous-frame fence waits %llu, average %llu us, max %llu us",
		       mPresentFenceWaitCalls, mPresentFenceWaitNs / mPresentFenceWaitCalls / 1000, mPresentFenceWaitMaxNs / 1000);
	if (mPresentCapacityCalls)
		pvstat("host: present:   in-flight capacity checks %llu, average %llu us, max %llu us",
		       mPresentCapacityCalls, mPresentCapacityNs / mPresentCapacityCalls / 1000, mPresentCapacityMaxNs / 1000);
	if (mSubmitBusyExhausted || mSubmitNotReadyExhausted || mSubmitFailed)
		pvstat("host: render:   GPU submit failures: busy timeout %u, ring not-ready timeout %u, other errors %u",
		       mSubmitBusyExhausted, mSubmitNotReadyExhausted, mSubmitFailed);
	if (mTickCalls) {
		pvstat("host: render:   host ticks %llu, average %llu us, max %llu us, >=250 us %llu, >=1 ms %llu",
		       mTickCalls, mTickNs / mTickCalls / 1000, mTickMaxNs / 1000, mTickOver250us, mTickOver1ms);
		pvstat("host: render:   tick phases avg/max us: IRQ %llu/%llu, FIFO %llu/%llu, pipelines %llu/%llu, submit %llu/%llu, display %llu/%llu, finish %llu/%llu",
		       mTickPhaseNs[0] / mTickCalls / 1000, mTickPhaseMaxNs[0] / 1000, mTickPhaseNs[1] / mTickCalls / 1000, mTickPhaseMaxNs[1] / 1000,
		       mTickPhaseNs[2] / mTickCalls / 1000, mTickPhaseMaxNs[2] / 1000, mTickPhaseNs[3] / mTickCalls / 1000, mTickPhaseMaxNs[3] / 1000,
		       mTickPhaseNs[4] / mTickCalls / 1000, mTickPhaseMaxNs[4] / 1000, mTickPhaseNs[5] / mTickCalls / 1000, mTickPhaseMaxNs[5] / 1000);
		pvstat("host: render:   tick detail avg/max us: registers %llu/%llu, root map %llu/%llu, FIFO %llu/%llu",
		       mTickSubphaseNs[0] / mTickCalls / 1000, mTickSubphaseMaxNs[0] / 1000,
		       mTickSubphaseNs[1] / mTickCalls / 1000, mTickSubphaseMaxNs[1] / 1000,
		       mTickSubphaseNs[2] / mTickCalls / 1000, mTickSubphaseMaxNs[2] / 1000);
		pvstat("host: render:   tick detail avg/max us: channels %llu/%llu, batch flush %llu/%llu",
		       mTickSubphaseNs[3] / mTickCalls / 1000, mTickSubphaseMaxNs[3] / 1000,
		       mTickSubphaseNs[4] / mTickCalls / 1000, mTickSubphaseMaxNs[4] / 1000);
		pvstat("host: render:   tick detail avg/max us: flip completion %llu/%llu, display polling %llu/%llu",
		       mTickSubphaseNs[5] / mTickCalls / 1000, mTickSubphaseMaxNs[5] / 1000,
		       mTickSubphaseNs[6] / mTickCalls / 1000, mTickSubphaseMaxNs[6] / 1000);
	}
	if (mTickGapCalls)
		pvstat("host: render:   tick start gaps %llu, average %llu us, max %llu us, >=500 us %llu, >=1 ms %llu, >=2 ms %llu",
		       mTickGapCalls, mTickGapNs / mTickGapCalls / 1000, mTickGapMaxNs / 1000, mTickGapOver500us, mTickGapOver1ms, mTickGapOver2ms);
	if (mTickLateCalls)
		pvstat("host: render:   timer scheduling lateness avg/max %llu/%llu us, >=250 us %llu, >=1 ms %llu, >=2 ms %llu",
		       mTickLateNs / mTickLateCalls / 1000, mTickLateMaxNs / 1000, mTickLateOver250us, mTickLateOver1ms, mTickLateOver2ms);
	pvstat("host: render:   %u textures in place, %u copied, mapping %llu ms (%u new, %llu pages), rows %llu ms (%llu KiB, %u copies reused); "
	      "shadows: %u made, %u freed, %llu MiB; stale %u dropped, %u old, %u locked, %u rewritten", mInPlace, mCopied, mMapNs / 1000000, mMapMisses, mMapPages, mCopyNs / 1000000, mCopiedBytes >> 10,
	      mCopiesReused, mShadowsMade, mShadowsFreed, mShadowBytes >> 20, mStale[0], mStale[1], mStale[2], mStale[3]);

	if (mNotRun)
		pvstat("host: render:   %u draws not run, the first with \"%s\": %s", mNotRun, mNotRunName, mNotRunWhy);

	if (mBlockingTranslations)   // since the boot: each held every channel, the display's too (Apple's 300 ms)
		pvstat("host: render:   %u translations waited for inside a command buffer, the display channels not served", mBlockingTranslations);

	// where the waits for the card came from (pvgpu.cpp lines), the most first
	char sites[160] = "";
	for (uint32_t k = 0, at = 0; k < 6 && at < sizeof(sites) - 16; k++) {
		WaitSite *top = nullptr;

		for (WaitSite &w : mWaitSites)
			top = w.count && (!top || w.count > top->count) ? &w : top;

		if (!top)
			break;

		at += snprintf(sites + at, sizeof(sites) - at, " %u@%u", top->count, top->line);
		top->count = 0;
	}
	if (sites[0])
		pvstat("host: render:   waits:%s", sites);
	memset(mWaitSites, 0, sizeof(mWaitSites));

	char ports[320] = "", gaps[200] = "";
	for (uint32_t p = 0, at = 0, gat = 0; p < 8 && at < sizeof(ports) - 64 && gat < sizeof(gaps) - 64; p++) {
		const PortTiming &t = mPortTiming[p];

		if (!t.frames)
			continue;

		at += snprintf(ports + at, sizeof(ports) - at, " port %u: %u (%u shown, %u missed, %u underflows, VBL to present %llu us, most %llu us);",
		               p, t.frames, t.shown, t.missed, t.underflows, t.vblNs / t.frames / 1000, t.vblMaxNs / 1000);
		gat += snprintf(gaps + gat, sizeof(gaps) - gat, " port %u: %u/%u/%u/%u;", p, t.gaps[0], t.gaps[1], t.gaps[2], t.gaps[3]);
	}
	if (ports[0] || mLateDone)
		pvstat("host: render:   frames:%s stamps behind draws %u, waited %llu us, most %llu us", ports, mLateDone,
		       mLateDone ? mLateNs / mLateDone / 1000 : 0, mLateMaxNs / 1000);
	if (gaps[0])
		pvstat("host: render:   frames after 1, 2, 3 and 4 to 8 VBLs:%s", gaps);
	for (uint32_t p = 0; p < 8; p++)
		if (mPortTiming[p].frames) {
			const uint32_t *v = mPortTiming[p].vblHist;
			pvstat("host: render:   port %u: VBL to present under 4, 8, 12, 16 ms and more: %u/%u/%u/%u/%u (the VBL %u us after the vblank)", p, v[0], v[1],
			       v[2], v[3], v[4], gVblDelayUs);
		}
	if (mVbls)
		pvstat("host: render:   VBL events: %u, %llu us late on average, %u by 2 ms or more, the latest %llu us", mVbls,
		       mVblLateNs / mVbls / 1000, mVblsLate, mVblLateMaxNs / 1000);
	mVbls = mVblsLate = 0;
	mVblLateNs = mVblLateMaxNs = 0;

	uint64_t clocks = 0, active = 0;

	if (gCompute->rtGfxClocks(clocks, active) && mClocksAt) {
		const uint64_t us = (now - mClocksAt) / 1000;

		pvstat("host: render:   card: %llu MHz on average (clocks not gated), %llu %% of them busy", us ? clocks / us : 0,
		       clocks ? active * 100 / clocks : 0);
	}

	mClocksAt = now;

	pvstat("host: render:   targets: surfaces on the card %u (%llu MiB), in memory %u (%llu MiB); textures shared %u (%llu MiB), managed %u (%llu MiB), "
	       "private %u (%llu MiB)", mTargetDraws[0], mTargetBytes[0] >> 20, mTargetDraws[1], mTargetBytes[1] >> 20, mTargetDraws[2], mTargetBytes[2] >> 20,
	       mTargetDraws[3], mTargetBytes[3] >> 20, mTargetDraws[4], mTargetBytes[4] >> 20);
	memset(mTargetDraws, 0, sizeof(mTargetDraws));
	pvstat("host: render:   draws into targets held %u, in place %u, staged %u, multisampled %u; holds refused %u", mHowDrawn[0], mHowDrawn[1],
	       mHowDrawn[2], mHowDrawn[3], mHoldFailed);
	memset(mHowDrawn, 0, sizeof(mHowDrawn));
	mHoldFailed = 0;

	for (uint32_t k = 0; k < 4; k++) {
		CopiedTop *top = nullptr;

		for (CopiedTop &t : mCopiedTop)
			top = t.bytes && (!top || t.bytes > top->bytes) ? &t : top;

		if (!top)
			break;

		pvstat("host: render:   copied most: %s of task %u, %ux%u, %u bytes a row: %u times, %llu MiB", top->surface ? "a surface" : "a texture", top->task,
		       top->width, top->height, top->rowBytes, top->times, top->bytes >> 20);
		top->bytes = 0;
	}
	memset(mCopiedTop, 0, sizeof(mCopiedTop));
	memset(mTargetBytes, 0, sizeof(mTargetBytes));

	addTimes();

	char times[200] = "";
	for (uint32_t k = 0, at = 0; k < 8 && at < sizeof(times) - 48; k++) {
		GpuTime *top = nullptr;

		for (GpuTime &g : mGpuTimes)
			top = g.ticks && (!top || g.ticks > top->ticks) ? &g : top;

		if (!top)
			break;

		at += snprintf(times + at, sizeof(times) - at, " %s %u: %llu ms;", top->name, top->count, top->ticks / 100000);
		top->ticks = 0;
	}
	if (times[0])
		pvstat("host: render:   on the card:%s clears %llu MiB", times, mClearBytes >> 20);
	mClearBytes = 0;
	memset(mGpuTimes, 0, sizeof(mGpuTimes));

	uint32_t kept = 0;
	for (const CardSurface &c : mCardSurface)
		kept += c.handle != 0;
	pvstat("host: render:   surfaces on the card: %u, %u loaded into it, %u written back; shadows filled and written back by the card: %u, %u", kept,
	       mCardLoads, mCardBacks, mCardFills, mCardFlushes);
	mCardLoads = mCardBacks = mCardFills = mCardFlushes = 0;

	for (PortTiming &t : mPortTiming)
		t = { t.last, 0, 0, 0, 0, {}, 0, 0, t.vblAt, t.inUse };
	mLateNs = mLateMaxNs = 0;
	mLateDone = 0;

	mNotRun = 0;
	mTexLines = 0;
	mShadowsMade = mShadowsFreed = 0;
	mStagedLines = 0;
	memset(mStale, 0, sizeof(mStale));
	mInPlace = mCopied = 0;
	mWaits = mCodeIns = mTranslations = mPresents = 0;
	mMapNs = 0;
	mMapMisses = 0;
	mMapPages = mCopiedBytes = mCopyNs = 0;
	mCopiesReused = 0;
	memset(mPhaseNs, 0, sizeof(mPhaseNs));
	mDrawStatSince = now;
	mDrawStatCount = 0;
	mDrawStatNs = 0;
	mDrawStatMaxNs = 0;
	mSubmitNs = mSubmitMaxNs = mSubmitCalls = mSubmitSlow = 0;
	mSubmitBusyRetries = mSubmitNotReadyMs = 0;
	mSubmitBusyWaitNs = mSubmitNotReadyWaitNs = 0;
	mSubmitBusyWaitMaxNs = mSubmitNotReadyWaitMaxNs = 0;
	mSubmitRuntimeNs = mSubmitRuntimeMaxNs = mSubmitRuntimeCalls = 0;
	mSubmitRuntimeOver250us = mSubmitRuntimeOver1ms = 0;
	mFenceWaitNs = mFenceWaitMaxNs = mFenceWaitCalls = mFenceWaitFailures = 0;
	mFenceBatchWaitNs = mFenceOldestWaitNs = 0;
	mPresentCardNs = mPresentCardMaxNs = mPresentCardCalls = 0;
	mPresentFallbackNs = mPresentFallbackMaxNs = mPresentFallbackCalls = 0;
	mPresentFenceWaitNs = mPresentFenceWaitMaxNs = mPresentFenceWaitCalls = 0;
	mPresentCapacityNs = mPresentCapacityMaxNs = mPresentCapacityCalls = 0;
	mSubmitBusyMaxRetries = mSubmitNotReadyMaxMs = 0;
	mSubmitBusyExhausted = mSubmitNotReadyExhausted = mSubmitFailed = 0;
	mTickNs = mTickMaxNs = mTickCalls = mTickOver250us = mTickOver1ms = 0;
	memset(mTickPhaseNs, 0, sizeof(mTickPhaseNs));
	memset(mTickPhaseMaxNs, 0, sizeof(mTickPhaseMaxNs));
	memset(mTickSubphaseNs, 0, sizeof(mTickSubphaseNs));
	memset(mTickSubphaseMaxNs, 0, sizeof(mTickSubphaseMaxNs));
	mTickGapNs = mTickGapMaxNs = mTickGapCalls = 0;
	mTickGapOver500us = mTickGapOver1ms = mTickGapOver2ms = 0;
	mTickLateNs = mTickLateMaxNs = mTickLateCalls = 0;
	mTickLateOver250us = mTickLateOver1ms = mTickLateOver2ms = 0;
}

void RDNA4PvHost::pollDisplay() {
	if (!mNub)   // the display host (startDisplay): no guest display to serve (its waits called this: panic, 2026-11-21)
		return;
	volatile uint32_t *c = mNub->ctrl();
	if (!c)
		return;
	{   // the cursor kick (hardware-cursor mode): informational only, the shared-state fields below carry the data
		const uint32_t kick = c[kRegCursorKick / 4];
		if (kick != mKickPrev) {
			pvlog("host: ctrl+0x%03x (cursor kick) 0x%08x -> 0x%08x", kRegCursorKick, mKickPrev, kick);
			mKickPrev = kick;
		}
	}
	const uint64_t now = nowNs();
	bool frame = false;
	if (mDisp & kDispVbl) {
		if (!mNextVblNs)
			mNextVblNs = now + kVblPeriodNs;
		if (now >= mNextVblNs) {
			const uint64_t late = now - mNextVblNs;

			frame = true;
			mVbls++;
			mVblLateNs += late < 4 * kVblPeriodNs ? late : 0;
			mVblLateMaxNs = late < 4 * kVblPeriodNs && late > mVblLateMaxNs ? late : mVblLateMaxNs;
			mVblsLate += late >= 2000000 && late < 4 * kVblPeriodNs;
			// the next frame is one period after the last due time; after a long stall start over instead of firing a burst
			mNextVblNs = now - mNextVblNs > 4 * kVblPeriodNs ? now + kVblPeriodNs : mNextVblNs + kVblPeriodNs;
		}
	}
	uint32_t want = 0;
	for (uint32_t port = 0; port < pvstream::disp::kMaxPorts; port++) {
		Pipe &p = mPipe[port];
		if (!p.live)
			continue;
		if (!pipeStillOurs(port)) {
			dropPipe(port, nullptr);
			continue;
		}
		uint8_t *va = reinterpret_cast<uint8_t *>(p.map->getVirtualAddress());
		uint32_t *pending = reinterpret_cast<uint32_t *>(va + pvstream::disp::kPending);
		const uint32_t enabled = *reinterpret_cast<volatile uint32_t *>(va + pvstream::disp::kEnabled);
		if (enabled != p.lastEnabled) {
			pvlog("host: display pipe %u: enabled mask 0x%x -> 0x%x%s", port, p.lastEnabled, enabled,
			      (enabled & pvstream::disp::kEventOnline) && !(p.lastEnabled & pvstream::disp::kEventOnline) ? " (enable())" : "");
			p.lastEnabled = enabled;
		}
		if (vblDue(port, now, frame) && (enabled & pvstream::disp::kEventVbl)) {
			__atomic_fetch_or(pending, pvstream::disp::kEventVbl, __ATOMIC_SEQ_CST);
			if (mVblFrames++ < 3 || mVblFrames % 600 == 0)
				pvlog("host: VBL event %u on display pipe %u (+0x100 bit 0)", mVblFrames, port);
		}
		if (__atomic_load_n(pending, __ATOMIC_SEQ_CST) & enabled)
			want |= 1u << port;
		// the cursor state the guest keeps in the page (hardware-cursor mode): log changes
		uint32_t pos;
		memcpy(&pos, va + pvstream::disp::kCursorPos, 4);
		const uint8_t visible = va[pvstream::disp::kCursorVisible];
		if ((pos != p.cursorPos || visible != p.cursorVisible) && p.cursorLines++ < 12)
			pvlog("host: display pipe %u cursor: position (%u, %u)%s, %s", port, pos & 0xffff, pos >> 16, pos == 0xffffffff ? " [unset]" : "", visible ? "visible" : "hidden");
		// onto the head's cursor plane (the page holds the hot spot's position)
		if ((pos != p.cursorPos || visible != p.cursorVisible) && pos != 0xffffffff && PvScanout::cursorReady(port))
			PvScanout::cursorMove(port, static_cast<int32_t>(pos & 0xffff), static_cast<int32_t>(pos >> 16), visible);
		// moving, then standing 250 ms or more, then moving again: logged (or the mouse was held still that long)
		if (pos != p.cursorPos && pos != 0xffffffff) {
			const uint64_t gap = p.cursorAt ? now - p.cursorAt : 0;
			if (gap >= 250000000 && p.cursorGap && p.cursorGap < 50000000)
				pvstat("host: display pipe %u cursor: stood %llu ms after moving (the last tick %llu ms before this one)", port, gap / 1000000,
				       mTickAt && now > mTickAt ? (now - mTickAt) / 1000000 : 0);
			p.cursorGap = gap;
			p.cursorAt = now;
		}
		p.cursorPos = pos;
		p.cursorVisible = visible;
	}
	mVblSoonest = mNextVblNs;
	for (const uint64_t due : mPortVblNs)
		mVblSoonest = due && (!mVblSoonest || due < mVblSoonest) ? due : mVblSoonest;

	const uint32_t fresh = want & ~mDispBits;
	if (want != mDispBits)
		c[kRegIntrStatusDisp / 4] = (c[kRegIntrStatusDisp / 4] & ~mDispBits) | want;
	mDispBits = want;
	if (want && (fresh || now - mLastDispIrqNs >= 10000000ull)) {
		mLastDispIrqNs = now;
		mNub->raiseInterrupt(0, true);   // with the line off as well, as the stamps (completeStamp)
	}
}

// Whether port `port`'s VBL event is due now: on the shared tick (`tick`), or for a port flipping its frames when its head's vblank
// starts. WindowServer composes the next frame then, which leaves it most of a period to be copied before the vblank after.
bool RDNA4PvHost::vblDue(uint32_t port, uint64_t now, bool tick)
{
	const ScanoutMap *sm = port < kScanoutPorts ? &mScanout[port] : nullptr;
	uint64_t *due = port < 8 ? &mPortVblNs[port] : nullptr;
	uint32_t line = 0, lines = 0, blankStart = 0;
	bool fire = tick;

	if (!due)
		return tick;

	/* Sample the physical scanline on every host tick, even while the next
	 * guest VBL event is not due. Estimating refresh only at predicted event
	 * deadlines aliases a 120 Hz head to 60 Hz when the initial 60 Hz deadline
	 * skips every other hardware blank. */
	const bool scanoutValid = sm && sm->flips && sm->otg < 8 &&
	                          gCompute->rtScanoutScan(sm->otg, line, lines, blankStart) &&
	                          lines && line < lines && blankStart < lines;
	if (scanoutValid) {
		if (mPortLineCount[port] != lines) {
			mPortLineCount[port] = lines;
			mPortLastLine[port] = line;
			mPortLastWrapNs[port] = 0;
			mPortSawWrap[port] = false;
			mPortPeriodNs[port] = 0;
		} else {
			if (line < mPortLastLine[port]) {
				if (mPortSawWrap[port]) {
					const uint64_t measured = now - mPortLastWrapNs[port];
					if (measured >= 1000000ull && measured <= 50000000ull)
						mPortPeriodNs[port] = mPortPeriodNs[port]
							? (3 * mPortPeriodNs[port] + measured) / 4 : measured;
				}
				mPortLastWrapNs[port] = now;
				mPortSawWrap[port] = true;
			}
			mPortLastLine[port] = line;
		}
	} else {
		mPortLineCount[port] = 0;
		mPortSawWrap[port] = false;
		mPortLastWrapNs[port] = 0;
	}

	if (scanoutValid && *due && now < *due)
		return false;

	if (!scanoutValid) {
		*due = 0;
	} else {
		// The paravirtual display's first estimate is 60 Hz, but the real head may be 75/120/144 Hz.
		// Once two hardware vblanks have been observed, use that head's measured period when converting
		// scan lines to time. A fixed 16.67 ms estimate makes high-refresh heads' wakeups drift badly.
		const uint64_t period = mPortPeriodNs[port] ? mPortPeriodNs[port] : kVblPeriodNs;
		const uint64_t toBlank = static_cast<uint64_t>((blankStart + lines - line) % lines) * period / lines;

		uint64_t requested = 0, inUse = 0;

		// an early wake-up (the tick runs every 250 us to 1 ms): the vblank is still to come. The event debug.rdna4_pvvbldelay us after the
		// vblank (at most half a period): WindowServer composes later, its frame waits less for the vblank after (but misses it when late).
		fire = *due && toBlank > period / 8;
		*due = now + toBlank + MIN(static_cast<uint64_t>(gVblDelayUs) * 1000, period / 2);

		if (fire && gCompute->rtScanoutShown(sm->hubp, requested, inUse) && inUse != mPortTiming[port].inUse) {
			mPortTiming[port].shown++;
			mPortTiming[port].inUse = inUse;
		}
	}

	if (fire) {
		PortTiming &timing = mPortTiming[port];
		/* Period estimation is updated from scanline wraps above, not from
		 * these event deadlines, which may be intentionally throttled. */
		timing.vblAt = now;
	}
	if (fire && !port)
		gVblAtNs = now;

	return fire;
}

// Completion of a command that asked for a stamp: the driver's event machine tests `*stampPtr[index] >= value` with stampPtr[index] = (FIFO buffer page)+4*index
// (IOAccelEventMachine2::getStampOffset); the root channel is index 0, a child channel's index is the `kind` of its state record. Then INTR_STATUS_GPU bit
// `index` and the MSI wake the waiter (signalStamps); without the interrupt the waiter finds the stamp after its next timed wake-up.
void RDNA4PvHost::completeStamp(uint32_t index, uint32_t value) {
	if (!mFifoMap || index >= 0x1000 / 4)
		return;
	volatile uint32_t *stamps = reinterpret_cast<volatile uint32_t *>(mFifoMap->getVirtualAddress());
	if (static_cast<int32_t>(value - stamps[index]) > 0)
		stamps[index] = value;
	__sync_synchronize();
	if (volatile uint32_t *c = mNub->ctrl()) {
		if (index < 32) {
			c[kRegIntrStatusGpu / 4] |= 1u << index;
			mIrqBits |= 1u << index;
		}
	}
	// Delivered with the line off too: IOAccelEventMachine2::waitForStamp has it on only while a thread waits synchronously for a stamp
	// (on at entry, off again at exit), so a completed command buffer nobody waited for was noticed only when the driver next polled, and
	// Metal's completion handlers came 50-100 ms late. Its interrupt action reads the status and finishes the stamps that are reached.
	const bool delivered = mNub->raiseInterrupt(0, true);
	static uint32_t logged = 0;
	if (logged++ < 12 || !delivered)
		pvlog("host: stamp[%u] = %u written (FIFO page offset 0x%x), INTR_STATUS_GPU bit %u set, interrupt 0 %s", index, value, index * 4, index,
		      delivered ? "raised" : "pending (the line is disabled or has no handler yet)");
}

// ---- child channels ----
//
// The driver defines a channel in two steps (AppleParavirtVirtualChannel::init): it fills the channel's 20-byte state record in the ROOT page at
// +0x400 + (n - 1) * 20 = {u32 write, u32 read, u32 0, u16 kind (the stamp index), u16 0, u32 page-list page}, then sends FIFO command 0x30 {n}. The ring is the
// pages listed in the page-list page (one u32 page number per 4 KiB of ring, zero-terminated since the page was zeroed). Commands are appended to the ring
// with the root FIFO's framing; write/read are monotonic byte counters (position = counter % ring size); the guest rings ctrl+0x20 with the channel number
// only when the ring was empty, so the host polls every defined channel.

void RDNA4PvHost::mapRoot() {
	volatile uint32_t *c = mNub->ctrl();
	if (!c)
		return;
	const uint32_t pfn = c[kRegRootPage / 4];
	if (pfn == mRootPfn)
		return;
	dropChannels();
	OSSafeReleaseNULL(mRootMap);
	OSSafeReleaseNULL(mRootDesc);
	mRootPfn = 0;
	if (!pfn)
		return;
	mRootDesc = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(pfn) << 12, 0x1000, kIODirectionInOut);
	mRootMap = mRootDesc ? mRootDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
	if (!mRootMap) {
		static uint32_t fails = 0;
		if (fails++ < 4)
			pvlog("host: cannot map the root page 0x%x", pfn);
		OSSafeReleaseNULL(mRootDesc);
		return;
	}
	mRootPfn = pfn;
	pvlog("host: root page 0x%x mapped (channel state records at +0x%x)", pfn, kRecordOffset);
	for (uint32_t n = 1; n <= kMaxChannels; n++)
		if (mPendingDefine & (1u << n)) {
			mPendingDefine &= ~(1u << n);
			defineChannel(n);
		}
}

void RDNA4PvHost::dropChannels() {
	dropPipes();
	for (Channel &ch : mCh) {
		OSSafeReleaseNULL(ch.map);
		OSSafeReleaseNULL(ch.desc);
		ch = Channel();
	}
	mPendingDefine = 0;
}

void RDNA4PvHost::freeChannel(uint32_t n) {
	if (n < 1 || n > kMaxChannels || !mCh[n].live)
		return;
	OSSafeReleaseNULL(mCh[n].map);
	OSSafeReleaseNULL(mCh[n].desc);
	mCh[n] = Channel();
	pvlog("host: channel %u freed", n);
	for (uint32_t port = 0; port < pvstream::disp::kMaxPorts; port++)
		if (mPipe[port].live && mPipe[port].channel == n)
			dropPipe(port, "its channel was freed");
}

void RDNA4PvHost::defineChannel(uint32_t n) {
	if (n < 1 || n > kMaxChannels) {
		pvlog("host: DefineChannel %u refused (channels 1..%u are supported)", n, kMaxChannels);
		return;
	}
	if (!mRootMap) {
		mPendingDefine |= 1u << n;
		pvlog("host: DefineChannel %u before the root page was announced: kept for later", n);
		return;
	}
	freeChannel(n);
	const uint8_t *root = reinterpret_cast<const uint8_t *>(mRootMap->getVirtualAddress());
	const uint32_t off = kRecordOffset + (n - 1) * kRecordBytes;       // < 0x1000 for every n <= kMaxChannels
	uint32_t rec[kRecordBytes / 4];
	memcpy(rec, root + off, sizeof(rec));
	const uint32_t listPfn = rec[4];
	const uint32_t kind = rec[3] & 0xffff;
	if (!listPfn) {
		pvlog("host: channel %u: state record has no page list (record %08x %08x %08x %08x %08x)", n, rec[0], rec[1], rec[2], rec[3], rec[4]);
		return;
	}
	IOMemoryDescriptor *listDesc = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(listPfn) << 12, 0x1000, kIODirectionIn);
	IOMemoryMap *listMap = listDesc ? listDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
	if (!listMap) {
		pvlog("host: channel %u: cannot map the page list 0x%x", n, listPfn);
		OSSafeReleaseNULL(listDesc);
		return;
	}
	uint32_t pages = 0;
	const uint32_t *list = reinterpret_cast<const uint32_t *>(listMap->getVirtualAddress());
	while (pages < kMaxRingPages && pages < 0x1000 / 4 && list[pages])
		pages++;
	IOAddressRange *ranges = pages ? static_cast<IOAddressRange *>(IOMalloc(pages * sizeof(IOAddressRange))) : nullptr;
	if (ranges) {
		for (uint32_t i = 0; i < pages; i++) {
			ranges[i].address = static_cast<mach_vm_address_t>(list[i]) << 12;
			ranges[i].length = 0x1000;
		}
		mCh[n].desc = IOMemoryDescriptor::withAddressRanges(ranges, pages, kIODirectionInOut | kIOMemoryTypePhysical64, nullptr);
		IOFree(ranges, pages * sizeof(IOAddressRange));
	}
	listMap->release();
	listDesc->release();
	mCh[n].map = mCh[n].desc ? mCh[n].desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
	if (!mCh[n].map) {
		pvlog("host: channel %u: cannot map its ring (%u pages listed in page 0x%x)", n, pages, listPfn);
		OSSafeReleaseNULL(mCh[n].desc);
		mCh[n] = Channel();
		return;
	}
	mCh[n].live = true;
	mCh[n].kind = kind;
	mCh[n].ringBytes = pages * 0x1000;
	pvlog("host: channel %u defined: stamp index %u, ring of %u pages (%u bytes) from page list 0x%x, counters write %u read %u", n, kind, pages, pages * 0x1000, listPfn,
	      rec[0], rec[1]);
}

void RDNA4PvHost::serveDisplay() {
	if (mInDisplayPoll)
		return;
	mInDisplayPoll = true;
	dropIrqBits();
	completeLate();
	pollChannels(true);
	flushBatch();
	flipDone();
	pollDisplay();
	completeLate();
	mInDisplayPoll = false;
}

void RDNA4PvHost::pollChannels(bool displayOnly) {
	if (!mRootMap)
		return;
	uint8_t *root = reinterpret_cast<uint8_t *>(mRootMap->getVirtualAddress());
	for (uint32_t n = 1; n <= kMaxChannels; n++) {
		Channel &ch = mCh[n];
		if (!ch.live || (displayOnly && (!ch.display || n == mConsuming)))
			continue;
		volatile uint32_t *rec = reinterpret_cast<volatile uint32_t *>(root + kRecordOffset + (n - 1) * kRecordBytes);
		const uint32_t written = rec[0], read = rec[1];
		if (written == read)
			continue;
		const uint32_t pending = written - read;
		if (pending > ch.ringBytes) {
			pvlog("host: channel %u claims %u bytes pending in a %u byte ring (read %u, written %u): resynchronising", n, pending, ch.ringBytes, read, written);
			rec[1] = written;
			continue;
		}
		char tag[12];
		snprintf(tag, sizeof(tag), "ch%u", n);
		mChannelPolls++;
		const uint32_t outer = mConsuming;
		mConsuming = n;
		// the guest compares the read counter with the write counter to see that the ring is empty and how much room is left
		rec[1] = read + consume(CmdSource { tag, reinterpret_cast<const uint8_t *>(ch.map->getVirtualAddress()), ch.ringBytes, ch.kind, n }, read, pending);
		mConsuming = outer;
	}
}

// ---- self-test: plays the guest driver against the nub (the register sequence of AppleParavirtAccelerator, s.6.1) ----

class RDNA4PvTestOwner : public OSObject {
	OSDeclareDefaultStructors(RDNA4PvTestOwner)
public:
	static void action(OSObject *owner, IOInterruptEventSource *, int count) {
		// `count`: how many interrupts were coalesced into this call of the work loop
		if (auto *o = OSDynamicCast(RDNA4PvTestOwner, owner))
			__atomic_add_fetch(&o->host->mTestIrqSeen, count > 0 ? static_cast<uint32_t>(count) : 1u, __ATOMIC_RELAXED);
	}
	static RDNA4PvTestOwner *create(RDNA4PvHost *host) {
		auto *o = OSTypeAlloc(RDNA4PvTestOwner);
		if (o && !o->init())
			OSSafeReleaseNULL(o);
		if (o)
			o->host = host;
		return o;
	}
	RDNA4PvHost *host { nullptr };
};
OSDefineMetaClassAndStructors(RDNA4PvTestOwner, OSObject)

void RDNA4PvHost::testCheck(bool ok, const char *what) {
	pvlog("selftest: %-52s %s", what, ok ? "ok" : "FAIL");
	if (!ok)
		mTestOk = false;
}

void RDNA4PvHost::selfTest() {
	switch (mStep) {
	case kStepIdle: {
		if (mTicks < 4)
			return;
		pvlog("selftest: start");
		RDNA4PvNub *n = mNub;
		testCheck(n->configTest(), "config space, capabilities, personality matching");

		// 1. what AppleParavirtGPUControl::setupMMIO does: map register 0x10, control block at +0x1000
		mTestBar = n->mapDeviceMemoryWithRegister(0x10, 0);
		testCheck(mTestBar != nullptr, "mapDeviceMemoryWithRegister(0x10)");
		if (!mTestBar) {
			mStep = kStepDone;
			break;
		}
		volatile uint32_t *c = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(mTestBar->getVirtualAddress()) + kCtrl);
		c[0x200 / 4] = 0x600dc0de;   // a marker written through the driver's mapping must be visible through the host's
		testCheck(n->ctrl()[0x200 / 4] == 0x600dc0de, "driver's mapping and the host's pointer are the same RAM");
		c[0x200 / 4] = 0;

		// 2. setupVersion: write 6, read back; the host (here: plain RAM) accepts what was written
		c[kRegVersion / 4] = 6;
		testCheck(c[kRegVersion / 4] == 6, "version handshake: 6 written, 6 read back");

		// 3. setupFIFO: 64 KiB buffer (options 0x890 as Apple's driver), header zeroed, announce page/length/start, enable
		mTestFifo = IOBufferMemoryDescriptor::withOptions(0x890, 0x10000, 1);
		testCheck(mTestFifo && mTestFifo->prepare() == kIOReturnSuccess, "FIFO buffer (0x10000 bytes, options 0x890) allocated and wired");
		if (!mTestFifo) {
			mStep = kStepDone;
			break;
		}
		uint8_t *fifo = static_cast<uint8_t *>(mTestFifo->getBytesNoCopy());
		bzero(fifo, 0x1000);
		const uint64_t phys = mTestFifo->getPhysicalAddress();
		// setupRoot: the 4 KiB root page, announced before the FIFO; and one child channel the way VirtualChannel::init builds it: a 12 KiB buffer whose first
		// page is the page list, pages 1 and 2 the ring (8 KiB), the channel's state record in the root page, then (below) FIFO command DefineChannel
		mTestRoot = IOBufferMemoryDescriptor::withOptions(0x890, 0x1000, 1);
		mTestChan = IOBufferMemoryDescriptor::withOptions(0x890, 0x3000, 1);
		testCheck(mTestRoot && mTestChan && mTestRoot->prepare() == kIOReturnSuccess && mTestChan->prepare() == kIOReturnSuccess,
		          "root page and a child channel (page list + 2 ring pages) allocated and wired");
		if (!mTestRoot || !mTestChan) {
			mStep = kStepDone;
			break;
		}
		uint8_t *rootPage = static_cast<uint8_t *>(mTestRoot->getBytesNoCopy());
		uint8_t *chanMem = static_cast<uint8_t *>(mTestChan->getBytesNoCopy());
		bzero(rootPage, 0x1000);
		bzero(chanMem, 0x3000);
		const uint32_t chanPfn = static_cast<uint32_t>(mTestChan->getPhysicalAddress() >> 12);
		const uint32_t chanRing = 0x2000, chanNumber = 3, chanKind = 3;
		reinterpret_cast<uint32_t *>(chanMem)[0] = chanPfn + 1;     // page list: the ring's pages
		reinterpret_cast<uint32_t *>(chanMem)[1] = chanPfn + 2;
		uint32_t *record = reinterpret_cast<uint32_t *>(rootPage + 0x400 + (chanNumber - 1) * 20);
		record[0] = chanRing - 8;     // write counter: start 8 bytes before the end of the ring so the first command wraps
		record[1] = chanRing - 8;     // read counter
		record[2] = 0;
		record[3] = chanKind;         // u16 kind (stamp index), u16 0
		record[4] = chanPfn;          // page-list page
		c[kRegRootPage / 4] = static_cast<uint32_t>(mTestRoot->getPhysicalAddress() >> 12);
		c[kRegFifoBasePage / 4] = static_cast<uint32_t>(phys >> 12);
		c[kRegFifoLength / 4] = static_cast<uint32_t>(mTestFifo->getLength());
		c[kRegFifoStart / 4] = 0x1000;
		c[kRegControlFifo / 4] = 1;

		// 4. setupInterrupts first (the driver registers its handler before it submits anything): an IOInterruptEventSource on the provider, index 0
		mTestOwner = RDNA4PvTestOwner::create(this);
		mTestLoop = IOWorkLoop::workLoop();
		if (mTestOwner && mTestLoop) {
			mTestSource = IOInterruptEventSource::interruptEventSource(mTestOwner, RDNA4PvTestOwner::action, mNub, 0);
			if (mTestSource && mTestLoop->addEventSource(mTestSource) == kIOReturnSuccess)
				mTestSource->enable();
			else
				OSSafeReleaseNULL(mTestSource);
		}
		testCheck(mTestSource != nullptr, "IOInterruptEventSource on the nub (index 0)");
		mTestIrqSeen = 0;

		// 5. setupDeviceInfo: the 4 KiB reply buffer, then writeFifo of two FIFO commands as the driver builds them, the first crossing the ring's end:
		//    DefineChannel 3 (16 bytes), GetDeviceInfo with its 0x2d record and signal 1 (24 bytes)
		mTestReply = IOBufferMemoryDescriptor::withOptions(0x890, 0x1000, 1);
		testCheck(mTestReply && mTestReply->prepare() == kIOReturnSuccess, "GetDeviceInfo reply buffer (4 KiB) allocated and wired");
		if (!mTestReply) {
			mStep = kStepDone;
			break;
		}
		bzero(mTestReply->getBytesNoCopy(), 0x1000);
		const uint32_t replyPage = static_cast<uint32_t>(mTestReply->getPhysicalAddress() >> 12);
		const uint32_t ringLen = 0x10000 - 0x1000;
		uint32_t written = ringLen - 8;
		c[kRegFifoRead / 4] = written;     // (the host's view of where it stands; the poller resynchronises to it on the first announcement)
		mConsumed = written;
		mTestShared = IOBufferMemoryDescriptor::withOptions(0x890, 0x1000, 1);
		testCheck(mTestShared && mTestShared->prepare() == kIOReturnSuccess, "display shared state page (4 KiB) allocated and wired");
		if (!mTestShared) {
			mStep = kStepDone;
			break;
		}
		bzero(mTestShared->getBytesNoCopy(), 0x1000);
		const uint32_t sharedPage = static_cast<uint32_t>(mTestShared->getPhysicalAddress() >> 12);
		mTestShared2 = IOBufferMemoryDescriptor::withOptions(0x890, 0x1000, 1);
		testCheck(mTestShared2 && mTestShared2->prepare() == kIOReturnSuccess, "second display shared state page (for the child channel) allocated and wired");
		if (!mTestShared2) {
			mStep = kStepDone;
			break;
		}
		bzero(mTestShared2->getBytesNoCopy(), 0x1000);
		// the Display pipe's command on the child channel: DisplaySetupSharedState {port 5, page}, signal 7, 20 bytes across the ring's wrap; then the write counter
		const uint32_t childCmd[5] = { 0x00000001, 20, 7, 5, static_cast<uint32_t>(mTestShared2->getPhysicalAddress() >> 12) };
		for (uint32_t i = 0; i < sizeof(childCmd); i++)
			chanMem[0x1000 + (record[0] + i) % chanRing] = reinterpret_cast<const uint8_t *>(childCmd)[i];
		__sync_synchronize();
		record[0] += sizeof(childCmd);
		const uint32_t cmds[15] = {
			0x00000030, 16, 0, 3,                                          // {u16 id 0x30, u16 0}, length 16, signal 0, channel 3
			0x0000003a, 24, 1, pvstream::kDeviceInfoRecord, 0x200, replyPage, // {u16 id 0x3a, u16 0}, length 24, signal 1, record {0x2d, 4096/8, page}
			0x00000001, 20, 2, 2, sharedPage                                 // DisplaySetupSharedState: length 20, signal 2, {port 2, page}
		};
		const uint32_t cmdBytes = sizeof(cmds);
		for (uint32_t i = 0; i < cmdBytes; i++)
			fifo[0x1000 + (written + i) % ringLen] = reinterpret_cast<const uint8_t *>(cmds)[i];
		written += cmdBytes;
		c[kRegFifoWritten / 4] = written;
		mTestExpect = written;
		mStep = kStepWaitFifo;
		mStepDeadline = nowMs() + 300;
		break;
	}
	case kStepWaitFifo: {
		volatile uint32_t *c = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(mTestBar->getVirtualAddress()) + kCtrl);
		const uint8_t *fifo = static_cast<const uint8_t *>(mTestFifo->getBytesNoCopy());
		const bool consumed = c[kRegFifoRead / 4] == c[kRegFifoWritten / 4];
		const volatile uint32_t *stamps = reinterpret_cast<const volatile uint32_t *>(fifo);
		if (!(consumed && mReplies >= 1 && stamps[0] == 2 && stamps[3] == 7) && nowMs() < mStepDeadline)
			return;
		testCheck(consumed, "host consumed the FIFO (FIFO_READ caught up with FIFO_WRITTEN)");
		testCheck(mFifoMap != nullptr && mFifoPfn == c[kRegFifoBasePage / 4], "host mapped the announced FIFO page");
		testCheck(mCmds >= 4, "host decoded the four FIFO commands (three on the root FIFO, one on the child channel)");
		testCheck(mReplies == 1, "host answered GetDeviceInfo once");
		// the reply: exactly what buildDeviceInfoReply gives, and Apple's parser (mirror) reads it into the struct the Metal bundle will see
		uint8_t expect[0x1000];
		pvstream::buildDeviceInfoReply(expect, sizeof(expect), gGpuCoreCount);
		const uint8_t *reply = static_cast<const uint8_t *>(mTestReply->getBytesNoCopy());
		testCheck(memcmp(reply, expect, sizeof(expect)) == 0, "GetDeviceInfo reply buffer holds the documented key/value pairs");
		uint8_t info[pvstream::kDeviceInfoBytes] = {};
		pvstream::parseDeviceInfoReference(reply, 0x1000 / 8, info);
		uint32_t msaa, gpuCores, shaderVersion;
		memcpy(&msaa, info + 0x00, 4);
		memcpy(&gpuCores, info + 0x84, 4);
		memcpy(&shaderVersion, info + 0x44, 4);
		testCheck(msaa == 4 && info[0xac] == 1 && gpuCores == gGpuCoreCount && info[0xcd] == 1 && info[0xb5] == 0 && shaderVersion == 0x20002,
		          "parseDeviceInfo (mirror): MSAASamples 4, GpuCoreCount of the card, DeserializerVersion undefined, shader version defaulted to 2.2");
		// the completion: stamp 0 = the command's signal, the way IOAccelEventMachine2 tests it
		testCheck(*reinterpret_cast<const volatile uint32_t *>(fifo) == 2, "stamp[0] == 2 in the FIFO page (the last signal of the batch: GetDeviceInfo 1, display 2)");
		uint16_t port16;
		memcpy(&port16, static_cast<const uint8_t *>(mTestShared->getBytesNoCopy()) + 0x12, 2);
		testCheck(port16 == 2, "display shared state page: port 2 written at +0x12 (what AppleParavirtDisplayPipe asserts)");
		// the child channel: defined from its state record, its ring read through the page list, the command on it answered, its stamp and its record updated
		testCheck(mCh[3].live && mCh[3].kind == 3 && mCh[3].ringBytes == 0x2000, "child channel 3 defined from the root page record (stamp index 3, ring of 2 pages)");
		testCheck(stamps[3] == 7, "stamp[3] == 7 in the FIFO page (the child command's signal)");
		memcpy(&port16, static_cast<const uint8_t *>(mTestShared2->getBytesNoCopy()) + 0x12, 2);
		testCheck(port16 == 5, "child channel: DisplaySetupSharedState answered: port 5 written at +0x12");
		const uint32_t *rec = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(mTestRoot->getBytesNoCopy()) + 0x400 + 2 * 20);
		testCheck(rec[1] == rec[0] && rec[0] == 0x1ff8 + 20, "child channel record: read counter caught up with write counter (0x200c)");
		mStep = kStepWaitHostIrq;
		mStepDeadline = nowMs() + 300;
		break;
	}
	case kStepWaitHostIrq: {
		volatile uint32_t *c = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(mTestBar->getVirtualAddress()) + kCtrl);
		if (mTestIrqSeen < 2 && nowMs() < mStepDeadline)
			return;
		testCheck(mTestIrqSeen == 2, "host raised interrupt 0 for both stamps (root 0, child 3) and the registered handler saw two");
		testCheck((c[kRegIntrStatusGpu / 4] & 9) == 0, "INTR_STATUS_GPU bits 0 and 3 dropped again by the host");
		// and an explicit interrupt, as before
		mTestIrqSeen = 0;
		testCheck(mTestSource && mNub->raiseInterrupt(0), "raiseInterrupt(0): handler registered and enabled");
		mStep = kStepWaitInterrupt;
		mStepDeadline = nowMs() + 300;
		break;
	}
	case kStepWaitInterrupt: {
		if (!mTestIrqSeen && nowMs() < mStepDeadline)
			return;
		testCheck(mTestIrqSeen == 1, "interrupt delivered once to the event source's action");
		mStep = kStepDisplay;
		mDispPhase = 0;
		break;
	}
	case kStepDisplay: {
		// The display side, with the test playing the guest's half of AppleParavirtDisplayPipe: enable(), signalDisplay's atomic take of the pending bits,
		// enableVBLInterrupt, then the pipe's commands on its channel and the cursor fields. Pipe port 2 is the root-FIFO one (page mTestShared), port 5 the
		// child channel's (page mTestShared2, channel 3, stamp 3).
		using namespace pvstream::disp;
		volatile uint32_t *c = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(mTestBar->getVirtualAddress()) + kCtrl);
		uint8_t *page1 = static_cast<uint8_t *>(mTestShared->getBytesNoCopy());
		uint8_t *page2 = static_cast<uint8_t *>(mTestShared2->getBytesNoCopy());
		auto pending = [](uint8_t *pg) { return reinterpret_cast<uint32_t *>(pg + kPending); };
		auto enabled = [](uint8_t *pg) { return reinterpret_cast<uint32_t *>(pg + kEnabled); };
		auto take = [&](uint8_t *pg) {   // DisplayPipe::signalDisplay: clear the enabled bits of the pending word with a compare-exchange, act on those
			const uint32_t en = __atomic_load_n(enabled(pg), __ATOMIC_SEQ_CST);
			uint32_t old = __atomic_load_n(pending(pg), __ATOMIC_SEQ_CST);
			while (!__atomic_compare_exchange_n(pending(pg), &old, old & ~en, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
			return old & en;
		};
		switch (mDispPhase) {
		case 0: {
			InfoRead r;
			readInfo(page1, &r);
			testCheck(r.port == 2 && r.id == 3 && r.width == 1920 && r.height == 1080 && r.cursorWidth == 64 && r.cursorHeight == 64 && r.txnProtocol == 0 &&
			              r.count == 1 && r.modes[0].width == 1920 && r.modes[0].height == 1080 && r.modes[0].refresh == (60u << 16) && r.cookie == 1 &&
			              !strcmp(r.name, "AMD RDNA4 PV"),
			          "display info in the shared state page: port, 1920x1080 @ 60, cursor 64x64, FIFO 0x06, one mode");
			testCheck(__atomic_load_n(pending(page1), __ATOMIC_SEQ_CST) == kEventOnline && __atomic_load_n(pending(page2), __ATOMIC_SEQ_CST) == kEventOnline &&
			              mOnlineEvents == 2,
			          "online event (+0x100 bit 2) pending on both pipes");
			testCheck((c[kRegIntrStatusDisp / 4] & 0xff) == 0, "INTR_STATUS_DISP quiet while no pipe is enabled");
			mTestIrqSeen = 0;
			__atomic_store_n(enabled(page1), 0xc, __ATOMIC_SEQ_CST);   // DisplayPipe::enable()
			mDispT0 = nowMs();
			mDispPhase = 1;
			return;
		}
		case 1: {
			if (!(c[kRegIntrStatusDisp / 4] & (1u << 2)) && nowMs() < mDispT0 + 300)
				return;
			testCheck(c[kRegIntrStatusDisp / 4] & (1u << 2), "INTR_STATUS_DISP bit 2 (pipe port 2) set once the pipe is enabled");
			testCheck(c[kRegIntrStatusDisp / 4] == (1u << 2), "... and only that bit (pipe 5 is not enabled)");
			testCheck(take(page1) == kEventOnline, "signalDisplay finds the online event and clears it");
			mDispT0 = nowMs();
			mDispPhase = 2;
			return;
		}
		case 2: {
			if ((c[kRegIntrStatusDisp / 4] & (1u << 2)) && nowMs() < mDispT0 + 300)
				return;
			testCheck(!(c[kRegIntrStatusDisp / 4] & (1u << 2)), "INTR_STATUS_DISP bit 2 dropped once the event was taken");
			testCheck(mTestIrqSeen >= 1, "the interrupt was raised for it");
			// enableVBLInterrupt on the child channel's pipe: ~60 Hz for 250 ms
			__atomic_store_n(enabled(page2), kEventVbl, __ATOMIC_SEQ_CST);
			mTestVbls = 0;
			mTestSawBit = 0;
			mDispT0 = nowMs();
			mDispPhase = 3;
			return;
		}
		case 3: {
			if (c[kRegIntrStatusDisp / 4] & (1u << 5))
				mTestSawBit = 1;
			if (take(page2) & kEventVbl)
				mTestVbls++;
			if (nowMs() < mDispT0 + 250)
				return;
			testCheck(mTestVbls >= 5 && mTestVbls <= 20, "VBL: 5..20 events in 250 ms on the pipe that enabled VBL (60 Hz = 15)");
			testCheck(mTestSawBit, "... each raised INTR_STATUS_DISP bit 5");
			testCheck(!(__atomic_load_n(pending(page1), __ATOMIC_SEQ_CST) & kEventVbl), "no VBL event on the pipe whose guest did not enable it");
			pvlog("selftest: %u VBL events in 250 ms", mTestVbls);
			__atomic_store_n(enabled(page2), 0, __ATOMIC_SEQ_CST);     // disableVBLInterrupt / disable()
			mDispT0 = nowMs();
			mDispPhase = 4;
			return;
		}
		case 4: {
			if (nowMs() < mDispT0 + 20)   // let the host see the mask and drop bit 5
				return;
			testCheck((c[kRegIntrStatusDisp / 4] & 0xff) == 0, "INTR_STATUS_DISP quiet again after VBL was disabled");
			// the pipe's other commands on its channel (child channel 3, ring after the DisplaySetupSharedState written earlier): ProcessOnline ack, cursor state and
			// glyph, SubmitTransaction 0x06 and 0x07, FlushChannelEvent; the last three carry signals 21, 22, 23
			const uint32_t chanRing = 0x2000;
			uint8_t *rootPage = static_cast<uint8_t *>(mTestRoot->getBytesNoCopy());
			uint8_t *chanMem = static_cast<uint8_t *>(mTestChan->getBytesNoCopy());
			uint32_t *record = reinterpret_cast<uint32_t *>(rootPage + 0x400 + (3 - 1) * 20);
			uint32_t words[80];
			uint32_t n = 0;
			auto cmd = [&](uint16_t id, uint32_t signal, const uint32_t *payload, uint32_t count) {
				words[n++] = id;                                    // {u16 id, u16 0}
				words[n++] = 12 + count * 4;
				words[n++] = signal;
				for (uint32_t i = 0; i < count; i++)
					words[n++] = payload[i];
			};
			const uint32_t ack[] = { 5, 1 };                                                                     // ProcessOnline acknowledgement {port, cookie}
			const uint32_t cursorState[] = { 5, 1 };                                                              // {port, visible}
			const uint32_t glyph[] = { 5, 3, 0x7000, 0, 0x8000, 0, 256, 0, 64 | (48u << 16), 3 | (5u << 16), 0x99 };   // cursor glyph, 44 bytes
			const uint32_t txn6[] = { 5, 77, 3 };                                                                  // SubmitTransaction {port, surface, task}
			const uint32_t txn7[] = { 5, 3, 77, 0, 0, 0, 0, 0, 0 };                                                // SubmitTransaction2: 36 bytes, no gamma table
			cmd(0x02, 0, ack, 2);
			cmd(0x05, 0, cursorState, 2);
			cmd(0x04, 0, glyph, 11);
			cmd(0x06, 21, txn6, 3);
			cmd(0x07, 22, txn7, 9);
			cmd(0x1e, 23, nullptr, 0);                                                                             // FlushChannelEvent: no payload
			for (uint32_t i = 0; i < n * 4; i++)
				chanMem[0x1000 + (record[0] + i) % chanRing] = reinterpret_cast<const uint8_t *>(words)[i];
			__sync_synchronize();
			record[0] += n * 4;
			mTestExpectTransactions = mTransactions + 2;
			mDispT0 = nowMs();
			mDispPhase = 5;
			return;
		}
		case 5: {
			const uint32_t *rec = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(mTestRoot->getBytesNoCopy()) + 0x400 + 2 * 20);
			const volatile uint32_t *stamps = reinterpret_cast<const volatile uint32_t *>(mTestFifo->getBytesNoCopy());
			if (!(rec[0] == rec[1] && stamps[3] == 23) && nowMs() < mDispT0 + 300)
				return;
			testCheck(rec[0] == rec[1], "the pipe's commands were consumed from its channel ring");
			testCheck(stamps[3] == 23, "stamp[3] == 23: the last signal of the batch (SubmitTransaction 21, SubmitTransaction2 22, FlushChannelEvent 23)");
			testCheck(mTransactions == mTestExpectTransactions && mCursorCmds == 2 && mFlushes == 1 && mOnlineAcks == 1,
			          "host counted 2 transactions, 2 cursor commands, 1 flush and the online acknowledgement");
			// the cursor fields the guest keeps in the shared state (hardware-cursor mode)
			const uint32_t pos = 10 | (20u << 16);
			memcpy(page2 + kCursorPos, &pos, 4);
			page2[kCursorVisible] = 1;
			mDispT0 = nowMs();
			mDispPhase = 6;
			return;
		}
		case 6: {
			if (nowMs() < mDispT0 + 20)
				return;
			testCheck(mPipe[5].cursorPos == (10u | (20u << 16)) && mPipe[5].cursorVisible == 1, "host noticed the cursor position and visibility in the shared state");
			// "the page is no longer ours" (hub-task-456): VBL on again for pipe 5, wait for the host's first write, then the guest "frees" the pages: pipe 5's
			// port field is overwritten, pipe 2's enabled mask becomes one the driver never stores. Neither pipe may be written again.
			__atomic_store_n(enabled(page2), kEventVbl, __ATOMIC_SEQ_CST);
			mDispT0 = nowMs();
			mDispPhase = 7;
			return;
		}
		case 7: {
			if (!(__atomic_load_n(pending(page2), __ATOMIC_SEQ_CST) & kEventVbl) && nowMs() < mDispT0 + 300)
				return;
			testCheck(take(page2) & kEventVbl, "(control) the host still writes VBL events into pipe 5's page while it is ours");
			const uint16_t scribble = 0xdead;
			memcpy(page2 + kPort, &scribble, 2);                                  // pipe 5's page reused by someone else
			__atomic_store_n(enabled(page1), 0x80, __ATOMIC_SEQ_CST);              // pipe 2's page reused: not a mask the driver stores
			mDispT0 = nowMs();
			mDispPhase = 8;
			return;
		}
		default: {
			if (nowMs() < mDispT0 + 60)   // more than three frames
				return;
			testCheck(!mPipe[5].live && !mPipe[2].live, "host let go of both pipes: port field overwritten (pipe 5), implausible enabled mask (pipe 2)");
			testCheck(!(__atomic_load_n(pending(page2), __ATOMIC_SEQ_CST) & kEventVbl) && __atomic_load_n(pending(page1), __ATOMIC_SEQ_CST) == 0,
			          "... and wrote nothing more into either page");
			testCheck((c[kRegIntrStatusDisp / 4] & 0xff) == 0 && mDispBits == 0, "... and dropped their INTR_STATUS_DISP bits");
			mStep = kStepTeardown;
			return;
		}
		}
	}
	case kStepTeardown: {
		// teardown, in the order Apple's driver would: interrupts, FIFO registers, buffers
		if (mTestSource) {
			mTestSource->disable();
			mTestLoop->removeEventSource(mTestSource);
			OSSafeReleaseNULL(mTestSource);
		}
		OSSafeReleaseNULL(mTestLoop);
		OSSafeReleaseNULL(mTestOwner);
		volatile uint32_t *c = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(mTestBar->getVirtualAddress()) + kCtrl);
		c[kRegControlFifo / 4] = 0;
		c[kRegRootPage / 4] = 0;
		c[kRegFifoBasePage / 4] = 0;
		c[kRegFifoLength / 4] = 0;
		c[kRegFifoWritten / 4] = 0;
		c[kRegFifoRead / 4] = 0;
		c[kRegVersion / 4] = 0;
		mStep = kStepDone;
		mStepDeadline = nowMs() + 30;   // let the poller drop its mapping before the pages go back
		break;
	}
	case kStepDone: {
		if (nowMs() >= mStepDeadline) {
			if (mTestFifo) {
				testCheck(mFifoMap == nullptr && mRootMap == nullptr && !mCh[3].live && !mPipe[2].live && !mPipe[5].live && mDispBits == 0,
				          "host dropped its FIFO, root page, channel and display pipe mappings when the guest cleared the registers");
				mTestFifo->complete();
				OSSafeReleaseNULL(mTestFifo);
			}
			if (mTestReply) {
				mTestReply->complete();
				OSSafeReleaseNULL(mTestReply);
			}
			if (mTestShared) {
				mTestShared->complete();
				OSSafeReleaseNULL(mTestShared);
			}
			if (mTestShared2) {
				mTestShared2->complete();
				OSSafeReleaseNULL(mTestShared2);
			}
			if (mTestChan) {
				mTestChan->complete();
				OSSafeReleaseNULL(mTestChan);
			}
			if (mTestRoot) {
				mTestRoot->complete();
				OSSafeReleaseNULL(mTestRoot);
			}
			OSSafeReleaseNULL(mTestBar);
			pvlog("selftest: %s", mTestOk ? "PASS" : "FAIL");
			mLevel = 1;   // done: keep polling, stop testing
		}
		break;
	}
	}
}

// ======================================================================================================================================
// The nub
// ======================================================================================================================================

bool RDNA4PvNub::build() {
	mLock = IOLockAlloc();
	mBar0Desc = IOBufferMemoryDescriptor::withCapacity(kBar0Size, kIODirectionInOut, false);
	if (!mLock || !mBar0Desc || mBar0Desc->prepare() != kIOReturnSuccess)
		return false;
	mBar0 = mBar0Desc->getBytesNoCopy();
	bzero(mBar0, kBar0Size);

	// one display a head when the heads are the paravirtual displays (pvscanout.hpp)
	if (PvScanout::enabled()) {
		const uint32_t displays = PvScanout::count();

		memcpy(static_cast<uint8_t *>(mBar0) + kCtrl + kRegNumDisplays, &displays, sizeof(displays));
	}

	// Config space of a display controller function with one memory BAR and an MSI capability.
	auto put32 = [this](unsigned off, uint32_t v) { memcpy(&mConfig[off], &v, sizeof(v)); };
	put32(0x00, (static_cast<uint32_t>(kDevice) << 16) | kVendor);
	put32(0x04, 0x00100000);          // command 0, status: capabilities list
	const uint32_t klass = pvClass();
	put32(0x08, klass << 8 | 1);      // class (default 03 display, subclass 00, prog-if 00), revision 1
	put32(0x0c, 0x00000000);          // header type 0
	put32(0x10, 0xe0000000);          // BAR0: 32-bit memory, 16 KiB (never decoded: the RAM stands in for it)
	put32(0x2c, (0x0000u << 16) | kVendor);   // subsystem 106b:0000
	put32(0x34, 0x00000050);          // capabilities pointer
	put32(0x3c, 0x000001ff);          // interrupt pin A
	put32(0x50, 0x00800005);          // MSI capability, 64-bit capable, no next

	auto data = [this](const char *key, const void *bytes, unsigned len) {
		if (auto *d = OSData::withBytes(bytes, len)) {
			setProperty(key, d);
			d->release();
		}
	};
	data("vendor-id", "\x6b\x10\x00\x00", 4);
	data("device-id", "\xee\xee\x00\x00", 4);
	data("revision-id", "\x01\x00\x00\x00", 4);
	data("subsystem-vendor-id", "\x6b\x10\x00\x00", 4);
	data("subsystem-id", "\x00\x00\x00\x00", 4);
	data("class-code", &klass, 4);   // little-endian, as in the device tree
	char compatible[48];   // "pci106b,eeee", "pciclass,<class>", "pciclass,<class without prog-if>", each NUL-terminated
	const int len = snprintf(compatible, sizeof(compatible), "pci106b,eeee%cpciclass,%06x%cpciclass,%04x", 0, klass, 0, klass >> 8);
	data("compatible", compatible, static_cast<unsigned>(len) + 1);
	setProperty("RDNA4PvGpu", "fake Apple paravirtual GPU (106b:eeee), BAR0 in RAM, M0 of docs/metal-phase-plan.md");
	setName("PVGPU");
	return true;
}

void **RDNA4PvNub::patchVtable() {
	void **orig = *reinterpret_cast<void ***>(this);
	void **copy = static_cast<void **>(IOMalloc(kVtableSlots * sizeof(void *)));
	if (!copy) {
		pvlog("vtable copy failed: the Tahoe-only IOPCIDevice slots keep their real (bridge-dependent) implementations");
		return nullptr;
	}
	memcpy(copy, orig, kVtableSlots * sizeof(void *));
	copy[kSlotConfigRead32] = reinterpret_cast<void *>(&tRead32);
	copy[kSlotConfigRead16] = reinterpret_cast<void *>(&tRead16);
	copy[kSlotConfigRead8] = reinterpret_cast<void *>(&tRead8);
	copy[kSlotConfigWrite32] = reinterpret_cast<void *>(&tWrite32);
	copy[kSlotConfigWrite16] = reinterpret_cast<void *>(&tWrite16);
	copy[kSlotConfigWrite8] = reinterpret_cast<void *>(&tWrite8);
	copy[kSlotConfigureInterrupts] = reinterpret_cast<void *>(&tConfigureInterrupts);
	copy[kSlotDeviceMemoryRead] = reinterpret_cast<void *>(&tDevRead);
	copy[kSlotDeviceMemoryWrite] = reinterpret_cast<void *>(&tDevWrite);
	copy[kSlotPowerStateWillChangeToGated] = reinterpret_cast<void *>(&tPowerGated);
	*reinterpret_cast<void ***>(this) = copy;   // a published nub is never released, so the copy is never orphaned; publish() frees it if attach fails
	return copy;
}

bool RDNA4PvNub::publish(IOService *parent, uint32_t level) {
	if (!parent || !level)
		return false;
	sysctl_register_oid(&sysctl__debug_rdna4_pvtalk);
	sysctl_register_oid(&sysctl__debug_rdna4_pvinplace);
	sysctl_register_oid(&sysctl__debug_rdna4_pvpresent);
	sysctl_register_oid(&sysctl__debug_rdna4_pvvbldelay);
	sysctl_register_oid(&sysctl__debug_rdna4_pvvblat);
	sysctl_register_oid(&sysctl__debug_rdna4_pvdrawsync);
	sysctl_register_oid(&sysctl__debug_rdna4_pvprofile);
	sysctl_register_oid(&sysctl__debug_rdna4_pvtexid);
	sysctl_register_oid(&sysctl__debug_rdna4_pvtex);
	registerFrameSysctls();
	sysctl_register_oid(&sysctl__debug_rdna4_pvnotrun);
	// publish() is reached from two threads (the GPU path in attach() and RDNA4PvLate's work loop): claim the single slot atomically before building
	// anything, give it back on the paths that can be retried.
	static bool claimed = false;
	bool expected = false;
	if (!__atomic_compare_exchange_n(&claimed, &expected, true, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		return false;
	// The nub appends data members to IOPCIDevice's layout as MacKernelSDK's header knows it. If Tahoe's real class is bigger, those would overlap its
	// own members: refuse (for good: the claim stays).
	const OSSymbol *realName = OSSymbol::withCStringNoCopy("IOPCIDevice");
	const OSMetaClass *real = realName ? OSMetaClass::getMetaClassWithName(realName) : nullptr;
	OSSafeReleaseNULL(realName);
	const size_t realSize = real ? real->getClassSize() : 0;
	if (!real || realSize > sizeof(IOPCIDevice)) {
		pvlog("refused: IOPCIDevice is %zu bytes in this macOS, MacKernelSDK's header says %zu", realSize, sizeof(IOPCIDevice));
		return false;
	}
	auto *nub = OSTypeAlloc(RDNA4PvNub);
	if (!nub) {
		__atomic_store_n(&claimed, false, __ATOMIC_RELEASE);
		return false;
	}
	if (!nub->init(static_cast<OSDictionary *>(nullptr)) || !nub->build()) {
		pvlog("could not build the nub");
		nub->release();
		__atomic_store_n(&claimed, false, __ATOMIC_RELEASE);
		return false;
	}
	void **vtableCopy = nub->patchVtable();
	if (!nub->attach(parent)) {
		pvlog("attach to %s failed", parent->getName());
		nub->release();   // its free() runs through the patched vtable, whose dtor/free slots are the original ones
		if (vtableCopy)
			IOFree(vtableCopy, kVtableSlots * sizeof(void *));
		__atomic_store_n(&claimed, false, __ATOMIC_RELEASE);
		return false;
	}
	gNub = nub;   // keeps the creation reference: never released

	IOPCIDevice *gpu = OSDynamicCast(IOPCIDevice, parent);
	if (gpu && gpu->configRead16(kIOPCIConfigVendorID) == 0x1002) {
		const uint16_t device = gpu->configRead16(kIOPCIConfigDeviceID);
		const uint8_t revision = gpu->configRead8(kIOPCIConfigRevisionID);

		gGpuCoreCount = Sku::computeUnits(device, revision);
	}

	nub->registerService();
	pvlog("registerService returned");
	watchForGlAccelerator();
	pvPause();
	pvlog("fake Apple paravirtual GPU published under %s: PCI %04x:%04x, BAR0 %u bytes of RAM (control block at +0x%x), level %u; IOPCIDevice is %zu bytes here (header %zu)",
	      parent->getName(), kVendor, kDevice, kBar0Size, kCtrl, level, realSize, sizeof(IOPCIDevice));
	gHost = RDNA4PvHost::start(nub, level);
	if (!gHost)
		pvlog("polling host did not start (the nub stays published)");
	return true;
}

class RDNA4PvLate : public OSObject {
	OSDeclareDefaultStructors(RDNA4PvLate)
public:
	static void schedule(uint32_t level, uint32_t delayMs) {
		auto *l = OSTypeAlloc(RDNA4PvLate);
		if (!l || !l->init()) {
			OSSafeReleaseNULL(l);
			return;
		}
		l->mLevel = level;
		l->mDeadline = nowMs() + delayMs;
		l->mLoop = IOWorkLoop::workLoop();
		l->mTimer = l->mLoop ? IOTimerEventSource::timerEventSource(l, tickAction) : nullptr;
		if (!l->mTimer || l->mLoop->addEventSource(l->mTimer) != kIOReturnSuccess) {
			OSSafeReleaseNULL(l->mTimer);
			OSSafeReleaseNULL(l->mLoop);
			l->release();
			return;
		}
		l->mTimer->setTimeoutMS(500);   // kept alive by the creation reference: one per boot, never released
	}
private:
	static void tickAction(OSObject *owner, IOTimerEventSource *) {
		if (auto *l = OSDynamicCast(RDNA4PvLate, owner))
			l->tick();
	}
	void tick() {
		if (gNub)
			return;   // the GPU path got there first
		if (nowMs() < mDeadline) {
			mTimer->setTimeoutMS(500);
			return;
		}
#ifdef AMDRadeonRDNA4_VM_TEST
		IOService *parent = gLateParent ? gLateParent : IOService::getPlatform();   // a VM without the RDNA4 device: under the platform
#else
		// On a real machine a fake GPU without the card behind it is not published: three boots on the rig (2026-10-21) froze with
		// AppleGPUWrangler panicking 1.5-2 s after the publish under the platform expert; in the two whose log could be read, the kext's
		// IONDRVSupport hook had never run (no bring-up, only the firmware's picture on the DP display).
		IOService *parent = gLateParent;
		// Nor one whose work cannot run: Metal would see a device whose every command buffer "completes" without the card (rig, 2026-10-22:
		// stage 2 failed, all mtlprobe checks wrong).
		const char *why = !parent ? "the GPU has not attached" : !gCompute || !gCompute->runtimeReady() ? "the compute runtime is not up" : nullptr;
		// Not yet: looked at again every 500 ms for 2 minutes (with rdna4-pvgpu-delay=5 the GPU had not attached when the delay ran out, and
		// the boot came up without displays, 2026-11-10), now for 10 minutes: USB interfaces held the registry busy until IOKit's 240 s
		// timeout, the GPU attached at 261 s and the boot stayed without a desktop (2026-11-21, a wedged XH00 after the UR22's resets)
		if (why) {
			static constexpr uint64_t kWaitMs = 600000;
			const bool waiting = nowMs() < mDeadline + kWaitMs;
			if (!mSaid || !waiting)
				pvlog("not publishing after the delay yet: %s%s", why, waiting ? ": waiting" : ": giving up");
			mSaid = true;
			if (waiting)
				mTimer->setTimeoutMS(500);
			return;
		}
#endif
		pvlog("publishing after the delay under %s (%s)", parent->getName(), parent == gLateParent ? "the GPU" : "the platform expert: no GPU attached");
		RDNA4PvNub::publish(parent, mLevel);
	}
	uint32_t mLevel { 0 };
	uint64_t mDeadline { 0 };
	bool mSaid { false };
	IOWorkLoop *mLoop { nullptr };
	IOTimerEventSource *mTimer { nullptr };
};
OSDefineMetaClassAndStructors(RDNA4PvLate, OSObject)

void RDNA4PvNub::publishLater(uint32_t level, uint32_t delayMs) { RDNA4PvLate::schedule(level, delayMs); }
void RDNA4PvNub::setLateParent(IOService *gpu) { gLateParent = gpu; }   // the GPU stays for the boot: no reference taken
void RDNA4PvNub::setCompute(RDNA4Compute *compute) { gCompute = compute; }

int RDNA4PvHost::dumpTexture(uint32_t task, uint32_t id, struct sysctl_req *req)
{
	TextureSource t;
	const bool found = textureSource(task, id, t);   // not found: the header, the record and the descriptor only, to see why

	const TextureFormat *fm = textureFormat(t.format);
	const uint32_t bpp = fm ? fm->bpp : 4;
	const uint32_t head[4] = { t.width, t.height, t.format, bpp };
	const uint32_t rowBytes = found ? t.width * bpp : 0;
	uint32_t rec[3] = {}, desc[29] = {};

	readGuest(task, heapRecord(task, id), reinterpret_cast<uint8_t *>(rec), sizeof(rec));
	readGuest(task, rec[1], reinterpret_cast<uint8_t *>(desc), sizeof(desc));

	if (rowBytes > 0x10000)
		return EINVAL;

	auto *row = static_cast<uint8_t *>(IOMalloc(rowBytes ? rowBytes : 1));

	if (!row)
		return ENOMEM;

	int err = SYSCTL_OUT(req, head, sizeof(head));

	err = err ? err : SYSCTL_OUT(req, rec, sizeof(rec));
	err = err ? err : SYSCTL_OUT(req, desc, sizeof(desc));

	for (uint32_t y = 0; rowBytes && y < t.height && !err; y++) {
		if (!readTextureRow(task, t, y, row, rowBytes))
			memset(row, 0, rowBytes);

		err = SYSCTL_OUT(req, row, rowBytes);
	}

	IOFree(row, rowBytes ? rowBytes : 1);

	return err;
}

void RDNA4PvNub::setPhysmap(uint8_t *base, uint8_t *max)
{
	gPhysmap = base;
	gPhysmapEnd = max;
}


bool RDNA4PvNub::raiseInterrupt(int source, bool offToo) {
	if (source < 0 || source >= kMaxInterrupts)
		return false;
	IOInterruptAction h;
	OSObject *t;
	void *r;
	IOLockLock(mLock);
	const bool ok = mInt[source].registered && (mInt[source].enabled || offToo);
	// Like a level interrupt: the status bits stay set until the driver clears
	// them, so a raise while its event source has the line disabled (it does
	// while its work loop runs) is not lost. Dropping it stalled Apple's driver
	// after 16 command buffers (card, Sequoia, 2026-11-03).
	if (mInt[source].registered && !mInt[source].enabled)
		mInt[source].pending = true;
	h = mInt[source].handler;
	t = mInt[source].target;
	r = mInt[source].refCon;
	IOLockUnlock(mLock);
	if (ok && h)
		h(t, r, this, source);
	return ok;
}

bool RDNA4PvNub::interruptBusy(int source) {
	bool busy;

	if (source < 0 || source >= kMaxInterrupts)
		return false;

	IOLockLock(mLock);
	busy = mInt[source].registered && (!mInt[source].enabled || mInt[source].pending);
	IOLockUnlock(mLock);

	return busy;
}

bool RDNA4PvNub::configTest() {
	bool ok = true;
	IOPCIAddressSpace sp {};
	ok &= configRead32(sp, 0) == ((static_cast<uint32_t>(kDevice) << 16) | kVendor);
	UInt8 off = 0;
	ok &= findPCICapability(5, &off) != 0 && off == 0x50;
	ok &= findPCICapability(0x10, &off) == 0;
	configWrite16(sp, 0x04, 0x0006);
	ok &= (configRead16(sp, 0x04) & 0x0006) == 0x0006;
	// Personality matching: Apple's table matches, others do not.
	auto *t = OSDictionary::withCapacity(2);
	bool matched = false, notMatched = true;
	if (t) {
		auto *good = OSString::withCString("0xEEEE106B");
		t->setObject("IOPCIMatch", good);
		SInt32 score = 0;
		matched = matchPropertyTable(t, &score);
		OSSafeReleaseNULL(good);
		auto *bad = OSString::withCString("0x12341234 0x56785678&0xffff0000");
		t->setObject("IOPCIMatch", bad);
		notMatched = !matchPropertyTable(t, &score);
		OSSafeReleaseNULL(bad);
		t->removeObject("IOPCIMatch");
		notMatched &= !matchPropertyTable(t, &score);   // no PCI key at all: not ours
		t->release();
	}
	return ok && matched && notMatched;
}

// ---- lifecycle: the IOService behaviour, none of IOPCIDevice's bridge-dependent code ----

// IOPCIDevice::init allocates the class's private data (`reserved`), which Tahoe's IOPCIDevice methods use without checking.
bool RDNA4PvNub::init(OSDictionary *propTable) { PVCALL("init"); return IOPCIDevice::init(propTable); }
bool RDNA4PvNub::init(IORegistryEntry *from, const IORegistryPlane *plane) { PVCALL("init"); return IOPCIDevice::init(from, plane); }
void RDNA4PvNub::free() {
	PVCALL("free");
	if (mBar0Desc) {
		mBar0Desc->complete();
		OSSafeReleaseNULL(mBar0Desc);
	}
	if (mLock) {
		IOLockFree(mLock);
		mLock = nullptr;
	}
	IOService::free();
}
bool RDNA4PvNub::attach(IOService *provider) { PVCALL("attach"); return IOService::attach(provider); }
void RDNA4PvNub::detach(IOService *provider) { PVCALL("detach"); IOService::detach(provider); }
void RDNA4PvNub::detachAbove(const IORegistryPlane *plane) { PVCALL("detachAbove"); IOService::detachAbove(plane); }
// The overrides that keep the kext linker from redirecting base-class symbols (pvgpu.hpp). Not traced: every property access comes here.
bool RDNA4PvNub::setProperty(const OSSymbol *aKey, OSObject *anObject) { return IORegistryEntry::setProperty(aKey, anObject); }
bool RDNA4PvNub::setProperty(const OSString *aKey, OSObject *anObject) { return IORegistryEntry::setProperty(aKey, anObject); }
bool RDNA4PvNub::setProperty(const char *aKey, OSObject *anObject) { return IORegistryEntry::setProperty(aKey, anObject); }
bool RDNA4PvNub::setProperty(const char *aKey, const char *aString) { return IORegistryEntry::setProperty(aKey, aString); }
bool RDNA4PvNub::setProperty(const char *aKey, bool aBoolean) { return IORegistryEntry::setProperty(aKey, aBoolean); }
bool RDNA4PvNub::setProperty(const char *aKey, unsigned long long aValue, unsigned int aNumberOfBits) {
	return IORegistryEntry::setProperty(aKey, aValue, aNumberOfBits);
}
bool RDNA4PvNub::setProperty(const char *aKey, void *bytes, unsigned int length) { return IORegistryEntry::setProperty(aKey, bytes, length); }
OSObject *RDNA4PvNub::getProperty(const OSSymbol *aKey) const { return IORegistryEntry::getProperty(aKey); }
IOReturn RDNA4PvNub::addPowerChild(IOService *theChild) { return IOService::addPowerChild(theChild); }
IOReturn RDNA4PvNub::removePowerChild(IOPowerConnection *theChild) { return IOService::removePowerChild(theChild); }
void RDNA4PvNub::detachFromChild(IORegistryEntry *child, const IORegistryPlane *plane) {
	PVCALL("detachFromChild");
	IORegistryEntry::detachFromChild(child, plane);
}
IOReturn RDNA4PvNub::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) {
	PVCALL("newUserClient");
	return IOService::newUserClient(owningTask, securityID, type, properties, handler);
}
bool RDNA4PvNub::handleOpen(IOService *forClient, IOOptionBits options, void *arg) { PVCALL("handleOpen"); return IOService::handleOpen(forClient, options, arg); }
void RDNA4PvNub::handleClose(IOService *forClient, IOOptionBits options) { PVCALL("handleClose"); IOService::handleClose(forClient, options); }
IOReturn RDNA4PvNub::requestProbe(IOOptionBits) { PVCALL("requestProbe"); return kIOReturnUnsupported; }
IOReturn RDNA4PvNub::powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { PVCALL("powerStateWillChangeTo"); return IOPMAckImplied; }
IOReturn RDNA4PvNub::setPowerState(unsigned long, IOService *) { PVCALL("setPowerState"); return IOPMAckImplied; }
unsigned long RDNA4PvNub::maxCapabilityForDomainState(IOPMPowerFlags) { PVCALL("maxCapabilityForDomainState"); return 0; }
unsigned long RDNA4PvNub::initialPowerStateForDomainState(IOPMPowerFlags) { PVCALL("initialPowerStateForDomainState"); return 0; }
unsigned long RDNA4PvNub::powerStateForDomainState(IOPMPowerFlags) { PVCALL("powerStateForDomainState"); return 0; }
bool RDNA4PvNub::compareName(OSString *name, OSString **matched) const { PVCALL("compareName"); return IOService::compareName(name, matched); }
IOService *RDNA4PvNub::matchLocation(IOService *client) { PVCALL("matchLocation"); return IOService::matchLocation(client); }
IOReturn RDNA4PvNub::getResources() { PVCALL("getResources"); return IOService::getResources(); }
IOReturn RDNA4PvNub::setProperties(OSObject *properties) { PVCALL("setProperties"); return IOService::setProperties(properties); }
IOReturn RDNA4PvNub::callPlatformFunction(const OSSymbol *f, bool w, void *p1, void *p2, void *p3, void *p4) {
	PVCALL("callPlatformFunction");
	return IOService::callPlatformFunction(f, w, p1, p2, p3, p4);
}
IOReturn RDNA4PvNub::callPlatformFunction(const char *f, bool w, void *p1, void *p2, void *p3, void *p4) {
	PVCALL("callPlatformFunction");
	return IOService::callPlatformFunction(f, w, p1, p2, p3, p4);
}
IODeviceMemory *RDNA4PvNub::getDeviceMemoryWithIndex(unsigned int) { PVCALL("getDeviceMemoryWithIndex"); return nullptr; }

// ---- matching: only a personality that names this device by IOPCIMatch / IOPCIPrimaryMatch matches; everything else is offered and refused ----

// IOService::matchPropertyTable(table, score) calls the virtual one-argument version, which this class overrides: the PCI logic therefore lives in a helper
// that calls neither (the first run of this code in the emulator overflowed the kernel stack between the two overloads, hub-task-427).
bool RDNA4PvNub::matchPci(OSDictionary *table) {
	if (!table)
		return false;
	const uint32_t ids = (static_cast<uint32_t>(kDevice) << 16) | kVendor;
	const uint32_t sub = (0x0000u << 16) | kVendor;
	const char *primary = stringKey(table, "IOPCIMatch");
	if (!primary)
		primary = stringKey(table, "IOPCIPrimaryMatch");
	const char *secondary = stringKey(table, "IOPCISecondaryMatch");
	const char *klass = stringKey(table, "IOPCIClassMatch");
	bool ok = primary != nullptr && matchIds(primary, ids);
	if (ok && secondary && !matchIds(secondary, sub))
		ok = false;
	if (ok && klass && !matchIds(klass, pvClass() << 8))
		ok = false;
	// rdna4-pvgpu-match=0: the nub stays published but no driver matches it (to tell the nub's own effects from those of Apple's driver).
	uint32_t allow = 1;
	PE_parse_boot_argn("rdna4-pvgpu-match", &allow, sizeof(allow));
	const bool refused = ok && !allow;
	if (refused)
		ok = false;
	static uint32_t offered = 0;
	if (__atomic_fetch_add(&offered, 1u, __ATOMIC_RELAXED) < 40) {
		const char *cls = stringKey(table, "IOClass"), *bundle = stringKey(table, "CFBundleIdentifier");
		pvlog("match offered: %s %s (IOPCIMatch %s) -> %s", bundle ? bundle : "?", cls ? cls : "?", primary ? primary : "-",
		      ok ? "MATCH" : refused ? "no (refused: rdna4-pvgpu-match=0)" : "no");
	}
	return ok;
}

bool RDNA4PvNub::matchPropertyTable(OSDictionary *table) { PVCALL("matchPropertyTable"); return matchPci(table) && IOService::matchPropertyTable(table); }

bool RDNA4PvNub::matchPropertyTable(OSDictionary *table, SInt32 *score) { PVCALL("matchPropertyTable"); return matchPci(table) && IOService::matchPropertyTable(table, score); }

// ---- config space ----

UInt32 RDNA4PvNub::configRead32(IOPCIAddressSpace, UInt8 offset) {
	PVCALL("configRead32");
	uint32_t v = 0;
	memcpy(&v, &mConfig[offset & 0xfc], sizeof(v));
	return v;
}
UInt16 RDNA4PvNub::configRead16(IOPCIAddressSpace, UInt8 offset) {
	PVCALL("configRead16");
	uint16_t v = 0;
	memcpy(&v, &mConfig[offset & 0xfe], sizeof(v));
	return v;
}
UInt8 RDNA4PvNub::configRead8(IOPCIAddressSpace, UInt8 offset) { PVCALL("configRead8"); return mConfig[offset]; }
void RDNA4PvNub::configWrite32(IOPCIAddressSpace, UInt8 offset, UInt32 data) {
	PVCALL("configWrite32");
	if (offset >= 0x04)   // vendor/device are read-only
		memcpy(&mConfig[offset & 0xfc], &data, sizeof(data));
}
void RDNA4PvNub::configWrite16(IOPCIAddressSpace, UInt8 offset, UInt16 data) {
	PVCALL("configWrite16");
	if (offset >= 0x04)
		memcpy(&mConfig[offset & 0xfe], &data, sizeof(data));
}
void RDNA4PvNub::configWrite8(IOPCIAddressSpace, UInt8 offset, UInt8 data) {
	PVCALL("configWrite8");
	if (offset >= 0x04)
		mConfig[offset] = data;
}
UInt32 RDNA4PvNub::tahoeConfigRead(UInt32 width, UInt8 offset) {
	PVCALL("tahoeConfigRead");
	IOPCIAddressSpace sp {};
	return width == 32 ? configRead32(sp, offset) : width == 16 ? configRead16(sp, offset) : configRead8(sp, offset);
}
void RDNA4PvNub::tahoeConfigWrite(UInt32 width, UInt8 offset, UInt32 data) {
	PVCALL("tahoeConfigWrite");
	IOPCIAddressSpace sp {};
	if (width == 32)
		configWrite32(sp, offset, data);
	else if (width == 16)
		configWrite16(sp, offset, static_cast<UInt16>(data));
	else
		configWrite8(sp, offset, static_cast<UInt8>(data));
}
IOReturn RDNA4PvNub::tahoeDeviceMemoryRead(UInt8, UInt64 offset, void *data, UInt8 size) {
	PVCALL("tahoeDeviceMemoryRead");
	if (!mBar0 || !data || !size || offset > kBar0Size || size > kBar0Size - offset)   // (offset + size could wrap)
		return kIOReturnBadArgument;
	memcpy(data, static_cast<uint8_t *>(mBar0) + offset, size);
	return kIOReturnSuccess;
}
IOReturn RDNA4PvNub::tahoeDeviceMemoryWrite(UInt8, UInt64 offset, UInt64 data, UInt8 size) {
	PVCALL("tahoeDeviceMemoryWrite");
	if (!mBar0 || !size || size > 8 || offset > kBar0Size || size > kBar0Size - offset)
		return kIOReturnBadArgument;
	memcpy(static_cast<uint8_t *>(mBar0) + offset, &data, size);
	return kIOReturnSuccess;
}
IOReturn RDNA4PvNub::saveDeviceState(IOOptionBits) { PVCALL("saveDeviceState"); return kIOReturnSuccess; }
IOReturn RDNA4PvNub::restoreDeviceState(IOOptionBits) { PVCALL("restoreDeviceState"); return kIOReturnSuccess; }
UInt32 RDNA4PvNub::setConfigBits(UInt8 offset, UInt32 mask, UInt32 value) {
	PVCALL("setConfigBits");
	IOPCIAddressSpace sp {};
	const UInt32 old = configRead32(sp, offset);
	configWrite32(sp, offset, (old & ~mask) | (value & mask));
	return old;
}
bool RDNA4PvNub::setMemoryEnable(bool enable) {
	PVCALL("setMemoryEnable");
	IOPCIAddressSpace sp {};
	const UInt16 cmd = configRead16(sp, 0x04);
	configWrite16(sp, 0x04, enable ? (cmd | 0x2) : (cmd & ~0x2));
	return (cmd & 0x2) != 0;
}
bool RDNA4PvNub::setIOEnable(bool enable, bool) {
	PVCALL("setIOEnable");
	IOPCIAddressSpace sp {};
	const UInt16 cmd = configRead16(sp, 0x04);
	configWrite16(sp, 0x04, enable ? (cmd | 0x1) : (cmd & ~0x1));
	return (cmd & 0x1) != 0;
}
bool RDNA4PvNub::setBusMasterEnable(bool enable) {
	PVCALL("setBusMasterEnable");
	IOPCIAddressSpace sp {};
	const UInt16 cmd = configRead16(sp, 0x04);
	configWrite16(sp, 0x04, enable ? (cmd | 0x4) : (cmd & ~0x4));
	return (cmd & 0x4) != 0;
}
UInt32 RDNA4PvNub::findPCICapability(UInt8 capabilityID, UInt8 *offset) {
	PVCALL("findPCICapability");
	UInt8 at = mConfig[0x34] & 0xfc;
	if (offset && *offset)   // continue after the previous hit
		at = mConfig[(*offset) + 1] & 0xfc;
	for (int guard = 0; at && guard < 48; guard++) {
		if (mConfig[at] == capabilityID) {
			if (offset)
				*offset = at;
			uint32_t v = 0;
			memcpy(&v, &mConfig[at], sizeof(v));
			return v;
		}
		at = mConfig[at + 1] & 0xfc;
	}
	return 0;
}
UInt32 RDNA4PvNub::extendedFindPCICapability(UInt32 capabilityID, IOByteCount *offset) {
	PVCALL("extendedFindPCICapability");
	if (capabilityID >= 0x80000000u || capabilityID > 0xff)
		return 0;   // no extended capabilities
	UInt8 o = offset ? static_cast<UInt8>(*offset) : 0;
	const UInt32 r = findPCICapability(static_cast<UInt8>(capabilityID), &o);
	if (offset)
		*offset = o;
	return r;
}
UInt8 RDNA4PvNub::getBusNumber() { PVCALL("getBusNumber"); return 0; }
UInt8 RDNA4PvNub::getDeviceNumber() { PVCALL("getDeviceNumber"); return 0; }
UInt8 RDNA4PvNub::getFunctionNumber() { PVCALL("getFunctionNumber"); return 0; }
IODeviceMemory *RDNA4PvNub::getDeviceMemoryWithRegister(UInt8) { PVCALL("getDeviceMemoryWithRegister"); return nullptr; }
IOMemoryMap *RDNA4PvNub::mapDeviceMemoryWithRegister(UInt8 reg, IOOptionBits) {
	PVCALL("mapDeviceMemoryWithRegister");
	if (reg != 0x10 || !mBar0Desc)
		return nullptr;
	// An alias of the RAM the host polls: a second mapping of the same pages, retained for the caller.
	return mBar0Desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
}
IODeviceMemory *RDNA4PvNub::ioDeviceMemory() { PVCALL("ioDeviceMemory"); return nullptr; }
void RDNA4PvNub::ioWrite32(UInt16, UInt32, IOMemoryMap *) { PVCALL("ioWrite32");}
void RDNA4PvNub::ioWrite16(UInt16, UInt16, IOMemoryMap *) { PVCALL("ioWrite16");}
void RDNA4PvNub::ioWrite8(UInt16, UInt8, IOMemoryMap *) { PVCALL("ioWrite8");}
UInt32 RDNA4PvNub::ioRead32(UInt16, IOMemoryMap *) { PVCALL("ioRead32"); return 0xffffffff; }
UInt16 RDNA4PvNub::ioRead16(UInt16, IOMemoryMap *) { PVCALL("ioRead16"); return 0xffff; }
UInt8 RDNA4PvNub::ioRead8(UInt16, IOMemoryMap *) { PVCALL("ioRead8"); return 0xff; }
bool RDNA4PvNub::hasPCIPowerManagement(IOOptionBits) { PVCALL("hasPCIPowerManagement"); return false; }
IOReturn RDNA4PvNub::enablePCIPowerManagement(IOOptionBits) { PVCALL("enablePCIPowerManagement"); return kIOReturnUnsupported; }

// ---- interrupts: the nub is its own interrupt controller; the host side calls the handler ----

IOReturn RDNA4PvNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon) {
	PVCALL("registerInterrupt");
	if (source < 0 || source >= kMaxInterrupts || !handler)
		return kIOReturnBadArgument;
	IOLockLock(mLock);
	const bool busy = mInt[source].registered;
	if (!busy) {
		mInt[source].target = target;
		mInt[source].handler = handler;
		mInt[source].refCon = refCon;
		mInt[source].registered = true;
		mInt[source].enabled = false;
	}
	IOLockUnlock(mLock);
	pvlog("interrupt %d registered%s", source, busy ? " (refused: already registered)" : "");
	return busy ? kIOReturnNoResources : kIOReturnSuccess;
}
IOReturn RDNA4PvNub::unregisterInterrupt(int source) {
	PVCALL("unregisterInterrupt");
	if (source < 0 || source >= kMaxInterrupts)
		return kIOReturnBadArgument;
	IOLockLock(mLock);
	mInt[source] = Interrupt();
	IOLockUnlock(mLock);
	pvlog("interrupt %d unregistered", source);
	return kIOReturnSuccess;
}
IOReturn RDNA4PvNub::getInterruptType(int source, int *type) {
	PVCALL("getInterruptType");
	if (source < 0 || source >= kMaxInterrupts || !type)
		return kIOReturnBadArgument;
	*type = kIOInterruptTypeEdge;   // MSI
	return kIOReturnSuccess;
}
IOReturn RDNA4PvNub::enableInterrupt(int source) {
	PVCALL("enableInterrupt");
	if (source < 0 || source >= kMaxInterrupts)
		return kIOReturnBadArgument;
	IOLockLock(mLock);
	mInt[source].enabled = true;
	const bool pending = mInt[source].pending;
	mInt[source].pending = false;
	IOLockUnlock(mLock);
	if (pending)
		raiseInterrupt(source);
	return kIOReturnSuccess;
}
IOReturn RDNA4PvNub::disableInterrupt(int source) {
	PVCALL("disableInterrupt");
	if (source < 0 || source >= kMaxInterrupts)
		return kIOReturnBadArgument;
	IOLockLock(mLock);
	mInt[source].enabled = false;
	IOLockUnlock(mLock);
	return kIOReturnSuccess;
}
IOReturn RDNA4PvNub::causeInterrupt(int source) { PVCALL("causeInterrupt"); return raiseInterrupt(source) ? kIOReturnSuccess : kIOReturnNotReady; }

void pvgpu::routeGlPages(KernelPatcher &patcher) { routeGlPagesNow(patcher); }

bool pvPresent(uint32_t port, uint32_t sid)
{
	return RDNA4PvHost::display(port, sid);
}

IOReturn pvPresentSource(const void *client, uint32_t sid, uint64_t handle)
{
	if (!client || !sid)
		return kIOReturnBadArgument;

	IOReturn r = handle ? kIOReturnNoResources : kIOReturnSuccess;

	IOLockLock(gSourceLock);
	ensureSourcesInitLocked();
	for (int16_t idx = gSourceBuckets[sourceBucket(sid)]; idx >= 0;) {   // the surface's source before (any client's) gone
		const int16_t next = gSourceHashNext[idx];
		if (gSources[idx].sid == sid)
			retireSourceLocked(idx);
		idx = next;
	}
	if (handle && allocSourceLocked({sid, client, handle, 0, 0, 0, 0, false, 0, false}) >= 0)
		r = kIOReturnSuccess;
	IOLockUnlock(gSourceLock);

	return r;
}

IOReturn pvShareSource(const void *client, uint32_t sid, uint64_t handle, uint64_t import, uint32_t seed)
{
	if (!client || !sid)
		return kIOReturnBadArgument;

	if (handle) {
		// The caller's own import of the surface (its pages mapped in its task: it has the surface) at the surface's first page: no one
		// shares a surface it cannot reach, so no app puts its pixels in place of another's
		void *s = retainSurface(sid);
		IOMemoryDescriptor *md = s ? gSurfaceFns.memory(s) : nullptr;
		uint64_t phys = 0;
		if (md && md->prepare() == kIOReturnSuccess) {
			IOByteCount length = 0;
			phys = md->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
			md->complete();
		}
		if (s)
			static_cast<OSObject *>(s)->release();
		const uint64_t mine = phys && gCompute ? gCompute->rtHostFirstPhys(client, import) : 0;
		if (!phys || mine != phys) {
			static uint32_t logged;
			if (logged++ < 8)
				pvlog("share: IOSurface %u refused: its memory at 0x%llx, the caller's import (0x%llx) at 0x%llx", sid, phys, import, mine);
			return kIOReturnNotPermitted;
		}
	}

	IOReturn r = handle ? kIOReturnNoResources : kIOReturnSuccess;

	IOLockLock(gSourceLock);
	ensureSourcesInitLocked();
	const uint32_t bucket = sourceBucket(sid);
	for (int16_t idx = gSourceBuckets[bucket]; idx >= 0; idx = gSourceHashNext[idx])   // another client's (WindowServer's) stays: refused
		if (handle && gSources[idx].sid == sid && gSources[idx].client != client) {
			IOLockUnlock(gSourceLock);
			return kIOReturnExclusiveAccess;
		}
	for (int16_t idx = gSourceBuckets[bucket]; idx >= 0;) {   // the caller's before gone
		const int16_t next = gSourceHashNext[idx];
		if (gSources[idx].sid == sid && gSources[idx].client == client)
			retireSourceLocked(idx);
		idx = next;
	}
	if (handle && allocSourceLocked({sid, client, handle, 0, 0, 0, 0, false, seed, true}) >= 0)
		r = kIOReturnSuccess;
	IOLockUnlock(gSourceLock);

	return r;
}

// An app's shared drawable (pvShareSource) of surface `sid` while its seed is still `seed`, other than the caller's: identified by its token
// (0: none).
static uint64_t appSourceLocked(const void *client, uint32_t sid, uint32_t seed, const void **owner, uint64_t *clientHandle)
{
	ensureSourcesInitLocked();
	for (int16_t idx = gSourceBuckets[sourceBucket(sid)]; idx >= 0; idx = gSourceHashNext[idx]) {
		const PresentSource &p = gSources[idx];
		if (p.sid == sid && p.app && !p.dead && p.seed == seed && p.client != client) {
			if (owner)
				*owner = p.client;
			if (clientHandle)
				*clientHandle = p.clientHandle;
			return (static_cast<uint64_t>(idx + 1) << 48) ^ p.clientHandle;
		}
	}
	return 0;
}

uint64_t pvSourceToken(const void *client, uint32_t sid, uint32_t seed)
{
	IOLockLock(gSourceLock);
	const uint64_t token = appSourceLocked(client, sid, seed, nullptr, nullptr);
	IOLockUnlock(gSourceLock);
	return token;
}

IOReturn pvMapSource(const void *client, uint32_t sid, uint32_t seed, uint64_t &handle, uint64_t &gpu, uint64_t &bytes, uint64_t &token)
{
	const void *owner = nullptr;
	uint64_t clientHandle = 0;

	IOLockLock(gSourceLock);
	token = appSourceLocked(client, sid, seed, &owner, &clientHandle);
	IOLockUnlock(gSourceLock);
	if (!token || !gCompute)
		return kIOReturnNotFound;
	// (the app freeing it meanwhile: the handle's generation no longer matches, refused; freed afterwards: kept while this maps it)
	return gCompute->rtMapClientVram(client, owner, clientHandle, handle, gpu, bytes);
}

void pvPresentSourcesOf(const void *client)
{
	IOLockLock(gSourceLock);
	ensureSourcesInitLocked();
	for (int16_t idx = gSourceActiveHead; idx >= 0;) {
		const int16_t next = gSourceListNext[idx];
		if (gSources[idx].client == client)
			retireSourceLocked(idx);
		idx = next;
	}
	IOLockUnlock(gSourceLock);
}
