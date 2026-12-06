//
//  vcn.cpp
//  AMDRadeonRDNA4
//
//  rdna4-vcn=1: the video engine (VCN 5.0.0, instance 0) started the way amdgpu starts it
//  on these chips, with dynamic power gating (vcn_v5_0_0_start_dpg_mode), and its unified queue tested the way
//  amdgpu_vcn_enc_ring_test_ring does: one END command, then the read pointer must move.
//  Step 0 of docs/vcn-plan.md; nothing uses the queue yet.
//
//  Order as amdgpu's: the firmware goes to the PSP after the RLC autoload (AMDGPU_UCODE_ID_VCN
//  comes after RLC_G in psp_load_non_psp_fw), so this runs after stage 3. With PSP-loaded
//  firmware amdgpu hands the DPG register writes to the PSP (indirect_sram), and the queue
//  rings by doorbell; both as here. Card-verified 2026-11-28 (ring test passes).
//
//  Registers: lib/linux/drivers/gpu/drm/amd/include/asic_reg/vcn/vcn_5_0_0_offset.h, all BASE_IDX 1.
//  Shared memory: struct amdgpu_vcn5_fw_shared (amdgpu_vcn.h), offsets computed on the host.
//

#include "compute.hpp"
#include "gpuvm.hpp"
#include "klog.hpp"
#include "n48n.hpp"
#include <IOKit/IOLib.h>

#define CLOG(fmt, ...)  rdna4Log("AMDRadeonRDNA4: vcn: " fmt "\n", ## __VA_ARGS__)

#ifndef AMDRadeonRDNA4_NO_FIRMWARE
extern "C" const uint8_t rdna4_fw_vcn[], rdna4_fw_vcn_end[];
#endif

