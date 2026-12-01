//
//  jpeg.cpp
//  AMDRadeonRDNA4
//
//  The JPEG decoder (JPEG 5.0.0, beside VCN 5.0.0), started with static power gating (jpeg_v5_0_0_start without
//  AMD_PG_SUPPORT_JPEG_DPG, which amdgpu's own ring reset uses on these chips), its ring rung by doorbell. Runs at the end
//  of stageVcn, once the MM hub translates the clients' address spaces (rdna4-vcn=1). docs/jpeg-plan.md.
//  amdgpu's default here, dynamic power gating with the register writes handed to the PSP (jpeg_v5_0_0_start_dpg_mode),
//  ran the ring but the decoder wrote nothing (card, 2026-11-29: picture buffers left as they were).
//
//  The ring's packets are amdgpu's (jpeg_v4_0_3_dec_ring_*, which jpeg_v5_0_0 uses). A client's command buffer is
//  checked and copied into the kext's memory first (N48N::Client::submit, as amdgpu_jpeg_dec_parse_cs), so the ring
//  fetches it in address space 0; only the decoder's own reads and writes go through the client's (UVD_LMI_JPEG_VMID).
//
//  Registers: lib/linux/drivers/gpu/drm/amd/include/asic_reg/vcn/vcn_5_0_0_offset.h (BASE_IDX 1; JPEG shares VCN's
//  base). The packets' register numbers are the block's internal ones (jpeg_v4_0_3.h, jpeg_v2_0.h).
//

#include "compute.hpp"
#include "klog.hpp"
#include "n48n.hpp"
#include "trial.hpp"
#include <IOKit/IOLib.h>

#define JLOG(fmt, ...)  rdna4Log("AMDRadeonRDNA4: jpeg: " fmt "\n", ## __VA_ARGS__)

namespace {
using GfxReg::Reg;
constexpr uint16_t kHwVcn = 12;
constexpr uint32_t kBad = 0xFFFFFFFF;

constexpr Reg DldoConfig { 1, 0x0000 }, DldoStatus { 1, 0x0001 }, PowerStatus { 1, 0x0003 }, DbCtrl { 1, 0x0068 };
constexpr Reg Pitch { 1, 0x0603 }, RbWptr { 1, 0x0640 }, RbCntl { 1, 0x0641 }, Status { 1, 0x0649 }, RbRptr { 1, 0x064a };
constexpr Reg RbSize { 1, 0x0653 }, RbVmid { 1, 0x0665 }, RbBarLo { 1, 0x0669 }, RbBarHi { 1, 0x066a };
constexpr Reg CgcGate { 1, 0x0720 }, CgcCtrl { 1, 0x0721 }, AddrConfig { 1, 0x060a }, JmiCntl { 1, 0x06ce }, SysIntEn { 1, 0x0701 };
constexpr Reg JpegCntl { 1, 0x05c0 }, JpegRbWptr { 1, 0x05c2 }, JpegRbRptr { 1, 0x05c3 }, IntStat { 1, 0x05cb };
constexpr Reg TierStatus { 1, 0x05cf }, OutbufWptr { 1, 0x0601 }, JpegVmid { 1, 0x0666 }, ReadLo { 1, 0x0672 }, WriteLo { 1, 0x0674 };
constexpr Reg IbBufStatus { 1, 0x064c }, IbSizeUpdate { 1, 0x064d };

constexpr uint32_t kPowerAntiHang = 0x1;                                      // UVD_JPEG_POWER_STATUS
constexpr uint32_t kOno1On = 1u << 4, kOno1Off = 2u << 4, kOno1Status = 1u << 2;   // UVD_IPX_DLDO_CONFIG / _STATUS
constexpr uint32_t kCgcDecMode = 0x10000, kCgcEncMode = 0x1000000;           // JPEG_CGC_CTRL JPEG0_DEC_MODE, JPEG_ENC_MODE
constexpr uint32_t kCgcGateAll = 0x1 | 0x100 | 0x200 | 0x400;                // JPEG_CGC_GATE JPEG0_DEC, JPEG_ENC, JMCIF, JRBBM
constexpr uint32_t kJmiSoftReset = 0x1, kSysIntDjrbc0 = 0x100;
constexpr uint32_t kDecodeDone = 0x2;                                         // UVD_JPEG_TIER_STATUS DECODE_DONE
constexpr uint32_t kSmuPowerUpJpeg = 0x2c, kSmuPowerDownJpeg = 0x2d;           // PPSMC_MSG_PowerUpJpeg, _PowerDownJpeg (smu_v14_0_2_ppsmc.h)
constexpr uint32_t kDoorbell = (0x188u << 1) + 1;                             // (AMDGPU_NAVI10_DOORBELL64_VCN0_1 << 1) + 1
constexpr uint32_t kDbEn = 0x40000000;                                        // VCN_JPEG_DB_CTRL EN

// Internal register numbers the packets name.
constexpr uint32_t kIpPitch = 0x4043, kIpGpcomCmd = 0x404d, kIpGpcomData0 = 0x404e, kIpGpcomData1 = 0x404f;
constexpr uint32_t kIpIbVmid = 0x40a4, kIpJpegVmid = 0x40a6, kIpFenceLo = 0x40ab, kIpFenceHi = 0x40ac;
constexpr uint32_t kIpIbLo = 0x40b6, kIpIbHi = 0x40b7, kIpIbSize = 0x4082, kIpRingRdLo = 0x42d4, kIpRingRdHi = 0x42d5;
constexpr uint32_t kIpCondTimer = 0x4085, kIpRefData = 0x4084, kIpStatus = 0x4089;
constexpr uint32_t kIpIbCondTimer = 0x408e, kIpIbRefData = 0x408f, kIpIbWriteLo = 0x40b8, kIpIbWriteHi = 0x40b9;
constexpr uint32_t kIpExternalReg = 0x1bfff, kExternalWriteAddr = 0x18000;
constexpr uint32_t kMmhubDeepSleepIb = 0x69004;   // PCTL0__MMHUB_DEEPSLEEP_IB on MMHUB 4.1.0 (jpeg_v4_0_3_dec_ring_insert_start)

constexpr uint32_t pkt(uint32_t reg, uint32_t cond = 0, uint32_t type = 0) { return (reg & 0x3ffff) | (cond & 0xf) << 24 | (type & 0xf) << 28; }
constexpr uint32_t kNop = 0x60000000;               // PACKETJ type 6
constexpr uint32_t kRingDw = 1024, kRingMask = kRingDw - 1, kAlignDw = 16;   // amdgpu_ring_init(512) x 2 submissions; align_mask 0xf
} // namespace

