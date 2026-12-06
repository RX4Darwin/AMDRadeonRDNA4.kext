//
//  pipe2.hpp
//  AMDRadeonRDNA4
//
//  Light a display pipe the firmware left dark: an HDMI stream on its own
//  timing generator and encoder, then one plane scanning a 32-bit linear
//  surface. This is what a second monitor needs; the lit pipe is not touched.
//
//  The register sequence is not written here. It is Linux's: tools/gen/pipegen
//  runs amdgpu DC's own DCN 4.01 functions (dce110_apply_single_controller_
//  ctx_to_hw, link_set_dpms_on, dcn401_program_pipe, with the HUBP timing
//  values from DML 2.1) against a recorder and writes the result to
//  pipe2_linux.inc, for one pipe, encoder, link and timing. build() adds what
//  only exists at run time: the three DMUB commands, the surface address and
//  the lit pipe's VM aperture. Display sleep and wake of the pipe come from
//  the same run (link_set_dpms_off, then link_set_dpms_on again).
//
//  A DisplayPort table (pipe2_linux_dp*.inc) has, where Linux trains the
//  link, one step for that (ModeSet::Op::Train, done by dptrain.hpp when the
//  plan runs), and the plan's writes to the sink's DPCD as Op::Aux steps.
//  Nothing else in it depends on the link's rate or lane count.
//
//  Freestanding; shared by the kext and test/atomdump.cpp.
//

#ifndef Pipe2_hpp
#define Pipe2_hpp

#include <stddef.h>
#include <stdint.h>

#include "dmub.hpp"
#include "dsc.hpp"
#include "edid.hpp"
#include "hpo.hpp"
#include "modeset.hpp"