namespace {
using GfxReg::Reg;
constexpr uint16_t kHwVcn = 12;   // VCN_HWID (soc15_hw_ip.h)
constexpr uint32_t kBad = 0xFFFFFFFF;   // what rd() returns for a register it cannot reach

constexpr Reg DldoStatus   { 1, 0x0001 }, PowerStatus { 1, 0x0002 };
constexpr Reg AddrConfig   { 1, 0x0042 }, Rb1DbCtrl   { 1, 0x0072 }, RbEnable    { 1, 0x0085 };
constexpr Reg RbRptr       { 1, 0x00ac }, RbWptr      { 1, 0x00ad }, MastIntEn   { 1, 0x0121 };
constexpr Reg RbBaseLo     { 1, 0x012a }, RbBaseHi    { 1, 0x012b }, RbSize      { 1, 0x012c };
constexpr Reg Status       { 1, 0x0183 };
constexpr Reg CacheOff0    { 1, 0x01c0 }, CacheSize0  { 1, 0x01c1 }, CacheOff1   { 1, 0x01c2 };
constexpr Reg CacheSize1   { 1, 0x01c3 }, CacheOff2   { 1, 0x01c4 }, CacheSize2  { 1, 0x01c5 };
constexpr Reg NcOff0       { 1, 0x01d2 }, NcSize0     { 1, 0x01d3 }, VcpuCntl    { 1, 0x01d6 };
constexpr Reg Nc0Lo        { 1, 0x02cb }, Nc0Hi       { 1, 0x02cc }, Cache0Lo    { 1, 0x02cf };
constexpr Reg Cache0Hi     { 1, 0x02d0 }, Cache1Lo    { 1, 0x02fb }, Cache1Hi    { 1, 0x02fc };
constexpr Reg Cache2Lo     { 1, 0x02ff }, Cache2Hi    { 1, 0x0300 }, LmiCtrl2    { 1, 0x032e };
constexpr Reg LmiCtrl      { 1, 0x0330 };

constexpr uint32_t kVcpuClkEn = 0x200, kVcpuBlkRst = 0x10000000, kMastIntVcpu = 0x2, kRb1En = 0x4;
constexpr uint32_t kPrbTimeout = 0xffu << 20;                                    // UVD_VCPU_CNTL PRB_TIMEOUT_VAL
constexpr uint32_t kPowerStatus = 0x1, kPgMode = 0x4, kPgEn = 0x100;             // UVD_POWER_STATUS
// UVD_LMI_CTRL: WRITE_CLEAN_TIMER_EN, REQ_MODE, CRC_RESET, MASK_MC_URGENT, (VCPU_)DATA_COHERENCY_EN, WRITE_CLEAN_TIMER 8, 0x100000
constexpr uint32_t kLmiCtrlDpg = 0x100 | 0x200 | 0x4000 | 0x1000 | 0x2000 | 0x200000 | 8 | 0x100000;
constexpr uint32_t kLmiCtrl2Dpg = 0x1fu << 17;                                    // RE_OFLD_MIF_WR_REQ_NUM
constexpr uint32_t kSramDw = 64 * 2;                                              // amdgpu's DPG SRAM buffer: 64 writes
constexpr GfxReg::Reg kNbifS2aDoorbell4 { 2, 0x01cf };                            // GDC_S2A0_S2A_DOORBELL_ENTRY_4_CTRL
constexpr uint32_t kDoorbellVcn0_1 = 0x188;                                       // AMDGPU_NAVI10_DOORBELL64_VCN0_1
constexpr uint32_t kDoorbellRing = (kDoorbellVcn0_1 << 1) + 2;                    // the unified ring's, instance 0 (dwords)
constexpr uint32_t kRb1DbEn = 0x40000000;                                         // VCN_RB1_DB_CTRL EN
constexpr uint32_t kVidSoc = 0x1fc00, kAonSoc = 0x1f800, kVidIp = 0, kAonIp = 0x30000;   // vcn_v5_0_0.h

constexpr uint32_t kStackBytes = 128u << 10, kContextBytes = 512u << 10;   // AMDGPU_VCN_STACK_SIZE, _CONTEXT_SIZE
constexpr uint32_t kRingBytes = 0x1000;                                    // amdgpu_ring_init(512 dwords) -> 4 KiB
constexpr uint32_t kAlignDw = 64;                                           // the unified ring's align_mask 0x3f
constexpr uint32_t kCmdEnd = 1, kCmdIb = 2, kCmdFence = 3, kCmdTrap = 4;     // VCN_ENC_CMD_* (NO_OP is 0)
constexpr uint32_t kRingMaskDw = kRingBytes / 4 - 1;

// struct amdgpu_vcn5_fw_shared: 532 bytes
constexpr uint32_t kShPresent = 0, kShSqEnabled = 16, kShSqMode = 17, kShSmuIface = 120, kShBytes = 0x1000;
constexpr uint32_t kFlagUnifiedQueue = 1u << 2, kFlagSmuDpmIface = 1u << 11;   // AMDGPU_FW_SHARED_FLAG_0_UNIFIED_QUEUE, AMDGPU_VCN_SMU_DPM_INTERFACE_FLAG
constexpr uint8_t kQueueRingReset = 1, kQueueDpgHoldOff = 2;
constexpr uint32_t kSmuPowerUpVcn = 0x2a;                                   // PPSMC_MSG_PowerUpVcn (smu_v14_0_2_ppsmc.h)

// The MM hub's VM (mmhub_4_1_0_offset.h, all BASE_IDX 0): VCN reads through it, not the GC hub.
using GfxReg::MmL2Cntl;     // 0x04e4
using GfxReg::MmCtx0Cntl;   // 0x0564
constexpr Reg MmL1TlbCntl { 0, 0x055b }, MmL2Cntl2 { 0, 0x04e5 }, MmL2Cntl3 { 0, 0x04e6 };
constexpr Reg MmL2Cntl4 { 0, 0x04fd }, MmL2Cntl5 { 0, 0x0503 }, MmCtx1Cntl { 0, 0x0565 };
constexpr Reg MmCtx1BaseLo { 0, 0x05d1 }, MmCtx1BaseHi { 0, 0x05d2 }, MmCtx1StartLo { 0, 0x05f1 }, MmCtx1StartHi { 0, 0x05f2 };
constexpr Reg MmCtx1EndLo { 0, 0x0611 }, MmCtx1EndHi { 0, 0x0612 }, MmFaultCntl { 0, 0x04ec };
constexpr Reg MmFaultStatusLo { 0, 0x04f0 }, MmFaultStatusHi { 0, 0x04f1 }, MmFaultAddrLo { 0, 0x04f2 }, MmFaultAddrHi { 0, 0x04f3 };
constexpr Reg MmInvReq17 { 0, 0x0598 }, MmInvAck17 { 0, 0x05aa }, MmInvRange0Lo { 0, 0x05ab }, MmInvRange0Hi { 0, 0x05ac };
constexpr Reg MmCtx0BaseLo { 0, 0x05cf }, MmCtx0BaseHi { 0, 0x05d0 }, MmCtx0StartLo { 0, 0x05ef }, MmCtx0StartHi { 0, 0x05f0 };
constexpr Reg MmCtx0EndLo { 0, 0x060f }, MmCtx0EndHi { 0, 0x0610 }, MmSysDefaultLsb { 0, 0x04c8 }, MmSysDefaultMsb { 0, 0x04c9 };
constexpr Reg MmFaultDefaultLo { 0, 0x04f4 }, MmFaultDefaultHi { 0, 0x04f5 }, MmFaultCntl2 { 0, 0x04ed };
constexpr Reg MmIdentLowLo { 0, 0x04f7 }, MmIdentLowHi { 0, 0x04f8 }, MmIdentHighLo { 0, 0x04f9 }, MmIdentHighHi { 0, 0x04fa };
constexpr Reg MmIdentOffsetLo { 0, 0x04fb }, MmIdentOffsetHi { 0, 0x04fc };
// MMVM_CONTEXT1_CNTL as mmhub_v4_1_0_setup_vmid_config: on, the GC tables' depth and block size, the fault defaults
// (range, dummy page, PDE0, valid, read, write, execute; PDE0's sits at bit 15), no retry (amdgpu's noretry on GC 12).
constexpr uint32_t kMmCtxCntl = 1u | GpuVm::kDepth << 1 | (GpuVm::kBlockSize - 9) << 4 |
                                (1u << 11 | 1u << 13 | 1u << 15 | 1u << 17 | 1u << 19 | 1u << 21 | 1u << 23);
// MMVM_INVALIDATE_ENG0_REQ, mmhub_v4_1_0_get_invalidate_req: legacy flush of L2 PTEs, PDE0-2 and L1 PTEs.
constexpr uint32_t kMmInvFlush = 1u << 19 | 1u << 20 | 1u << 21 | 1u << 22 | 1u << 23;
} // namespace

