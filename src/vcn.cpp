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
#include "klog.hpp"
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
} // namespace

void RDNA4Compute::stageVcn() {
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
	const uint32_t sr = smuSend(kSmuPowerUpVcn, 0 << 16, ret, 1000);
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

	// amdgpu_vcn_unified_ring_test_ib, in VMID 0 at the pool's addresses: the encoder's session create and close
	// (amdgpu_vcn_enc_ring_test_ib), then the decoder's create and destroy messages (amdgpu_vcn_dec_sw_ring_test_ib).
	// Each IB goes in with vcn_v2_0_enc_ring_emit_ib, then a fence (_emit_fence) the test waits for.
	trail("vcn: IB test");
	uint32_t wp = wptr + kAlignDw, seq = 0;
	auto submit = [&](uint32_t ibOff, uint32_t ibDw, const char *what) {
		const uint64_t ib = poolMc(kVcnOffset + ibOff), fence = poolMc(kVcnOffset + kVcnFence);
		const uint32_t cmds[] = { kCmdIb, 0, static_cast<uint32_t>(ib), static_cast<uint32_t>(ib >> 32), ibDw,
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
		CLOG("IB test: %s: %s (fence %u after %u us, rptr 0x%x)", what, ok ? "fenced" : "NOT fenced",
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
		const uint64_t session = poolMc(kVcnOffset + kVcnSession);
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
		const uint64_t m = poolMc(kVcnOffset + kVcnDecMsg);
		for (uint32_t i = 0; i < 72; i++)
			ib[i] = 0;
		ib[8] = 33 * 4 + 8, ib[9] = 1;               // sizeof(amdgpu_vcn_decode_buffer) + 8, AMDGPU_VCN_IB_FLAG_DECODE_BUFFER
		ib[10] = 1, ib[11] = static_cast<uint32_t>(m >> 32), ib[12] = static_cast<uint32_t>(m);   // MSG_BUFFER, its address
		header(ib, 33 + 4 + 2, false);
		return 8u + 2 + 33;
	};
	*poolDw(kVcnOffset + kVcnFence) = 0;
	flushHdp();
	const bool ibOk = submit(kVcnIb, encMsg(0x08000001), "encoder session create") &&
	                  submit(kVcnIb, encMsg(0x08000002), "encoder session close") &&
	                  submit(kVcnIb, decMsg(true), "decoder create") &&
	                  submit(kVcnIb, decMsg(false), "decoder destroy");
	CLOG("IB test: %s", ibOk ? "PASS" : "FAIL");
	env.owner->setProperty("Compute,VCN", ibOk ? "ring and IB tests passed" : "IB test failed");
	trail("vcn: done");
#endif
}
