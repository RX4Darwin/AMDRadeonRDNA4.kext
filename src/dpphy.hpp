//
//  dpphy.hpp
//  AMDRadeonRDNA4
//
//  What DisplayPort link training (dptrain.hpp) asks of the hardware, for
//  DCN 4.01: the link encoder registers behind a training pattern, and the
//  DMUB commands that turn the transmitter on and off and set the lanes'
//  drive. As amdgpu's link encoder has them (dcn10_link_encoder.c:
//  enc1_configure_encoder, dcn10_link_encoder_dp_set_phy_pattern,
//  link_encoder_disable, and the bp_transmitter_control it fills for
//  transmitter_control_v1_7).
//
//  test/atomdump.cpp holds the register steps against what Linux writes
//  while it trains (test/ref/dp_train_linux.inc, kTrainRegs_*).
//
//  Freestanding; shared by the kext and the host test.
//

#ifndef DpPhy_hpp
#define DpPhy_hpp

#include <stddef.h>
#include <stdint.h>

#include "dmub.hpp"
#include "dptrain.hpp"
#include "modeset.hpp"

namespace DpPhy {

constexpr size_t kMaxSteps = 8;

// Each writes its steps (DMU segment 2 updates and writes) to `out`, which
// has room for kMaxSteps, and returns how many. `link` is the link encoder
// (0 = UNIPHY A).

// Before the transmitter is enabled: the lane count, and the scrambler
// reset every 512th symbol.
size_t configureSteps(uint8_t link, uint8_t lanes, ModeSet::Step *out);
// A training pattern on the main link, or (Video) what the stream encoder
// sends, with the link marked trained.
size_t patternSteps(uint8_t link, DpTrain::Pattern p, ModeSet::Step *out);
// After the transmitter is disabled.
size_t offSteps(uint8_t link, ModeSet::Step *out);
// FEC ready on the link encoder (enc2_fec_set_ready), during training, after the sink's FEC_READY.
size_t fecReadySteps(uint8_t link, bool ready, ModeSet::Step *out);

// Once the link is trained and before the stream is unblanked: the link
// encoder's back end in DisplayPort mode and on, stream encoder `dig` clocked
// from this link's PHY, connected to the back end, on and mapped to the link
// (what link_set_dpms_on does there: dcn401_link_encoder_setup,
// dccg401_enable_symclk_se, connect_dig_be_to_fe, enc401_stream_encoder_enable
// and _map_to_link). test/atomdump.cpp finds each step in the generated
// DisplayPort tables' wake part.
size_t streamSteps(uint8_t dig, uint8_t link, ModeSet::Step *out);

// The transmitter of `link`, whose connector's hot-plug pin is `hpd`
// (counting from 1). The symbol clock goes in units of 10 kHz.
void buildEnable(Dmub::Cmd cmd, uint8_t link, uint8_t hpd, const DpTrain::Link &l);
// The lanes' voltage swing and pre-emphasis (levels 0..3). The command has
// no lane number: amdgpu sends it once per lane, each time with that lane's
// levels, which training keeps the same for all.
void buildDrive(Dmub::Cmd cmd, uint8_t link, uint8_t hpd, uint8_t connectorObjId, const DpTrain::Link &l,
                uint8_t swing, uint8_t preEmphasis);
void buildDisable(Dmub::Cmd cmd, uint8_t link, uint8_t hpd, uint8_t connectorObjId);

// 128b/132b HPO DP link encoder (dcn31_hpo_dp_link_encoder.c / dcn32_hpo_dp_link_encoder.c).
// `hpoInst` is the HPO DP link encoder instance (0..1; stride 0xd4 dwords in DMU seg 2).
size_t hpoPatternSteps(uint8_t hpoInst, DpTrain::Pattern p, ModeSet::Step *out);
size_t hpoOffSteps(uint8_t hpoInst, ModeSet::Step *out);
size_t hpoSatSteps(uint8_t hpoInst, uint8_t streamInst, uint8_t slots, ModeSet::Step *out);
size_t hpoVcRateSteps(uint8_t hpoInst, uint8_t streamInst, uint32_t x, uint32_t y, ModeSet::Step *out);
// Convert average MTP slots (`num / den`) into X (7-bit integer) and Y (25-bit ceiling fraction).
void computeHpoVcRate(uint64_t num, uint64_t den, uint32_t &x, uint32_t &y);

void buildHpoEnable(Dmub::Cmd cmd, uint8_t link, uint8_t hpd, uint8_t hpoInst, const DpTrain::Link &l);
void buildHpoFfe(Dmub::Cmd cmd, uint8_t link, uint8_t hpd, const DpTrain::Link &l, uint8_t ffePreset);
void buildHpoDisable(Dmub::Cmd cmd, uint8_t link, uint8_t hpd);

constexpr uint8_t kActionSetDrive = 11;   // TRANSMITTER_CONTROL_SET_VOLTAGE_AND_PREEMPASIS
constexpr uint8_t kHpoInstanceNone = 0xf4; // (uint8_t)(0 - ENGINE_ID_HPO_DP_0) in amdgpu transmitter_control_v1_7

} // namespace DpPhy

#endif /* DpPhy_hpp */
