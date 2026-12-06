//
//  dptrain.cpp
//  AMDRadeonRDNA4
//
//  See dptrain.hpp. The DC function each part mirrors is named above it.
//

#include "dptrain.hpp"

namespace DpTrain {

namespace {

// DPCD addresses.
constexpr uint32_t kTrainingAuxRdInterval = 0x00e;
constexpr uint32_t kLinkBwSet             = 0x100;
constexpr uint32_t kLaneCountSet          = 0x101;   // [4:0] lanes, [7] enhanced framing
constexpr uint32_t kTrainingPatternSet    = 0x102;   // [3:0] pattern, [5] scrambling off; the lanes' drive follows
constexpr uint32_t kTrainingLane0Set      = 0x103;
constexpr uint32_t kDownspreadCtrl        = 0x107;
constexpr uint32_t kChannelCodingSet      = 0x108;
constexpr uint32_t kSinkCount             = 0x200;
constexpr uint32_t kLane01Status          = 0x202;   // .. 0x207: status, alignment, sink status, adjust requests
constexpr uint32_t kSinkStatus            = 0x205;   // [3] INTRA_HOP_AUX_REPLY_INDICATION
constexpr uint32_t kSetPower              = 0x600;
constexpr uint32_t kFecConfiguration      = 0x120;   // [0] FEC_READY
constexpr uint32_t kUhbrAuxRdInterval     = 0x2216;  // 128B132B_TRAINING_AUX_RD_INTERVAL

constexpr uint8_t kMaxLevel = 3;
// A lane's pre-emphasis is limited by its voltage swing (voltage_swing_to_pre_emphasis).
constexpr uint8_t kMaxPreForSwing[4] = { 3, 2, 1, 0 };

// The six bytes from LANE0_1_STATUS on.
struct Status {
	uint8_t b[6];
	uint8_t lane(uint8_t l) const { return (b[l / 2] >> (4 * (l & 1))) & 0xf; }        // [0] CR, [1] EQ, [2] symbol lock
	uint8_t swing(uint8_t l) const { return (b[4 + l / 2] >> (4 * (l & 1))) & 0x3; }
	uint8_t pre(uint8_t l) const { return (b[4 + l / 2] >> (4 * (l & 1) + 2)) & 0x3; }
	uint8_t ffe(uint8_t l) const { return (b[4 + l / 2] >> (4 * (l & 1))) & 0xf; }
	bool all(uint8_t lanes, uint8_t bits) const {
		for (uint8_t l = 0; l < lanes; l++)
			if ((lane(l) & bits) != bits)
				return false;
		return true;
	}
	bool aligned() const { return b[2] & 1; }
	bool eqAligned128b() const { return (b[2] & 0x04) != 0; }
	bool cdsAligned128b() const { return (b[2] & 0x08) != 0; }
	bool ltFailed128b() const { return (b[2] & 0x10) != 0; }
};

struct Trainer {
	const Io   &io;
	const Sink &sink;
	const Link &link;
	uint8_t  swing { 0 }, pre { 0 };       // every lane is driven alike (disallow_per_lane_settings)
	uint8_t  ffePreset { 0 };              // 128b/132b maximized TX FFE preset (0..15)
	uint32_t crUs { 100 }, eqUs { 400 };   // what the sink wants between a change and a status read
	Status   st {};

	bool read(uint32_t address, uint8_t *data, size_t len) { return io.read(io.ctx, address, data, len); }
	bool write(uint32_t address, const uint8_t *data, size_t len) { return io.write(io.ctx, address, data, len); }
	bool write1(uint32_t address, uint8_t value) { return write(address, &value, 1); }

	// dp_hw_to_dpcd_lane_settings: the drive as TRAINING_LANEx_SET has it.
	uint8_t laneSet() const {
		return static_cast<uint8_t>(swing | (swing == kMaxLevel ? 0x04 : 0) | (pre << 3) | (pre == kMaxLevel ? 0x20 : 0));
	}