// Whether the ring has run every job and the decoder has finished the last client job's picture. The ring cannot tell:
// its fence comes as soon as the command buffer has been read, as no conditional wait (PACKETJ type 3) in a command buffer
// blocks on this block (card, 2026-11-29: a wait that is never met passes at once, with any timer value), so
// the picture is still being written when the fence lands and the next job's soft reset would cut it short. So the CPU
// reads UVD_JPEG_TIER_STATUS, and one decode runs at a time. ponytail: not reliable yet. A soft reset from the CPU does
// not clear DECODE_DONE, and whether a job's own packets clear it before its fence lands varied between boots: some
// pictures were read back before they were written (card, 2026-11-29, docs/jpeg-plan.md). A completion the CPU can trust
// (a status the decoder writes to memory, or the JPEG interrupt) is the next step.
bool RDNA4Compute::jpegIdle() {
	if (*poolDw(kJpegOffset + kJpegFence) != jpegSerial)
		return false;
	if (jpegDecoding) {
		const uint32_t tier = rd(kHwVcn, TierStatus);
		if (jpegTierLogged < 6) {
			jpegTierLogged++;
			uint64_t now = 0;
			absolutetime_to_nanoseconds(mach_absolute_time(), &now);
			JLOG("job %u fenced (seen %llu us after its doorbell), TIER_STATUS 0x%08x", jpegSerial, (now - jpegSubmitNs) / 1000, tier);
		}
		if (jpegDonePoll && (tier == kBad || !(tier & kDecodeDone)))
			return false;
		jpegDecoding = false;
	}
	return true;
}

