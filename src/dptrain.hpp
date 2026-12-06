//
//  dptrain.hpp
//  AMDRadeonRDNA4
//
//  DisplayPort link training (8b/10b and 128b/132b UHBR): what brings a link
//  up before a stream can be sent over it. The firmware does this for the boot
//  display and the driver has never had to; a second DisplayPort display, or
//  the boot display after an unplug or mode switch to UHBR, needs it.
//
//  The procedure is amdgpu DC's (dp_enable_link_phy, dp_perform_link_training
//  and perform_link_training_with_retries in dc/link/protocols): transmitter
//  on, the sink woken and told the rate and lane count, clock recovery on
//  TPS1, channel equalisation on TPS4, TPS3 or TPS2, each with the lanes'
//  voltage swing and pre-emphasis raised as the sink asks, then the pattern
//  off and one look at the link status. tools/gen/pipegen runs Linux's own code
//  against simulated sinks (its "dplink" scenario) and test/atomdump.cpp
//  holds this one's sequence of DPCD transfers, patterns, drive settings and
//  delays against Linux's, sink by sink (test/ref/dp_train_linux.inc).
//
//  Left out, unlike amdgpu: non-transparent LTTPR per-segment training, FEC,
//  granting POST_LT_ADJ_REQ, and falling back to a lower rate or lane count:
//  amdgpu does that while it detects the display, not here.
//
//  Freestanding: everything the hardware and the sink do comes through Io.
//  Shared by the kext and the host test.
//

#ifndef DpTrain_hpp
#define DpTrain_hpp

#include <stddef.h>
#include <stdint.h>

