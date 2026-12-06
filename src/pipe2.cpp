//
//  pipe2.cpp
//  AMDRadeonRDNA4
//
//  See pipe2.hpp.
//

#include "pipe2.hpp"
#include "dpphy.hpp"
#include "otgtiming.hpp"

namespace Pipe2 {

namespace {

// One entry of the generated table. kind:
//   W write, U update, T wait for (reg & mask) == value, D delay arg us,
//   R require (reg & mask) == value before anything is written,
//   1 2 3 start of the init / stream / plane part of lighting, 4 5 6 of sleep / wake / avi,
//   P E X DMUB set pixel clock / encoder stream setup / transmitter enable,
//   S the sink's SCDC TMDS_CONFIG = arg (if the sink has SCDC),
//   A word arg of the AVI infoframe, for the timing the pipe runs (aviWord),
//   a t O DisplayPort: write the table's AUX entry arg to the sink / train
//   the link / DMUB transmitter disable,
//   M m DisplayPort: MSA word arg of the timing the pipe runs / the first
//   Mvid of that timing on the link's rate (ModeSet::dpMsa, dpVidM),
//   K pattern generator colour arg (0 R, 1 G, 2 B),
//   C copy from the lit pipe's register, arg dwords per HUBP instance below,
//   H L surface address high / low.
struct Gen {
	char        kind;
	uint8_t     seg;
	uint16_t    dword;
	uint32_t    mask, value, arg;
	const char *what;
};

// A register that changes with the mode. who: M the mode-set engine programs
// it to the same value, S the engine programs it by rule and Linux's value
// replaces that, D only the table has it.
struct ModeReg {
	char        who;
	uint8_t     seg;
	uint16_t    dword;
	uint32_t    mask;
	const char *name;
};

// One generated table per connector a second display can be on (the HDMI
// connectors of this project's card; tools/gen/pipegen/run.sh).
namespace Hpd3 {
#include "pipe2_linux.inc"
}
namespace Hpd4 {
#include "pipe2_linux_hpd4.inc"
}
// ... and the DisplayPort connectors.
namespace Hpd1 {
#include "pipe2_linux_dp1.inc"
}
namespace Hpd2 {
#include "pipe2_linux_dp2.inc"
}
// ... and those again for an HDMI monitor behind a passive DP++ adapter: the
// connector is DisplayPort, the stream HDMI.
namespace Hpd1Tmds {
#include "pipe2_linux_dp1_tmds.inc"
}
namespace Hpd2Tmds {
#include "pipe2_linux_dp2_tmds.inc"
}
// ... and all six again for pipe 2, the third display.
namespace P2Hpd3 {
#include "pipe2_linux_p2_hpd3.inc"
}
namespace P2Hpd4 {
#include "pipe2_linux_p2_hpd4.inc"
}
namespace P2Hpd1 {
#include "pipe2_linux_p2_dp1.inc"
}
namespace P2Hpd2 {
#include "pipe2_linux_p2_dp2.inc"
}
namespace P2Hpd1Tmds {
#include "pipe2_linux_p2_dp1_tmds.inc"
}
namespace P2Hpd2Tmds {
#include "pipe2_linux_p2_dp2_tmds.inc"
}
// ... and all six again for pipe 3, the fourth display.
namespace P3Hpd3 {
#include "pipe2_linux_p3_hpd3.inc"
}
namespace P3Hpd4 {
#include "pipe2_linux_p3_hpd4.inc"
}
namespace P3Hpd1 {
#include "pipe2_linux_p3_dp1.inc"
}
namespace P3Hpd2 {
#include "pipe2_linux_p3_dp2.inc"
}
namespace P3Hpd1Tmds {
#include "pipe2_linux_p3_dp1_tmds.inc"
}
namespace P3Hpd2Tmds {
#include "pipe2_linux_p3_dp2_tmds.inc"
}

// The HDMI connectors lit at 3840x2160@60, for each pipe.
// Pipe 0 itself on the first DisplayPort connector at the GOP's boot timing: lit again after the display
// hardware was started from nothing (rdna4-dcninit, src/dcninit.cpp).
namespace P0Hpd1Uhd {
#include "pipe2_linux_p0_dp1_uhd.inc"
}

namespace P0Hpd1Dsc144 {
#include "pipe2_linux_p0_dp1_dsc144.inc"
}
namespace P0Hpd1Dsc144b10 {
#include "pipe2_linux_p0_dp1_dsc144_10.inc"
}
namespace P01Hpd1Dsc240b10 {
#include "pipe2_linux_p01_dp1_dsc240_10.inc"
}
namespace P0Hpd1Dp21_144 {
#include "pipe2_linux_p0_dp21_144_10.inc"
}
namespace P01Hpd1Dp21_240Dsc {
#include "pipe2_linux_p01_dp21_240_dsc.inc"
}
namespace P0Hpd1Dsc60 {
#include "pipe2_linux_p0_dp1_dsc60.inc"
}
namespace P0Hpd1Hi {
#include "pipe2_linux_p0_dp1_hi.inc"
}

namespace P1Hpd3Uhd {
#include "pipe2_linux_p1_hpd3_uhd.inc"
}
namespace P1Hpd4Uhd {
#include "pipe2_linux_p1_hpd4_uhd.inc"
}
namespace P2Hpd3Uhd {
#include "pipe2_linux_p2_hpd3_uhd.inc"
}
namespace P2Hpd4Uhd {
#include "pipe2_linux_p2_hpd4_uhd.inc"
}
namespace P3Hpd3Uhd {
#include "pipe2_linux_p3_hpd3_uhd.inc"
}
namespace P3Hpd4Uhd {
#include "pipe2_linux_p3_hpd4_uhd.inc"
}

// The DisplayPort connectors lit at 3840x2160@60 for an HDMI sink behind a
// passive DP++ adapter, for each pipe.
namespace P1Hpd1TmdsUhd {
#include "pipe2_linux_p1_dp1_tmds_uhd.inc"
}
namespace P1Hpd2TmdsUhd {
#include "pipe2_linux_p1_dp2_tmds_uhd.inc"
}
namespace P2Hpd1TmdsUhd {
#include "pipe2_linux_p2_dp1_tmds_uhd.inc"
}
namespace P2Hpd2TmdsUhd {
#include "pipe2_linux_p2_dp2_tmds_uhd.inc"
}
namespace P3Hpd1TmdsUhd {
#include "pipe2_linux_p3_dp1_tmds_uhd.inc"
}
namespace P3Hpd2TmdsUhd {
#include "pipe2_linux_p3_dp2_tmds_uhd.inc"
}

// The DisplayPort connectors lit at 3840x2160@60 in YCbCr 4:2:0 for an HDMI
// sink behind a passive DP++ adapter that carries no more than 300 MHz.
namespace P1Hpd1TmdsY420 {
#include "pipe2_linux_p1_dp1_tmds_y420.inc"
}
namespace P1Hpd2TmdsY420 {
#include "pipe2_linux_p1_dp2_tmds_y420.inc"
}
namespace P2Hpd1TmdsY420 {
#include "pipe2_linux_p2_dp1_tmds_y420.inc"
}
namespace P2Hpd2TmdsY420 {
#include "pipe2_linux_p2_dp2_tmds_y420.inc"
}
namespace P3Hpd1TmdsY420 {
#include "pipe2_linux_p3_dp1_tmds_y420.inc"
}
namespace P3Hpd2TmdsY420 {
#include "pipe2_linux_p3_dp2_tmds_y420.inc"
}

// The DisplayPort connectors lit at 3840x2160@60 (CVT reduced blanking) for a
// DisplayPort sink, for each pipe.
namespace P1Hpd1Uhd {
#include "pipe2_linux_p1_dp1_uhd.inc"
}
namespace P1Hpd2Uhd {
#include "pipe2_linux_p1_dp2_uhd.inc"
}
namespace P2Hpd1Uhd {
#include "pipe2_linux_p2_dp1_uhd.inc"
}
namespace P2Hpd2Uhd {
#include "pipe2_linux_p2_dp2_uhd.inc"
}
namespace P3Hpd1Uhd {
#include "pipe2_linux_p3_dp1_uhd.inc"
}
namespace P3Hpd2Uhd {
#include "pipe2_linux_p3_dp2_uhd.inc"
}

struct Table {
	const Config               &config;
	const Gen                  *gen;        // the plan
	size_t                      ngen;
	const ModeReg              *regs;       // what changes with the mode ...
	size_t                      nregs;
	const Edid::DetailedTiming *timings;    // ... for these modes, the plan's first ...
	size_t                      nmodes;
	const uint32_t             *values;     // ... one row of nregs values per mode
	const AuxWrite             *aux;        // DisplayPort: what 'a' entries write
	size_t                      naux;
	const EncodingReg          *enc;        // 4:2:0: what differs in RGB
	size_t                      nenc;
};

template <size_t G, size_t R, size_t M>
constexpr Table table(const Config &config, const Gen (&gen)[G], const ModeReg (&regs)[R],
                      const Edid::DetailedTiming (&timings)[M], const uint32_t (&values)[M][R],
                      const AuxWrite *aux = nullptr, size_t naux = 0) {
	static_assert(R <= kMaxModeSteps, "the mode table");
	return { config, gen, G, regs, R, timings, M, &values[0][0], aux, naux, nullptr, 0 };
}

template <size_t G, size_t R, size_t M, size_t E>
constexpr Table table(const Config &config, const Gen (&gen)[G], const ModeReg (&regs)[R],
                      const Edid::DetailedTiming (&timings)[M], const uint32_t (&values)[M][R],
                      const EncodingReg (&enc)[E]) {
	static_assert(R + E <= kMaxModeSteps, "the mode table");
	return { config, gen, G, regs, R, timings, M, &values[0][0], nullptr, 0, enc, E };
}
template <size_t N> constexpr size_t countOf(const AuxWrite (&)[N]) { return N; }

constexpr Table kTables[] = {
	table(Hpd3::kConfig, Hpd3::kGen, Hpd3::kModeRegs, Hpd3::kModeTimings, Hpd3::kModeValues),
	table(Hpd4::kConfig, Hpd4::kGen, Hpd4::kModeRegs, Hpd4::kModeTimings, Hpd4::kModeValues),
	table(Hpd1::kConfig, Hpd1::kGen, Hpd1::kModeRegs, Hpd1::kModeTimings, Hpd1::kModeValues, Hpd1::kAux,
	      countOf(Hpd1::kAux)),
	table(Hpd2::kConfig, Hpd2::kGen, Hpd2::kModeRegs, Hpd2::kModeTimings, Hpd2::kModeValues, Hpd2::kAux,
	      countOf(Hpd2::kAux)),
	table(Hpd1Tmds::kConfig, Hpd1Tmds::kGen, Hpd1Tmds::kModeRegs, Hpd1Tmds::kModeTimings, Hpd1Tmds::kModeValues),
	table(Hpd2Tmds::kConfig, Hpd2Tmds::kGen, Hpd2Tmds::kModeRegs, Hpd2Tmds::kModeTimings, Hpd2Tmds::kModeValues),
	table(P2Hpd3::kConfig, P2Hpd3::kGen, P2Hpd3::kModeRegs, P2Hpd3::kModeTimings, P2Hpd3::kModeValues),
	table(P2Hpd4::kConfig, P2Hpd4::kGen, P2Hpd4::kModeRegs, P2Hpd4::kModeTimings, P2Hpd4::kModeValues),
	table(P2Hpd1::kConfig, P2Hpd1::kGen, P2Hpd1::kModeRegs, P2Hpd1::kModeTimings, P2Hpd1::kModeValues, P2Hpd1::kAux,
	      countOf(P2Hpd1::kAux)),
	table(P2Hpd2::kConfig, P2Hpd2::kGen, P2Hpd2::kModeRegs, P2Hpd2::kModeTimings, P2Hpd2::kModeValues, P2Hpd2::kAux,
	      countOf(P2Hpd2::kAux)),
	table(P2Hpd1Tmds::kConfig, P2Hpd1Tmds::kGen, P2Hpd1Tmds::kModeRegs, P2Hpd1Tmds::kModeTimings, P2Hpd1Tmds::kModeValues),
	table(P2Hpd2Tmds::kConfig, P2Hpd2Tmds::kGen, P2Hpd2Tmds::kModeRegs, P2Hpd2Tmds::kModeTimings, P2Hpd2Tmds::kModeValues),
	table(P3Hpd3::kConfig, P3Hpd3::kGen, P3Hpd3::kModeRegs, P3Hpd3::kModeTimings, P3Hpd3::kModeValues),
	table(P3Hpd4::kConfig, P3Hpd4::kGen, P3Hpd4::kModeRegs, P3Hpd4::kModeTimings, P3Hpd4::kModeValues),
	table(P3Hpd1::kConfig, P3Hpd1::kGen, P3Hpd1::kModeRegs, P3Hpd1::kModeTimings, P3Hpd1::kModeValues, P3Hpd1::kAux,
	      countOf(P3Hpd1::kAux)),
	table(P3Hpd2::kConfig, P3Hpd2::kGen, P3Hpd2::kModeRegs, P3Hpd2::kModeTimings, P3Hpd2::kModeValues, P3Hpd2::kAux,
	      countOf(P3Hpd2::kAux)),
	table(P3Hpd1Tmds::kConfig, P3Hpd1Tmds::kGen, P3Hpd1Tmds::kModeRegs, P3Hpd1Tmds::kModeTimings, P3Hpd1Tmds::kModeValues),
	table(P3Hpd2Tmds::kConfig, P3Hpd2Tmds::kGen, P3Hpd2Tmds::kModeRegs, P3Hpd2Tmds::kModeTimings, P3Hpd2Tmds::kModeValues),
	table(P0Hpd1Uhd::kConfig, P0Hpd1Uhd::kGen, P0Hpd1Uhd::kModeRegs, P0Hpd1Uhd::kModeTimings, P0Hpd1Uhd::kModeValues, P0Hpd1Uhd::kAux,
	      countOf(P0Hpd1Uhd::kAux)),
	table(P1Hpd3Uhd::kConfig, P1Hpd3Uhd::kGen, P1Hpd3Uhd::kModeRegs, P1Hpd3Uhd::kModeTimings, P1Hpd3Uhd::kModeValues),
	table(P1Hpd4Uhd::kConfig, P1Hpd4Uhd::kGen, P1Hpd4Uhd::kModeRegs, P1Hpd4Uhd::kModeTimings, P1Hpd4Uhd::kModeValues),
	table(P2Hpd3Uhd::kConfig, P2Hpd3Uhd::kGen, P2Hpd3Uhd::kModeRegs, P2Hpd3Uhd::kModeTimings, P2Hpd3Uhd::kModeValues),
	table(P2Hpd4Uhd::kConfig, P2Hpd4Uhd::kGen, P2Hpd4Uhd::kModeRegs, P2Hpd4Uhd::kModeTimings, P2Hpd4Uhd::kModeValues),
	table(P3Hpd3Uhd::kConfig, P3Hpd3Uhd::kGen, P3Hpd3Uhd::kModeRegs, P3Hpd3Uhd::kModeTimings, P3Hpd3Uhd::kModeValues),
	table(P3Hpd4Uhd::kConfig, P3Hpd4Uhd::kGen, P3Hpd4Uhd::kModeRegs, P3Hpd4Uhd::kModeTimings, P3Hpd4Uhd::kModeValues),
	table(P1Hpd1TmdsUhd::kConfig, P1Hpd1TmdsUhd::kGen, P1Hpd1TmdsUhd::kModeRegs, P1Hpd1TmdsUhd::kModeTimings, P1Hpd1TmdsUhd::kModeValues),
	table(P1Hpd2TmdsUhd::kConfig, P1Hpd2TmdsUhd::kGen, P1Hpd2TmdsUhd::kModeRegs, P1Hpd2TmdsUhd::kModeTimings, P1Hpd2TmdsUhd::kModeValues),
	table(P2Hpd1TmdsUhd::kConfig, P2Hpd1TmdsUhd::kGen, P2Hpd1TmdsUhd::kModeRegs, P2Hpd1TmdsUhd::kModeTimings, P2Hpd1TmdsUhd::kModeValues),
	table(P2Hpd2TmdsUhd::kConfig, P2Hpd2TmdsUhd::kGen, P2Hpd2TmdsUhd::kModeRegs, P2Hpd2TmdsUhd::kModeTimings, P2Hpd2TmdsUhd::kModeValues),
	table(P3Hpd1TmdsUhd::kConfig, P3Hpd1TmdsUhd::kGen, P3Hpd1TmdsUhd::kModeRegs, P3Hpd1TmdsUhd::kModeTimings, P3Hpd1TmdsUhd::kModeValues),
	table(P3Hpd2TmdsUhd::kConfig, P3Hpd2TmdsUhd::kGen, P3Hpd2TmdsUhd::kModeRegs, P3Hpd2TmdsUhd::kModeTimings, P3Hpd2TmdsUhd::kModeValues),
	table(P1Hpd1Uhd::kConfig, P1Hpd1Uhd::kGen, P1Hpd1Uhd::kModeRegs, P1Hpd1Uhd::kModeTimings, P1Hpd1Uhd::kModeValues, P1Hpd1Uhd::kAux,
	      countOf(P1Hpd1Uhd::kAux)),
	table(P1Hpd2Uhd::kConfig, P1Hpd2Uhd::kGen, P1Hpd2Uhd::kModeRegs, P1Hpd2Uhd::kModeTimings, P1Hpd2Uhd::kModeValues, P1Hpd2Uhd::kAux,
	      countOf(P1Hpd2Uhd::kAux)),
	table(P2Hpd1Uhd::kConfig, P2Hpd1Uhd::kGen, P2Hpd1Uhd::kModeRegs, P2Hpd1Uhd::kModeTimings, P2Hpd1Uhd::kModeValues, P2Hpd1Uhd::kAux,
	      countOf(P2Hpd1Uhd::kAux)),
	table(P2Hpd2Uhd::kConfig, P2Hpd2Uhd::kGen, P2Hpd2Uhd::kModeRegs, P2Hpd2Uhd::kModeTimings, P2Hpd2Uhd::kModeValues, P2Hpd2Uhd::kAux,
	      countOf(P2Hpd2Uhd::kAux)),
	table(P3Hpd1Uhd::kConfig, P3Hpd1Uhd::kGen, P3Hpd1Uhd::kModeRegs, P3Hpd1Uhd::kModeTimings, P3Hpd1Uhd::kModeValues, P3Hpd1Uhd::kAux,
	      countOf(P3Hpd1Uhd::kAux)),
	table(P3Hpd2Uhd::kConfig, P3Hpd2Uhd::kGen, P3Hpd2Uhd::kModeRegs, P3Hpd2Uhd::kModeTimings, P3Hpd2Uhd::kModeValues, P3Hpd2Uhd::kAux,
	      countOf(P3Hpd2Uhd::kAux)),
	table(P1Hpd1TmdsY420::kConfig, P1Hpd1TmdsY420::kGen, P1Hpd1TmdsY420::kModeRegs, P1Hpd1TmdsY420::kModeTimings, P1Hpd1TmdsY420::kModeValues, P1Hpd1TmdsY420::kEncoding),
	table(P1Hpd2TmdsY420::kConfig, P1Hpd2TmdsY420::kGen, P1Hpd2TmdsY420::kModeRegs, P1Hpd2TmdsY420::kModeTimings, P1Hpd2TmdsY420::kModeValues, P1Hpd2TmdsY420::kEncoding),
	table(P2Hpd1TmdsY420::kConfig, P2Hpd1TmdsY420::kGen, P2Hpd1TmdsY420::kModeRegs, P2Hpd1TmdsY420::kModeTimings, P2Hpd1TmdsY420::kModeValues, P2Hpd1TmdsY420::kEncoding),
	table(P2Hpd2TmdsY420::kConfig, P2Hpd2TmdsY420::kGen, P2Hpd2TmdsY420::kModeRegs, P2Hpd2TmdsY420::kModeTimings, P2Hpd2TmdsY420::kModeValues, P2Hpd2TmdsY420::kEncoding),
	table(P3Hpd1TmdsY420::kConfig, P3Hpd1TmdsY420::kGen, P3Hpd1TmdsY420::kModeRegs, P3Hpd1TmdsY420::kModeTimings, P3Hpd1TmdsY420::kModeValues, P3Hpd1TmdsY420::kEncoding),
	table(P3Hpd2TmdsY420::kConfig, P3Hpd2TmdsY420::kGen, P3Hpd2TmdsY420::kModeRegs, P3Hpd2TmdsY420::kModeTimings, P3Hpd2TmdsY420::kModeValues, P3Hpd2TmdsY420::kEncoding),
};
constexpr size_t kTableCount = sizeof(kTables) / sizeof(kTables[0]);

// Not in kTables: one mode and no mode registers, and use() must never pick it (useDsc()).
constexpr Table kDscTable = { P0Hpd1Dsc144::kConfig, P0Hpd1Dsc144::kGen, sizeof(P0Hpd1Dsc144::kGen) / sizeof(Gen), nullptr, 0,
                              P0Hpd1Dsc144::kModeTimings, 1, nullptr, P0Hpd1Dsc144::kAux, countOf(P0Hpd1Dsc144::kAux), nullptr, 0 };
// The same at 10 bits a component, as Linux runs the Samsung at 4K144.
constexpr Table kDsc10Table = { P0Hpd1Dsc144b10::kConfig, P0Hpd1Dsc144b10::kGen, sizeof(P0Hpd1Dsc144b10::kGen) / sizeof(Gen),
                                nullptr, 0, P0Hpd1Dsc144b10::kModeTimings, 1, nullptr, P0Hpd1Dsc144b10::kAux,
                                countOf(P0Hpd1Dsc144b10::kAux), nullptr, 0 };
// ODM 2:1 combine (pipes 0+1, DSC0+DSC1) at 10 bpc for 4K@240 (and other >1400 MHz single-pipe modes).
constexpr Table kDsc240Odm2Table = { P01Hpd1Dsc240b10::kConfig, P01Hpd1Dsc240b10::kGen,
                                     sizeof(P01Hpd1Dsc240b10::kGen) / sizeof(Gen), nullptr, 0,
                                     P01Hpd1Dsc240b10::kModeTimings, 1, nullptr, P01Hpd1Dsc240b10::kAux,
                                     countOf(P01Hpd1Dsc240b10::kAux), nullptr, 0 };
// DP 2.1 UHBR13.5 128b/132b HPO tables: 4K@144 uncompressed 10 bpc (variant 6) and 4K@240 ODM 2:1 16 bpp DSC (variant 7).
constexpr Table kDp21_144Table = { P0Hpd1Dp21_144::kConfig, P0Hpd1Dp21_144::kGen,
                                   sizeof(P0Hpd1Dp21_144::kGen) / sizeof(Gen), nullptr, 0,
                                   P0Hpd1Dp21_144::kModeTimings, 1, nullptr, P0Hpd1Dp21_144::kAux,
                                   countOf(P0Hpd1Dp21_144::kAux), nullptr, 0 };
constexpr Table kDp21_240DscTable = { P01Hpd1Dp21_240Dsc::kConfig, P01Hpd1Dp21_240Dsc::kGen,
                                      sizeof(P01Hpd1Dp21_240Dsc::kGen) / sizeof(Gen), nullptr, 0,
                                      P01Hpd1Dp21_240Dsc::kModeTimings, 1, nullptr, P01Hpd1Dp21_240Dsc::kAux,
                                      countOf(P01Hpd1Dp21_240Dsc::kAux), nullptr, 0 };
// The same at the GOP's 3840x2160@60 (533.25 MHz, one pixel a cycle), DSC forced on: a card test that tells the DSC set-up
// from the 144 Hz rate.
constexpr Table kDsc60Table = { P0Hpd1Dsc60::kConfig, P0Hpd1Dsc60::kGen, sizeof(P0Hpd1Dsc60::kGen) / sizeof(Gen), nullptr, 0,
                                P0Hpd1Dsc60::kModeTimings, 1, nullptr, P0Hpd1Dsc60::kAux, countOf(P0Hpd1Dsc60::kAux), nullptr, 0 };

const Table *cur = &kTables[0];   // the table in use (use())

// DIGn_HDMI_CONTROL: DATA_SCRAMBLE_EN and CLOCK_CHANNEL_RATE are the mode
// set's to write for the mode it switches to (ModeSet, "hdmi scrambler").
constexpr uint32_t kHdmiControl = 0x209e, kDigStride = 0x124, kHdmiScrambler = 0x6;

// What a mode-table register may write for a switch: all of its mask but the
// scrambler bits, which a row of another mode would set for that mode.
uint32_t applyMask(const ModeReg &r) {
	if (r.seg == 2 && r.dword == kHdmiControl + cur->config.dig * kDigStride)
		return r.mask & ~kHdmiScrambler;

	return r.mask;
}

// Row of a timing in the mode table, or -1.
int modeRow(const Edid::DetailedTiming &t) {
	for (size_t i = 0; i < cur->nmodes; i++)
		if (Edid::sameTiming(cur->timings[i], t))
			return static_cast<int>(i);

	// The request timing and the DET a mode needs follow from its clock and totals: a sink's timing that differs only in
	// where its syncs sit or which way they go (a Dell's 2560x1440 against Linux's CVT-RB one) takes that row.
	for (size_t i = 0; i < cur->nmodes; i++) {
		const Edid::DetailedTiming &k = cur->timings[i];

		if (k.pixelClockKHz == t.pixelClockKHz && k.hActive == t.hActive && k.hBlank == t.hBlank && k.vActive == t.vActive &&
		    k.vBlank == t.vBlank && k.interlaced == t.interlaced)
			return static_cast<int>(i);
	}

	return -1;
}

// The words of the AVI infoframe (version 2, 13 bytes) that depend on the
// timing, as amdgpu's set_avi_info_frame fills them for 8 bpc full-range RGB,
// or YCbCr 4:2:0 (Y = 3, BT.709 colorimetry, no RGB quantization range):
// word 1 is the checksum and PB1..3 (PB2 holds the picture aspect), 2 the VIC,
// 3 and 4 the bottom and right bar ends (v total + 1, h total + 1).
uint32_t aviWord(const Edid::DetailedTiming &t, uint32_t word, bool y420) {
	const uint32_t aspect = t.hActive * 9 == t.vActive * 16 ? 2 : t.hActive * 3 == t.vActive * 4 ? 1 : 0;
	const uint32_t pb1 = y420 ? 0x7e : 0x1e;
	const uint32_t pb2 = (aspect << 4) | 8 | (y420 ? 0x80 : 0);
	const uint32_t pb3 = y420 ? 0x80 : 0x88;
	const uint32_t pb[4] = { pb1 | (pb2 << 8) | (pb3 << 16), Edid::vicOf(t), t.vTotal() + 1, t.hTotal() + 1 };
	if (word != 1)
		return pb[word - 1];
	uint32_t sum = 0x82 + 0x02 + 0x0d;   // the header: type, version, length
	for (uint32_t v : pb)
		sum += (v & 0xff) + ((v >> 8) & 0xff) + ((v >> 16) & 0xff);
	return ((0x100 - (sum & 0xff)) & 0xff) | (pb[0] << 8);
}

} // namespace

const Config &config() { return cur->config; }
size_t configCount() { return kTableCount; }
const Config &configAt(size_t i) { return kTables[i].config; }

bool use(uint8_t hpd, bool tmds, uint8_t pipe, bool uhd, bool y420) {
	const Table *fallback = nullptr;

	for (const Table &t : kTables) {
		if (t.config.hpd != hpd || t.config.pipe != pipe || isUhd(t.config) != uhd || t.config.y420 != y420)
			continue;

		if (t.config.dp != tmds) {
			cur = &t;
			return true;
		}

		if (!fallback)
			fallback = &t;   // an HDMI connector's only table
	}

	if (!fallback)
		return false;

	cur = fallback;
	return true;
}

// 3840x2160 at 729 MHz (82 Hz) uncompressed on HBR3: the DIG two pixels a cycle without DSC (rdna4-dscboot=3).
constexpr Table kHiTable = { P0Hpd1Hi::kConfig, P0Hpd1Hi::kGen, sizeof(P0Hpd1Hi::kGen) / sizeof(Gen), nullptr, 0,
                             P0Hpd1Hi::kModeTimings, 1, nullptr, P0Hpd1Hi::kAux, countOf(P0Hpd1Hi::kAux), nullptr, 0 };
const Edid::DetailedTiming &dscTiming() { return kDsc10Table.config.timing; }

void useDsc(int variant) {
	switch (variant) {
	case 2: cur = &kDsc60Table; break;
	case 3: cur = &kHiTable; break;
	case 4: cur = &kDsc10Table; break;
	case 5: cur = &kDsc240Odm2Table; break;
	case 6: cur = &kDp21_144Table; break;
	case 7: cur = &kDp21_240DscTable; break;
	default: cur = &kDscTable; break;
	}
}

bool isUhd(const Config &c) { return c.timing.hActive >= kUhdWidth; }

bool hasUhdTable(uint8_t hpd) {
	for (const Table &t : kTables) {
		if (t.config.hpd == hpd && isUhd(t.config))
			return true;
	}

	return false;
}

bool hasDpTable(uint8_t hpd) {
	for (const Table &t : kTables) {
		if (t.config.hpd == hpd && t.config.dp)
			return true;
	}

	return false;
}

bool modeKnown(const Edid::DetailedTiming &t) { return modeRow(t) >= 0; }

const Edid::DetailedTiming *knownModes(size_t &count) {
	count = cur->nmodes;
	return cur->timings;
}

uint32_t modeDetSegments(const Edid::DetailedTiming &to) {
	const Config &c = cur->config;
	const int row = modeRow(to);
	for (size_t i = 0; i < cur->nregs; i++)
		if (cur->regs[i].seg == c.detSeg && cur->regs[i].dword == c.detCtrl[c.pipe])
			return cur->values[(row < 0 ? 0 : row) * cur->nregs + i] & 0x1f;
	return c.detSegments;   // the same in every mode
}

size_t modeSteps(const Edid::DetailedTiming &to, ModeSet::Step *out, size_t cap, ModeRegs which) {
	const int row = modeRow(to);
	if (row < 0 && which == ModeRegs::All)
		return 0;
	size_t n = 0;
	for (size_t i = 0; i < cur->nregs && n < cap; i++) {
		const ModeReg &r = cur->regs[i];
		// Row 0 is the mode the pipe was lit in.
		if (which == ModeRegs::All || r.who == 'D' || (r.who == 'S' && row >= 0)) {
			const uint32_t mask = which == ModeRegs::All ? r.mask : applyMask(r);
			const uint32_t value = cur->values[(row < 0 ? 0 : row) * cur->nregs + i];
			out[n++] = ModeSet::Step { ModeSet::Op::Update, r.seg, false, r.dword, mask, value & mask, 0, r.name };
		}
	}
	return n;
}

size_t encodingSteps(bool y420, ModeSet::Step *out, size_t cap) {
	size_t n = 0;

	for (size_t i = 0; i < cur->nenc && n < cap; i++) {
		const EncodingReg &r = cur->enc[i];

		out[n++] = ModeSet::Step { ModeSet::Op::Update, r.seg, false, r.dword, r.mask, y420 ? r.y420 : r.rgb, 0,
		                           r.what };
	}

	return n;
}

// DIGn_DIG_FIFO_CTRL0: OUTPUT_PIXEL_PER_CYCLE, two in 4:2:0
// (enc401_set_dig_input_mode).
constexpr uint32_t kDigFifoCtrl0 = 0x209b, kDigPixelsPerCycle = 0x300;

// What a plan step writes, but with the DIG's pixels a cycle of the encoding
// the pipe runs: a 4:2:0 table's pipe runs RGB too. An RGB table's own value
// stands: two pixels a cycle there are Linux's for a stream above 720 MHz
// (the DSC 4K144 table: forced to one, the FIFO overflowed, 2026-11-26).
static uint32_t digInputMode(const Gen &g, uint32_t value, bool y420) {
	const Config &c = cur->config;

	if (!c.y420 || g.seg != 2 || g.dword != kDigFifoCtrl0 + c.dig * kDigStride || !(g.mask & kDigPixelsPerCycle))
		return value;

	return (value & ~kDigPixelsPerCycle) | (y420 ? 0x100 : 0);
}

// What a plan step writes, but for this pipe's DET size when the target
// asks for another one.
static uint32_t detValue(const Target &t, const Gen &g) {
	const Config &c = cur->config;

	if (!t.detSegments || g.seg != c.detSeg)
		return g.value;
	if (g.dword != c.detCtrl[c.pipe] && !(t.dsc.odm2 && c.pipe + 1 < 4 && g.dword == c.detCtrl[c.pipe + 1]))
		return g.value;

	return (g.value & ~g.mask) | (t.detSegments & g.mask);
}

bool build(const Target &t, Plan &out, const char **why) {
	const char *dummy;
	const char *&err = why ? *why : dummy;
	const Config &c = cur->config;
	out.count = 0;
	out.ncmds = 0;
	out.naux = 0;

	if (t.part == Part::Light) {
		if (t.litHubp >= 4 || (t.litHubp == c.pipe && !t.alone)) {
			err = "the lit pipe uses the HUBP this plan lights";
			return false;
		}
		if (t.depth == Depth::Plane && (t.surface == 0 || (t.surface >> 48) != 0)) {
			err = "no scanout address";
			return false;
		}
	}
	const bool dynDsc = t.part == Part::Light && t.dsc.enabled && t.now.pixelClockKHz != 0;
	const bool dynUhbr = t.part == Part::Light && t.uhbr.enabled && t.now.pixelClockKHz != 0;
	const bool dynStream = dynDsc || dynUhbr;
	const bool moved = (t.part != Part::Light || dynStream) && t.now.pixelClockKHz;
	const Edid::DetailedTiming &timing = moved ? t.now : c.timing;
	// What the HDMI link carries: in YCbCr 4:2:0 half the pixel clock. A 4:2:0
	// table's pipe may run a smaller mode in RGB.
	const bool y420 = c.y420 && !(moved && t.rgb);
	const uint32_t khz = ModeSet::tmdsKHz(timing.pixelClockKHz, y420);
	const uint32_t planKHz = ModeSet::tmdsKHz(c.timing.pixelClockKHz, c.y420);

	// Dynamic DSC / UHBR HPO stream substitution: when lighting a DSC or DP 2.1 HPO table
	// for an arbitrary EDID timing, recompute OTG, DP DTO, DLG, DSC engine/PPS, and HPO
	// MSA/SAT/VC-rate/HBLANK registers from `timing`, `t.dsc`, and `t.uhbr`.
	OtgTiming::Regs dscRg {};
	uint32_t dscRegs[Dsc::kEngineRegs] {};
	uint32_t dscPps[4][9] {};
	uint32_t hpoMsa[9] {};
	uint32_t dscVstartup = 0;
	size_t dscPpsIdx = 0;
	if (dynStream) {
		if (!OtgTiming::compute(timing, dscRg) || timing.interlaced) {
			err = "target timing not programmable";
			return false;
		}
		dscVstartup = timing.vBlank > 2 ? timing.vBlank - 1u : 2u;
		if (dscVstartup > 0x3ffu)
			dscVstartup = 0x3ffu;
	}
	if (dynDsc) {
		Dsc::Config engCfg = t.dsc.config;
		Dsc::Timing engDt { timing.hActive, timing.vActive, timing.hTotal(), timing.vTotal(),
		                    timing.pixelClockKHz, t.dsc.bpc ? t.dsc.bpc : static_cast<uint8_t>(10) };
		if (t.dsc.odm2) {
			engCfg.slicesH /= 2;
			engDt.hActive /= 2;
		}
		Dsc::engineRegs(engCfg, engDt, t.dsc.pps, t.dsc.odm2, dscRegs);
		Dsc::ppsPackets(t.dsc.pps, dscPps);
	}
	if (dynUhbr) {
		ModeSet::Step attrSteps[16] {};
		const Hpo::StreamAttr sa { timing, t.uhbr.bpc ? t.uhbr.bpc : static_cast<uint8_t>(10), dynDsc, false };
		const size_t nsa = Hpo::streamAttributeSteps(0, sa, attrSteps);
		for (size_t i = 0; i < nsa; i++)
			if (attrSteps[i].seg == 2 && attrSteps[i].dword >= 0x3662 && attrSteps[i].dword <= 0x366a)
				hpoMsa[attrSteps[i].dword - 0x3662] = attrSteps[i].value;
	}
	auto dscValue = [&](const Gen &g, uint32_t v) -> uint32_t {
		if (!dynStream)
			return v;
		constexpr uint64_t kDpRefClkHz = 720000000ULL;
		const uint64_t pixHz = static_cast<uint64_t>(khz) * 1000ULL;
		const uint32_t pipeW = t.dsc.odm2 ? timing.hActive / 2u : timing.hActive;
		const uint32_t dimVH = (static_cast<uint32_t>(timing.vActive) << 16) | (pipeW & 0xffffu);
		const uint32_t dimHV = (pipeW << 16) | (static_cast<uint32_t>(timing.vActive) & 0xffffu);
		if (g.seg == 1) {
			if (g.dword == 0x0082) return static_cast<uint32_t>(kDpRefClkHz);
			if (g.dword == 0x0081) return static_cast<uint32_t>(pixHz % kDpRefClkHz);
			if (g.dword == 0x006f && g.mask == 0x1eu) return static_cast<uint32_t>((pixHz / kDpRefClkHz) << 1);
			return v;
		}
		if (g.seg != 2)
			return v;
		switch (g.dword) {
		case 0x1b2a: return dscRg.hTotal;
		case 0x1b2b: return dscRg.hBlankStartEnd;
		case 0x1b2c: return dscRg.hSyncA;
		case 0x1b2d: return g.mask == 0x1u ? (dscRg.hSyncPolInvert ? 1u : 0u) : v;
		case 0x1b2f: return dscRg.vTotal;
		case 0x1b30:
		case 0x1b31: return g.value ? dscRg.vTotal : 0u;
		case 0x1b38: return dscRg.vBlankStartEnd;
		case 0x1b39: return dscRg.vSyncA;
		case 0x1b3a: return g.mask == 0x1u ? (dscRg.vSyncPolInvert ? 1u : 0u) : v;
		case 0x1b85: return dscVstartup;
		case 0x1b63: return ((dscRg.vBlankStartEnd >> 16) & 0x7fffu) + 1u;
		case 0x1b9f: return (g.mask == 0x7fffu && !Edid::sameTiming(timing, c.timing))
		                    ? (timing.vBlank > 14 ? timing.vBlank - 14u : (timing.vBlank > 6 ? timing.vBlank - 6u : 1u))
		                    : v;
		case 0x0530: {
			if (g.mask != 0x7fff7fffu)
				return v;
			const uint32_t vBlankStart = dscRg.vBlankStartEnd & 0x7fffu;
			const uint32_t vBlankEnd = (dscRg.vBlankStartEnd >> 16) & 0x7fffu;
			const uint32_t fp2 = dscVstartup > vBlankEnd + 1u ? dscVstartup - (vBlankEnd + 1u) : 0u;
			return (vBlankStart << 16) | (fp2 & 0x7fffu);
		}
		case 0x209b: return g.mask == 0x300u
		                    ? (khz > 2880000u ? 0x300u : khz > 1440000u ? 0x200u : khz > 720000u ? 0x100u : 0u)
		                    : v;
		case 0x2126: return g.mask == 0xc000u
		                    ? (khz > 1440000u ? 0x8000u : khz > 720000u ? 0x4000u : 0u)
		                    : v;
		case 0x063b: return ModeSet::dlgBlankEnd(timing);
		case 0x0717: {
			if (!t.dsc.odm2)
				return v;
			const uint32_t b = ModeSet::dlgBlankEnd(timing);
			const uint32_t halfRef = static_cast<uint32_t>(
				(static_cast<uint64_t>(timing.hActive / 2) * 50000ULL + khz - 1) / khz);
			return (b & 0xffff0000u) | (((b & 0xffffu) + halfRef) & 0xffffu);
		}
		case 0x063d:
		case 0x0719: return (g.dword == 0x063d || t.dsc.odm2)
		                    ? static_cast<uint32_t>((static_cast<uint64_t>(timing.hTotal()) * 50000ULL << 8) / khz) : v;
		case 0x0654:
		case 0x0730: return (g.dword == 0x0654 || t.dsc.odm2)
		                    ? static_cast<uint32_t>((50000ULL << 19) / khz) : v;
		case 0x1856: return dimHV;
		case 0x18b0: return t.dsc.odm2 ? dimHV : v;
		case 0x18b4: return t.dsc.odm2 ? (pipeW & 0xffffu) : v;
		case 0x0d1f:
		case 0x0d20: return dimVH;
		case 0x0e8a:
		case 0x0e8b: return t.dsc.odm2 ? dimVH : v;
		case 0x05eb:
		case 0x05ed:
		case 0x05ef:
		case 0x05f1: return dimVH;
		case 0x06c7:
		case 0x06c9:
		case 0x06cb:
		case 0x06cd: return t.dsc.odm2 ? dimVH : v;
		case 0x06c5:
		case 0x06c8:
		case 0x06ca:
		case 0x06cc: return t.dsc.odm2 ? (pipeW & 0xffffu) : v;
		case 0x0607: return g.mask == 0x0000ffffu ? ((timing.hActive - 1u) & 0xffffu) : v;
		case 0x06e3: return (t.dsc.odm2 && g.mask == 0x0000ffffu) ? ((timing.hActive - 1u) & 0xffffu) : v;
		case 0x1acd: return g.value ? t.dsc.pps.bytesPerPixel : 0u;
		case 0x1ace:
			if (g.mask == 0x1fff0000u)
				return g.value ? ((t.dsc.config.sliceWidth & 0x1fffu) << 16) : 0u;
			if (g.mask == 0x00001fffu)
				return (g.value || t.dsc.odm2) ? (pipeW & 0x1fffu) : v;
			return v;
		case 0x2069:
		case 0x3652:
			if (dynDsc && dscPpsIdx < 36) {
				const uint32_t w = dscPps[dscPpsIdx / 9][dscPpsIdx % 9];
				dscPpsIdx++;
				return w;
			}
			return v;
		case 0x3662: case 0x3663: case 0x3664: case 0x3665: case 0x3666:
		case 0x3667: case 0x3668: case 0x3669: case 0x366a:
			return dynUhbr ? hpoMsa[g.dword - 0x3662] : v;
		case 0x366b:
			return (dynUhbr && g.value) ? static_cast<uint32_t>(t.uhbr.payload.hblankMinSymWidth) : v;
		case 0x36b9:
			return (dynUhbr && g.value)
			       ? (((t.uhbr.payload.rateX & 0x7fu) << 25) | (t.uhbr.payload.rateY & 0x01ffffffu)) : v;
		case 0x36bf:
			return (dynUhbr && g.mask == 0x7f07u && g.value)
			       ? (static_cast<uint32_t>(t.uhbr.payload.slots & 0x7fu) << 8) : v;
		default:
			if (dynDsc) {
				for (size_t k = 0; k < Dsc::kEngineRegs; k++)
					if (g.dword == Dsc::kEngineReg[k] ||
					    (t.dsc.odm2 && g.dword == Dsc::kEngineReg[k] + Dsc::kEngineStride))
						return dscRegs[k];
			}
			return v;
		}
	};
	size_t copyIdx = 0;

	// The scrambler setting in sleep and wake is the plan's (the infoframe has none).
	if (!c.dp && t.part != Part::Avi &&
	    (khz > ModeSet::kScrambleFromKHz) != (planKHz > ModeSet::kScrambleFromKHz)) {
		err = "sleep and wake are generated for the plan's side of 340 MHz";
		return false;
	}
	if (c.dp && t.part != Part::Sleep && !t.linkRate) {
		err = "DisplayPort: no link chosen";
		return false;
	}
	uint32_t msa[4];
	ModeSet::dpMsa(timing, msa);

	auto step = [&](ModeSet::Op op, const Gen &g, uint32_t mask, uint32_t value, uint32_t arg,
	                bool optional = false) {
		if (out.count >= kMaxSteps)
			return false;
		out.steps[out.count++] = ModeSet::Step { op, g.seg, optional, g.dword, mask, value, arg, g.what };
		return true;
	};
	auto dmub = [&](const Gen &g) -> Dmub::Cmd * {
		if (out.ncmds >= kMaxCmds || !step(ModeSet::Op::Dmub, g, 0, 0, static_cast<uint32_t>(out.ncmds)))
			return nullptr;
		return &out.cmds[out.ncmds++];
	};

	// SET_PIXEL_CLOCK: the link's PHY PLL at the pixel clock.
	auto pixelClock = [&](Dmub::Cmd &cmd) {
		Dmub::SetPixelClock pc {};
		pc.pixclk100Hz = khz * 10;
		pc.pllId = static_cast<uint8_t>(0x14 + c.link);   // ATOM_COMBOPHY_PLL0 + the link's PHY
		pc.encoderObjId = static_cast<uint8_t>(t.encoderObjId & 0xff);
		pc.encoderMode = Dmub::EncoderModeHdmi;
		pc.miscInfo = y420 ? Dmub::kPixelClockMiscYuv420 : 0;
		pc.crtcId = c.pipe;
		Dmub::buildSetPixelClock(cmd, pc);
	};
	Part part = Part::Light;   // of the entry: the requirements at the top belong to lighting
	for (size_t i = 0; i < cur->ngen; i++) {
		const Gen &g = cur->gen[i];
		if (g.kind >= '4' && g.kind <= '6')
			part = static_cast<Part>(g.kind - '3');
		if (part != t.part)
			continue;
		bool ok = true;
		switch (g.kind) {
		case '1': case '2': case '4': case '6':
			break;
		case '5':
			// HDMI: the PHY PLL first, as lighting does. The generated table
			// has the command at the end of the sleep part only, and a wake
			// at 594 MHz left the display dark after the transmitter was off
			// (both 4K displays, card, 2026-11-04).
			if (!c.dp) {
				Dmub::Cmd *cmd = dmub(g);
				if (cmd)
					pixelClock(*cmd);
				ok = cmd != nullptr;
			}
			break;
		case '3':
			if (t.depth == Depth::Stream)
				return true;
			break;
		case 'R': ok = step(ModeSet::Op::Require, g, g.mask, g.value, 0); break;
		case 'W': ok = step(ModeSet::Op::Write, g, 0, dscValue(g, g.value), 0); break;
		case 'U': ok = step(ModeSet::Op::Update, g, g.mask, dscValue(g, digInputMode(g, detValue(t, g), y420)), 0); break;
		// Linux carries on past a wait that times out, with a warning.
		case 'T': ok = step(ModeSet::Op::WaitValue, g, g.mask, g.value, g.arg, true); break;
		case 'D': ok = step(ModeSet::Op::Delay, g, 0, 0, g.arg); break;
		case 'A': ok = step(ModeSet::Op::Write, g, 0, aviWord(timing, g.arg, y420), 0); break;
		case 'K': {
			// The register holds the 16-bit colour twice (DPG_COLOUR0 and 1).
			const uint32_t v = t.depth == Depth::Stream ? kPatternColour[g.arg] * 0x10001u : g.value;
			ok = step(ModeSet::Op::Write, g, 0, v, 0);
			break;
		}
		case 'C':
			// The VM aperture as the lit pipe has it; a pipe alone leaves pipe 0 as the hardware has it (amdgpu does),
			// while ODM 2:1's second HUBP (entries 3..5) copies pipe 0's aperture.
			if (!t.alone)
				ok = step(ModeSet::Op::Copy, g, 0, 0, g.dword - (c.pipe - t.litHubp) * g.arg);
			else if (copyIdx >= 3)
				ok = step(ModeSet::Op::Copy, g, 0, 0, g.dword - g.arg);
			copyIdx++;
			break;
		case 'H': ok = step(ModeSet::Op::Write, g, 0, static_cast<uint32_t>(t.surface >> 32), 0); break;
		case 'L': ok = step(ModeSet::Op::Write, g, 0, static_cast<uint32_t>(t.surface), 0); break;
		case 'S':
			if (t.sinkScdc)
				ok = step(ModeSet::Op::Scdc, g, 0, g.arg, t.ddcLine, true);
			break;
		case 'a':
			ok = g.arg < cur->naux && out.naux < kMaxAux &&
			     step(ModeSet::Op::Aux, g, 0, 0, static_cast<uint32_t>(out.naux));
			if (ok) {
				AuxWrite aw = cur->aux[g.arg];
				if (dynUhbr && aw.address == 0x1c2 && aw.len == 1 && aw.data[0] != 0)
					aw.data[0] = t.uhbr.payload.slots;
				out.aux[out.naux++] = aw;
			}
			break;
		case 't': ok = step(ModeSet::Op::Train, g, 0, 0, 0); break;
		case 'M': ok = step(ModeSet::Op::Write, g, 0, msa[g.arg & 3], 0); break;
		case 'm':
			ok = step(ModeSet::Op::Update, g, g.mask, ModeSet::dpVidM(khz, DpTrain::symbolClockKHz(t.linkRate)), 0);
			break;
		case 'O':
			// ponytail: left out on a DisplayPort link other than 0: there DMUB's transmitter disable (Linux's own
			// step, dcn10_link_encoder_disable_output) stopped the whole card a fraction of a second after it ran
			// (card, 2026-11-15, link 1: every register 0xffffffff, then a hard hang; the same command on link 0 is
			// fine). The rest of the sleep (stream blanked, sink in D3, encoder and its symbol clock off) runs, and the
			// wake trains the link again on a transmitter that was left on (card-verified). Cause unknown: find it if
			// the PHY must really go off.
			if (c.dp && c.link != 0)
				break;
			if (Dmub::Cmd *cmd = dmub(g)) {
				if (DpTrain::isUhbr(t.linkRate))
					DpPhy::buildHpoDisable(*cmd, c.link, c.hpd);
				else
					DpPhy::buildDisable(*cmd, c.link, c.hpd, t.connectorObjId);
			} else
				ok = false;
			break;
		case 'P': case 'E': case 'X': {
			Dmub::Cmd *cmd = dmub(g);
			if (!cmd) {
				ok = false;
			} else if (g.kind == 'P') {
				pixelClock(*cmd);
			} else if (g.kind == 'E') {
				Dmub::DigEncoderStreamSetup es {};
				es.digId = c.dig;
				es.action = Dmub::EncoderActionStreamSetup;
				es.digMode = Dmub::EncoderModeHdmi;
				es.laneNum = 4;
				es.pclk10kHz = khz / 10;
				Dmub::buildDigEncoderStreamSetup(*cmd, es);
			} else {
				Dmub::TransmitterControl tx {};
				tx.phyId = c.link;
				tx.action = Dmub::TransmitterActionEnable;
				tx.digMode = Dmub::EncoderModeHdmi;
				tx.laneNum = 4;
				tx.symclk10kHz = khz / 10;
				tx.hpdSel = c.hpd;
				Dmub::buildTransmitterControl(*cmd, tx);
			}
			break;
		}
		default:
			err = "unknown entry in the generated table";
			return false;
		}
		if (!ok) {
			err = "plan too long";
			return false;
		}
	}
	return true;
}

} // namespace Pipe2