// One job on the ring, as amdgpu_ib_schedule puts it there: insert_start, emit_ib (fetched in address space 0,
// decoding in `vmid`'s), the client's fence (if `fenceMc`), the kext's own, insert_end, padded to 16 dwords. The command
// buffer is copied into the kext's one slot first (free: the last job has finished, jpegIdle).
uint32_t RDNA4Compute::jpegSubmit(uint32_t vmid, const uint32_t *words, uint32_t dwords, uint64_t fenceMc, uint32_t sequence) {
	static_assert(kJpegIbMaxDw == N48N::kJpegMaxIbDwords, "a slot holds the longest command buffer N48N takes");
	if (!jpegReady)
		return N48N::kNotReady;
	if (!dwords || dwords > kJpegIbMaxDw || vmid > 15)
		return N48N::kBadArgument;
	if (!jpegIdle()) {   // (one job at a time, jpegIdle)
		// A picture still not done 3 s after its job went on (a decoder that met an error stops without DECODE_DONE, card
		// 2026-11-29) is given up even if its client is not waiting for it: the block is reset.
		uint64_t now = 0;
		absolutetime_to_nanoseconds(mach_absolute_time(), &now);
		if (now - jpegSubmitNs < 3000000000ull)
			return N48N::kBusy;
		jpegReset("a picture not done in 3 s");
		if (!jpegReady)
			return N48N::kNotResponding;
	}
	if (vmid && jpegLogged < 8) {   // the decoder's state the previous job left (the first client jobs of a boot)
		jpegLogged++;
		auto r = [&](const Reg &g) { return rd(kHwVcn, g); };
		JLOG("before job %u (address space %u): TIER_STATUS 0x%08x INT_STAT 0x%08x CNTL 0x%08x bitstream rptr 0x%x wptr 0x%x OUTBUF_WPTR 0x%x JPEG_VMID 0x%x "
		     "read 0x%08x write 0x%08x JRBC_STATUS 0x%08x", jpegSerial + 1, vmid, r(TierStatus), r(IntStat), r(JpegCntl), r(JpegRbRptr), r(JpegRbWptr),
		     r(OutbufWptr), r(JpegVmid), r(ReadLo), r(WriteLo), r(Status));
		logMmhubFault();
	}
	const uint32_t serial = jpegSerial + 1, slot = kJpegOffset + kJpegIb;
	for (uint32_t i = 0; i < dwords; i++)
		*poolDw(slot + i * 4) = words[i];
	const uint64_t ib = poolMc(slot), ring = poolMc(kJpegOffset + kJpegRing), own = poolMc(kJpegOffset + kJpegFence);
	uint32_t at = jpegWp;
	auto put = [&](uint32_t reg, uint32_t v) {
		*poolDw(kJpegOffset + kJpegRing + (at++ & kRingMask) * 4) = reg;
		*poolDw(kJpegOffset + kJpegRing + (at++ & kRingMask) * 4) = v;
	};
	auto fence = [&](uint64_t mc, uint32_t seq) {   // jpeg_v4_0_3_dec_ring_emit_fence
		put(pkt(kIpGpcomData0), seq), put(pkt(kIpGpcomData1), seq);
		put(pkt(kIpFenceLo), static_cast<uint32_t>(mc)), put(pkt(kIpFenceHi), static_cast<uint32_t>(mc >> 32));
		put(pkt(kIpGpcomCmd), 0x8), put(pkt(kIpGpcomCmd, 0, 4), 0);
		put(pkt(0, 0, 6), 0), put(pkt(0, 0, 6), 0), put(pkt(0, 0, 7), 0);
	};
	put(pkt(kIpExternalReg), kMmhubDeepSleepIb), put(pkt(kExternalWriteAddr), 0x80010000);   // insert_start
	const uint32_t v = vmid | vmid << 4 | vmid << 8;
	put(pkt(kIpIbVmid), 0), put(pkt(kIpJpegVmid), v);                                    // emit_ib (with parse_cs: IB VMID 0)
	put(pkt(kIpIbLo), static_cast<uint32_t>(ib)), put(pkt(kIpIbHi), static_cast<uint32_t>(ib >> 32));
	put(pkt(kIpIbSize), dwords);
	put(pkt(kIpRingRdLo), static_cast<uint32_t>(ring)), put(pkt(kIpRingRdHi), static_cast<uint32_t>(ring >> 32));
	put(pkt(0, 0, 2), 0);
	put(pkt(kIpCondTimer), 0x01400200), put(pkt(kIpRefData), 0x2), put(pkt(kIpStatus, 3, 3), 0x2);
	if (fenceMc)
		fence(fenceMc, sequence);
	fence(own, serial);
	put(pkt(kIpExternalReg), kMmhubDeepSleepIb), put(pkt(kExternalWriteAddr), 0x00010000);   // insert_end
	while (at & (kAlignDw - 1))
		put(kNop, 0);
	jpegWp = at & kRingMask;
	jpegSerial = serial;
	jpegDecoding = vmid != 0;   // (the boot's IB test decodes nothing)
	absolutetime_to_nanoseconds(mach_absolute_time(), &jpegSubmitNs);
	flushHdp();
	reinterpret_cast<volatile uint32_t *>(doorbells)[kDoorbell] = jpegWp;
	return N48N::kSuccess;
}