// Context kVcnTestVmid of the MM hub: a 4-level table at kVcnPt mapping the VCN block (kVcnOffset .. + kVcnBytes) at
// GpuVm::kVaStart, as amdgpu's page tables map a BO (VALID, READABLE, WRITEABLE, IS_PTE, MTYPE NC). Needs mmHubInit
// first: under the firmware's setup nothing on the hub is translated (card, 2026-11-28: VCN read garbage at the
// test's addresses, 165 ms an IB, no fault logged).
bool RDNA4Compute::vcnVmTest() {
	auto mm = [&](const Reg &g) { return rd(IpDiscovery::HwMmhub, g); };
	CLOG("MMHUB: L1_TLB_CNTL 0x%08x L2_CNTL 0x%08x 0x%08x 0x%08x 0x%08x 0x%08x CONTEXT0 0x%08x CONTEXT1 0x%08x FAULT_CNTL 0x%08x",
	     mm(MmL1TlbCntl), mm(MmL2Cntl), mm(MmL2Cntl2), mm(MmL2Cntl3), mm(MmL2Cntl4), mm(MmL2Cntl5), mm(MmCtx0Cntl),
	     mm(MmCtx1Cntl), mm(MmFaultCntl));
	uint64_t phys[GpuVm::kLevels];   // the four table pages, root first
	for (uint32_t l = 0; l < GpuVm::kLevels; l++) {
		for (uint32_t off = 0; off < 0x1000; off += 4)
			*poolDw(kVcnOffset + kVcnPt + l * 0x1000 + off) = 0;
		if (!gpuPhysical(poolMc(kVcnOffset + kVcnPt + l * 0x1000), phys[l]))
			return false;
	}
	auto entry = [&](uint32_t level, uint32_t index, uint64_t v) {
		const uint32_t at = kVcnOffset + kVcnPt + level * 0x1000 + index * 8;
		*poolDw(at) = static_cast<uint32_t>(v), *poolDw(at + 4) = static_cast<uint32_t>(v >> 32);
	};
	const uint64_t va = GpuVm::kVaStart;
	for (uint32_t l = 0; l + 1 < GpuVm::kLevels; l++)
		entry(l, GpuVm::index(va, l), GpuVm::encodePde(phys[l + 1], GpuVm::kValid, l));
	for (uint32_t page = 0; page < kVcnBytes / 0x1000; page++) {
		uint64_t p = 0;
		if (!gpuPhysical(poolMc(kVcnOffset + page * 0x1000), p))
			return false;
		entry(GpuVm::kLevels - 1, GpuVm::index(va + page * 0x1000ull, GpuVm::kLevels - 1),
		      GpuVm::encodePte(p, GpuVm::kValid | GpuVm::kReadable | GpuVm::kWritable | GpuVm::kIsPte, false));
	}
	flushHdp();

	const uint32_t us = mmHubContextSet(kVcnTestVmid, phys[0]);
	CLOG("MMHUB context %u: table at 0x%llx, CNTL 0x%08x, flush %s after %u us", kVcnTestVmid, phys[0],
	     mm(Reg { 0, static_cast<uint32_t>(MmCtx1Cntl.dword + kVcnTestVmid - 1) }), us < 100000 ? "acknowledged" : "NOT acknowledged",
	     us);
	return us < 100000;
}

// MM hub context `vmid` (1..15) on the four-level table at `rootPhys` (the same tables the GC hub walks), flushed;
// rootPhys 0 turns it off. The microseconds the flush took (100000 = not acknowledged).
uint32_t RDNA4Compute::mmHubContextSet(uint32_t vmid, uint64_t rootPhys) {
	auto mmw = [&](const Reg &g, uint32_t v) { wr(IpDiscovery::HwMmhub, g, v); };
	const uint32_t n = vmid - 1;
	if (!rootPhys) {
		mmw(Reg { 0, static_cast<uint32_t>(MmCtx1Cntl.dword + n) }, 0);
		return mmHubFlush(vmid);
	}
	const uint64_t pde = GpuVm::encodePde(rootPhys, GpuVm::kValid, 0);
	mmw(Reg { 0, static_cast<uint32_t>(MmCtx1BaseLo.dword + 2 * n) }, static_cast<uint32_t>(pde));
	mmw(Reg { 0, static_cast<uint32_t>(MmCtx1BaseHi.dword + 2 * n) }, static_cast<uint32_t>(pde >> 32));
	mmw(Reg { 0, static_cast<uint32_t>(MmCtx1StartLo.dword + 2 * n) }, 0);
	mmw(Reg { 0, static_cast<uint32_t>(MmCtx1StartHi.dword + 2 * n) }, 0);
	mmw(Reg { 0, static_cast<uint32_t>(MmCtx1EndLo.dword + 2 * n) }, 0xffffffff);   // max_pfn - 1 for 48 bits
	mmw(Reg { 0, static_cast<uint32_t>(MmCtx1EndHi.dword + 2 * n) }, 0xf);
	mmw(Reg { 0, static_cast<uint32_t>(MmCtx1Cntl.dword + n) }, kMmCtxCntl);
	return mmHubFlush(vmid);
}