	// dp_set_hw_lane_settings, then dpcd_set_lt_pattern_and_lane_settings the
	// first time round and dpcd_set_lane_settings after; the sink's reading
	// interval; dp_get_lane_status_and_lane_adjust.
	bool round(bool first, Pattern p, uint32_t waitUs) {
		for (uint8_t l = 0; l < link.lanes; l++)
			if (!io.drive(io.ctx, l, swing, pre))
				return false;
		uint8_t buf[5];
		// TPS4 is sent scrambled; the others are not.
		buf[0] = static_cast<uint8_t>(p | (p == Tps4 ? 0 : 0x20));
		for (uint8_t l = 0; l < link.lanes; l++)
			buf[1 + l] = laneSet();
		if (!(first ? write(kTrainingPatternSet, buf, 1u + link.lanes) : write(kTrainingLane0Set, buf + 1, link.lanes)))
			return false;
		io.delayUs(io.ctx, waitUs);
		return read(kLane01Status, st.b, sizeof(st.b));
	}

	// dp_decide_lane_settings with maximize_lane_settings: the highest swing
	// and pre-emphasis any lane asks for, for all of them.
	void adjust() {
		uint8_t s = 0, p = 0;
		for (uint8_t l = 0; l < link.lanes; l++) {
			if (st.swing(l) > s)
				s = st.swing(l);
			if (st.pre(l) > p)
				p = st.pre(l);
		}
		swing = s;
		pre = p > kMaxPreForSwing[s] ? kMaxPreForSwing[s] : p;
	}

	// dp_enable_link_phy and dp_perform_link_training: one attempt.
	Result attempt() {
		if (isUhbr(link.rate))
			return attempt128b132b();
		swing = pre = 0;
		if (!io.phyOn(io.ctx, link))
			return Result::Io;
		if (!write1(kSetPower, 0x01))                       // D0
			return Result::Io;

		// decide_8b_10b_training_settings: the reading intervals, for
		// equalisation and for clock recovery.
		crUs = 100;
		eqUs = 400;
		if (sink.rev >= 0x12) {
			uint8_t interval = 0;
			if (!read(kTrainingAuxRdInterval, &interval, 1))
				return Result::Io;
			const uint8_t n = interval & 0x7f;
			eqUs = n >= 1 && n <= 4 ? n * 4000u : n == 5 ? 32000 : n == 6 ? 64000 : 400;
			if (!read(kTrainingAuxRdInterval, &interval, 1))
				return Result::Io;
			if (interval)
				crUs = (interval & 0x7f) ? (interval & 0x7f) * 4000u : 400;
		}

		// dpcd_exit_training_mode; dp_set_fec_ready (the sink's FEC_READY, then the link encoder's), as Linux does before
		// the link settings; dpcd_configure_channel_coding, dpcd_set_link_settings
		if (!write1(kTrainingPatternSet, 0))
			return Result::Io;
		if (link.fec && (!write1(kFecConfiguration, 0x01) || !io.fecReady || !io.fecReady(io.ctx, true)))
			return Result::Io;
		if (!write1(kChannelCodingSet, 0x01) ||                                       // 8b/10b
		    !write1(kDownspreadCtrl, 0x10) ||                                       // 0.5 % down-spread
		    !write1(kLaneCountSet, static_cast<uint8_t>(link.lanes | 0x80)) ||      // enhanced framing
		    !write1(kLinkBwSet, link.rate))
			return Result::Io;

		Result r = clockRecovery();
		if (r == Result::Ok)
			r = equalisation();
		if (r == Result::Io || !write1(kTrainingPatternSet, 0))   // dpcd_exit_training_mode
			return Result::Io;
		if (r != Result::Ok)
			return r;

		// dp_transition_to_video_idle, dp_check_link_loss_status
		if (!io.pattern(io.ctx, Video))
			return Result::Io;
		io.delayUs(io.ctx, 5000);
		uint8_t after[6];
		if (!read(kSinkCount, after, sizeof(after)))
			return Result::Io;
		for (uint8_t i = 0; i < 4; i++)
			st.b[i] = after[2 + i];                         // the same layout from LANE0_1_STATUS on
		return linkUp(st.b, link.lanes) ? Result::Ok : Result::LinkLost;
	}

