//
//  hpo.cpp
//  AMDRadeonRDNA4
//
//  See hpo.hpp. Register offsets are dcn_4_1_0_offset.h (instance 0 in DMU seg 2,
//  stride 0xd4 dwords per HPO stream encoder / VPG), bitfields dcn_4_1_0_sh_mask.h.
//

#include "hpo.hpp"
#include "dpphy.hpp"

namespace Hpo {

namespace {

// Seg 1 (DCCG)
constexpr uint32_t kDpstreamClkCntl   = 0x004a;
constexpr uint32_t kSymclk32SeCntl    = 0x0065;
constexpr uint32_t kGateDisableCntl5  = 0x0069;

// Seg 2 (DCCG gate3, OPTC, DP_STREAM_ENC0, VPG5, DP_SYM32_ENC0)
constexpr uint32_t kGateDisableCntl3  = 0x005a;
constexpr uint32_t kOtgControl        = 0x1b43;
constexpr uint32_t kStreamClkCtrl     = 0x3623;
constexpr uint32_t kStreamInputMux    = 0x3624;
constexpr uint32_t kClockRampFifoCtrl = 0x3626;
constexpr uint32_t kVpgAccessCtrl     = 0x3651;
constexpr uint32_t kVpgData           = 0x3652;
constexpr uint32_t kVpgFrameUpdate    = 0x3653;
constexpr uint32_t kVpgImmediate      = 0x3654;
constexpr uint32_t kVpgStatus         = 0x3655;
constexpr uint32_t kVpgMemPwr         = 0x3656;
constexpr uint32_t kSym32EncCtrl      = 0x365d;
constexpr uint32_t kSym32VidFifoCtrl  = 0x365e;
constexpr uint32_t kMsaDbCtrl         = 0x365f;
constexpr uint32_t kPixFmtDbCtrl      = 0x3660;
constexpr uint32_t kVidPixelFormat    = 0x3661;
constexpr uint32_t kVidMsa0           = 0x3662;
constexpr uint32_t kHblankCtrl        = 0x366b;
constexpr uint32_t kSdpGsp0           = 0x366c;   // + pktIdx (0..14)
constexpr uint32_t kSdpGsp11          = 0x3677;   // DSC PPS
constexpr uint32_t kSdpControl        = 0x367b;
constexpr uint32_t kVidVbidCtrl       = 0x3684;
constexpr uint32_t kVidStreamCtrl     = 0x3685;
constexpr uint32_t kVidCrcCtrl        = 0x3687;

// Seg 3 (HPO_TOP)
constexpr uint32_t kHpoTopHwControl   = 0x0e44;
constexpr uint32_t kStreamMapper0     = 0x0e56;   // + se

// DPCD payload allocation addresses
constexpr uint32_t kPayloadAllocSet      = 0x1c0;
constexpr uint32_t kPayloadAllocStart    = 0x1c1;
constexpr uint32_t kPayloadAllocCount    = 0x1c2;
constexpr uint32_t kLane01Status         = 0x202;
constexpr uint32_t kPayloadTableStatus   = 0x2c0;

struct Builder {
	ModeSet::Step *out;
	size_t n { 0 };
	void write(uint8_t seg, uint32_t reg, uint32_t val, const char *what) {
		out[n++] = ModeSet::Step { ModeSet::Op::Write, seg, false, reg, 0, val, 0, what };
	}
	void update(uint8_t seg, uint32_t reg, uint32_t mask, uint32_t val, const char *what) {
		out[n++] = ModeSet::Step { ModeSet::Op::Update, seg, false, reg, mask, val, 0, what };
	}
	void waitSet(uint8_t seg, uint32_t reg, uint32_t mask, uint32_t us, const char *what) {
		out[n++] = ModeSet::Step { ModeSet::Op::WaitSet, seg, false, reg, mask, mask, us, what };
	}
	void waitClear(uint8_t seg, uint32_t reg, uint32_t mask, uint32_t us, const char *what) {
		out[n++] = ModeSet::Step { ModeSet::Op::WaitClear, seg, false, reg, mask, 0, us, what };
	}
};

constexpr uint32_t pack4(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) {
	return static_cast<uint32_t>(b0) |
	       (static_cast<uint32_t>(b1) << 8) |
	       (static_cast<uint32_t>(b2) << 16) |
	       (static_cast<uint32_t>(b3) << 24);
}

} // namespace

bool computePayload(const Edid::DetailedTiming &t, uint32_t bitsPerPixel16, const DpTrain::Link &link,
                    Payload &out, uint8_t numSlicesH) {
	out = Payload {};
	if (!DpTrain::isUhbr(link.rate) || !t.pixelClockKHz || !bitsPerPixel16 || !t.hTotal())
		return false;
	const uint64_t linkKbps = DpTrain::bandwidthKbps(link);
	if (!linkKbps)
		return false;

	const uint64_t rawKbps = (static_cast<uint64_t>(t.pixelClockKHz) * bitsPerPixel16 + 15ULL) / 16ULL;
	uint64_t streamKbps = rawKbps;
	if (numSlicesH > 0) {
		// dc_dsc.c: dc_dsc_stream_bandwidth_overhead_in_kbps = ceil(num_slices_h * 256 * pix_clk_khz / h_total)
		const uint64_t hTotal = t.hTotal();
		const uint64_t overheadKbps =
		    (static_cast<uint64_t>(numSlicesH) * 256ULL * static_cast<uint64_t>(t.pixelClockKHz) + hTotal - 1ULL) / hTotal;
		streamKbps += overheadKbps;
	} else {
		// dc_dsc.c: apply_128b_132b_stream_overhead — pixel-to-128-bit-symbol packing padding per active line
		const uint64_t symNum = static_cast<uint64_t>(t.hActive) * bitsPerPixel16;
		if (symNum) {
			const uint64_t symCeil = (symNum + 2047ULL) / 2048ULL;
			if (symCeil * 2048ULL != symNum)
				streamKbps = (rawKbps * symCeil * 2048ULL + symNum - 1ULL) / symNum;
		}
	}

	// avg_slots = 64 * streamKbps / linkKbps
	const uint64_t num = 64ULL * streamKbps;
	const uint64_t slots = (num + linkKbps - 1u) / linkKbps;
	if (!slots || slots > 63u)
		return false;
	out.slots = static_cast<uint8_t>(slots);
	DpPhy::computeHpoVcRate(num, linkKbps, out.rateX, out.rateY);

	// link_hwss_hpo_dp.c: set_hpo_dp_hblank_min_symbol_width
	// floor((h_blank / pix_clk_khz) / (128 / link_bw_kbps * 64) * (64 * streamKbps / link_bw_kbps))
	// = floor((h_blank * streamKbps) / (pix_clk_khz * 128))
	const uint64_t hBlank = t.hBlank;
	out.hblankMinSymWidth =
	    static_cast<uint16_t>((hBlank * streamKbps) / (static_cast<uint64_t>(t.pixelClockKHz) * 128ULL));
	return true;
}

size_t ioEnableSteps(ModeSet::Step *out) {
	Builder b { out };
	b.update(3, kHpoTopHwControl, 0x1u, 0x1u, "hpo top io enable");
	b.update(1, kGateDisableCntl5, 0xc0u, 0xc0u, "dccg dpstreamclk0 gate disable");
	return b.n;
}

size_t optcOutMuxSteps(uint8_t otg, bool hpo, ModeSet::Step *out) {
	Builder b { out };
	b.update(2, kOtgControl + static_cast<uint32_t>(otg) * kOtgStride,
	         0x00300000u, hpo ? 0x00200000u : 0u, hpo ? "optc out mux hpo" : "optc out mux dio");
	return b.n;
}

size_t dccgStreamClkSteps(uint8_t otg, uint8_t se, uint8_t phy, bool enable, ModeSet::Step *out) {
	Builder b { out };
	const uint32_t seShift = static_cast<uint32_t>(se) * 4u;
	const uint32_t gate5Mask = 0x3u << (6u + static_cast<uint32_t>(se) * 2u);
	const uint32_t gate3Mask = 0x3u << (8u + static_cast<uint32_t>(se) * 2u);
	if (enable) {
		b.update(1, kGateDisableCntl5, gate5Mask, gate5Mask, "dccg dpstreamclk gate disable");
		b.update(1, kDpstreamClkCntl, 0xfu << seShift, (0x8u | (otg & 0x7u)) << seShift, "dccg enable dpstreamclk");
		b.update(2, kGateDisableCntl3, gate3Mask, gate3Mask, "dccg symclk32_se gate disable");
		b.update(1, kSymclk32SeCntl, 0xfu << seShift, (0x8u | (phy & 0x7u)) << seShift, "dccg enable symclk32_se");
	} else {
		b.update(1, kSymclk32SeCntl, 0xfu << seShift, 0u, "dccg disable symclk32_se");
		b.update(2, kGateDisableCntl3, gate3Mask, 0u, "dccg symclk32_se gate enable");
		b.update(1, kDpstreamClkCntl, 0xfu << seShift, 0u, "dccg disable dpstreamclk");
		b.update(1, kGateDisableCntl5, gate5Mask, 0u, "dccg dpstreamclk gate enable");
	}
	return b.n;
}

size_t streamAttributeSteps(uint8_t se, const StreamAttr &attr, ModeSet::Step *out) {
	Builder b { out };
	const uint32_t base = static_cast<uint32_t>(se) * kStride;
	const auto &t = attr.timing;
	const uint32_t hTotal = t.hTotal();
	const uint32_t vTotal = t.vTotal();
	const uint32_t hStart = t.hBlank - t.hSyncOffset;
	const uint32_t vStart = t.vBlank - t.vSyncOffset;
	const uint64_t vFreq = static_cast<uint64_t>(t.pixelClockKHz) * 1000ULL;

	const uint8_t bpcCode = attr.bpc == 8 ? 1u : attr.bpc == 10 ? 2u : attr.bpc == 12 ? 3u : 0u;
	const uint8_t misc0 = static_cast<uint8_t>(bpcCode << 5);
	const uint8_t misc1 = attr.vscColorimetry ? 0x40u : 0x00u;
	const uint8_t hsp = t.hSyncPositive ? 0x00u : 0x80u;
	const uint8_t vsp = t.vSyncPositive ? 0x00u : 0x80u;

	b.update(2, kMsaDbCtrl + base, 0x1u, 0x1u, "hpo msa double buffer");
	b.update(2, kPixFmtDbCtrl + base, 0x1u, 0x1u, "hpo pixel format double buffer");
	if (attr.compressed) {
		b.update(2, kVidPixelFormat + base, 0x00000331u, 0x00000001u | (static_cast<uint32_t>(bpcCode) << 8),
		         "hpo pixel format compressed");
	} else {
		b.update(2, kVidPixelFormat + base, 0x00000331u, static_cast<uint32_t>(bpcCode) << 8,
		         "hpo pixel format uncompressed");
	}

	b.write(2, kVidMsa0 + base, pack4(0, 0, 0, static_cast<uint8_t>((vFreq >> 40) & 0xff)), "hpo msa0");
	b.write(2, kVidMsa0 + 1 + base, pack4(0, 0, 0, static_cast<uint8_t>((vFreq >> 32) & 0xff)), "hpo msa1");
	b.write(2, kVidMsa0 + 2 + base, pack4(0, 0, 0, static_cast<uint8_t>((vFreq >> 24) & 0xff)), "hpo msa2");
	b.write(2, kVidMsa0 + 3 + base, pack4(static_cast<uint8_t>(hTotal >> 8), static_cast<uint8_t>(hStart >> 8),
	                                      static_cast<uint8_t>(t.hActive >> 8),
	                                      static_cast<uint8_t>((vFreq >> 16) & 0xff)), "hpo msa3");
	b.write(2, kVidMsa0 + 4 + base, pack4(static_cast<uint8_t>(hTotal & 0xff), static_cast<uint8_t>(hStart & 0xff),
	                                      static_cast<uint8_t>(t.hActive & 0xff),
	                                      static_cast<uint8_t>((vFreq >> 8) & 0xff)), "hpo msa4");
	b.write(2, kVidMsa0 + 5 + base, pack4(static_cast<uint8_t>(vTotal >> 8), static_cast<uint8_t>(vStart >> 8),
	                                      static_cast<uint8_t>(t.vActive >> 8),
	                                      static_cast<uint8_t>(vFreq & 0xff)), "hpo msa5");
	b.write(2, kVidMsa0 + 6 + base, pack4(static_cast<uint8_t>(vTotal & 0xff), static_cast<uint8_t>(vStart & 0xff),
	                                      static_cast<uint8_t>(t.vActive & 0xff), misc0), "hpo msa6");
	b.write(2, kVidMsa0 + 7 + base, pack4(static_cast<uint8_t>(hsp | ((t.hSyncWidth >> 8) & 0x7f)),
	                                      static_cast<uint8_t>(vsp | ((t.vSyncWidth >> 8) & 0x7f)),
	                                      0, misc1), "hpo msa7");
	b.write(2, kVidMsa0 + 8 + base, pack4(static_cast<uint8_t>(t.hSyncWidth & 0xff),
	                                      static_cast<uint8_t>(t.vSyncWidth & 0xff), 0, 0), "hpo msa8");
	return b.n;
}

size_t enableStreamSteps(uint8_t se, uint8_t linkEnc, ModeSet::Step *out) {
	Builder b { out };
	const uint32_t base = static_cast<uint32_t>(se) * kStride;
	b.update(2, kStreamClkCtrl + base, 0x1u, 0x1u, "hpo stream enc clock on");
	b.update(2, kSym32EncCtrl + base, 0x10u, 0x10u, "hpo sym32 enc reset");
	b.waitSet(2, kSym32EncCtrl + base, 0x100u, 100, "hpo sym32 enc reset done");
	b.update(2, kSym32EncCtrl + base, 0x10u, 0x0u, "hpo sym32 enc unreset");
	b.waitClear(2, kSym32EncCtrl + base, 0x100u, 100, "hpo sym32 enc unreset done");
	b.update(2, kSym32EncCtrl + base, 0x1u, 0x1u, "hpo sym32 enc enable");
	b.update(3, kStreamMapper0 + se, 0x7u, linkEnc & 0x7u, "hpo map stream to link");
	return b.n;
}

size_t unblankSteps(uint8_t se, uint8_t otg, uint16_t hblankMinSymWidth, ModeSet::Step *out) {
	Builder b { out };
	const uint32_t base = static_cast<uint32_t>(se) * kStride;
	b.write(2, kHblankCtrl + base, hblankMinSymWidth, "hpo hblank min symbol width");
	b.update(2, kStreamInputMux + base, 0x7u, otg & 0x7u, "hpo input mux otg");
	b.update(2, kVidStreamCtrl + base, 0x1u, 0x1u, "hpo vid stream enable");
	b.update(2, kSym32VidFifoCtrl + base, 0x10u, 0x10u, "hpo vid fifo reset");
	b.waitSet(2, kSym32VidFifoCtrl + base, 0x100u, 100, "hpo vid fifo reset done");
	b.update(2, kSym32VidFifoCtrl + base, 0x10u, 0x0u, "hpo vid fifo unreset");
	b.waitClear(2, kSym32VidFifoCtrl + base, 0x100u, 100, "hpo vid fifo unreset done");
	b.update(2, kSym32VidFifoCtrl + base, 0x1u, 0x1u, "hpo vid fifo enable");
	b.update(2, kClockRampFifoCtrl + base, 0x10u, 0x10u, "hpo clock ramp fifo reset");
	b.waitSet(2, kClockRampFifoCtrl + base, 0x100000u, 100, "hpo clock ramp fifo reset done");
	b.update(2, kClockRampFifoCtrl + base, 0x10u, 0x0u, "hpo clock ramp fifo unreset");
	b.waitClear(2, kClockRampFifoCtrl + base, 0x100000u, 100, "hpo clock ramp fifo unreset done");
	b.update(2, kVidCrcCtrl + base, 0x11u, 0x11u, "hpo vid crc init");
	b.update(2, kClockRampFifoCtrl + base, 0x1u, 0x1u, "hpo clock ramp fifo enable");
	return b.n;
}

size_t blankAndDisableSteps(uint8_t se, ModeSet::Step *out) {
	Builder b { out };
	const uint32_t base = static_cast<uint32_t>(se) * kStride;
	b.update(2, kVidStreamCtrl + base, 0x1u, 0x0u, "hpo vid stream disable");
	b.waitClear(2, kVidStreamCtrl + base, 0x100u, 20000, "hpo vid stream blanked");
	b.update(2, kSym32VidFifoCtrl + base, 0x1u, 0x0u, "hpo vid fifo disable");
	b.update(2, kClockRampFifoCtrl + base, 0x1u, 0x0u, "hpo clock ramp fifo disable");
	b.update(2, kVidCrcCtrl + base, 0x11u, 0x0u, "hpo vid crc off");
	static constexpr uint32_t kGspIndices[] = { 0u, 2u, 3u, 4u, 5u, 11u };
	for (uint32_t idx : kGspIndices)
		b.update(2, kSdpGsp0 + idx + base, 0x1u, 0x0u, "hpo sdp gsp off");
	b.update(2, kSdpControl + base, 0x1u, 0x0u, "hpo sdp stream off");
	b.update(2, kSym32EncCtrl + base, 0x1u, 0x0u, "hpo sym32 enc disable");
	b.update(2, kStreamClkCtrl + base, 0x1u, 0x0u, "hpo stream enc clock off");
	return b.n;
}

size_t vpgPacketSteps(uint8_t se, uint8_t pktIdx, const uint32_t sdp[9], bool enable, bool immediate,
                      ModeSet::Step *out) {
	Builder b { out };
	const uint32_t base = static_cast<uint32_t>(se) * kStride;
	if (enable && sdp) {
		b.update(2, kVpgMemPwr + base, 0x11u, 0x1u, "hpo vpg poweron");
		b.waitClear(2, kVpgStatus + base, 0x2u, 500, "hpo vpg conflict clear wait");
		b.update(2, kVpgStatus + base, 0x10u, 0x10u, "hpo vpg conflict clear");
		b.update(2, kVpgAccessCtrl + base, 0xffu, static_cast<uint32_t>(pktIdx) * 9u, "hpo vpg data index");
		for (int i = 0; i < 9; i++)
			b.write(2, kVpgData + base, sdp[i], "hpo vpg data");
		const uint32_t bit = 1u << (pktIdx & 0xfu);
		b.update(2, (immediate ? kVpgImmediate : kVpgFrameUpdate) + base, bit, bit, "hpo vpg packet update");
		b.update(2, kSdpGsp0 + pktIdx + base, 0x1u, 0x1u, "hpo sdp gsp on");
		b.update(2, kSdpControl + base, 0x1u, 0x1u, "hpo sdp stream on");
	} else {
		b.update(2, kSdpGsp0 + pktIdx + base, 0x1u, 0x0u, "hpo sdp gsp off");
	}
	return b.n;
}

size_t dscPpsSteps(uint8_t se, const uint32_t pps[4][9], bool enable, ModeSet::Step *out) {
	Builder b { out };
	const uint32_t base = static_cast<uint32_t>(se) * kStride;
	if (!enable) {
		b.update(2, kSdpGsp11 + base, 0x1u, 0x0u, "hpo dsc pps gsp11 off");
		return b.n;
	}
	b.update(2, kSdpGsp11 + base, 0x60u, 0x60u, "hpo dsc pps 128B payload");
	for (uint32_t chunk = 0; chunk < 4; chunk++) {
		const uint32_t idx = 11u + chunk;
		b.waitClear(2, kVpgStatus + base, 0x2u, 500, "hpo vpg conflict clear wait");
		b.update(2, kVpgStatus + base, 0x10u, 0x10u, "hpo vpg conflict clear");
		b.update(2, kVpgAccessCtrl + base, 0xffu, idx * 9u, "hpo vpg pps index");
		for (int i = 0; i < 9; i++)
			b.write(2, kVpgData + base, pps[chunk][i], "hpo vpg pps data");
		const uint32_t bit = 1u << idx;
		b.update(2, kVpgImmediate + base, bit, bit, "hpo vpg pps immediate update");
	}
	b.update(2, kSdpGsp11 + base, 0xffff0000u, 0x00020000u, "hpo dsc pps line 2");
	b.update(2, kVidVbidCtrl + base, 0xffff0001u, 0x00030000u, "hpo dsc vbid line 3");
	b.update(2, kSdpGsp11 + base, 0x1u, 0x1u, "hpo dsc pps gsp11 on");
	b.update(2, kSdpControl + base, 0x1u, 0x1u, "hpo sdp stream on");
	return b.n;
}

bool allocatePayload(const DpTrain::Io &io, uint8_t lanes, uint8_t slots,
                     bool (*programSat)(void *ctx), void *satCtx) {
	auto write1 = [&](uint32_t addr, uint8_t v) { return io.write(io.ctx, addr, &v, 1); };
	auto read1 = [&](uint32_t addr, uint8_t &v) { return io.read(io.ctx, addr, &v, 1); };

	if (!write1(kPayloadTableStatus, 0x01) ||
	    !write1(kPayloadAllocSet, 0x01) ||
	    !write1(kPayloadAllocStart, 0x00) ||
	    !write1(kPayloadAllocCount, slots))
		return false;

	bool updated = false;
	for (uint32_t i = 0; i < 30; i++) {
		uint8_t st = 0;
		if (!read1(kPayloadTableStatus, st))
			return false;
		if (st & 0x01) {
			updated = true;
			break;
		}
		io.delayUs(io.ctx, 5000);
	}
	if (!updated)
		return false;

	if (programSat && !programSat(satCtx))
		return false;

	for (uint32_t i = 0; i < 30; i++) {
		uint8_t linkSt[3] {};
		if (!io.read(io.ctx, kLane01Status, linkSt, sizeof(linkSt)) || !DpTrain::linkUp(linkSt, lanes))
			return false;
		uint8_t st = 0;
		if (!read1(kPayloadTableStatus, st))
			return false;
		if (st & 0x02)
			return true;
		io.delayUs(io.ctx, 5000);
	}
	return false;
}

} // namespace Hpo