// jpeg_v5_0_0_start, static: amdgpu_dpm_enable_jpeg, the ONO1 island on and the anti-hang mechanism off
// (jpeg_v5_0_0_disable_power_gating), all clocks on, the tiling config, the JPEG memory interface out of reset, JRBC's
// interrupt, then the ring (empty, at write pointer 0).
bool RDNA4Compute::jpegStart() {
	auto r = [&](const Reg &g) { return rd(kHwVcn, g); };
	auto w = [&](const Reg &g, uint32_t v) { wr(kHwVcn, g, v); };
	uint32_t ret = 0;
	const uint32_t sr = smuSend(kSmuPowerUpJpeg, 0 << 16, ret, 1000);
	if (sr != 1 || r(PowerStatus) == kBad) {
		JLOG("SMU PowerUpJpeg: 0x%02x, POWER_STATUS 0x%08x: not started", sr, r(PowerStatus));
		return false;
	}
	w(DldoConfig, kOno1On);
	uint32_t us = 0;
	for (; us < 10000 && (r(DldoStatus) & kOno1Status); us += 10)
		IODelay(10);
	w(PowerStatus, r(PowerStatus) & ~kPowerAntiHang);
	w(CgcGate, 0);
	w(CgcCtrl, r(CgcCtrl) & ~(kCgcDecMode | kCgcEncMode));
	w(AddrConfig, rd(IpDiscovery::HwGc, GfxReg::GbAddrConfig));
	w(JmiCntl, r(JmiCntl) & ~kJmiSoftReset);
	w(SysIntEn, r(SysIntEn) | kSysIntDjrbc0);
	JLOG("powered (ONO1 %s after %u us): POWER_STATUS 0x%08x DLDO_STATUS 0x%08x CGC_CTRL 0x%08x JMI_CNTL 0x%08x", us < 10000 ? "on" : "NOT on",
	     us, r(PowerStatus), r(DldoStatus), r(CgcCtrl), r(JmiCntl));

	const uint64_t ring = poolMc(kJpegOffset + kJpegRing);
	w(DbCtrl, kDoorbell << 2 | kDbEn);
	w(RbVmid, 0);
	w(RbCntl, 0x3);   // (RB_NO_FETCH, RB_RPTR_WR_EN)
	w(RbBarLo, static_cast<uint32_t>(ring)), w(RbBarHi, static_cast<uint32_t>(ring >> 32));
	w(RbRptr, 0), w(RbWptr, 0);
	w(RbCntl, 0x2);
	w(RbSize, kRingDw);
	jpegWp = r(RbWptr) & kRingMask;
	return true;
}

// jpeg_v5_0_0_ring_reset as amdgpu does it on these chips (static path): the JPEG memory interface reset, clocks gated, the
// ONO1 island off, PowerDownJpeg, then started again. Every job on the ring is dropped: the kext's fence is moved to the
// last job so its slots are free, and the clients' fences are never written (N48N counts their work lost).
void RDNA4Compute::jpegReset(const char *why) {
	auto r = [&](const Reg &g) { return rd(kHwVcn, g); };
	auto w = [&](const Reg &g, uint32_t v) { wr(kHwVcn, g, v); };
	JLOG("reset (%s): INT_STAT 0x%08x CNTL 0x%08x bitstream rptr 0x%x wptr 0x%x JRBC_STATUS 0x%08x rptr 0x%x wptr 0x%x", why, r(IntStat),
	     r(JpegCntl), r(JpegRbRptr), r(JpegRbWptr), r(Status), r(RbRptr), jpegWp);
	jpegReady = false;
	w(JmiCntl, r(JmiCntl) | kJmiSoftReset);
	w(CgcCtrl, r(CgcCtrl) | kCgcDecMode);
	w(CgcGate, r(CgcGate) | kCgcGateAll);
	w(PowerStatus, r(PowerStatus) | kPowerAntiHang);
	w(DldoConfig, kOno1Off);
	for (uint32_t us = 0; us < 10000 && !(r(DldoStatus) & kOno1Status); us += 10)
		IODelay(10);
	uint32_t ret = 0;
	(void)smuSend(kSmuPowerDownJpeg, 0 << 16, ret, 1000);
	*poolDw(kJpegOffset + kJpegFence) = jpegSerial;
	flushHdp();
	jpegDecoding = false;
	jpegReady = jpegStart();
	JLOG("reset: %s", jpegReady ? "the queue takes work again" : "FAILED, the JPEG queue is off until the next boot");
}