	// perform_8b_10b_clock_recovery_sequence
	Result clockRecovery() {
		if (!io.pattern(io.ctx, Tps1))
			return Result::Io;
		// Five rounds at one voltage swing, a hundred in all.
		for (uint32_t same = 0, rounds = 0; same < 5 && rounds < 100; rounds++) {
			if (!round(rounds == 0, Tps1, crUs))
				return Result::Io;
			if (st.all(link.lanes, 0x1))
				return Result::Ok;
			if (swing == kMaxLevel)
				break;
			same = st.swing(0) == swing ? same + 1 : 0;
			adjust();
		}
		return Result::ClockRecovery;
	}

	// perform_8b_10b_channel_equalization_sequence
	Result equalisation() {
		const Pattern p = sink.tps4 ? Tps4 : sink.tps3 ? Tps3 : Tps2;   // the DCN 4.01 encoder sends all of them
		if (!io.pattern(io.ctx, p))
			return Result::Io;
		for (uint32_t tries = 0; tries <= 5; tries++) {
			if (!round(tries == 0, p, eqUs))
				return Result::Io;
			if (!st.all(link.lanes, 0x1))
				return Result::ClockLost;
			if (st.all(link.lanes, 0x6) && st.aligned())
				return Result::Ok;
			adjust();
		}
		return Result::Equalisation;
	}

	// dpcd_exit_training_mode (128b/132b): write 0 to DP_TRAINING_PATTERN_SET, then poll
	// DP_SINK_STATUS[3] (INTRA_HOP_AUX_REPLY_INDICATION) until clear.
	bool exitTraining128b() {
		if (!write1(kTrainingPatternSet, 0))
			return false;
		const uint32_t maxMs = sink.lttprCount ? static_cast<uint32_t>(sink.lttprCount) * 300u : 10u;
		for (uint32_t ms = 0; ms <= maxMs; ms++) {
			uint8_t sinkSt = 0;
			if (!read(kSinkStatus, &sinkSt, 1))
				return false;
			if (!(sinkSt & 0x08))
				return true;
			if (ms < maxMs)
				io.delayUs(io.ctx, 1000);
		}
		return true;
	}

	// Extract per-lane TX FFE presets (0..15) and maximize across active lanes so both DPCD 0x103..0x106
	// and the hardware DMUB call agree (disallow_per_lane_settings = true in amdgpu).
	void decideFfe(uint8_t dpcdLanes[4]) {
		uint8_t maxP = 0;
		for (uint8_t l = 0; l < link.lanes && l < 4; l++) {
			const uint8_t p = st.ffe(l);
			if (p > maxP)
				maxP = p;
		}
		for (uint8_t l = 0; l < 4; l++)
			dpcdLanes[l] = l < link.lanes ? maxP : 0;
		ffePreset = maxP;
	}