// A client's command buffers on the unified queue, as amdgpu's job on it: vcn_v2_0_enc_ring_emit_ib for each in the
// client's VMID (its MM hub context mirrors its GC one), then a fence of `sequence` at `fenceMc` and a trap, padded with
// NO_OPs to the queue's 64 dwords and rung by doorbell. Room is counted from the queue's read pointer.
uint32_t RDNA4Compute::vcnSubmit(uint32_t vmid, const N48N::Ib *ibs, uint32_t count, uint64_t fenceMc, uint32_t sequence) {
	if (!vcnReady)
		return N48N::kNotReady;
	const uint32_t need = (5 * count + 5 + kAlignDw - 1) / kAlignDw * kAlignDw;
	const uint32_t rptr = rd(kHwVcn, RbRptr);
	if (rptr == kBad)
		return N48N::kNotResponding;
	const uint32_t used = (vcnWp - rptr) & kRingMaskDw;
	if (need + used + kAlignDw > kRingMaskDw + 1)
		return N48N::kBusy;
	uint32_t at = vcnWp;
	auto put = [&](uint32_t v) { *poolDw(kVcnOffset + kVcnRing + (at++ & kRingMaskDw) * 4) = v; };
	for (uint32_t i = 0; i < count; i++) {
		put(kCmdIb), put(vmid), put(static_cast<uint32_t>(ibs[i].va)), put(static_cast<uint32_t>(ibs[i].va >> 32));
		put(ibs[i].dwords);
	}
	put(kCmdFence), put(static_cast<uint32_t>(fenceMc)), put(static_cast<uint32_t>(fenceMc >> 32)), put(sequence);
	put(kCmdTrap);
	while (at != vcnWp + need)
		put(0);
	vcnWp = at & kRingMaskDw;
	flushHdp();
	reinterpret_cast<volatile uint32_t *>(doorbells)[kDoorbellRing] = vcnWp;
	return N48N::kSuccess;
}

// MMVM_INVALIDATE_ENG17 for one VMID; the microseconds it took to be acknowledged (100000 = not).
uint32_t RDNA4Compute::mmHubFlush(uint32_t vmid) {
	wr(IpDiscovery::HwMmhub, MmInvReq17, kMmInvFlush | 1u << vmid);
	uint32_t us = 0;
	for (; us < 100000 && !(rd(IpDiscovery::HwMmhub, MmInvAck17) & 1u << vmid); us += 10)
		IODelay(10);
	return us;
}