namespace DpTrain {

// Rates as the sink's LINK_BW_SET takes them: the lane's bit rate / 0.27 Gbit/s.
constexpr uint8_t kRbr = 0x06, kHbr = 0x0a, kHbr2 = 0x14, kHbr3 = 0x1e;
constexpr uint8_t kUhbr10 = 0x01, kUhbr20 = 0x02, kUhbr13_5 = 0x04;

constexpr bool isUhbr(uint8_t rate) {
	return rate == kUhbr10 || rate == kUhbr20 || rate == kUhbr13_5;
}

constexpr uint32_t linkRateMbps(uint8_t rate) {
	return rate == kRbr ? 1620 : rate == kHbr ? 2700 : rate == kHbr2 ? 5400 : rate == kHbr3 ? 8100 :
	       rate == kUhbr10 ? 10000 : rate == kUhbr13_5 ? 13500 : rate == kUhbr20 ? 20000 : 0;
}

struct Link {
	uint8_t lanes;   // 1, 2 or 4
	uint8_t rate;    // kRbr .. kHbr3, or kUhbr10 / kUhbr13_5 / kUhbr20
	bool    fec;     // forward error correction (a DSC stream needs it): made ready on both ends before training
};

// Decode DPCD 0x2216 (128B132B_TRAINING_AUX_RD_INTERVAL) into microseconds.
// Bit 7 (UNIT): 0 = 2 ms, 1 = 1 ms; bits [6:0] (VALUE): (VALUE + 1) * unit.
constexpr uint32_t uhbrAuxRdIntervalUs(uint8_t raw) {
	return (static_cast<uint32_t>(raw & 0x7fu) + 1u) * ((raw & 0x80u) ? 1000u : 2000u);
}

// The symbol clock of an 8b/10b rate (what the transmitter is enabled with), and what
// a link carries: 8 of every 10 bits on each lane for 8b/10b, or 96.41% effective
// efficiency (96.71% data efficiency x 99.7% downspread) for 128b/132b UHBR.
constexpr uint32_t symbolClockKHz(uint8_t rate) { return rate * 27000u; }
constexpr uint32_t bandwidthKbps(const Link &l) {
	return isUhbr(l.rate)
		? static_cast<uint32_t>(static_cast<uint64_t>(linkRateMbps(l.rate)) * 1000ULL * l.lanes / 10000ULL * 9641ULL)
		: l.rate * 270000u / 10 * 8 * l.lanes;
}
static_assert(symbolClockKHz(kHbr2) == 540000 && bandwidthKbps(Link { 4, kHbr2 }) == 17280000, "HBR2");
static_assert(bandwidthKbps(Link { 4, kUhbr10 }) == 38564000, "UHBR10");
static_assert(bandwidthKbps(Link { 4, kUhbr13_5 }) == 52061400, "UHBR13.5");
static_assert(bandwidthKbps(Link { 4, kUhbr20 }) == 77128000, "UHBR20");

// The training pattern on the main link; the numbers are the sink's
// TRAINING_PATTERN_SELECT values.
enum Pattern : uint8_t { Video = 0, Tps1 = 1, Tps2 = 2, Tps3 = 3, Tps4 = 7 };

// What training needs to know of the sink: its receiver capability field.
// A DP 1.4 sink's Display Stream Compression decoder, from DPCD 0x060..0x06F (DP_DSC_SUPPORT on), as Linux's
// dc_dsc_parse_dsc_dpcd (dc/dsc/dc_dsc.c) reads it; a branch device's extra caps (0x0A0) are not read.
struct DscCaps {
	uint8_t  version;            // DP_DSC_REV: major in [3:0], minor in [7:4] (0x11 = 1.1, 0x21 = 1.2)
	uint32_t rcBufferBytes;      // the rate buffer: (RC_BUF_SIZE + 1) blocks of 1, 4, 16 or 64 KiB
	uint8_t  sliceCaps1;         // DP_DSC_SLICE_CAP_1: 1, 2, 4, 6, 8, 10, 12 slices per line, bit 0 on
	uint8_t  sliceCaps2;         // DP_DSC_SLICE_CAP_2: 16, 20, 24 slices
	uint8_t  lineBufferBits;     // line buffer bit depth, 8 to 16
	bool     blockPrediction;
	uint16_t maxBitsPerPixel16;  // DP_DSC_MAX_BITS_PER_PIXEL (eDP: bits per pixel in 1/16, 0 for DP)
	uint8_t  colorFormats;       // DP_DSC_DEC_COLOR_FORMAT_CAP: RGB 1, 4:4:4 2, simple 4:2:2 4, native 4:2:2 8, native 4:2:0 16
	uint8_t  colorDepths;        // DP_DSC_DEC_COLOR_DEPTH_CAP: 8 bpc 2, 10 bpc 4, 12 bpc 8
	uint32_t throughputMode0;    // MPixels/s with one pixel per clock (plus the DP 2.1 delta)
	uint32_t throughputMode1;    // ... with two (4:2:0 and native 4:2:2)
	uint32_t maxSliceWidth;      // pixels (DP_DSC_MAX_SLICE_WIDTH x 320)
	uint8_t  bppIncrementDiv;    // the bits-per-pixel step is 1 / this: 16, 8, 4, 2 or 1
};
// False if the sink has no DSC decoder or a field holds a value Linux refuses.

struct Sink {
	uint8_t rev;        // DPCD_REV, 0x12 = 1.2
	uint8_t maxRate;    // MAX_LINK_RATE
	uint8_t maxLanes;   // MAX_LANE_COUNT
	bool    tps3, tps4; // training patterns it supports beyond TPS2
	bool    hasDsc;     // a DSC decoder (DPCD 1.4 and DP_DSC_SUPPORT), described by dsc
	DscCaps dsc;
	bool    coding128b132b { false };   // MAIN_LINK_CHANNEL_CODING (0x006) bit 1
	uint8_t uhbrRates { 0 };            // 128B132B_SUPPORTED_LINK_RATES (0x2215)
	uint8_t uhbrAuxRdInterval { 0 };    // 128B132B_TRAINING_AUX_RD_INTERVAL (0x2216)
	uint8_t lttprRev { 0 };             // 0xF0000 LTTPR revision
	uint8_t lttprCount { 0 };           // 0xF0002 decoded repeater count (0..8)
	uint8_t lttprUhbrRates { 0 };       // 0xF0007 PHY_REPEATER_128B132B_RATES
};
// From DPCD 0x000 on (at least four bytes). False if they are not a sink's.
bool parseCaps(const uint8_t *caps, size_t len, Sink &out);
// Decode DP 2.0/2.1 128b/132b UHBR capabilities (DPCD 0x006, 0x2215, 0x2216).
void parseUhbrCaps(uint8_t codingCap, uint8_t uhbrRates, uint8_t auxRdInterval, Sink &out);
// Decode LTTPR capabilities from DPCD 0xF0000..0xF0007 (dp_parse_lttpr_repeater_count).
void parseLttprCaps(const uint8_t lttpr[8], Sink &out);
// From DPCD 0x060 on: false if the sink has no DSC decoder or a field holds a value Linux refuses.
bool parseDscCaps(const uint8_t dsc[16], DscCaps &out);
// Whether the decoder takes an RGB stream of that bit depth (8, 10 or 12), as setup_dsc_config asks.
bool dscDecodesRgb(const DscCaps &caps, uint8_t bpc);



// Whether a link is up, from the sink's LANE0_1_STATUS, LANE2_3_STATUS and
// LANE_ALIGN_STATUS_UPDATED (DPCD 0x202..0x204): clock recovery, equalisation
// and symbol lock on every lane, and the lanes aligned (what
// dp_check_link_loss_status looks at).
bool linkUp(const uint8_t status[3], uint8_t lanes);

// The smallest link of the sink's that carries a stream: amdgpu's order
// (decide_dp_link_settings), more lanes before a higher rate. False if even
// the sink's largest is too small.
bool pickLink(const Sink &sink, uint32_t pixelClockKHz, uint32_t bitsPerPixel, Link &out);

// The hardware and the sink. Each returns false if it could not be done,
// which ends the training.
struct Io {
	void *ctx;
	bool (*read)(void *ctx, uint32_t address, uint8_t *data, size_t len);          // the sink's DPCD, over AUX
	bool (*write)(void *ctx, uint32_t address, const uint8_t *data, size_t len);
	bool (*phyOn)(void *ctx, const Link &link);     // transmitter on at this rate and lane count
	bool (*phyOff)(void *ctx);
	bool (*pattern)(void *ctx, Pattern p);          // what the transmitter sends
	bool (*drive)(void *ctx, uint8_t lane, uint8_t swing, uint8_t preEmphasis);   // one lane, levels 0..3
	void (*delayUs)(void *ctx, uint32_t us);
	bool (*fecReady)(void *ctx, bool ready);        // the link encoder's FEC ready (Link::fec only)
	bool (*ffe)(void *ctx, uint8_t preset);         // 128b/132b TX FFE preset (0..15, single call for all lanes)
};

enum class Result : uint8_t {
	Ok,
	BadLink,         // not a link this sink has
	Io,              // the hardware or the AUX channel failed
	ClockRecovery,   // no lock on TPS1 at any drive the sink asked for
	Equalisation,    // no equalisation, symbol lock or alignment in six tries (8b/10b) or EQ phase (128b/132b)
	ClockLost,       // clock recovery went away during equalisation
	LinkLost,        // trained, but the status afterwards said otherwise
	Cds,             // 128b/132b CDS (symbol lock + CDS interlane align) timed out
	LtFailed,        // 128b/132b sink asserted LT_FAILED_128b_132b (DPCD 0x204 bit 4)
};
const char *resultName(Result r);

struct Report {
	Result  result;
	uint8_t attempts;              // 1..kAttempts
	Result  tries[4];              // what each attempt ended in
	uint8_t swing, preEmphasis;    // the drive the lanes ended on (8b/10b)
	uint8_t ffePreset;             // the TX FFE preset the lanes ended on (128b/132b)
	uint8_t status[6];             // the last LANE0_1_STATUS .. ADJUST_REQUEST_LANE2_3 read
};

// amdgpu trains up to four times at the same settings, with the sink put to
// sleep, the transmitter off and a growing pause in between.
constexpr uint8_t kAttempts = 4;

// Bring `link` up. After Result::Ok the link carries the idle pattern and
// the transmitter is on; after any other the transmitter is as the last
// attempt left it (on, for a training failure), for the caller to turn off.
Result bringUp(const Io &io, const Sink &sink, const Link &link, Report *report = nullptr);

} // namespace DpTrain

#endif /* DpTrain_hpp */