	// dp_perform_128b_132b_link_training (dc/link/protocols/link_dp_training_128b_132b.c)
	Result attempt128b132b() {
		ffePreset = 0;
		if (!io.phyOn(io.ctx, link))
			return Result::Io;
		if (!write1(kSetPower, 0x01) || !exitTraining128b())
			return Result::Io;
		// 128b/132b has mandatory built-in FEC (no 0x120 FEC_READY write); enhanced framing bit is 0.
		if (!write1(kChannelCodingSet, 0x02) ||
		    !write1(kDownspreadCtrl, 0x10) ||
		    !write1(kLaneCountSet, link.lanes) ||
		    !write1(kLinkBwSet, link.rate))
			return Result::Io;

		// Channel EQ done sequence: TPS1 -> read 0x2216 & 0x202..0x207 -> FFE + TPS2 + 5-byte write.
		if (!io.pattern(io.ctx, Tps1) || !write1(kTrainingPatternSet, 0x01))
			return Result::Io;
		uint8_t auxRdRaw = 0;
		if (!read(kUhbrAuxRdInterval, &auxRdRaw, 1) || !read(kLane01Status, st.b, sizeof(st.b)))
			return Result::Io;
		uint32_t auxRdUs = uhbrAuxRdIntervalUs(auxRdRaw);
		uint8_t dpcdFfe[4] {};
		decideFfe(dpcdFfe);
		if (io.ffe && !io.ffe(io.ctx, ffePreset))
			return Result::Io;
		if (!io.pattern(io.ctx, Tps2))
			return Result::Io;
		const uint8_t tps2Buf[5] = { 0x02, dpcdFfe[0], dpcdFfe[1], dpcdFfe[2], dpcdFfe[3] };
		if (!write(kTrainingPatternSet, tps2Buf, sizeof(tps2Buf)))
			return Result::Io;

		// Loop 1: poll for CHANNEL_EQ_DONE across all active lanes (max 20 iterations).
		uint32_t eqWaitUs = 0;
		Result r = Result::Ok;
		for (uint32_t loop = 1;; loop++) {
			io.delayUs(io.ctx, auxRdUs);
			eqWaitUs += auxRdUs;
			if (!read(kLane01Status, st.b, sizeof(st.b)) || !read(kUhbrAuxRdInterval, &auxRdRaw, 1))
				return Result::Io;
			auxRdUs = uhbrAuxRdIntervalUs(auxRdRaw);
			if (st.all(link.lanes, 0x02))
				break;
			if (loop >= 20) {
				r = Result::Equalisation;
				break;
			}
			if (st.ltFailed128b()) {
				r = Result::LtFailed;
				break;
			}
			decideFfe(dpcdFfe);
			if (io.ffe && !io.ffe(io.ctx, ffePreset))
				return Result::Io;
			if (!write(kTrainingLane0Set, dpcdFfe, sizeof(dpcdFfe)))
				return Result::Io;
		}

		// Loop 2: poll for EQ_INTERLANE_ALIGN_DONE_128b_132b (400 ms total with Loop 1, 2500 us step).
		while (r == Result::Ok && !st.eqAligned128b()) {
			if (eqWaitUs >= 400000u) {
				r = Result::Equalisation;
				break;
			}
			if (st.ltFailed128b()) {
				r = Result::LtFailed;
				break;
			}
			io.delayUs(io.ctx, 2500);
			eqWaitUs += 2500;
			if (!read(kLane01Status, st.b, sizeof(st.b)))
				return Result::Io;
		}

		// CDS done sequence: DPCD TPS2_CDS (0x03), poll SYMBOL_LOCKED + CDS_INTERLANE_ALIGN_DONE.
		if (r == Result::Ok) {
			if (!write1(kTrainingPatternSet, 0x03))
				return Result::Io;
			const uint32_t cdsLimitUs = (static_cast<uint32_t>(sink.lttprCount) + 1u) * 20000u;
			uint32_t cdsWaitUs = 0;
			for (;;) {
				io.delayUs(io.ctx, 2500);
				cdsWaitUs += 2500;
				if (!read(kLane01Status, st.b, sizeof(st.b)))
					return Result::Io;
				if (st.all(link.lanes, 0x04) && st.cdsAligned128b())
					break;
				if (st.ltFailed128b()) {
					r = Result::LtFailed;
					break;
				}
				if (cdsWaitUs >= cdsLimitUs) {
					r = Result::Cds;
					break;
				}
			}
		}

		if (!exitTraining128b())
			return Result::Io;
		if (r != Result::Ok)
			return r;

		// dp_transition_to_video_idle, dp_check_link_loss_status
		if (!io.pattern(io.ctx, Video))
			return Result::Io;
		io.delayUs(io.ctx, 5000);
		uint8_t after[6];
		if (!read(kSinkCount, after, sizeof(after)))
			return Result::Io;
		for (uint8_t i = 0; i < 4; i++)
			st.b[i] = after[2 + i];
		return linkUp(st.b, link.lanes) ? Result::Ok : Result::LinkLost;
	}
};

} // namespace

bool linkUp(const uint8_t status[3], uint8_t lanes) {
	Status st {};
	for (size_t i = 0; i < 3; i++)
		st.b[i] = status[i];
	return lanes && st.all(lanes, 0x7) && st.aligned();
}

const char *resultName(Result r) {
	switch (r) {
	case Result::Ok:            return "trained";
	case Result::BadLink:       return "not a link of this sink";
	case Result::Io:            return "hardware or AUX failure";
	case Result::ClockRecovery: return "no clock recovery";
	case Result::Equalisation:  return "no channel equalisation";
	case Result::ClockLost:     return "clock recovery lost during equalisation";
	case Result::LinkLost:      return "link lost after training";
	case Result::Cds:           return "128b/132b CDS timed out";
	case Result::LtFailed:      return "128b/132b sink reported LT_FAILED";
	}
	return "?";
}

bool parseCaps(const uint8_t *caps, size_t len, Sink &out) {
	if (!caps || len < 4)
		return false;
	out.rev = caps[0];
	out.maxRate = caps[1];
	out.maxLanes = caps[2] & 0x1f;
	out.tps3 = caps[2] & 0x40;
	out.tps4 = caps[3] & 0x80;
	const bool rate = out.maxRate == kRbr || out.maxRate == kHbr || out.maxRate == kHbr2 || out.maxRate == kHbr3;
	const bool lanes = out.maxLanes == 1 || out.maxLanes == 2 || out.maxLanes == 4;
	return out.rev >= 0x10 && rate && lanes;
}

void parseUhbrCaps(uint8_t codingCap, uint8_t uhbrRates, uint8_t auxRdInterval, Sink &out) {
	out.coding128b132b = (codingCap & 0x02) != 0;
	out.uhbrRates = out.coding128b132b ? static_cast<uint8_t>(uhbrRates & 0x07) : 0;
	out.uhbrAuxRdInterval = out.coding128b132b ? auxRdInterval : 0;
}

// dp_parse_lttpr_repeater_count (link_dp_capability.c): 0x80->1 .. 0x01->8, else 0.
static uint8_t parseLttprRepeaterCount(uint8_t raw) {
	switch (raw) {
	case 0x80: return 1;
	case 0x40: return 2;
	case 0x20: return 3;
	case 0x10: return 4;
	case 0x08: return 5;
	case 0x04: return 6;
	case 0x02: return 7;
	case 0x01: return 8;
	default:   return 0;
	}
}

void parseLttprCaps(const uint8_t lttpr[8], Sink &out) {
	out.lttprRev = 0;
	out.lttprCount = 0;
	out.lttprUhbrRates = 0;
	if (!lttpr)
		return;
	out.lttprRev = lttpr[0];
	out.lttprCount = parseLttprRepeaterCount(lttpr[2]);
	out.lttprUhbrRates = static_cast<uint8_t>(lttpr[7] & 0x07);
}

// dc_dsc_parse_dsc_dpcd and its helpers (dsc_buff_block_size_from_dpcd, dsc_line_buff_depth_from_dpcd,
// dsc_throughput_from_dpcd, dsc_bpp_increment_div_from_dpcd), dsc[i] = DPCD 0x060 + i.
bool parseDscCaps(const uint8_t dsc[16], DscCaps &out) {
	out = DscCaps {};
	if (!dsc || !(dsc[0x0] & 0x01))                                      // DP_DSC_DECOMPRESSION_IS_SUPPORTED
		return false;
	out.version = dsc[0x1];
	static constexpr uint32_t kBlock[4] = { 1024, 4 * 1024, 16 * 1024, 64 * 1024 };
	out.rcBufferBytes = (dsc[0x3] + 1u) * kBlock[dsc[0x2] & 0x03];
	out.sliceCaps1 = dsc[0x4];
	const uint8_t depth = dsc[0x5];
	if (depth <= 7)
		out.lineBufferBits = static_cast<uint8_t>(depth + 9);
	else if (depth == 8)
		out.lineBufferBits = 8;
	else
		return false;
	out.blockPrediction = dsc[0x6] & 0x01;
	out.maxBitsPerPixel16 = static_cast<uint16_t>(dsc[0x7] | dsc[0x8] << 8);
	out.colorFormats = dsc[0x9];
	out.colorDepths = dsc[0xa];
	// 0 unsupported, 1-14: 340 to 1000 in steps of 50 (1: 340, 2: 400), 15: 170 (DP 1.4a)
	auto throughput = [](uint8_t code, uint32_t &mps) {
		if (code > 15)
			return false;
		mps = code == 0 ? 0 : code == 15 ? 170 : code == 1 ? 340 : 400 + (code - 2u) * 50;
		return true;
	};
	if (!throughput(dsc[0xb] & 0x0f, out.throughputMode0) || !throughput(dsc[0xb] >> 4, out.throughputMode1))
		return false;
	out.throughputMode0 += (dsc[0x2] >> 3) * 2u;                       // DP 2.1a: the mode 0 delta, in 2 MPixels/s
	out.maxSliceWidth = dsc[0xc] * 320u;
	out.sliceCaps2 = dsc[0xd];
	static constexpr uint8_t kDiv[5] = { 16, 8, 4, 2, 1 };
	if ((dsc[0xf] & 0x7) > 4)
		return false;
	out.bppIncrementDiv = kDiv[dsc[0xf] & 0x7];
	return true;
}

bool dscDecodesRgb(const DscCaps &caps, uint8_t bpc) {
	const uint8_t depth = bpc == 8 ? 0x02 : bpc == 10 ? 0x04 : bpc == 12 ? 0x08 : 0;

	return (caps.colorFormats & 0x01) && (caps.colorDepths & depth);
}

bool pickLink(const Sink &sink, uint32_t pixelClockKHz, uint32_t bitsPerPixel, Link &out) {
	static constexpr uint8_t rates[] = { kRbr, kHbr, kHbr2, kHbr3 };
	const uint64_t need = static_cast<uint64_t>(pixelClockKHz) * bitsPerPixel;
	for (uint8_t rate : rates) {
		if (rate > sink.maxRate)
			break;
		for (uint8_t lanes = 1; lanes <= sink.maxLanes; lanes *= 2) {
			const Link l { lanes, rate };
			if (bandwidthKbps(l) >= need) {
				out = l;
				return true;
			}
		}
	}
	return false;
}

// perform_link_training_with_retries
Result bringUp(const Io &io, const Sink &sink, const Link &link, Report *report) {
	Report dummy;
	Report &rep = report ? *report : dummy;
	rep = Report {};
	const bool lanes = link.lanes == 1 || link.lanes == 2 || link.lanes == 4;
	const bool rateOk = isUhbr(link.rate)
		? (sink.coding128b132b && (sink.uhbrRates & link.rate) != 0)
		: (link.rate >= kRbr && link.rate <= sink.maxRate);
	if (!lanes || link.lanes > sink.maxLanes || !rateOk)
		return rep.result = Result::BadLink;

	Trainer t { io, sink, link };
	uint32_t pauseMs = 50;
	for (rep.attempts = 1;; rep.attempts++) {
		rep.result = rep.tries[rep.attempts - 1] = t.attempt();
		rep.swing = t.swing;
		rep.preEmphasis = t.pre;
		rep.ffePreset = t.ffePreset;
		for (size_t i = 0; i < sizeof(rep.status); i++)
			rep.status[i] = t.st.b[i];
		// A sink that stopped answering will not start again by itself.
		if (rep.result == Result::Ok || rep.result == Result::Io || rep.attempts == kAttempts)
			return rep.result;
		// dp_disable_link_phy: the sink to D3 (amdgpu does not look at whether
		// it took that), the transmitter off.
		uint8_t d3 = 0x02;
		io.write(io.ctx, kSetPower, &d3, 1);
		if (!io.phyOff(io.ctx))
			return rep.result = Result::Io;
		pauseMs += 50;
		io.delayUs(io.ctx, pauseMs * 1000);
	}
}

} // namespace DpTrain