// mmhub_v4_1_0_gart_enable, reduced as gcHubInit reduces the GC hub's: VMID0 stays physical through the system
// aperture the firmware set over the FB range, context 0 is a flat table over one unused page (kPtOffset), stray
// accesses go to the scratch page. What makes the other contexts translate at all is the L1 TLB's system access mode:
// the firmware leaves 0 (physical only), amdgpu sets 3 (outside the system aperture through the context's tables).
// Every display, PSP and DMUB buffer the kext knows of is in VRAM, inside that aperture.
bool RDNA4Compute::mmHubInit() {
	using namespace GfxReg;
	auto mm = [&](const Reg &g) { return rd(IpDiscovery::HwMmhub, g); };
	auto mmw = [&](const Reg &g, uint32_t v) { wr(IpDiscovery::HwMmhub, g, v); };
	const uint64_t sysLow = static_cast<uint64_t>(mm(MmSysApertureLow)) << 18, sysHigh = static_cast<uint64_t>(mm(MmSysApertureHigh)) << 18;
	if (sysLow > sv.fbMcBase || sysHigh < sv.fbMcTop - (1u << 18)) {
		CLOG("MMHUB: the system aperture 0x%llx..0x%llx does not cover the FB 0x%llx..0x%llx: left alone", sysLow, sysHigh,
		     sv.fbMcBase, sv.fbMcTop);
		return false;
	}
	const uint64_t phys = static_cast<uint64_t>(sv.gcFbOffset) << 24;
	const uint64_t pt = phys + pool.offset + kPtOffset, scratch = phys + pool.offset + kScratchOffset;   // gcHubInit's (zeroed)
	mmw(MmCtx0BaseLo, static_cast<uint32_t>(pt) | 1), mmw(MmCtx0BaseHi, static_cast<uint32_t>(pt >> 32));
	mmw(MmCtx0StartLo, 0), mmw(MmCtx0StartHi, 0), mmw(MmCtx0EndLo, 0), mmw(MmCtx0EndHi, 0);
	mmw(MmSysDefaultLsb, static_cast<uint32_t>(scratch >> 12)), mmw(MmSysDefaultMsb, static_cast<uint32_t>(scratch >> 44));
	mmw(MmFaultDefaultLo, static_cast<uint32_t>(scratch >> 12)), mmw(MmFaultDefaultHi, static_cast<uint32_t>(scratch >> 44));
	mmw(MmFaultCntl2, mm(MmFaultCntl2) | kL2FaultRetryRead);
	mmw(MmFaultCntl, (mm(MmFaultCntl) | kL2FaultEnableDefaults) & ~kL2FaultCrashBits);

	uint32_t v = mm(MmL2Cntl);
	v &= ~(kL2FragmentProcessing | kL2Pde0TagGenMode | kL2PdeFaultClassify | (3u << 19) | kL2IdentityFragMask |
	       kL2DefaultPageToSys);
	mmw(MmL2Cntl, v | kL2EnableCache | kL2Ctx1IdentityAccess);
	mmw(MmL2Cntl2, mm(MmL2Cntl2) | kL2InvalidateL1Tlbs | kL2InvalidateL2Cache);
	mmw(MmL2Cntl3, (kL2Cntl3Default & ~(kL2Cntl3BankMask | kL2Cntl3BigKMask)) | 9 | (6u << 15));
	mmw(MmL2Cntl4, kL2Cntl4Default & ~kL2Cntl4TapPhysMask);
	mmw(MmL2Cntl5, kL2Cntl5Default & ~kL2Cntl5SmallKMask);

	mmw(MmCtx0Cntl, (mm(MmCtx0Cntl) & ~(kCtxDepthMask | kCtxRetryPermFault)) | kVmCtxEnable);
	mmw(MmIdentLowLo, 0xffffffff), mmw(MmIdentLowHi, 0xf), mmw(MmIdentHighLo, 0), mmw(MmIdentHighHi, 0);
	mmw(MmIdentOffsetLo, 0), mmw(MmIdentOffsetHi, 0);
	for (uint32_t e = 0; e < 18; e++)
		mmw(Reg { 0, MmInvRange0Lo.dword + 2 * e }, 0xffffffff), mmw(Reg { 0, MmInvRange0Hi.dword + 2 * e }, 0x1f);

	v = mm(MmL1TlbCntl) & ~(kL1TlbSysAccess3 | kL1TlbSysUnmapped | kL1TlbEcoMask | kL1TlbMtypeMask);
	mmw(MmL1TlbCntl, v | kL1TlbEnable | kL1TlbSysAccess3 | kL1TlbAdvDriver | kL1TlbMtypeUc);
	flushHdp();
	const uint32_t us = mmHubFlush(0);
	CLOG("MMHUB: set up as amdgpu's (system aperture 0x%llx..0x%llx): L1_TLB_CNTL 0x%08x L2_CNTL 0x%08x CONTEXT0 0x%08x, "
	     "VMID0 flush %s after %u us", sysLow, sysHigh, mm(MmL1TlbCntl), mm(MmL2Cntl), mm(MmCtx0Cntl),
	     us < 100000 ? "acknowledged" : "NOT acknowledged", us);
	return true;
}

void RDNA4Compute::logMmhubFault() {
	auto mm = [&](const Reg &g) { return rd(IpDiscovery::HwMmhub, g); };
	CLOG("MMHUB fault status 0x%08x%08x, address 0x%08x%08x", mm(MmFaultStatusHi), mm(MmFaultStatusLo),
	     mm(MmFaultAddrHi), mm(MmFaultAddrLo));
}