void RDNA4Compute::stageJpeg() {
	jpegReady = false;
	auto r = [&](const Reg &g) { return rd(kHwVcn, g); };
	auto w = [&](const Reg &g, uint32_t v) { wr(kHwVcn, g, v); };
	if (kJpegOffset + kJpegBytes > pool.size) {
		JLOG("no room in the pool");
		return;
	}
	for (uint32_t off = 0; off < kJpegBytes; off += 4)
		*poolDw(kJpegOffset + off) = 0;
	flushHdp();
	trail("vcn: jpeg start");
	JLOG("before the start: POWER_STATUS 0x%08x DLDO_STATUS 0x%08x JMI_CNTL 0x%08x", r(PowerStatus), r(DldoStatus), r(JmiCntl));
	if (!jpegStart())
		return;
	jpegSerial = 0;
	jpegReady = true;

	// amdgpu_jpeg_dec_ring_test_ib: an IB that writes the pitch register, then a fence, then the register read back.
	trail("vcn: jpeg IB test");
	// (0xdeadbeef is what this block's registers read as while it is gated, so the IB writes another value.)
	w(Pitch, 0xcafedead);
	const uint32_t cpuWrite = r(Pitch);
	uint32_t ib[16] = { pkt(kIpPitch), 0x4a504547 };
	for (uint32_t i = 2; i < 16; i += 2)
		ib[i] = kNop, ib[i + 1] = 0;
	const uint32_t sub = jpegSubmit(0, ib, 16, 0, 0);
	uint32_t waited = 0;
	for (; sub == N48N::kSuccess && waited < 1000000 && *poolDw(kJpegOffset + kJpegFence) != jpegSerial; waited += 10)
		IODelay(10);
	const bool ok = sub == N48N::kSuccess && *poolDw(kJpegOffset + kJpegFence) == jpegSerial && r(Pitch) == 0x4a504547;
	JLOG("IB test: %s (fence %u after %u us; pitch 0x%08x after the CPU's 0x%08x, rptr 0x%x wptr 0x%x, JRBC_STATUS 0x%08x)", ok ? "PASS" : "FAIL",
	     *poolDw(kJpegOffset + kJpegFence), waited, r(Pitch), cpuWrite, r(RbRptr), jpegWp, r(Status));
	jpegReady = ok;
	uint32_t poll = 1;
	jpegDonePoll = !Trial::bootArg("rdna4-jpegdonepoll", poll) || poll;
	if (!jpegDonePoll)
		JLOG("DECODE_DONE not read: a job is done when its fence is in (rdna4-jpegdonepoll=0)");
	uint32_t probe = 0;
	if (ok && Trial::bootArg("rdna4-jpegprobe", probe) && probe)
		jpegProbe();
	const char *result = "IB test failed";
	if (ok)
		result = jpegReady ? "IB test passed" : "IB test passed, probe reset failed";
	env.owner->setProperty("Compute,JPEG", result);
	trail("vcn: jpeg done");
}

