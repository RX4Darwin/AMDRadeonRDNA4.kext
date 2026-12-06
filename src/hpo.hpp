//
//  hpo.hpp
//  AMDRadeonRDNA4
//
//  DCN 4.01 HPO DisplayPort stream encoder, DCCG stream clocks, OPTC out mux,
//  VPG generic/PPS info packets, and DPCD 128b/132b SST payload allocation
//  (dcn31_hpo_dp_stream_encoder.c, dcn401_dccg.c, dcn401_optc.c, link_dpms.c).
//
//  Freestanding; shared by the kext and the host test (test/atomdump.cpp).
//

#ifndef Hpo_hpp
#define Hpo_hpp

#include <stddef.h>
#include <stdint.h>

#include "dptrain.hpp"
#include "edid.hpp"
#include "modeset.hpp"

namespace Hpo {

constexpr uint32_t kStride    = 0xd4;   // DMU seg 2 stride per HPO stream encoder (0..3) and VPG (5..8)
constexpr uint32_t kOtgStride = 0x80;   // DMU seg 2 stride per OTG (0..3)
constexpr size_t   kMaxSteps  = 64;

struct StreamAttr {
	Edid::DetailedTiming timing;
	uint8_t bpc { 10 };                 // 8, 10, or 12
	bool    compressed { false };       // true when feeding DSC into HPO stream encoder
	bool    vscColorimetry { false };   // set MSA MISC1 bit 6 when VSC SDP carries colorimetry
};

struct Payload {
	uint8_t  slots { 0 };               // 1..63 MTP slots (0 when deallocating)
	uint32_t rateX { 0 };               // DP_DPHY_SYM32_VC_RATE_CNTL integer part [31:25]
	uint32_t rateY { 0 };               // DP_DPHY_SYM32_VC_RATE_CNTL 25-bit ceiling fraction [24:0]
	uint16_t hblankMinSymWidth { 0 };   // DP_SYM32_ENC_HBLANK_CONTROL [15:0]
};

// Compute MTP slot count, throttled VCP X.Y rate, and HBLANK_MINIMUM_SYMBOL_WIDTH for a 128b/132b
// stream at `bitsPerPixel16` (bits per pixel in 1/16, e.g. 480 = 30 bpp uncompressed 10 bpc,
// 256 = 16.0 bpp DSC). Pass `numSlicesH > 0` for DSC streams so Linux's DSC slice overhead
// (dc_dsc_stream_bandwidth_overhead_in_kbps) is included; pass 0 for uncompressed streams
// (apply_128b_132b_stream_overhead). Returns false if the mode exceeds 63 MTP slots on `link`.
bool computePayload(const Edid::DetailedTiming &t, uint32_t bitsPerPixel16, const DpTrain::Link &link,
                    Payload &out, uint8_t numSlicesH = 0);

// Ensure HPO_TOP_HW_CONTROL.HPO_IO_EN = 1 (DMU seg 3, 0x0e44) and DPSTREAMCLK0 is un-gated
// (DCCG_GATE_DISABLE_CNTL5, DMU seg 1, 0x0069 bits 6..7).
size_t ioEnableSteps(ModeSet::Step *out);

// OPTC401 OTG_OUT_MUX (DMU seg 2, 0x1b43 + otg * 0x80): 2 = HPO, 0 = DIO.
size_t optcOutMuxSteps(uint8_t otg, bool hpo, ModeSet::Step *out);

// DCCG401 DPSTREAMCLK + SYMCLK32_SE enable/disable (seg 1 0x004a/0x0065/0x0069 + seg 2 0x005a).
size_t dccgStreamClkSteps(uint8_t otg, uint8_t se, uint8_t phy, bool enable, ModeSet::Step *out);

// dcn31_hpo_dp_stream_enc_set_stream_attribute: double-buffer enables, pixel format, MSA0..8.
size_t streamAttributeSteps(uint8_t se, const StreamAttr &attr, ModeSet::Step *out);

// dcn31_hpo_dp_stream_enc_enable_stream + map_stream_to_link (seg 2 0x3623/0x365d + seg 3 0x0e56+se).
size_t enableStreamSteps(uint8_t se, uint8_t linkEnc, ModeSet::Step *out);

// dcn31_set_hblank_min_symbol_width + dcn31_hpo_dp_stream_enc_dp_unblank.
size_t unblankSteps(uint8_t se, uint8_t otg, uint16_t hblankMinSymWidth, ModeSet::Step *out);

// dcn31_hpo_dp_stream_enc_dp_blank + stop_dp_info_packets + disable.
size_t blankAndDisableSteps(uint8_t se, ModeSet::Step *out);

// Write a 36-byte (9-dword) generic SDP to VPG(5+se) slot `pktIdx` (0=VSC, 3=HDR10) and enable/disable
// its continuous transmission in DP_SYM32_ENC_SDP_GSP<pktIdx> + SDP_STREAM_ENABLE.
size_t vpgPacketSteps(uint8_t se, uint8_t pktIdx, const uint32_t sdp[9], bool enable, bool immediate,
                      ModeSet::Step *out);

// dcn31_hpo_dp_stream_enc_set_dsc_pps_info_packet: write 4x9 dwords to VPG(5+se) slots 11..14,
// enable GSP11 (128B payload, line 2) + VBID compressed flag (line 3) + SDP_STREAM_ENABLE.
size_t dscPpsSteps(uint8_t se, const uint32_t pps[4][9], bool enable, ModeSet::Step *out);

// DPCD 128b/132b SST payload allocation/deallocation (link_dpms.c: update_sst_payload):
//   0x2c0=1 -> 0x1c0=1, 0x1c1=0, 0x1c2=slots -> poll 0x2c0&1 -> programSat() (SAT + ACT) -> poll 0x2c0&2.
// `slots = 0` deallocates the payload.
bool allocatePayload(const DpTrain::Io &io, uint8_t lanes, uint8_t slots,
                     bool (*programSat)(void *ctx), void *satCtx);

} // namespace Hpo

#endif /* Hpo_hpp */