void RDNA4Compute::stageVcn() {
	vcnReady = false;
#ifdef AMDRadeonRDNA4_NO_FIRMWARE
	CLOG("this build carries no firmware");
#else
	const size_t len = static_cast<size_t>(rdna4_fw_vcn_end - rdna4_fw_vcn);
	AmdFw::Common hdr;
	AmdFw::Blob fw;
	if (!AmdFw::parseCommon(rdna4_fw_vcn, len, hdr) || !AmdFw::payload(rdna4_fw_vcn, len, fw)) {
		CLOG("embedded firmware does not parse");
		return;
	}
	if (!poolCpu || kVcnOffset + kVcnBytes > pool.size) {
		CLOG("no room in the pool");
		return;
	}
	auto r = [&](const Reg &g) { return rd(kHwVcn, g); };
	auto w = [&](const Reg &g, uint32_t v) { wr(kHwVcn, g, v); };
	auto rmw = [&](const Reg &g, uint32_t clear, uint32_t set) { w(g, (r(g) & ~clear) | set); };
	// WREG32_SOC24_DPG_MODE, indirect (amdgpu's indirect_sram: PSP-loaded firmware with DPG): each write collected as
	// {VCN-internal register, value} and the list handed to the PSP as VCN0_RAM, which makes the writes.
	// SOC24_DPG_MODE_OFFSET: the video range from VCN_VID_SOC_ADDRESS, the always-on range from VCN_AON_SOC_ADDRESS.
	uint32_t sram[kSramDw], sramDw = 0;
	auto dpg = [&](const Reg &g, uint32_t v) {
		uint32_t off = 0;
		if (!env.disc->regByteOffset(kHwVcn, 0, g.seg, g.dword, off))
			return;
		const uint32_t a = off & 0xfffff;
		const uint32_t in = a >= kVidSoc && a < kVidSoc + 0x2600 ? a - kVidSoc + kVidIp
		                  : a >= kAonSoc && a < kAonSoc + 0x600  ? a - kAonSoc + kAonIp : a;
		if (sramDw + 2 <= kSramDw)
			sram[sramDw++] = in >> 2, sram[sramDw++] = v;
	};
	auto sh8 = [&](uint32_t off) { return reinterpret_cast<volatile uint8_t *>(poolCpu + kVcnOffset + off); };
	IpDiscovery::IpEntry ip;
	if (!env.disc || !env.disc->findIp(kHwVcn, 0, ip)) {
		CLOG("no VCN instance 0 in the IP discovery table");
		return;
	}
	IpDiscovery::IpEntry ip1;
	CLOG("VCN %u.%u.%u, %s instance", ip.major, ip.minor, ip.revision, env.disc->findIp(kHwVcn, 1, ip1) ? "a second" : "no second");

	// The VCPU's memory (amdgpu_vcn_sw_init, PSP-loaded firmware: no copy of it here): shared state, ring, stack, context.
	for (uint32_t off = 0; off < kVcnBytes; off += 4)
		*poolDw(kVcnOffset + off) = 0;
	*poolDw(kVcnOffset + kShPresent) = kFlagUnifiedQueue | kFlagSmuDpmIface;
	*sh8(kShSqEnabled) = 1;
	*sh8(kShSmuIface) = 0;   // AMDGPU_VCN_SMU_DPM_INTERFACE_DGPU
	flushHdp();

	trail("vcn: LOAD_IP_FW");
	Psp::Response resp;
	const Psp::Result lr = psp.loadIpFw(fw, Psp::FwVcn, resp);
	const uint64_t tmr = static_cast<uint64_t>(resp.fwAddrHi) << 32 | resp.fwAddrLo;
	CLOG("LOAD_IP_FW (%u bytes, version 0x%08x): %s, status 0x%x, firmware at MC 0x%llx", fw.size, hdr.ucodeVersion,
	     lr.what, lr.value, tmr);
	if (!lr.ok)
		return;

	trail("vcn: power up");
	uint32_t ret = 0;
	// up to 3 s: a display coming up at the same time keeps the SMU busy, and in 3 of 8 boots its answer (ok) came 1.1-1.4 s
	// after the message, past the 1 s waited before: the boot went on without the video engine (2026-12-01). amdgpu waits 2 s.
	const uint32_t sr = smuSend(kSmuPowerUpVcn, 0 << 16, ret, 3000);
	CLOG("SMU PowerUpVcn: 0x%02x; STATUS 0x%08x POWER_STATUS 0x%08x DLDO_STATUS 0x%08x VCPU_CNTL 0x%08x", sr,
	     r(Status), r(PowerStatus), r(DldoStatus), r(VcpuCntl));
	if (sr != 1 || r(Status) == kBad)
		return;
	// nbif_v6_3_1_vcn_doorbell_range, instance 0: doorbells from (VCN0_1 << 1) go to VCN (AWID 4), 8 of them.
	if (!doorbellMapBar()) {
		CLOG("no doorbell BAR");
		return;
	}
	const uint32_t e4 = rd(IpDiscovery::HwNbif, kNbifS2aDoorbell4);
	wr(IpDiscovery::HwNbif, kNbifS2aDoorbell4, (e4 & ~0xf1ffffbfu) | 1u | 4u << 1 | (kDoorbellVcn0_1 << 1) << 7 |
	                                           8u << 17 | 4u << 28);

	// vcn_v5_0_0_start_dpg_mode: Navi 48 and 44 take dynamic power gating (soc24.c pg_flags AMD_PG_SUPPORT_VCN_DPG), and
	// the plain start does not reach the VCPU there (card, 2026-11-28: UVD_VCPU_CNTL kept its reset value 0x1ff00000
	// through every write and the VCPU never reported).
	trail("vcn: start");
	rmw(PowerStatus, kPowerStatus, 1);                       // the register anti-hang mechanism off
	rmw(PowerStatus, 0, kPgMode | kPgEn);                    // dynamic power gating on
	dpg(VcpuCntl, kPrbTimeout | kVcpuClkEn | kVcpuBlkRst);
	dpg(MastIntEn, 0);
	dpg(LmiCtrl, kLmiCtrlDpg);

	// vcn_v5_0_0_mc_resume_dpg_mode, PSP-loaded and indirect: window 0 (firmware) and window 1's address are 0, the
	// PSP fills them in; window 1 the stack's size, 2 the context, the non-cached one the shared state.
	const uint64_t context = poolMc(kVcnOffset + kVcnContext), shared = poolMc(kVcnOffset);
	dpg(Cache0Lo, 0), dpg(Cache0Hi, 0), dpg(CacheOff0, 0), dpg(CacheSize0, 0);
	dpg(Cache1Lo, 0), dpg(Cache1Hi, 0), dpg(CacheOff1, 0), dpg(CacheSize1, kStackBytes);
	dpg(Cache2Lo, static_cast<uint32_t>(context)), dpg(Cache2Hi, static_cast<uint32_t>(context >> 32));
	dpg(CacheOff2, 0), dpg(CacheSize2, kContextBytes);
	dpg(Nc0Lo, static_cast<uint32_t>(shared)), dpg(Nc0Hi, static_cast<uint32_t>(shared >> 32));
	dpg(NcOff0, 0), dpg(NcSize0, kShBytes);
	dpg(AddrConfig, rd(IpDiscovery::HwGc, GfxReg::GbAddrConfig));

	dpg(VcpuCntl, kPrbTimeout | kVcpuClkEn);                 // out of reset
	dpg(LmiCtrl2, kLmiCtrl2Dpg);
	dpg(MastIntEn, kMastIntVcpu);
	trail("vcn: DPG SRAM");
	const AmdFw::Blob list { reinterpret_cast<const uint8_t *>(sram), sramDw * 4 };
	const Psp::Result sr2 = psp.loadIpFw(list, Psp::FwVcn0Ram, resp);
	CLOG("DPG SRAM through the PSP (%u writes): %s, status 0x%x", sramDw / 2, sr2.what, sr2.value);
	if (!sr2.ok)
		return;

	trail("vcn: ring");
	const uint64_t ring = poolMc(kVcnOffset + kVcnRing);
	w(RbBaseLo, static_cast<uint32_t>(ring)), w(RbBaseHi, static_cast<uint32_t>(ring >> 32));
	w(RbSize, kRingBytes / 4);
	rmw(RbEnable, kRb1En, 0);
	*sh8(kShSqMode) |= kQueueRingReset;
	w(RbRptr, 0), w(RbWptr, 0);
	w(RbWptr, r(RbRptr));
	rmw(RbEnable, 0, kRb1En);
	*sh8(kShSqMode) &= static_cast<uint8_t>(~(kQueueRingReset | kQueueDpgHoldOff));
	w(Rb1DbCtrl, kDoorbellRing << 2 | kRb1DbEn);
	flushHdp();
	(void)r(Status);

	// amdgpu_vcn_enc_ring_test_ring: END, padded with NO_OPs (zeros, already there) to the ring's alignment.
	trail("vcn: ring test");
	const uint32_t rptr = r(RbRptr), wptr = r(RbWptr);
	*poolDw(kVcnOffset + kVcnRing + wptr * 4) = kCmdEnd;
	flushHdp();
	reinterpret_cast<volatile uint32_t *>(doorbells)[kDoorbellRing] = wptr + kAlignDw;   // WDOORBELL32
	uint32_t us = 0, now = rptr;
	for (; us < 100000 && (now = r(RbRptr)) == rptr; us += 10)
		IODelay(10);
	const bool moved = now != rptr;
	CLOG("unified ring test: %s (rptr 0x%x -> 0x%x after %u us, wptr 0x%x); STATUS 0x%08x, firmware 0x%08x",
	     moved ? "PASS" : "FAIL", rptr, now, us, wptr + kAlignDw, r(Status), hdr.ucodeVersion);
	if (!moved) {
		env.owner->setProperty("Compute,VCN", "ring test failed");
		return;
	}

	// amdgpu_vcn_unified_ring_test_ib: the encoder's session create and close (amdgpu_vcn_enc_ring_test_ib), then the
	// decoder's create and destroy messages (amdgpu_vcn_dec_sw_ring_test_ib). Each IB goes in with
	// vcn_v2_0_enc_ring_emit_ib, then a fence (_emit_fence, kernel memory as amdgpu's fence driver) the test waits for.
	// The IB, its messages and the session buffer are read through `vmid` at `base` + their pool offset: VMID 0 at the
	// pool's MC addresses, or an MMHUB address space mapping them (vcnVmTest).
	uint32_t wp = wptr + kAlignDw, seq = 0;
	auto ibTest = [&](uint32_t vmid, uint64_t base) {
		auto submit = [&](uint32_t ibDw, const char *what) {
			const uint64_t ib = base + kVcnIb, fence = poolMc(kVcnOffset + kVcnFence);
			const uint32_t cmds[] = { kCmdIb, vmid, static_cast<uint32_t>(ib), static_cast<uint32_t>(ib >> 32), ibDw,
			                          kCmdFence, static_cast<uint32_t>(fence), static_cast<uint32_t>(fence >> 32), ++seq,
			                          kCmdTrap };
			for (uint32_t i = 0; i < kAlignDw; i++)
				*poolDw(kVcnOffset + kVcnRing + ((wp + i) & kRingMaskDw) * 4) = i < 10 ? cmds[i] : 0;
			wp += kAlignDw;
			flushHdp();
			reinterpret_cast<volatile uint32_t *>(doorbells)[kDoorbellRing] = wp & kRingMaskDw;
			uint32_t waited = 0;
			for (; waited < 1000000 && *poolDw(kVcnOffset + kVcnFence) != seq; waited += 10)
				IODelay(10);
			const bool ok = *poolDw(kVcnOffset + kVcnFence) == seq;
			CLOG("IB test (VMID %u): %s: %s (fence %u after %u us, rptr 0x%x)", vmid, what, ok ? "fenced" : "NOT fenced",
			     *poolDw(kVcnOffset + kVcnFence), waited, r(RbRptr));
			return ok;
		};
		// amdgpu_vcn_unified_ring_ib_header: the queue checksum (over the packed dwords that follow it) and engine info.
		auto header = [&](volatile uint32_t *ib, uint32_t packDw, bool enc) {
			ib[0] = 0x10, ib[1] = 0x30000002, ib[3] = packDw;
			ib[4] = 0x10, ib[5] = 0x30000001, ib[6] = enc ? 2 : 3, ib[7] = packDw * 4;
			uint32_t sum = 0;
			for (uint32_t i = 0; i < packDw; i++)
				sum += ib[4 + i];
			ib[2] = sum;
		};
		auto encMsg = [&](uint32_t op) {   // amdgpu_vcn_enc_get_create_msg / _destroy_msg: 0x11 packed dwords
			volatile uint32_t *ib = poolDw(kVcnOffset + kVcnIb);
			const uint64_t session = base + kVcnSession;
			const uint32_t body[] = { 0x18, 1, 1, static_cast<uint32_t>(session >> 32), static_cast<uint32_t>(session), 0,
			                          0x14, 2, 0x1c, 0, 0, 8, op };
			for (uint32_t i = 0; i < 24; i++)
				ib[i] = i >= 8 && i - 8 < 13 ? body[i - 8] : 0;
			header(ib, 0x11, true);
			return 8u + 13;   // the IB's length is what was written (amdgpu's ib->length_dw), the zeros after it are padding
		};
		auto decMsg = [&](bool create) {   // amdgpu_vcn_dec_get_create_msg / _destroy_msg, sent by amdgpu_vcn_dec_sw_send_msg
			volatile uint32_t *msg = poolDw(kVcnOffset + kVcnDecMsg);
			const uint32_t c[] = { 0x28, 0x38, 1, 0, 1, 0, 1, 0x28, 0x10, 0, 7, 0, 0x780, 0x440 };
			const uint32_t d[] = { 0x28, 0x18, 0, 2, 1, 0 };
			for (uint32_t i = 0; i < 1024; i++)
				msg[i] = create ? (i < 14 ? c[i] : 0) : (i < 6 ? d[i] : 0);
			volatile uint32_t *ib = poolDw(kVcnOffset + kVcnIb);
			const uint64_t m = base + kVcnDecMsg;
			for (uint32_t i = 0; i < 72; i++)
				ib[i] = 0;
			ib[8] = 33 * 4 + 8, ib[9] = 1;               // sizeof(amdgpu_vcn_decode_buffer) + 8, AMDGPU_VCN_IB_FLAG_DECODE_BUFFER
			ib[10] = 1, ib[11] = static_cast<uint32_t>(m >> 32), ib[12] = static_cast<uint32_t>(m);   // MSG_BUFFER, its address
			header(ib, 33 + 4 + 2, false);
			return 8u + 2 + 33;
		};
		*poolDw(kVcnOffset + kVcnFence) = 0;
		seq = 0;
		flushHdp();
		const bool ok = submit(encMsg(0x08000001), "encoder session create") &&
		                submit(encMsg(0x08000002), "encoder session close") &&
		                submit(decMsg(true), "decoder create") &&
		                submit(decMsg(false), "decoder destroy");
		CLOG("IB test (VMID %u): %s", vmid, ok ? "PASS" : "FAIL");
		return ok;
	};
	trail("vcn: IB test");
	if (!ibTest(0, poolMc(kVcnOffset))) {
		env.owner->setProperty("Compute,VCN", "IB test failed");
		return;
	}
	trail("vcn: VM test");
	CLOG("MMHUB before: L1_TLB_CNTL 0x%08x L2_CNTL 0x%08x", rd(IpDiscovery::HwMmhub, MmL1TlbCntl), rd(IpDiscovery::HwMmhub, MmL2Cntl));
	const bool vmOk = mmHubInit() && vcnVmTest() && ibTest(kVcnTestVmid, GpuVm::kVaStart);
	logMmhubFault();
	(void)mmHubContextSet(kVcnTestVmid, 0);
	env.owner->setProperty("Compute,VCN", vmOk ? "ring, IB and VM tests passed" : "ring and IB tests passed, VM test failed");
	// The queue is the Vulkan clients' from here on (N48N's video queue), if the address-space test passed.
	vcnWp = wp & kRingMaskDw;
	vcnFirmware = hdr.ucodeVersion;
	vcnIpVersion = static_cast<uint32_t>(ip.major) << 16 | static_cast<uint32_t>(ip.minor) << 8 | ip.revision;
	vcnReady = vmOk;
	if (vmOk)
		stageJpeg();
	trail("vcn: done");
#endif
}