namespace Pipe2 {

// What a table (pipe2_linux*.inc) was generated for.
struct Config {
	uint8_t  pipe;            // OTG = OPP = HUBP = DPP = MPCC instance
	uint8_t  dig;             // stream encoder (DIG front-end)
	uint8_t  link;            // link encoder / PHY / PLL
	uint8_t  hpd;             // HPD pin, counting from 1 like the VBIOS path records
	Edid::DetailedTiming timing;
	uint16_t vstartup;        // lines, from DML
	uint16_t detSegments;     // DET buffer segments DML gives the plane
	uint8_t  detSeg;          // DCHUBBUB_DET0..3_CTRL: segment and dwords
	uint16_t detCtrl[4];
	bool     dp;              // DisplayPort: the plan trains the link (Op::Train) and talks to the sink over AUX
	bool     y420;            // HDMI in YCbCr 4:2:0, the link at half the pixel clock (an adapter's 300 MHz)
};

// A register a 4:2:0 table's pipe holds differently in RGB (kEncoding).
struct EncodingReg {
	uint8_t     seg;
	uint32_t    dword;
	uint32_t    mask;
	uint32_t    rgb, y420;
	const char *what;
};
// There is one table per connector a second display can be on. use() picks
// the one for a display on that HPD pin, for everything below (false, and no
// change, if there is none); until then it is the first. A DisplayPort
// connector has two: `tmds` picks the HDMI one, for a monitor behind a passive
// DP++ adapter (the HDMI connectors' only table is taken either way). There
// is a set of them for each pipe a display beyond the boot one can be on
// (1 to 3): `pipe` picks the set. An HDMI connector, and a DisplayPort one
// for an HDMI sink behind a DP++ adapter, has a second table that lights the
// pipe at 3840x2160@60 (scrambled, and DISPCLK raised first): `uhd` picks it.
// A DisplayPort connector has a third, at 3840x2160@60 in YCbCr 4:2:0 for an
// HDMI sink behind an adapter that carries no more than 300 MHz: `uhd` and
// `y420` pick it.
size_t configCount();
const Config &configAt(size_t i);
bool use(uint8_t hpd, bool tmds = false, uint8_t pipe = 1, bool uhd = false, bool y420 = false);
// The boot display's pipe 0 on the first DisplayPort connector lit at 3840x2160@144 with DSC (docs/dsc-plan.md): Linux's
// sequence for the rig's Samsung's DSC decoder (its DPCD 0x060 caps) on four HBR3 lanes with FEC, DISPCLK 1.39 GHz.
// A card test of the DSC sequence (rdna4-dscboot=1), selected by this alone (use() never picks it).
const Edid::DetailedTiming &dscTiming();   // 3840x2160@144, the 10 bpc DSC table's (useDsc(4)), not selected
void useDsc(int variant = 1);   // rdna4-dscboot: 1 4K144 DSC, 2 4K60 DSC forced, 3 4K at 729 MHz uncompressed, 4 4K144 DSC 10 bpc, 5 4K240 ODM 2:1 DSC 10 bpc, 6 DP2.1 UHBR13.5 4K144 uncompressed 10 bpc, 7 DP2.1 UHBR13.5 4K240 ODM 2:1 DSC 10 bpc
// Whether a table lights its pipe at 3840x2160; whether the connector on that
// HPD pin has one.
constexpr uint16_t kUhdWidth = 3840;
bool isUhd(const Config &c);
bool hasUhdTable(uint8_t hpd);
// Whether the connector on that HPD pin is a DisplayPort one (it has a
// DisplayPort table besides its HDMI one).
bool hasDpTable(uint8_t hpd);
const Config &config();   // of the table in use

// The DET buffer is 1344 KiB in 64 KiB segments, shared by all planes
// (DCN4_01_CRB_SIZE_KB / DCN4_01_CRB_SEGMENT_SIZE_KB).
constexpr uint32_t kDetSegmentsTotal = 21;

enum class Depth : uint8_t {
	Stream,   // timing, encoder and PHY only: the sink shows kPatternColour
	Plane,    // and the plane: the sink shows the surface
};

// Which part of the table: lighting the dark pipe, or display sleep and wake
// of the lit one. Sleep leaves the timing generator and the plane running and
// takes the stream encoder and the transmitter away, as amdgpu does for DPMS
// off; wake is the link half of lighting again.
// Avi sends the AVI infoframe alone, for after a mode switch (the order is the
// table's: parts '4', '5', '6' follow lighting).
enum class Part : uint8_t { Light, Sleep, Wake, Avi };

// 16-bit R, G, B of the solid colour the pattern generator shows at
// Depth::Stream. Not black, so that a lit pipe can be told from a dead one.
constexpr uint16_t kPatternColour[3] = { 0x1000, 0x6000, 0x9000 };

struct Target {
	uint8_t  litHubp;          // HUBP of the pipe the firmware lit: its VM aperture is copied
	uint16_t encoderObjId;     // VBIOS path of the connector on Config::hpd
	uint64_t surface;          // scanout address, as the lit HUBP's address register counts
	Depth    depth;
	bool     sinkScdc;         // the sink's EDID announces SCDC (Edid::hdmi2Caps)
	uint8_t  ddcLine;          // the connector's DDC line, for the SCDC write
	Part     part;             // only Light needs litHubp and surface
	uint8_t  connectorObjId;   // DisplayPort: the VBIOS connector object, for the transmitter disable
	uint8_t  linkRate;         // DisplayPort: the rate the link is trained at (DpTrain::kRbr ..), for the first Mvid
	// The timing the pipe runs, once a mode switch (ModeSet) took it off the
	// plan's; pixelClockKHz 0 = the plan's. Sleep, Wake and Avi follow it: the
	// pixel clock in the DMUB commands, the infoframe's VIC and bars, and for
	// DisplayPort the MSA and the first Mvid.
	Edid::DetailedTiming now;
	// A 4:2:0 table's pipe running a mode in RGB, one the adapter carries so
	// (encodingSteps): the DMUB clocks, the infoframe and the DIG's pixels a
	// cycle of the sleep and wake parts follow it.
	bool rgb;
	// Light: the DET segments to give the plane, when the plan's (DML's for
	// this pipe alone) do not fit next to the other pipes; 0 = the plan's.
	uint8_t detSegments;
	// Light of a pipe with no lit pipe beside it (pipe 0 after the display hardware was started from nothing,
	// rdna4-dcninit): the VM aperture is not copied from a lit HUBP but left as the hardware has it, as amdgpu leaves
	// it on a discrete card (litHubp is then the plan's own pipe).
	bool alone;
	// Light of a DSC table (useDsc) for an arbitrary timing `now` (4K@120, 4K@144 of any monitor's EDID): the
	// timing's OTG, DP DTO, DLG, OPTC DSC, DSC engine and VPG PPS registers are computed from `now` and `dsc`
	// instead of using the table's fixed 1332.75 MHz values.
	struct DscStream {
		bool        enabled;
		bool        odm2;     // ODM 2:1 combine (pipes 0+1, DSC0+DSC1)
		uint8_t     bpc;      // 8 or 10
		Dsc::Config config;
		Dsc::Pps    pps;
	} dsc;
	// Light of a DP 2.1 128b/132b HPO table (useDsc(6) uncompressed, useDsc(7) ODM 2:1 DSC):
	// dynamically computes HPO MSA0..8, SAT slots, VC rate X.Y, HBLANK min width, and DPCD 0x1c2.
	struct UhbrStream {
		bool         enabled;
		uint8_t      bpc;      // 8 or 10
		Hpo::Payload payload;
	} uhbr;
};

constexpr size_t kMaxSteps = 960;
constexpr size_t kMaxCmds  = 4;
constexpr size_t kMaxAux   = 12;

// Bytes for the sink's DPCD (an Op::Aux step names one).
struct AuxWrite {
	uint32_t address;
	uint8_t  len;
	uint8_t  data[9];
};

struct Plan {
	ModeSet::Step steps[kMaxSteps];
	size_t        count;
	Dmub::Cmd     cmds[kMaxCmds];
	size_t        ncmds;
	AuxWrite      aux[kMaxAux];
	size_t        naux;
};

// Returns false (and `why`) if the target cannot be expressed. Every
// Op::Require step comes before the first write; Sleep and Wake have none
// (they are for the pipe Part::Light lit).
bool build(const Target &t, Plan &out, const char **why);

// What changes with the mode on the lit pipe besides the timing itself: the
// HUBP's request timing (DLG, TTU), the DET size and the timing generator's
// global sync, all of which Linux takes from DML. tools/gen/pipegen ran it for
// the timings of tools/gen/pipegen/modes.txt with the plane on the plan's
// surface, and the table holds what differs.
//
// modeSteps gives the updates for a switch to `to`, for the OTG update lock
// after the mode-set engine's own steps (ModeSet::Target::extra). For a
// timing of the table they are Linux's values for it. For any other they are
// the plan mode's values of the registers the engine leaves alone, that is
// the state the pipe was lit in; such a mode should stay near the plan's
// pixel clock.
constexpr size_t kMaxModeSteps = 48;
enum class ModeRegs : uint8_t {
	Apply,   // what the switch writes
	All,     // every register that changes with the mode, as Linux leaves it: only for a timing of the table
};
bool modeKnown(const Edid::DetailedTiming &t);
const Edid::DetailedTiming *knownModes(size_t &count);   // the table's timings, the plan's first
size_t modeSteps(const Edid::DetailedTiming &to, ModeSet::Step *out, size_t cap, ModeRegs which = ModeRegs::Apply);
// The DET segments the pipe holds after a switch to `to`.
uint32_t modeDetSegments(const Edid::DetailedTiming &to);
// A 4:2:0 table's updates for its pipe to run in that encoding, for the OTG
// update lock before modeSteps': what Linux leaves different between lighting
// the plan's timing in RGB and in 4:2:0. None for other tables.
size_t encodingSteps(bool y420, ModeSet::Step *out, size_t cap);

// The link (0 = UNIPHY A) a VBIOS encoder object drives, or -1: object ids
// 0x1e, 0x20, 0x21 are UNIPHY, UNIPHY1, UNIPHY2 with two links each, picked
// by the enum id in bits 11:8. 0x2120 is link 2.
constexpr int linkOfEncoder(uint16_t objId) {
	const int pair = (objId & 0xff) == 0x1e ? 0 : (objId & 0xff) == 0x20 ? 1 : (objId & 0xff) == 0x21 ? 2 : -1;
	const int which = ((objId >> 8) & 0xf) - 1;
	return pair < 0 || which < 0 || which > 1 ? -1 : pair * 2 + which;
}
static_assert(linkOfEncoder(0x2120) == 2 && linkOfEncoder(0x211e) == 0 && linkOfEncoder(0x2220) == 3 &&
              linkOfEncoder(0x2114) == -1, "encoder object to link");

// The colour path, one block instance per pipe: the DPP and the blender follow
// the HUBP, the formatter and the output CSC the OPP. `whole` blocks are small
// and have no LUT data port, so every register of them can be read.
struct ColourBlock { uint8_t seg; uint16_t first, stride; bool perOpp, whole; };
constexpr ColourBlock kColourBlocks[] = {
	{ 2, 0x0cc5, 0x16b, false, false },   // DPP: CNVC, DSCL, CM
	{ 2, 0x183c, 0x05a, true,  false },   // OPP: FMT, DPG, OPP_PIPE
	{ 3, 0x0000, 0x015, false, true  },   // MPCC
	{ 3, 0x007e, 0x05e, false, false },   // MPCC OGAM
	{ 3, 0x0453, 0x0b0, false, false },   // MPCC MCM
	{ 3, 0x02f2, 0x004, true,  true  },   // MPC out mux, denormalisation and clamp
	{ 3, 0x030b, 0x00d, true,  true  },   // MPC out CSC
};

// A colour-path register of pipe `pipe`, in the instance another pipe uses
// (its HUBP and OPP numbers); -1 if `dword` is not one.
constexpr int colourTwin(uint8_t seg, uint32_t dword, uint8_t pipe, uint8_t hubp, uint8_t opp) {
	for (const ColourBlock &b : kColourBlocks)
		if (seg == b.seg && dword >= b.first + pipe * b.stride && dword < b.first + (pipe + 1u) * b.stride)
			return static_cast<int>(dword) - (pipe - (b.perOpp ? opp : hubp)) * b.stride;
	return -1;
}
// CM1_CM_CONTROL, FMT1_FMT_CONTROL, MPC_OUT1_CSC_MODE, MPCC1_MPCC_TOP_SEL; HUBPREQ1 is not colour
static_assert(colourTwin(2, 0x0ed2, 1, 0, 0) == 0x0d67 && colourTwin(2, 0x189a, 1, 0, 0) == 0x1840 &&
              colourTwin(3, 0x0318, 1, 0, 0) == 0x030b && colourTwin(3, 0x0015, 1, 0, 0) == 0 &&
              colourTwin(3, 0x0015, 1, 2, 0) == 0x002a && colourTwin(2, 0x06e6, 1, 0, 0) == -1, "colour twins");

} // namespace Pipe2

#endif /* Pipe2_hpp */