// rdna4-jpegprobe=1, at boot after the IB test, kext only (docs/jpeg-plan.md, "The kext's completion"). Three questions,
// logged as "jpeg: probe ...", then the block is reset so the clients' queue starts clean:
//  A. Does the ring fence while its IB still waits? An IB whose wait is never met (finite timer) and then writes a marker
//     to the pitch. JRBC_STATUS before the job, and at the fence: the IB's remaining size, buffer status, the pitch;
//     then when (if) the marker lands.
//  B. Does GPCOM_CMD 8 from inside an IB write GPCOM_DATA0 to the IB's write address (LMI_JRBC_IB_MEM_WR_64BIT_BAR)?
//  C. Can the CPU write UVD_JPEG_OUTBUF_WPTR (1, then 0, each read back)?
void RDNA4Compute::jpegProbe() {
	auto r = [&](const Reg &g) { return rd(kHwVcn, g); };
	auto w = [&](const Reg &g, uint32_t v) { wr(kHwVcn, g, v); };
	auto fenced = [&](uint32_t limitUs) {
		uint32_t us = 0;
		for (; us < limitUs && *poolDw(kJpegOffset + kJpegFence) != jpegSerial; us += 10)
			IODelay(10);
		return us;
	};
	auto pad = [](uint32_t *ib, uint32_t n) {
		for (; n < 16; n += 2)
			ib[n] = kNop, ib[n + 1] = 0;
	};
	constexpr uint32_t kMarker = 0x50524f42, kSeen = 0x53454e44, kTimer = 0x00ffffff;   // (no continuous poll: the wait ends)
	trail("vcn: jpeg probe");

	// A.
	w(Pitch, 0xcafedead);
	uint32_t a[16] = { pkt(kIpIbRefData), 0x12345678, pkt(kIpIbCondTimer), kTimer, pkt(kIpPitch, 3, 3), 0xffffffff, pkt(kIpPitch), kMarker };
	pad(a, 8);
	const uint32_t before = r(Status);
	if (jpegSubmit(0, a, 16, 0, 0) != N48N::kSuccess) {
		JLOG("probe: A not submitted");
	} else {
		const uint32_t us = fenced(1000000);
		const uint32_t left = r(IbSizeUpdate), buf = r(IbBufStatus), st = r(Status), pitch = r(Pitch);
		JLOG("probe A: JRBC_STATUS 0x%08x before; fence %s after %u us: IB_SIZE_UPDATE 0x%08x IB_BUF_STATUS 0x%08x JRBC_STATUS 0x%08x pitch 0x%08x",
		     before, *poolDw(kJpegOffset + kJpegFence) == jpegSerial ? "in" : "NOT in", us, left, buf, st, pitch);
		uint32_t ms = 0;
		for (; ms < 3000 && r(Pitch) != kMarker; ms++)
			IOSleep(1);
		const uint32_t later = r(Pitch);
		JLOG("probe A: marker %s after %u ms more: IB_SIZE_UPDATE 0x%08x IB_BUF_STATUS 0x%08x JRBC_STATUS 0x%08x pitch 0x%08x",
		     later == kMarker ? "written" : "NOT written", ms, r(IbSizeUpdate), r(IbBufStatus), r(Status), later);
		const char *verdict = "the IB never finished";
		if (pitch == kMarker)
			verdict = "the ring waited for the IB, whose wait gave up when its timer ran out (the fence's time above)";
		else if (later == kMarker)
			verdict = "the ring fenced while the IB still waited (the IB's wait holds, the ring's does not)";
		JLOG("probe A: %s", verdict);
	}
	jpegReset("probe A done");
	if (!jpegReady)
		return;

	// B.
	const uint32_t slotOff = kJpegOffset + kJpegFence + 8;
	*poolDw(slotOff) = 0;
	flushHdp();
	const uint64_t slot = poolMc(slotOff);
	uint32_t b[16] = { pkt(kIpGpcomData0), kSeen, pkt(kIpGpcomData1), kSeen, pkt(kIpIbWriteLo), static_cast<uint32_t>(slot),
	                   pkt(kIpIbWriteHi), static_cast<uint32_t>(slot >> 32), pkt(kIpGpcomCmd), 0x8 };
	pad(b, 10);
	if (jpegSubmit(0, b, 16, 0, 0) != N48N::kSuccess) {
		JLOG("probe: B not submitted");
	} else {
		const uint32_t us = fenced(1000000);
		uint32_t ms = 0;
		for (; ms < 100 && *poolDw(slotOff) != kSeen; ms++)
			IOSleep(1);
		JLOG("probe B: fence %s after %u us; the IB's own fence %s (0x%08x, %u ms after); JRBC_STATUS 0x%08x",
		     *poolDw(kJpegOffset + kJpegFence) == jpegSerial ? "in" : "NOT in", us, *poolDw(slotOff) == kSeen ? "WRITTEN" : "not written",
		     *poolDw(slotOff), ms, r(Status));
	}

	// C.
	const uint32_t was = r(OutbufWptr);
	w(OutbufWptr, 1);
	const uint32_t one = r(OutbufWptr);
	w(OutbufWptr, 0);
	const uint32_t zero = r(OutbufWptr);
	w(OutbufWptr, was);
	JLOG("probe C: OUTBUF_WPTR 0x%08x; 0x%08x after the CPU wrote 1, 0x%08x after 0 (%s); 0x%08x put back", was, one, zero,
	     one == 1 && zero == 0 ? "writable" : "not writable", r(OutbufWptr));
	jpegReset("probe done");
}
