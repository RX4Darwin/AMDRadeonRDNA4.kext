//
//  atomdump.cpp
//  AMDRadeonRDNA4
//
//  Host-side harness for the kext's AtomBios parser. Compiles the exact same
//  src/atombios.cpp the kext uses and runs it against a ROM dump, so the
//  parsing logic is verified on the developer machine without GPU hardware.
//  The other host tests of the kext's engines have gathered here too; they
//  need no ROM.
//
//    make atomdump
//    Build/host/atomdump [firmware/Sapphire.RX9070XT.16384.241213.rom]
//
//  The ROM dump is not in the repository (firmware/README.md). Without it the
//  ROM checks are left out and everything else runs. Exits nonzero if the
//  image fails to parse, expected tables are missing or a check fails, so
//  `make test` can gate on it.
//

#include "../src/atombios.hpp"
#include "../src/ipdiscovery.hpp"
#include "../src/edid.hpp"
#include "../src/otgtiming.hpp"
#include "../src/modes.hpp"
#include "../src/dmub.hpp"
#include "../src/pipe.hpp"
#include "../src/ndrv.hpp"
#include "../src/drr.hpp"
#include "../src/modeset.hpp"
#include "../src/pipe2.hpp"
#include "../src/dptrain.hpp"
#include "../src/dpphy.hpp"
#include "../src/hpo.hpp"
#include "../src/dpdual.hpp"
#include "../src/amdfw.hpp"
#include "../src/fwset.hpp"
#include "../src/sku.hpp"
#include "../src/psp.hpp"
#include "../src/hdcpta.hpp"
#include "../src/sdma.hpp"
#include "../src/ih.hpp"
#include "../src/smu_metrics.h"
#include "../src/pm4.hpp"
#include "../src/codeobj.hpp"
#include "../src/gpuheap.hpp"
#include "../src/hostrefusals.hpp"
#include "../src/flip.hpp"
#include "../src/hdr.hpp"
#include "../src/audio.hpp"
#include "../src/gpuvm.hpp"
#include "../src/vmid.hpp"
#include "../src/ptpages.hpp"
#include "../src/gpuvmtable.hpp"
#include "../src/vmtree.hpp"
#include "../src/n48n.hpp"
#include "n48n-host/hostbackend.hpp"
#include "../src/vadd_codeobj.h"
#include "../src/bench_codeobj.h"
#include "../src/gfxregs.hpp"
#include "../src/linuxref.hpp"
#include "../src/trial.hpp"
#include "../src/dcninit.hpp"
#include "rdna4compute.h"

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <map>
#include <utility>

// The Samsung LS27DG702 (Odyssey G70D) full 256-byte EDID (base + CTA-861
// extension) captured from the live system's IODisplayEDID (2026-07-11) —
// fixture for the DTD/CTA parsers and the OTG timing computation.
static const char kSamsungEdidHex[] =
	"00ffffffffffff004c2d6fe0000000000e220104b53c22783b32b5ad5045a125"
	"0e505421880081c0810081809500a9c0b300010101014dd000a0f0703e803020"
	"3500ba882100001a000000fd0c309045458f010a202020202020000000fc004f"
	"64797373657920473730440a000000ff004831414b3530303030300a2020027a"
	"02033af04761103f04035f762309070783010000e305c301741a0000030f3090"
	"000060085b3690000000000000e6060501605b00e5018b84903d565e00a0a0a0"
	"295030203500ba882100001a6fc200a0a0a0555030203500ba882100001a0474"
	"801871382d40582c4500ba882100001e00000000000000000000000000000005";

// The Lenovo G25-10 EDID base block captured from EDID,DDC2 in ioreg
// (read over the DC_I2C engine, 2026-07-12) — the HDMI sink the second-pipe
// mode-set must drive.
static const char kLenovoEdidHex[] =
	"00ffffffffffff0030aefe6500000000321e010380361e782a9055a75553a028"
	"135054a10800d1c0b30081c081809500a9c001010101023a801871382d40582c"
	"4500202f2100001e000000fd0030901eaa22000a202020202020000000fc004c"
	"454e204732352d31300a2020000000ff005534423433304e390a202020200171";

// The test rig's Dell P2723QE on HDMI, behind a DP++ adapter (2026-11-04): a
// Y420 Capability Map that takes VIC 97 and 96 (its first two SVDs) in
// YCbCr 4:2:0.
static const char kDellHdmiEdidHex[] =
	"00ffffffffffff0010ac3df14c4a4c4118200103803c2278ea5095a8544ea526"
	"0f5054a54b00714f8180a9c0d1c001010101010101014dd000a0f0703e803020"
	"350055502100001a000000ff00424437375a50330a2020202020000000fc0044"
	"454c4c20503237323351450a000000fd0018560f873c000a2020202020200160"
	"020331b15161605f5e5d101f222120041312110302016d030c001000383c2000"
	"6001020367d85dc401788003e40f03000008e80030f2705a80b0588a00555021"
	"00001c565e00a0a0a029503020350055502100001c114400a080002550302036"
	"0055502100001c000000000000000000000000000000000000000000000000ad";

// Synthetic 1080p 60/75 Hz HDMI monitor — the target user's class of sink.
// Hand-assembled so every field the mode table depends on is known; the
// checksums (bytes 127 and 255) are filled in at runtime.
static const char kSynthBaseHex[] =
	"00ffffffffffff00"                        // 0-7    header
	"4f2e3412010000000122"                    // 8-17   "SYN", product, serial, week 1 2024
	"0103"                                    // 18-19  EDID 1.3 (so digital => CVT-RB accepted)
	"80351e780a"                              // 20-24  digital, 53x30 cm, gamma 2.2, RGB + preferred
	"9055a75553a028135054"                    // 25-34  chromaticity (Lenovo's)
	"010800"                                  // 35-37  established: 800x600@60, 1024x768@60
	"8180b300010101010101010101010101"        // 38-53  standard: 1280x1024@60, 1680x1050@60
	"023a801871382d40582c45000f282100001e"    // 54     DTD 1920x1080@60 148.5 MHz (CEA), 527x296 mm
	"2a4480a070382740302035000f282100001a"    // 72     DTD 1920x1080@75 174.5 MHz CVT-RB, +h -v
	"000000fd00384b1e5512000a202020202020"    // 90     range: 56-75 Hz, 30-85 kHz, 180 MHz
	"000000fc0053594e313038305037350a2020"    // 108    name "SYN1080P75"
	"0100";                                   // 126    1 extension, checksum
static const char kSynthCtaHex[] =            // rest of the block is zero
	"02030f71"                                // CTA rev 3, DTDs at 15, audio/444/422, 1 native
	"4490041f02"                              // video: VIC 16 (native), 4, 31, 2
	"65030c001000"                            // HDMI VSDB, phys addr 1.0.0.0, no TMDS cap
	"011d007251d01e206e2855000f282100001e";   // DTD 1280x720@60 74.25 MHz (= VIC 4)

static void fixChecksum(uint8_t *block) {
	uint8_t sum = 0;
	for (size_t i = 0; i < 127; i++)
		sum = static_cast<uint8_t>(sum + block[i]);
	block[127] = static_cast<uint8_t>(0x100 - sum);
}

static bool hexToBytes(const char *hex, uint8_t *out, size_t outLen) {
	for (size_t i = 0; i < outLen; i++) {
		unsigned v;
		if (sscanf(hex + 2 * i, "%2x", &v) != 1)
			return false;
		out[i] = static_cast<uint8_t>(v);
	}
	return true;
}

// Verify the EDID DTD parser against the known 4K60 preferred timing.
static int testEdidParser() {
	int failures = 0;
	uint8_t edid[256];
	if (!hexToBytes(kSamsungEdidHex, edid, sizeof(edid))) {
		fprintf(stderr, "FAIL: EDID fixture is malformed\n");
		return 1;
	}

	Edid::DetailedTiming t {};
	if (!Edid::preferredTiming(edid, sizeof(edid), t)) {
		fprintf(stderr, "FAIL: preferred timing did not parse\n");
		return 1;
	}

	printf("\nedid fixture (Samsung Odyssey G70D):\n");
	printf("  preferred: %ux%u@%u.%03uHz pclk=%ukHz\n", t.hActive, t.vActive,
	       t.refreshMilliHz() / 1000, t.refreshMilliHz() % 1000, t.pixelClockKHz);
	printf("  h: blank=%u fp=%u sw=%u pol=%c   v: blank=%u fp=%u sw=%u pol=%c\n",
	       t.hBlank, t.hSyncOffset, t.hSyncWidth, t.hSyncPositive ? '+' : '-',
	       t.vBlank, t.vSyncOffset, t.vSyncWidth, t.vSyncPositive ? '+' : '-');

	struct { const char *name; uint32_t got, want; } checks[] = {
		{ "hActive",  t.hActive,        3840 },
		{ "vActive",  t.vActive,        2160 },
		{ "pclk",     t.pixelClockKHz,  533250 },
		{ "hBlank",   t.hBlank,         160 },
		{ "vBlank",   t.vBlank,         62 },
		{ "hSyncOff", t.hSyncOffset,    48 },
		{ "hSyncW",   t.hSyncWidth,     32 },
		{ "vSyncOff", t.vSyncOffset,    3 },
		{ "vSyncW",   t.vSyncWidth,     5 },
		{ "hTotal",   t.hTotal(),       4000 },
		{ "vTotal",   t.vTotal(),       2222 },
	};
	for (auto &c : checks) {
		if (c.got != c.want) {
			fprintf(stderr, "FAIL: EDID %s = %u, expected %u\n", c.name, c.got, c.want);
			failures++;
		}
	}
	// 533250000 / (4000*2222) = 59.99 Hz
	if (t.refreshMilliHz() / 100 != 599) {
		fprintf(stderr, "FAIL: refresh %u mHz, expected ~59.99 Hz\n", t.refreshMilliHz());
		failures++;
	}

	// OTG register images per optc1_program_timing. These exact raw values
	// must appear in the OTG0 line of a rdna4-modedump log (the GOP
	// programmed the same timing) — hardware validation of the math before
	// any OTG is written by us.
	OtgTiming::Regs r {};
	if (!OtgTiming::compute(t, r)) {
		fprintf(stderr, "FAIL: OTG computation rejected the 4K60 timing\n");
		return failures + 1;
	}
	printf("  expected OTG0 (diff vs modedump): h_total=0x%08x h_blank=0x%08x "
	       "h_sync=0x%08x\n                                    v_total=0x%08x "
	       "v_blank=0x%08x v_sync=0x%08x\n",
	       r.hTotal, r.hBlankStartEnd, r.hSyncA, r.vTotal, r.vBlankStartEnd, r.vSyncA);
	struct { const char *name; uint32_t got, want; } otgChecks[] = {
		{ "OTG_H_TOTAL",           r.hTotal,         3999 },
		{ "OTG_H_SYNC_A",          r.hSyncA,         32u << 16 },
		{ "OTG_H_BLANK_START_END", r.hBlankStartEnd, 3952u | (112u << 16) },
		{ "OTG_V_TOTAL",           r.vTotal,         2221 },
		{ "OTG_V_SYNC_A",          r.vSyncA,         5u << 16 },
		{ "OTG_V_BLANK_START_END", r.vBlankStartEnd, 2219u | (59u << 16) },
	};
	for (auto &c : otgChecks) {
		if (c.got != c.want) {
			fprintf(stderr, "FAIL: %s = 0x%08x, expected 0x%08x\n", c.name, c.got, c.want);
			failures++;
		}
	}
	if (r.hSyncPolInvert != false || r.vSyncPolInvert != true) {
		fprintf(stderr, "FAIL: sync polarity inversion (h=%d v=%d), expected h=0 v=1\n",
		        r.hSyncPolInvert, r.vSyncPolInvert);
		failures++;
	}

	// CTA-861 extension: capabilities the HDMI mode-set must respect.
	Edid::CtaCaps cta {};
	if (!Edid::parseCtaBlock(edid + 128, cta)) {
		fprintf(stderr, "FAIL: CTA extension did not parse\n");
		return failures + 1;
	}
	printf("  cta: rev %u underscan=%d audio=%d ycbcr444=%d ycbcr422=%d "
	       "vics=%zu hdmi_vsdb=%d max_tmds=%ukHz dtds=%zu\n",
	       cta.revision, cta.underscan, cta.basicAudio, cta.ycbcr444,
	       cta.ycbcr422, cta.vicCount, cta.hasHdmiVsdb, cta.maxTmdsKHz,
	       cta.dtdCount);
	if (cta.dtdCount)
		printf("  cta first dtd: %ux%u pclk=%ukHz\n",
		       cta.firstDtd.hActive, cta.firstDtd.vActive, cta.firstDtd.pixelClockKHz);
	if (cta.revision != 3 || !cta.basicAudio || !cta.ycbcr444 || !cta.ycbcr422) {
		fprintf(stderr, "FAIL: CTA flags/revision mismatch\n");
		failures++;
	}
	bool has4k60 = false, has1080p60 = false;
	for (size_t i = 0; i < cta.vicCount; i++) {
		if (cta.vics[i] == 97) has4k60 = true;    // 3840x2160p60
		if (cta.vics[i] == 16) has1080p60 = true; // 1920x1080p60
	}
	if (!has4k60 || !has1080p60) {
		fprintf(stderr, "FAIL: expected VICs 97 and 16 in the video block\n");
		failures++;
	}
	// This is a DisplayPort sink: no HDMI LLC vendor block expected.
	if (cta.hasHdmiVsdb) {
		fprintf(stderr, "FAIL: unexpected HDMI VSDB on a DP sink\n");
		failures++;
	}

	// --- Lenovo G25-10 (the HDMI sink the second pipe must light) ---
	uint8_t lenovo[128];
	Edid::DetailedTiming lt {};
	if (!hexToBytes(kLenovoEdidHex, lenovo, sizeof(lenovo)) ||
	    !Edid::preferredTiming(lenovo, sizeof(lenovo), lt)) {
		fprintf(stderr, "FAIL: Lenovo fixture did not parse\n");
		return failures + 1;
	}
	OtgTiming::Regs lr {};
	if (!OtgTiming::compute(lt, lr)) {
		fprintf(stderr, "FAIL: OTG computation rejected the 1080p60 timing\n");
		return failures + 1;
	}
	printf("\nedid fixture (Lenovo G25-10, HDMI):\n");
	printf("  preferred: %ux%u@%u.%03uHz pclk=%ukHz\n", lt.hActive, lt.vActive,
	       lt.refreshMilliHz() / 1000, lt.refreshMilliHz() % 1000, lt.pixelClockKHz);
	printf("  OTG1 program values: h_total=0x%08x h_blank=0x%08x h_sync=0x%08x\n"
	       "                       v_total=0x%08x v_blank=0x%08x v_sync=0x%08x\n",
	       lr.hTotal, lr.hBlankStartEnd, lr.hSyncA,
	       lr.vTotal, lr.vBlankStartEnd, lr.vSyncA);
	struct { const char *name; uint32_t got, want; } lchecks[] = {
		{ "pclk",      lt.pixelClockKHz,   148500 },
		{ "hActive",   lt.hActive,         1920 },
		{ "vActive",   lt.vActive,         1080 },
		{ "OTG_H_TOTAL",           lr.hTotal,         2199 },
		{ "OTG_H_SYNC_A",          lr.hSyncA,         44u << 16 },
		{ "OTG_H_BLANK_START_END", lr.hBlankStartEnd, 2112u | (192u << 16) },
		{ "OTG_V_TOTAL",           lr.vTotal,         1124 },
		{ "OTG_V_SYNC_A",          lr.vSyncA,         5u << 16 },
		{ "OTG_V_BLANK_START_END", lr.vBlankStartEnd, 1121u | (41u << 16) },
	};
	for (auto &c : lchecks) {
		if (c.got != c.want) {
			fprintf(stderr, "FAIL: Lenovo %s = 0x%x, expected 0x%x\n",
			        c.name, c.got, c.want);
			failures++;
		}
	}
	if (lr.hSyncPolInvert || lr.vSyncPolInvert) {
		fprintf(stderr, "FAIL: Lenovo sync polarity should be +/+\n");
		failures++;
	}

	// --- DMUB command header encoding ---
	// type QUERY_FEATURE_CAPS(6), subtype 0, payload 60 -> 0x3c000006
	if (Dmub::headerWord(Dmub::CmdQueryFeatureCaps, 0, 60) != 0x3c000006u) {
		fprintf(stderr, "FAIL: DMUB header encode (query caps)\n");
		failures++;
	}
	// type VBIOS(128), subtype SET_PIXEL_CLOCK(2), payload 28 -> 0x1c000280
	if (Dmub::headerWord(Dmub::CmdVbios, Dmub::VbiosSetPixelClock, 28) != 0x1c000280u) {
		fprintf(stderr, "FAIL: DMUB header encode (vbios)\n");
		failures++;
	}
	return failures;
}

// --- EDID -> mode table ------------------------------------------------------

static int check(bool ok, const char *fmt, ...) {
	if (ok)
		return 0;
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "FAIL: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	return 1;
}

static bool timingIs(const Edid::DetailedTiming &t, uint32_t pclk,
                     uint16_t ha, uint16_t hfp, uint16_t hsw, uint16_t hbp,
                     uint16_t va, uint16_t vfp, uint16_t vsw, uint16_t vbp,
                     bool hpos, bool vpos) {
	return t.pixelClockKHz == pclk &&
	       t.hActive == ha && t.hSyncOffset == hfp && t.hSyncWidth == hsw &&
	       t.hBlank == hfp + hsw + hbp &&
	       t.vActive == va && t.vSyncOffset == vfp && t.vSyncWidth == vsw &&
	       t.vBlank == vfp + vsw + vbp &&
	       t.hSyncPositive == hpos && t.vSyncPositive == vpos && !t.interlaced;
}

static void printModes(const char *title, const Modes::Mode *m, size_t n) {
	printf("  %s: %zu modes\n", title, n);
	for (size_t i = 0; i < n; i++) {
		const Edid::DetailedTiming &t = m[i].t;
		printf("    #%-2u %4ux%-4u @%3u.%03u Hz %6u kHz  h %u/%u/%u/%u %c  v %u/%u/%u/%u %c  "
		       "16.16=0x%07x %-7s%s\n",
		       m[i].id, t.hActive, t.vActive,
		       m[i].refreshMilliHz / 1000, m[i].refreshMilliHz % 1000, t.pixelClockKHz,
		       t.hActive, t.hSyncOffset, t.hSyncWidth,
		       static_cast<unsigned>(t.hBlank - t.hSyncOffset - t.hSyncWidth),
		       t.hSyncPositive ? '+' : '-',
		       t.vActive, t.vSyncOffset, t.vSyncWidth,
		       static_cast<unsigned>(t.vBlank - t.vSyncOffset - t.vSyncWidth),
		       t.vSyncPositive ? '+' : '-',
		       Modes::refresh1616(t), Modes::sourceName(m[i].source),
		       m[i].native ? " native" : "");
	}
}

// Structural rules every built table must obey, whatever the EDID.
static int checkModeTable(const char *name, const Modes::Mode *m, size_t n,
                          const Modes::Limits &lim) {
	int f = 0;
	for (size_t i = 0; i < n; i++) {
		const Modes::Mode &a = m[i];
		f += check(a.id == i + 1, "%s: mode %zu has id %u", name, i, a.id);
		f += check(Modes::usable(a.t), "%s: mode %u is not usable", name, a.id);
		f += check(!a.native || i == 0, "%s: native mode %u is not first", name, a.id);
		f += check((!lim.maxHActive || a.t.hActive <= lim.maxHActive) &&
		           (!lim.maxVActive || a.t.vActive <= lim.maxVActive) &&
		           (!lim.maxPixelClockKHz || a.t.pixelClockKHz <= lim.maxPixelClockKHz),
		           "%s: mode %u (%ux%u %u kHz) exceeds the limits", name, a.id,
		           a.t.hActive, a.t.vActive, a.t.pixelClockKHz);
		for (size_t j = 0; j < i; j++) {
			const Modes::Mode &b = m[j];
			f += check(!(a.t.hActive == b.t.hActive && a.t.vActive == b.t.vActive &&
			             (a.refreshMilliHz + 500) / 1000 == (b.refreshMilliHz + 500) / 1000),
			           "%s: modes %u and %u are duplicates (%ux%u@%u)", name, b.id, a.id,
			           a.t.hActive, a.t.vActive, (a.refreshMilliHz + 500) / 1000);
		}
		if (i > 0 && !m[i - 1].native) {
			const Modes::Mode &p = m[i - 1];
			bool ordered = p.t.hActive != a.t.hActive ? p.t.hActive > a.t.hActive :
			               p.t.vActive != a.t.vActive ? p.t.vActive > a.t.vActive :
			               p.refreshMilliHz > a.refreshMilliHz;
			f += check(ordered, "%s: modes %u and %u out of order", name, p.id, a.id);
		}
	}
	return f;
}

struct ExpectedMode {
	uint16_t h, v;
	uint32_t hz;        // whole Hz
	uint32_t pclk;
	uint8_t  source;
};

static int expectTable(const char *name, const Modes::Mode *m, size_t n,
                       const ExpectedMode *e, size_t ne, bool firstNative) {
	int f = check(n == ne, "%s: %zu modes, expected %zu", name, n, ne);
	for (size_t i = 0; i < n && i < ne; i++) {
		uint32_t hz = (m[i].refreshMilliHz + 500) / 1000;
		f += check(m[i].t.hActive == e[i].h && m[i].t.vActive == e[i].v && hz == e[i].hz &&
		           m[i].t.pixelClockKHz == e[i].pclk && m[i].source == e[i].source,
		           "%s: id %u is %ux%u@%u %u kHz (%s), expected %ux%u@%u %u kHz (%s)",
		           name, m[i].id, m[i].t.hActive, m[i].t.vActive, hz, m[i].t.pixelClockKHz,
		           Modes::sourceName(m[i].source), e[i].h, e[i].v, e[i].hz, e[i].pclk,
		           Modes::sourceName(e[i].source));
		f += check(m[i].native == (firstNative && i == 0), "%s: id %u native=%d",
		           name, m[i].id, m[i].native);
	}
	return f;
}

static bool buildSynthEdid(uint8_t out[256]) {
	memset(out, 0, 256);
	if (strlen(kSynthBaseHex) != 256 || strlen(kSynthCtaHex) != 66)
		return false;
	if (!hexToBytes(kSynthBaseHex, out, 128) || !hexToBytes(kSynthCtaHex, out + 128, 33))
		return false;
	fixChecksum(out);
	fixChecksum(out + 128);
	return true;
}

static int testModes() {
	using Modes::Mode;
	using Modes::Limits;
	int failures = 0;
	const Limits unlimited { 0, 0, 0 };
	const Limits hdmi1080 { 1920, 1080, 340000 };   // boot fb size, HDMI 1.4 TMDS

	// VIC 16 must be exactly the CEA-861 1080p60 raster (= DMT 0x52).
	Edid::DetailedTiming v16 {};
	failures += check(Edid::vicTiming(16, v16) &&
	                  timingIs(v16, 148500, 1920, 88, 44, 148, 1080, 4, 5, 36, true, true),
	                  "VIC 16 is not 148500 kHz 1920/88/44/148 1080/4/5/36 +/+");
	Edid::DetailedTiming dmt52 {};
	failures += check(Edid::dmtTiming(1920, 1080, 60, false, dmt52) &&
	                  timingIs(dmt52, 148500, 1920, 88, 44, 148, 1080, 4, 5, 36, true, true),
	                  "DMT 1920x1080@60 differs from VIC 16");
	Edid::DetailedTiming tmp {};
	failures += check(!Edid::vicTiming(5, tmp) && !Edid::vicTiming(20, tmp),
	                  "interlaced VICs 5/20 must not map to a timing");
	// DMT RB preference: 1680x1050 has both variants; 1600x900 only the RB one.
	failures += check(Edid::dmtTiming(1680, 1050, 60, true, tmp) && tmp.pixelClockKHz == 119000 &&
	                  Edid::dmtTiming(1680, 1050, 60, false, tmp) && tmp.pixelClockKHz == 146250 &&
	                  Edid::dmtTiming(1600, 900, 60, false, tmp) && tmp.pixelClockKHz == 108000,
	                  "DMT reduced-blanking variant selection");
	// Every table row must itself be a sane raster (catches a typo'd porch).
	for (uint16_t vic = 1; vic < 256; vic++)
		if (Edid::vicTiming(static_cast<uint8_t>(vic), tmp))
			failures += check(Modes::usable(tmp), "VIC %u table row is not usable", vic);

	// --- Samsung Odyssey G70D (4K DP) ---
	uint8_t samsung[256];
	if (!hexToBytes(kSamsungEdidHex, samsung, sizeof(samsung)))
		return failures + check(false, "Samsung fixture is malformed");
	Edid::BaseInfo sb {};
	failures += check(Edid::parseBaseBlock(samsung, sizeof(samsung), sb), "Samsung base block rejected");
	failures += check(Edid::blockChecksumOk(samsung + 128), "Samsung CTA checksum");
	printf("\nmode table (Samsung Odyssey G70D, EDID %u.%u):\n", sb.version, sb.revision);
	printf("  image %ux%u mm (base %ux%u cm)  range V %u-%u Hz H %u-%u kHz max %u kHz  "
	       "dtds=%zu ext=%u rb=%d\n", sb.widthMm, sb.heightMm, sb.screenWidthCm,
	       sb.screenHeightCm, sb.range.minVHz, sb.range.maxVHz, sb.range.minHKHz,
	       sb.range.maxHKHz, sb.range.maxPixelClockKHz, sb.dtdCount, sb.extensionCount,
	       sb.reducedBlanking);
	// The DTD's 698x392 mm is a 31.5" panel; this is a 27": the cm size wins.
	failures += check(sb.widthMm == 600 && sb.heightMm == 340, "Samsung image size %ux%u mm",
	                  sb.widthMm, sb.heightMm);
	// EDID 1.4 offset flags 0x0c: both H rates +255 kHz.
	failures += check(sb.range.present && sb.range.minVHz == 48 && sb.range.maxVHz == 144 &&
	                  sb.range.minHKHz == 324 && sb.range.maxHKHz == 324 &&
	                  sb.range.maxPixelClockKHz == 1430000 && !sb.reducedBlanking,
	                  "Samsung range limits");
	Edid::CtaCaps sc {};
	failures += check(Edid::parseCtaBlock(samsung + 128, sc) && sc.dtdCount == 3 &&
	                  sc.dtds[1].pixelClockKHz == 497750 && sc.dtds[2].pixelClockKHz == 297000,
	                  "Samsung CTA DTDs (all three)");

	// A DisplayID 1.3 block with one Type I timing: the Samsung's own 4K60 (each field minus one, 10 kHz clock).
	uint8_t did[128] = { 0x70, 0x13, 23, 0x00, 0x00, 0x03, 0x00, 20,
	                     0x4c, 0xd0, 0x00, 0x80, 0xff, 0x0e, 0x9f, 0x00, 0x2f, 0x80, 0x1f, 0x00,
	                     0x6f, 0x08, 0x3d, 0x00, 0x02, 0x00, 0x04, 0x00 };
	Edid::DetailedTiming dt[2], pref {};
	const size_t dn = Edid::displayIdTimings(did, dt, 2);
	failures += check(dn == 1 && Edid::preferredTiming(samsung, 128, pref) && Edid::sameTiming(dt[0], pref) && dt[0].pixelClockKHz == 533250 &&
	                  dt[0].hSyncPositive && !dt[0].vSyncPositive,
	                  "DisplayID Type I timing: %zu, %ux%u %u kHz", dn, dn ? dt[0].hActive : 0,
	                  dn ? dt[0].vActive : 0, dn ? dt[0].pixelClockKHz : 0);
	did[5] = 0x22;   // the same as Type VII (DisplayID 2.0): 1 kHz units
	failures += check(Edid::displayIdTimings(did, dt, 2) == 1 && dt[0].pixelClockKHz == 53325,
	                  "DisplayID Type VII clock %u kHz", dt[0].pixelClockKHz);
	did[0] = 0x02;
	failures += check(Edid::displayIdTimings(did, dt, 2) == 0, "a CTA block has no DisplayID timings");

	// The Samsung's block 2 as the card read it (2026-11-15): five Type I timings. Its modes on the 4-lane HBR2 link
	// with DISPCLK at 650 MHz: 2560x1440@144 (604.25 MHz) and 1920x1080@144 join, 3840x2160@120 and @144 do not.
	{
		static const uint32_t five[5][7] = {   // kHz, h active/blank/fp/sw, v active/blank (v fp/sw below)
			{ 1188000, 3840, 560, 176, 88, 2160, 90 }, { 1332750, 3840, 160, 48, 32, 2160, 154 },
			{ 533250, 3840, 160, 48, 32, 2160, 62 }, { 604250, 2560, 160, 48, 32, 1440, 103 },
			{ 346500, 1920, 160, 48, 32, 1080, 77 } };
		static const uint32_t vsync[5][2] = { { 8, 10 }, { 3, 5 }, { 3, 5 }, { 3, 5 }, { 3, 5 } };
		uint8_t full[384] = {};
		memcpy(full, samsung, 256);
		uint8_t *b2 = full + 256;
		b2[0] = 0x70; b2[1] = 0x13; b2[2] = 3 + 5 * 20; b2[5] = 0x03; b2[7] = 5 * 20;
		for (int i = 0; i < 5; i++) {
			uint8_t *d = b2 + 8 + 20 * i;
			const uint32_t f[8] = { five[i][1], five[i][2], five[i][3] | 0x8000u, five[i][4], five[i][5], five[i][6],
			                        vsync[i][0], vsync[i][1] };
			const uint32_t clock = five[i][0] / 10 - 1;
			d[0] = clock & 0xff; d[1] = (clock >> 8) & 0xff; d[2] = clock >> 16;
			for (int k = 0; k < 8; k++) {
				const uint32_t v = f[k] - 1;   // the polarity bit survives: fp is at least 1
				d[4 + 2 * k] = v & 0xff;
				d[5 + 2 * k] = (v >> 8) & 0xff;
			}
		}
		uint8_t sum = 0;
		for (int i = 0; i < 127; i++)
			sum += b2[i];
		b2[127] = static_cast<uint8_t>(-sum);
		full[126] = 2;   // the base block announces both extensions
		uint8_t s0 = 0;
		for (int i = 0; i < 127; i++)
			s0 += full[i];
		full[127] = static_cast<uint8_t>(-s0);
		Modes::Limits hbr2 { 3840, 2160, 650000 };
		Mode dm[Modes::MaxModes];
		const size_t dmn = Modes::build(full, 384, hbr2, dm, Modes::MaxModes);
		bool q144 = false, f144 = false, uhdFast = false;
		for (size_t i = 0; i < dmn; i++) {
			q144 |= dm[i].t.hActive == 2560 && dm[i].t.pixelClockKHz == 604250 && dm[i].source == Modes::SourceDisplayId;
			f144 |= dm[i].t.hActive == 1920 && dm[i].t.pixelClockKHz == 346500 && dm[i].source == Modes::SourceDisplayId;
			uhdFast |= dm[i].t.hActive == 3840 && dm[i].t.pixelClockKHz > 533250;
		}
		failures += check(q144 && f144 && !uhdFast && dm[0].native && dm[0].t.pixelClockKHz == 533250,
		                  "Samsung with its DisplayID block on HBR2: 1440p144 %d, 1080p144 %d, a faster 4K %d (%zu modes)",
		                  q144, f144, uhdFast, dmn);
	}

	Mode sm[Modes::MaxModes];
	size_t sn = Modes::build(samsung, sizeof(samsung), unlimited, sm, Modes::MaxModes);
	printModes("unlimited", sm, sn);
	failures += checkModeTable("Samsung", sm, sn, unlimited);
	// VIC 97 (= the preferred 4K60) and VIC 63 (= CTA DTD 3) are deduplicated;
	// VIC 95 (2160p30) falls below the 48 Hz range floor; VIC 118 is not in
	// the CEA table.
	static const ExpectedMode samsungExpect[] = {
		{ 3840, 2160,  60, 533250, Modes::SourceDtd },
		{ 2560, 1440, 120, 497750, Modes::SourceCtaDtd },
		{ 2560, 1440,  60, 241500, Modes::SourceCtaDtd },
		{ 1920, 1080, 120, 297000, Modes::SourceCtaDtd },
		{ 1920, 1080,  60, 148500, Modes::SourceVic },
		{ 1680, 1050,  60, 146250, Modes::SourceStd },   // EDID 1.4, no CVT-RB flag
		{ 1600,  900,  60, 108000, Modes::SourceStd },
		{ 1440,  900,  60, 106500, Modes::SourceStd },
		{ 1280, 1024,  60, 108000, Modes::SourceStd },
		{ 1280,  800,  60,  83500, Modes::SourceStd },
		{ 1280,  720,  60,  74250, Modes::SourceVic },
		{ 1024,  768,  60,  65000, Modes::SourceEst },
		{  800,  600,  72,  50000, Modes::SourceEst },
		{  800,  600,  60,  40000, Modes::SourceEst },
		{  720,  480,  60,  27000, Modes::SourceVic },
		{  640,  480,  60,  25175, Modes::SourceEst },
	};
	failures += expectTable("Samsung", sm, sn, samsungExpect,
	                        sizeof(samsungExpect) / sizeof(samsungExpect[0]), true);
	for (size_t i = 0; i < sn; i++)
		if (sm[i].t.hActive == 1920 && sm[i].t.vActive == 1080 && sm[i].refreshMilliHz == 60000)
			failures += check(timingIs(sm[i].t, 148500, 1920, 88, 44, 148, 1080, 4, 5, 36, true, true),
			                  "Samsung 1080p60 (VIC 16) raster");

	Mode sl[Modes::MaxModes];
	size_t sln = Modes::build(samsung, sizeof(samsung), hdmi1080, sl, Modes::MaxModes);
	printModes("limits 1920x1080 / 340 MHz", sl, sln);
	failures += checkModeTable("Samsung/limited", sl, sln, hdmi1080);
	failures += check(sln == sn - 3, "Samsung/limited: %zu modes, expected %zu", sln, sn - 3);
	for (size_t i = 0; i < sln; i++) {
		failures += check(sl[i].t.hActive <= 1920 && sl[i].t.vActive <= 1080,
		                  "Samsung/limited: %ux%u survived", sl[i].t.hActive, sl[i].t.vActive);
		// The preferred 4K timing is gone and no SVD is flagged native.
		failures += check(!sl[i].native, "Samsung/limited: mode %u marked native", sl[i].id);
	}

	// --- Lenovo G25-10 (1080p HDMI, EDID 1.3, base block only) ---
	uint8_t lenovo[128];
	if (!hexToBytes(kLenovoEdidHex, lenovo, sizeof(lenovo)))
		return failures + check(false, "Lenovo fixture is malformed");
	Edid::BaseInfo lb {};
	failures += check(Edid::parseBaseBlock(lenovo, sizeof(lenovo), lb), "Lenovo base block rejected");
	printf("\nmode table (Lenovo G25-10, EDID %u.%u):\n", lb.version, lb.revision);
	printf("  image %ux%u mm (base %ux%u cm)  range V %u-%u Hz H %u-%u kHz max %u kHz  "
	       "dtds=%zu ext=%u rb=%d\n", lb.widthMm, lb.heightMm, lb.screenWidthCm,
	       lb.screenHeightCm, lb.range.minVHz, lb.range.maxVHz, lb.range.minHKHz,
	       lb.range.maxHKHz, lb.range.maxPixelClockKHz, lb.dtdCount, lb.extensionCount,
	       lb.reducedBlanking);
	failures += check(lb.widthMm == 544 && lb.heightMm == 303, "Lenovo image size %ux%u mm",
	                  lb.widthMm, lb.heightMm);
	failures += check(lb.range.minVHz == 48 && lb.range.maxVHz == 144 && lb.range.minHKHz == 30 &&
	                  lb.range.maxHKHz == 170 && lb.range.maxPixelClockKHz == 340000 &&
	                  lb.reducedBlanking, "Lenovo range limits / RB inference");
	Mode lm[Modes::MaxModes];
	// Only the base block was captured although byte 126 announces one
	// extension: build() must use just what it was given.
	size_t ln = Modes::build(lenovo, sizeof(lenovo), hdmi1080, lm, Modes::MaxModes);
	printModes("limits 1920x1080 / 340 MHz", lm, ln);
	failures += checkModeTable("Lenovo", lm, ln, hdmi1080);
	static const ExpectedMode lenovoExpect[] = {
		{ 1920, 1080, 60, 148500, Modes::SourceDtd },    // STD 1920x1080@60 deduplicated
		{ 1680, 1050, 60, 119000, Modes::SourceStd },    // digital EDID 1.3: CVT-RB
		{ 1600,  900, 60, 108000, Modes::SourceStd },
		{ 1440,  900, 60,  88750, Modes::SourceStd },
		{ 1280, 1024, 60, 108000, Modes::SourceStd },
		{ 1280,  720, 60,  74250, Modes::SourceStd },
		{ 1024,  768, 60,  65000, Modes::SourceEst },
		{  800,  600, 60,  40000, Modes::SourceEst },
		{  640,  480, 60,  25175, Modes::SourceEst },    // 720x400@70 (IBM) skipped
	};
	failures += expectTable("Lenovo", lm, ln, lenovoExpect,
	                        sizeof(lenovoExpect) / sizeof(lenovoExpect[0]), true);

	// --- synthetic 1080p 60/75 Hz monitor ---
	uint8_t syn[256];
	if (!buildSynthEdid(syn))
		return failures + check(false, "synthetic EDID fixture is malformed");
	Edid::BaseInfo yb {};
	failures += check(Edid::parseBaseBlock(syn, sizeof(syn), yb) && yb.dtdCount == 2 &&
	                  yb.hasPreferred && yb.range.minVHz == 56 && yb.range.maxVHz == 75 &&
	                  yb.range.maxPixelClockKHz == 180000 && yb.widthMm == 527 &&
	                  yb.heightMm == 296 && yb.reducedBlanking,
	                  "synthetic base block fields");
	Edid::CtaCaps yc {};
	failures += check(Edid::parseCtaBlock(syn + 128, yc) && yc.vicCount == 4 &&
	                  yc.vics[0] == 16 && yc.vicNative[0] && yc.vics[1] == 4 && !yc.vicNative[1] &&
	                  yc.vics[2] == 31 && yc.vics[3] == 2 && yc.hasHdmiVsdb && yc.maxTmdsKHz == 0 &&
	                  yc.dtdCount == 1, "synthetic CTA block fields");
	// HDMI 2.0: without an HDMI Forum block the sink has no SCDC; with one
	// (version 1, 600 MHz, SCDC_Present) it does, and the mode table's TMDS
	// limit follows it past the HDMI 1.4 block's.
	const Edid::Hdmi2Caps none = Edid::hdmi2Caps(syn, sizeof(syn));
	uint8_t hf[256];
	memcpy(hf, syn, sizeof(hf));
	static const uint8_t hfCta[] = {
		0x02, 0x03, 0x18, 0x71,                               // data blocks up to offset 24
		0x41, 0x61,                                           // video: VIC 97 (3840x2160@60, 594 MHz)
		0x67, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x00, 0x3c,       // HDMI 1.4 block, 300 MHz
		0x67, 0xd8, 0x5d, 0xc4, 0x01, 0x78, 0x80, 0x00,       // HDMI Forum block, 600 MHz, SCDC
	};
	memset(hf + 128, 0, 128);
	memcpy(hf + 128, hfCta, sizeof(hfCta));
	fixChecksum(hf + 128);
	hf[99] = 60;                                              // range limits: 600 MHz, not 180
	fixChecksum(hf);
	Edid::CtaCaps hc {};
	const Edid::Hdmi2Caps two = Edid::hdmi2Caps(hf, sizeof(hf));
	failures += check(!none.scdc && none.maxTmdsKHz == 0 && Edid::parseCtaBlock(hf + 128, hc) &&
	                  hc.maxTmdsKHz == 300000 && hc.hfMaxTmdsKHz == 600000 && hc.scdcPresent &&
	                  two.scdc && two.maxTmdsKHz == 600000,
	                  "HDMI Forum block: scdc %d/%d max %u/%u kHz", none.scdc, two.scdc, none.maxTmdsKHz,
	                  two.maxTmdsKHz);
	static Mode hfModes[Modes::MaxModes];
	const Limits hdmi2 { 0, 0, 600000 };
	size_t hn = Modes::build(hf, sizeof(hf), hdmi2, hfModes, Modes::MaxModes);
	bool has594 = false;
	for (size_t i = 0; i < hn; i++)
		has594 = has594 || hfModes[i].t.pixelClockKHz == 594000;
	failures += check(has594, "HDMI Forum block: the 594 MHz mode is not offered (%zu modes)", hn);
	// The EDID's own list of formats, whatever the mode table kept of it.
	failures += check(Edid::hasVic(hf, sizeof(hf), 97) && !Edid::hasVic(hf, sizeof(hf), 16) &&
	                  Edid::hasVic(syn, sizeof(syn), 16) && !Edid::hasVic(syn, sizeof(syn), 97) &&
	                  !Edid::hasVic(hf, 128, 97) && !Edid::hasVic(hf, sizeof(hf), 0),
	                  "Edid::hasVic");

	// YCbCr 4:2:0: the Dell's map names its first two SVDs (VIC 97, 96); the
	// synthetic monitors have none.
	uint8_t dell[256];
	failures += check(hexToBytes(kDellHdmiEdidHex, dell, sizeof(dell)) && Edid::takesY420(dell, sizeof(dell), 97) &&
	                  Edid::takesY420(dell, sizeof(dell), 96) && !Edid::takesY420(dell, sizeof(dell), 95) &&
	                  !Edid::takesY420(dell, sizeof(dell), 16) && !Edid::takesY420(hf, sizeof(hf), 97) &&
	                  !Edid::takesY420(dell, 128, 97),
	                  "Edid::takesY420");

	// The 75 Hz DTD is `cvt -r 1920 1080 75`: 1080/3/5/31, i.e. 74.97 Hz.
	const Edid::DetailedTiming &t75 = yb.dtds[1];
	failures += check(timingIs(t75, 174500, 1920, 48, 32, 80, 1080, 3, 5, 31, true, false),
	                  "synthetic 1080p75 DTD did not parse back");
	uint32_t r75 = Modes::refresh1616(t75);
	printf("\nmode table (synthetic 1080p 60/75 Hz HDMI monitor):\n");
	printf("  1080p75: %u mHz, 16.16 = 0x%08x (%u.%05u Hz)\n", t75.refreshMilliHz(), r75,
	       r75 >> 16, static_cast<unsigned>((static_cast<uint64_t>(r75 & 0xffff) * 100000) >> 16));
	failures += check(t75.refreshMilliHz() >= 74950 && t75.refreshMilliHz() <= 75000,
	                  "1080p75 refresh %u mHz", t75.refreshMilliHz());
	uint64_t r75mHz = (static_cast<uint64_t>(r75) * 1000 + 32768) >> 16;
	failures += check(static_cast<uint64_t>(r75) * 1000 >= 74950ull * 65536 && r75 <= (75u << 16) &&
	                  (r75mHz == t75.refreshMilliHz() || r75mHz == t75.refreshMilliHz() + 1),
	                  "1080p75 16.16 refresh 0x%08x inconsistent with %u mHz", r75, t75.refreshMilliHz());
	failures += check(Modes::refresh1616(yb.dtds[0]) == (60u << 16),
	                  "1080p60 16.16 refresh 0x%08x, expected 0x003c0000",
	                  Modes::refresh1616(yb.dtds[0]));

	Mode ym[Modes::MaxModes];
	size_t yn = Modes::build(syn, sizeof(syn), hdmi1080, ym, Modes::MaxModes);
	printModes("limits 1920x1080 / 340 MHz", ym, yn);
	failures += checkModeTable("synthetic", ym, yn, hdmi1080);
	// VIC 16 = DTD 1 and VIC 4 = the CTA DTD are deduplicated; VIC 31
	// (1080p50) is below the 56 Hz range floor.
	static const ExpectedMode synthExpect[] = {
		{ 1920, 1080, 60, 148500, Modes::SourceDtd },
		{ 1920, 1080, 75, 174500, Modes::SourceDtd },
		{ 1680, 1050, 60, 119000, Modes::SourceStd },
		{ 1280, 1024, 60, 108000, Modes::SourceStd },
		{ 1280,  720, 60,  74250, Modes::SourceCtaDtd },
		{ 1024,  768, 60,  65000, Modes::SourceEst },
		{  800,  600, 60,  40000, Modes::SourceEst },
		{  720,  480, 60,  27000, Modes::SourceVic },
	};
	const size_t synthCount = sizeof(synthExpect) / sizeof(synthExpect[0]);
	failures += expectTable("synthetic", ym, yn, synthExpect, synthCount, true);

	// Same EDID, same limits: same table (IDs are persisted by WindowServer).
	Mode ym2[Modes::MaxModes];
	size_t yn2 = Modes::build(syn, sizeof(syn), hdmi1080, ym2, Modes::MaxModes);
	failures += check(yn2 == yn && memcmp(ym, ym2, yn * sizeof(Mode)) == 0,
	                  "synthetic: second build differs");

	// A short output array keeps the highest-priority sources.
	Mode small[3];
	size_t smalln = Modes::build(syn, sizeof(syn), hdmi1080, small, 3);
	failures += check(smalln == 3 && small[0].native && small[1].refreshMilliHz / 1000 == 74 &&
	                  small[2].source == Modes::SourceCtaDtd, "synthetic: cap=3 table");

	// Untrusted input: a corrupt extension is skipped, a corrupt base block
	// or a truncated blob yields nothing.
	uint8_t bad[256];
	memcpy(bad, syn, sizeof(bad));
	bad[140] ^= 0x40;
	Mode bm[Modes::MaxModes];
	size_t bn = Modes::build(bad, sizeof(bad), hdmi1080, bm, Modes::MaxModes);
	failures += check(bn == synthCount - 2, "bad CTA checksum: %zu modes, expected %zu",
	                  bn, synthCount - 2);
	for (size_t i = 0; i < bn; i++)
		failures += check(bm[i].source != Modes::SourceCtaDtd && bm[i].source != Modes::SourceVic,
		                  "bad CTA checksum: mode %u came from the extension", bm[i].id);
	failures += check(Modes::build(syn, 200, hdmi1080, bm, Modes::MaxModes) == synthCount - 2,
	                  "partial extension must be ignored");
	failures += check(Modes::build(syn, 127, hdmi1080, bm, Modes::MaxModes) == 0,
	                  "truncated base block must yield no modes");
	memcpy(bad, syn, sizeof(bad));
	bad[60] ^= 0x01;
	failures += check(Modes::build(bad, sizeof(bad), hdmi1080, bm, Modes::MaxModes) == 0,
	                  "bad base checksum must yield no modes");
	failures += check(Modes::build(nullptr, 256, hdmi1080, bm, Modes::MaxModes) == 0,
	                  "null EDID must yield no modes");

	// --- OTG images for the 1080p75 timing (optc1_program_timing math) ---
	OtgTiming::Regs r {};
	failures += check(OtgTiming::compute(t75, r), "OTG computation rejected 1080p75");
	printf("  1080p75 OTG: h_total=0x%08x h_blank=0x%08x h_sync=0x%08x\n"
	       "              v_total=0x%08x v_blank=0x%08x v_sync=0x%08x pol_inv h=%d v=%d\n",
	       r.hTotal, r.hBlankStartEnd, r.hSyncA, r.vTotal, r.vBlankStartEnd, r.vSyncA,
	       r.hSyncPolInvert, r.vSyncPolInvert);
	uint32_t hbs = r.hBlankStartEnd & 0xffff, hbe = r.hBlankStartEnd >> 16;
	uint32_t vbs = r.vBlankStartEnd & 0xffff, vbe = r.vBlankStartEnd >> 16;
	failures += check(r.hTotal == 2079 && r.hSyncA == (32u << 16) && hbs == 2032 && hbe == 112 &&
	                  r.vTotal == 1118 && r.vSyncA == (5u << 16) && vbs == 1116 && vbe == 36 &&
	                  !r.hSyncPolInvert && r.vSyncPolInvert, "1080p75 OTG register images");
	// Self-consistency with the counter-origin-at-sync model: active spans
	// blank_end..blank_start, front porch follows it, sync + back porch
	// precede it.
	failures += check(hbs - hbe == t75.hActive && r.hTotal + 1 - hbs == t75.hSyncOffset &&
	                  hbe == (r.hSyncA >> 16) + (t75.hBlank - t75.hSyncOffset - t75.hSyncWidth) &&
	                  vbs - vbe == t75.vActive && r.vTotal + 1 - vbs == t75.vSyncOffset &&
	                  vbe == (r.vSyncA >> 16) + (t75.vBlank - t75.vSyncOffset - t75.vSyncWidth),
	                  "1080p75 OTG images inconsistent with the timing");

	// --- match / ensure ---
	Edid::DetailedTiming probe = t75;
	probe.pixelClockKHz = t75.pixelClockKHz + t75.pixelClockKHz * 3 / 1000;   // +0.3%
	failures += check(Modes::match(ym, yn, probe) == 1, "match: +0.3%% clock must match mode 2");
	probe.pixelClockKHz = t75.pixelClockKHz - t75.pixelClockKHz * 3 / 1000;   // -0.3%
	failures += check(Modes::match(ym, yn, probe) == 1, "match: -0.3%% clock must match mode 2");
	probe.pixelClockKHz = t75.pixelClockKHz + t75.pixelClockKHz / 100;        // +1%
	failures += check(Modes::match(ym, yn, probe) == -1, "match: +1%% clock must not match");
	probe = t75;
	probe.vBlank++;
	failures += check(Modes::match(ym, yn, probe) == -1, "match: different v_total must not match");

	Mode em[Modes::MaxModes];
	memcpy(em, ym, sizeof(em));
	size_t en = yn;
	failures += check(Modes::ensure(em, en, Modes::MaxModes, t75, Modes::SourceBoot) == 1 &&
	                  en == yn && em[1].source == Modes::SourceDtd,
	                  "ensure: an existing timing must be found, not added");
	// Issue #113: a 1080p60 DTD with VIC 16's raster but vfp 2 / vbp 38 is
	// found by match, so the second pipe's table puts VIC 16 in its place.
	{
		Edid::DetailedTiming vic16 {}, dtd {};
		Mode one[1] {};
		Edid::vicTiming(16, vic16);
		dtd = vic16;
		dtd.vSyncOffset = 2;
		one[0].t = dtd;
		failures += check(!Edid::sameTiming(dtd, vic16) && Modes::match(one, 1, vic16) == 0 &&
		                  one[0].t.pixelClockKHz == vic16.pixelClockKHz,
		                  "match: VIC 16 with other vertical porches must be found (#113)");
	}
	Edid::DetailedTiming uxga {};
	Edid::dmtTiming(1600, 1200, 60, false, uxga);
	int ui = Modes::ensure(em, en, Modes::MaxModes, uxga, Modes::SourceBoot);
	failures += check(ui == static_cast<int>(yn) && en == yn + 1 && em[ui].id == yn + 1 &&
	                  em[ui].source == Modes::SourceBoot && !em[ui].native &&
	                  timingIs(em[ui].t, 162000, 1600, 64, 192, 304, 1200, 1, 3, 46, true, true),
	                  "ensure: absent boot timing must be appended as id %zu", yn + 1);
	for (size_t i = 0; i < yn; i++)
		failures += check(em[i].id == ym[i].id && em[i].t.pixelClockKHz == ym[i].t.pixelClockKHz,
		                  "ensure: existing mode %zu changed", i);
	// GOP running 1080p60 as CVT-RB (138.5 MHz, 2080x1111): same size and
	// whole-Hz rate as the native DTD, so it replaces it in place.
	Edid::DetailedTiming cvtrb60 { 138500, 1920, 160, 48, 32, 1080, 31, 3, 5, true, false, false };
	int ci = Modes::ensure(em, en, Modes::MaxModes, cvtrb60, Modes::SourceBoot);
	failures += check(ci == 0 && en == yn + 1 && em[0].id == 1 && em[0].native &&
	                  em[0].source == Modes::SourceBoot && em[0].t.pixelClockKHz == 138500,
	                  "ensure: same-slot boot timing must replace mode 1 in place");
	failures += checkModeTable("synthetic+boot", em, 1, hdmi1080);
	// Full table: the last (lowest-priority) entry makes room, keeping its id.
	size_t fn = yn;
	memcpy(em, ym, sizeof(em));
	int fi = Modes::ensure(em, fn, yn, uxga, Modes::SourceBoot);
	failures += check(fi == static_cast<int>(yn - 1) && fn == yn && em[yn - 1].id == yn &&
	                  em[yn - 1].t.vActive == 1200, "ensure: full table must replace the last entry");
	Edid::DetailedTiming interlaced = t75;
	interlaced.interlaced = true;
	failures += check(Modes::ensure(em, fn, Modes::MaxModes, interlaced, Modes::SourceBoot) == -1,
	                  "ensure: interlaced timing must be rejected");

	// --- robustness: mutated EDIDs (checksums re-fixed so parsing goes
	// deep) must never produce a table that breaks the invariants ---
	uint32_t seed = 0x9e3779b9u;
	auto rnd = [&seed]() { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
	int fuzzFailures = 0;
	for (int iter = 0; iter < 20000 && fuzzFailures < 5; iter++) {
		uint8_t fz[512];
		memcpy(fz, syn, 256);
		memcpy(fz + 256, syn + 128, 128);   // a third block for multi-extension paths
		memset(fz + 384, 0, 128);
		fz[126] = static_cast<uint8_t>(rnd() % 5);
		int flips = 1 + static_cast<int>(rnd() % 12);
		for (int k = 0; k < flips; k++)
			fz[8 + rnd() % 504] = static_cast<uint8_t>(rnd());
		for (size_t blk = 0; blk < 4; blk++)
			if (rnd() % 8)
				fixChecksum(fz + blk * 128);
		size_t flen = rnd() % 4 ? 512 : rnd() % 513;
		Limits fl { rnd() % 2 ? 0u : 640 + rnd() % 3200, rnd() % 2 ? 0u : 480 + rnd() % 1800,
		            rnd() % 2 ? 0u : rnd() % 700000 };
		Mode fm[Modes::MaxModes];
		size_t fcap = 1 + rnd() % Modes::MaxModes;
		size_t fnm = Modes::build(fz, flen, fl, fm, fcap);
		int e = check(fnm <= fcap, "fuzz %d: %zu modes > cap %zu", iter, fnm, fcap);
		e += checkModeTable("fuzz", fm, fnm, fl);
		if (e)
			fprintf(stderr, "  (fuzz iteration %d)\n", iter);
		fuzzFailures += e;
	}
	failures += fuzzFailures;
	printf("  fuzz: 20000 mutated EDIDs, invariants %s\n", fuzzFailures ? "VIOLATED" : "held");
	return failures;
}

static const char *tableNames[AtomBios::MaxDataTable] = {
	"utilitypipeline", "multimedia_info", "smc_dpm_info", "sw_datatable3",
	"firmwareinfo", "sw_datatable5", "lcd_info", "sw_datatable7", "smu_info",
	"sw_datatable9", "sw_datatable10", "vram_usagebyfirmware", "gpio_pin_lut",
	"sw_datatable13", "gfx_info", "powerplayinfo", "sw_datatable16",
	"sw_datatable17", "sw_datatable18", "sw_datatable19", "sw_datatable20",
	"sw_datatable21", "displayobjectinfo", "indirectioaccess", "umc_info",
	"sw_datatable25", "sw_datatable26", "dce_info", "vram_info", "sw_datatable29",
	"integratedsysteminfo", "asic_profiling_info", "voltageobject_info",
	"sw_datatable33", "sw_datatable34",
};

// ---------------------------------------------------------------------------
// Pipe discovery against a synthetic HDMI pipe, and DMUB payload encodings.
// ---------------------------------------------------------------------------

// Sparse DCN register image: unknown registers read 0, like idle hardware.
struct FakeReg { uint8_t base; uint32_t dword; uint32_t value; };
struct FakeDcn {
	FakeReg regs[64];
	size_t  n = 0;
	void set(uint8_t base, uint32_t dword, uint32_t value) { regs[n++] = { base, dword, value }; }
	static uint32_t read(void *ctx, uint8_t base, uint32_t dword) {
		auto *self = static_cast<FakeDcn *>(ctx);
		for (size_t i = 0; i < self->n; i++)
			if (self->regs[i].base == base && self->regs[i].dword == dword)
				return self->regs[i].value;
		return 0;
	}
};

// The GOP put the HDMI monitor on OTG1 <- OPP1 <- MPCC/HUBP1, DIG2 front-end
// mapped to link 2 (HPD3), CEA 1080p60. Discovery must find all of it and
// invert the OTG images back to the exact timing.
static int testPipeDiscovery() {
	using namespace Pipe;
	Edid::DetailedTiming t {};
	t.pixelClockKHz = 148500;
	t.hActive = 1920; t.hBlank = 280; t.hSyncOffset = 88; t.hSyncWidth = 44;
	t.vActive = 1080; t.vBlank = 45;  t.vSyncOffset = 4;  t.vSyncWidth = 5;
	t.hSyncPositive = true; t.vSyncPositive = true;
	OtgTiming::Regs otg {};
	if (!OtgTiming::compute(t, otg)) {
		fprintf(stderr, "FAIL: pipe fixture timing did not compute\n");
		return 1;
	}

	FakeDcn dcn;
	const uint32_t o = 1 * Reg::kOtgStride, d = 2 * Reg::kDigStride;
	dcn.set(2, Reg::kOtgControl, 0);                       // OTG0 off
	dcn.set(2, Reg::kOtgControl + o, 0x00010001);          // OTG1 running
	dcn.set(2, Reg::kOtgHTotal + o, otg.hTotal);
	dcn.set(2, Reg::kOtgHBlank + o, otg.hBlankStartEnd);
	dcn.set(2, Reg::kOtgHSyncA + o, otg.hSyncA);
	dcn.set(2, Reg::kOtgVTotal + o, otg.vTotal);
	dcn.set(2, Reg::kOtgVBlank + o, otg.vBlankStartEnd);
	dcn.set(2, Reg::kOtgVSyncA + o, otg.vSyncA);
	dcn.set(2, Reg::kDigFeCntl, 0x0);                      // DIG0 stale, OTG0, disabled
	dcn.set(2, Reg::kDigFeCntl + d, 0x1);                  // DIG2 <- OTG1
	dcn.set(2, Reg::kDigFeEnCntl + d, 0x1);
	dcn.set(2, Reg::kDigFeClkCntl + d, 0x13);              // FE mode HDMI, clk en
	dcn.set(2, Reg::kStreamMapper + 2, 0x2);               // DIG2 -> link 2
	dcn.set(2, Reg::kDigBeCntl + d, (1u << (8 + 2)) | (2u << 28));   // DIG_HPD_SELECT 2 = HPD3
	dcn.set(2, Reg::kDigBeClkCntl + d, 0x13);              // BE mode HDMI
	dcn.set(2, Reg::kOptcDataSource + 1 * Reg::kOdmStride, 1u << 16);   // seg0 <- OPP1
	for (uint32_t m = 0; m < 4; m++)
		dcn.set(3, Reg::kMpccOppId + m * Reg::kMpccStride, m == 1 ? 1 : 0xf);
	dcn.set(2, Reg::kHubpViewportDim + 1 * Reg::kHubpStride, 1920 | (1080u << 16));
	dcn.set(2, Reg::kHubpSurfacePitch + 1 * Reg::kHubpStride, 1920 - 1);

	State s;
	int fails = 0;
	if (!discover(&FakeDcn::read, &dcn, s)) {
		fprintf(stderr, "FAIL: pipe discovery found no running OTG\n");
		return 1;
	}
	printf("\npipe discovery (synthetic HDMI on OTG1/DIG2):\n");
	printf("  otg=%u dig=%u link=%u hpd=%u opp=%u hubp=%u signal=%s viewport=%ux%u pitch=%u\n",
	       s.otg, s.dig, s.link, s.hpd, s.opp, s.hubp, signalName(s.signal),
	       s.viewportW, s.viewportH, s.pitchPx);
	auto expect = [&](const char *what, uint32_t got, uint32_t want) {
		if (got != want) {
			fprintf(stderr, "FAIL: pipe %s = %u, expected %u\n", what, got, want);
			fails++;
		}
	};
	expect("otg", s.otg, 1);
	expect("dig", s.dig, 2);
	expect("link", s.link, 2);
	expect("hpd", s.hpd, 3);
	expect("opp", s.opp, 1);
	expect("hubp", s.hubp, 1);
	expect("signal", static_cast<uint32_t>(s.signal), static_cast<uint32_t>(Signal::Hdmi));
	expect("viewportW", s.viewportW, 1920);
	expect("viewportH", s.viewportH, 1080);
	expect("pitch", s.pitchPx, 1920);
	if (!s.isTmds()) {
		fprintf(stderr, "FAIL: HDMI pipe not reported as TMDS\n");
		fails++;
	}

	Edid::DetailedTiming back {};
	if (!timingFromOtg(s, back)) {
		fprintf(stderr, "FAIL: timingFromOtg rejected the OTG images\n");
		return fails + 1;
	}
	expect("hActive", back.hActive, t.hActive);
	expect("hBlank", back.hBlank, t.hBlank);
	expect("hSyncOffset", back.hSyncOffset, t.hSyncOffset);
	expect("hSyncWidth", back.hSyncWidth, t.hSyncWidth);
	expect("vActive", back.vActive, t.vActive);
	expect("vBlank", back.vBlank, t.vBlank);
	expect("vSyncOffset", back.vSyncOffset, t.vSyncOffset);
	expect("vSyncWidth", back.vSyncWidth, t.vSyncWidth);
	if (!back.hSyncPositive || !back.vSyncPositive) {
		fprintf(stderr, "FAIL: timingFromOtg polarity should be +/+\n");
		fails++;
	}

	// 60 Hz frame = 16666667 ns -> 2200 * 1125 * 1e6 / period = 148500 kHz.
	uint32_t pclk = pixelClockFromFramePeriod(s, 16666667ULL);
	printf("  inverted timing %ux%u h %u/%u/%u v %u/%u/%u; 16.67 ms frame -> %u kHz\n",
	       back.hActive, back.vActive, back.hSyncOffset, back.hSyncWidth, back.hBlank,
	       back.vSyncOffset, back.vSyncWidth, back.vBlank, pclk);
	if (pclk < 148499 || pclk > 148501) {
		fprintf(stderr, "FAIL: pixel clock from frame period = %u kHz, expected 148500\n", pclk);
		fails++;
	}

	// No OTG running -> discovery must decline.
	FakeDcn idle;
	State none;
	if (discover(&FakeDcn::read, &idle, none) || none.valid()) {
		fprintf(stderr, "FAIL: discovery claimed a pipe on idle hardware\n");
		fails++;
	}
	return fails;
}

// Byte placement of the DMUB VBIOS payloads (dmub_cmd.h / atomfirmware.h).
static int testDmubPayloads() {
	int fails = 0;
	auto expect = [&](const char *what, uint32_t got, uint32_t want) {
		if (got != want) {
			fprintf(stderr, "FAIL: dmub %s = 0x%08x, expected 0x%08x\n", what, got, want);
			fails++;
		}
	};
	Dmub::Cmd c;

	Dmub::TransmitterControl tx {};
	tx.phyId = 2; tx.action = Dmub::TransmitterActionEnable;
	tx.digMode = Dmub::EncoderModeHdmi; tx.laneNum = 4;
	tx.symclk10kHz = 14850; tx.hpdSel = 3;
	Dmub::buildTransmitterControl(c, tx);
	expect("tx header", c[0], 0x3c000180);
	expect("tx phy/action/mode/lanes", c[1], 0x04030102);
	expect("tx symclk", c[2], 14850);
	expect("tx hpd/fe/conn/hpo", c[3], 0x00000003);
	for (int i = 4; i < 16; i++)
		expect("tx reserved", c[i], 0);

	Dmub::SetPixelClock pc {};
	pc.pixclk100Hz = 1485000; pc.pllId = 22; pc.encoderObjId = 0x21;
	pc.encoderMode = Dmub::EncoderModeHdmi; pc.crtcId = 1;
	Dmub::buildSetPixelClock(c, pc);
	expect("pclk header", c[0], 0x10000280);
	expect("pclk 100Hz", c[1], 1485000);
	expect("pclk pll/obj/mode/misc", c[2], 0x00032116);
	expect("pclk crtc/deep", c[3], 0x00000001);

	Dmub::DigEncoderStreamSetup enc {};
	enc.digId = 2; enc.action = Dmub::EncoderActionStreamSetup;
	enc.digMode = Dmub::EncoderModeHdmi; enc.laneNum = 4; enc.pclk10kHz = 14850;
	Dmub::buildDigEncoderStreamSetup(c, enc);
	expect("enc header", c[0], 0x0c000080);
	expect("enc dig/action/mode/lanes", c[1], 0x04030f02);
	expect("enc pclk", c[2], 14850);
	expect("enc bpc/linkrate", c[3], 0);

	printf("\ndmub payloads: transmitter/pixel-clock/encoder headers "
	       "0x3c000180/0x10000280/0x0c000080 %s\n", fails ? "MISMATCH" : "ok");
	return fails;
}

// --- NDRV csc translator -----------------------------------------------------

// --- HDMI modeset plan -------------------------------------------------------

// A register file the plan runs against: writes land, polls are skipped.
struct PlanRegs {
	struct R { uint8_t seg; uint32_t dw, v; };
	std::vector<R> regs;
	uint32_t get(uint8_t seg, uint32_t dw) const {
		for (const R &r : regs)
			if (r.seg == seg && r.dw == dw)
				return r.v;
		return 0;
	}
	bool has(uint8_t seg, uint32_t dw) const {
		for (const R &r : regs)
			if (r.seg == seg && r.dw == dw)
				return true;
		return false;
	}
	void set(uint8_t seg, uint32_t dw, uint32_t v) {
		for (R &r : regs)
			if (r.seg == seg && r.dw == dw) {
				r.v = v;
				return;
			}
		regs.push_back({ seg, dw, v });
	}
	static uint32_t read(void *ctx, uint8_t seg, uint32_t dw) {
		return static_cast<PlanRegs *>(ctx)->get(seg, dw);
	}
	// What the registers hold after a plan's writes and updates (a ModeSet::Plan or a Pipe2::Plan).
	template <typename Plan> void run(const Plan &p) {
		for (size_t i = 0; i < p.count; i++) {
			const ModeSet::Step &s = p.steps[i];
			if (s.op == ModeSet::Op::Write)
				set(s.seg, s.dword, s.value);
			else if (s.op == ModeSet::Op::Update)
				set(s.seg, s.dword, (get(s.seg, s.dword) & ~s.mask) | s.value);
		}
	}
};

// The VBIOS encoder object of a second-pipe plan's link: UNIPHY, UNIPHY1, UNIPHY2 with two links each.
static uint16_t encoderObjOf(const Pipe2::Config &c) {
	static const uint8_t uniphy[3] = { 0x1e, 0x20, 0x21 };
	return static_cast<uint16_t>(0x2000 | (((c.link & 1) + 1) << 8) | uniphy[c.link / 2]);
}

// The last write to `dw` in the plan (its final value).
static const ModeSet::Step *findWrite(const ModeSet::Plan &p, uint32_t dw, size_t *at = nullptr) {
	const ModeSet::Step *last = nullptr;
	for (size_t i = 0; i < p.count; i++)
		if (p.steps[i].op == ModeSet::Op::Write && p.steps[i].dword == dw) {
			if (at)
				*at = i;
			last = &p.steps[i];
		}
	return last;
}

// Exercise the actual boot-pipe Linux rows and the locked surface writes, including a
// 1080p drawable whose firmware timing and scaler were already set for QHD.
static int testLargerDpSurface() {
	if (!Pipe2::use(1, false, 0, true))
		return check(false, "surface: boot DP table unavailable");
	const auto uhd = Pipe2::config().timing;
	const Edid::DetailedTiming qhd {241500, 2560, 160, 48, 32, 1440, 41, 3, 5, true, false, false};
	int failures = 0;
	for (const auto &mode : {qhd, uhd}) {
		ModeSet::Target t {};
		t.dp = true;
		t.from = qhd;
		t.to = mode;
		t.dpMaxKHz = 650000;
		t.dto = {0, mode.pixelClockKHz * 1000, 720000000};
		t.vidM = ModeSet::dpVidM(mode.pixelClockKHz, 540000);
		t.scalerOff = true;
		t.surface = 0x12345000000ull;
		t.pitchPx = uhd.hActive;
		ModeSet::Step dml[Pipe2::kMaxModeSteps];
		t.extra = dml;
		t.nextra = Pipe2::modeSteps(mode, dml, Pipe2::kMaxModeSteps);
		ModeSet::Plan forward {}, rollback {};
		if (!t.nextra || !ModeSet::build(t, forward, nullptr))
			return check(false, "surface: no generated forward plan for %ux%u", mode.hActive, mode.vActive);
		ModeSet::Target undo = t;
		undo.from = mode;
		undo.to = qhd;
		if (!ModeSet::build(undo, rollback, nullptr))
			return check(false, "surface: no return plan");
		PlanRegs regs;
		regs.set(2, 0x0607, 1919);
		regs.set(2, 0x060b, 0x123);
		regs.set(2, 0x060a, 0x40000000);
		regs.set(2, 0x05eb, 1920u | (1080u << 16));
		regs.set(2, 0x0d19, 1);
		const PlanRegs home = regs;
		failures += check(ModeSet::capturePlane(rollback, PlanRegs::read, &regs), "surface: capture boot plane");
		regs.run(forward);
		failures += check(regs.get(2, 0x0607) == t.pitchPx - 1 && regs.get(2, 0x060a) == uint32_t(t.surface) &&
		                  regs.get(2, 0x060b) == t.surface >> 32 && regs.get(2, 0x05eb) ==
		                  (uint32_t(mode.hActive) | (uint32_t(mode.vActive) << 16)), "surface: pitch, address and viewport");
		regs.run(rollback);
		for (size_t i = rollback.planeBegin; i < rollback.planeEnd; ++i) {
			const auto &field = rollback.steps[i];
			const uint32_t mask = field.op == ModeSet::Op::Update ? field.mask : ~0u;
			failures += check(((regs.get(field.seg, field.dword) ^ home.get(field.seg, field.dword)) & mask) == 0,
			                  "surface: restore %s", field.what);
		}
		regs.set(2, 0x0607, ~0u);
		failures += check(!ModeSet::capturePlane(rollback, PlanRegs::read, &regs), "surface: unreadable pitch");
		t.pitchPx = mode.hActive - 1;
		failures += check(!ModeSet::build(t, forward, nullptr), "surface: reject undersized pitch");
		t.pitchPx = uhd.hActive;
		t.surface++;
		failures += check(!ModeSet::build(t, forward, nullptr), "surface: reject misaligned address");
	}
	if (!failures)
		printf("surface: generated QHD and UHD plane switches and stretched-console restoration passed\n");
	return failures;
}

static int testModeSet() {
	int failures = 0;
	Edid::DetailedTiming t1080 {}, t720 {};
	t1080.pixelClockKHz = 148500;
	t1080.hActive = 1920; t1080.hBlank = 280; t1080.hSyncOffset = 88; t1080.hSyncWidth = 44;
	t1080.vActive = 1080; t1080.vBlank = 45; t1080.vSyncOffset = 4; t1080.vSyncWidth = 5;
	t1080.hSyncPositive = t1080.vSyncPositive = true;
	t720.pixelClockKHz = 74250;                 // CEA VIC 4
	t720.hActive = 1280; t720.hBlank = 370; t720.hSyncOffset = 110; t720.hSyncWidth = 40;
	t720.vActive = 720; t720.vBlank = 30; t720.vSyncOffset = 5; t720.vSyncWidth = 5;
	t720.hSyncPositive = t720.vSyncPositive = true;

	// The emulated card's (and the recorded board's) HDMI pipe: OTG0 / OPP0 /
	// HUBP0, DIG2 -> link 2 (UNIPHYC), HPD3, VBIOS path 0x330c / 0x2120.
	ModeSet::Target t {};
	t.otg = 0; t.dig = 2; t.link = 2; t.hpd = 3; t.opp = 0; t.hubp = 0;
	t.encoderObjId = 0x2120; t.connectorObjId = 0x330c;
	t.from = t1080; t.to = t720;

	static ModeSet::Plan plan;
	const char *why = "";
	if (!ModeSet::build(t, plan, &why))
		return check(false, "modeset: 1080p -> 720p plan refused: %s", why);
	failures += check(plan.ncmds == 4, "modeset: %zu DMUB commands, expected 4", plan.ncmds);

	// DMUB payloads, in amdgpu's order: transmitter off, PLL, stream setup,
	// transmitter on.
	const Dmub::Cmd &off = plan.cmds[0], &pll = plan.cmds[1], &enc = plan.cmds[2], &on = plan.cmds[3];
	failures += check(off[0] == 0x3c000180 && off[1] == 0x00030002 && (off[3] & 0xffff) == 0x0003 &&
	                  ((off[3] >> 16) & 0xff) == 0x0c,
	                  "modeset: transmitter disable %08x %08x %08x %08x", off[0], off[1], off[2], off[3]);
	failures += check(pll[0] == 0x10000280 && pll[1] == 742500 && pll[2] == 0x00032016 &&
	                  (pll[3] & 0xff) == 0,
	                  "modeset: set pixel clock %08x %08x %08x %08x", pll[0], pll[1], pll[2], pll[3]);
	failures += check(enc[0] == 0x0c000080 && enc[1] == 0x04030f02 && enc[2] == 7425,
	                  "modeset: stream setup %08x %08x %08x", enc[0], enc[1], enc[2]);
	failures += check(on[0] == 0x3c000180 && on[1] == 0x04030102 && on[2] == 7425 &&
	                  (on[3] & 0xff) == 3,
	                  "modeset: transmitter enable %08x %08x %08x %08x", on[0], on[1], on[2], on[3]);

	// Timing images match amdgpu's for VIC 4 (optc1_program_timing).
	struct { uint32_t dw, want; const char *name; } timing[] = {
		{ 0x1b2a, 0x00000671, "h total" },   { 0x1b2b, 0x01040604, "h blank" },
		{ 0x1b2c, 0x00280000, "h sync" },    { 0x1b2f, 0x000002ed, "v total" },
		{ 0x1b38, 0x001902e9, "v blank" },   { 0x1b39, 0x00050000, "v sync" },
		{ 0x05eb, 0x02d00500, "viewport" },  { 0x0d1f, 0x02d00500, "recout" },
		{ 0x0d20, 0x02d00500, "mpc size" },  { 0x1856, 0x050002d0, "dpg size" },
	};
	for (auto &e : timing) {
		const ModeSet::Step *s = findWrite(plan, e.dw);
		failures += check(s && s->value == e.want, "modeset: %s = 0x%08x, expected 0x%08x",
		                  e.name, s ? s->value : 0, e.want);
	}
	// VTG: VCOUNT_INIT = active end (745), FP2 = VSTARTUP - (blank end + 1).
	const ModeSet::Step *vtg = findWrite(plan, 0x0530);
	uint32_t vstartup = ModeSet::vstartupLines(t720);
	failures += check(vtg && vtg->value == ((745u << 16) | (vstartup - 26)),
	                  "modeset: vtg params 0x%08x (vstartup %u)", vtg ? vtg->value : 0, vstartup);

	// Timing is written with the OTG stopped and the DMUB PLL command sent
	// before the OTG runs again.
	size_t hTotalAt = 0, otgOff = SIZE_MAX, otgOn = SIZE_MAX, pllAt = SIZE_MAX;
	findWrite(plan, 0x1b2a, &hTotalAt);
	for (size_t i = 0; i < plan.count; i++) {
		const ModeSet::Step &s = plan.steps[i];
		if (s.op == ModeSet::Op::Update && s.dword == 0x1b43 && (s.mask & 1))
			(s.value & 1 ? otgOn : otgOff) = i;
		if (s.op == ModeSet::Op::Dmub && s.arg == 1)
			pllAt = i;
	}
	failures += check(otgOff < pllAt && pllAt < hTotalAt && hTotalAt < otgOn,
	                  "modeset: order otg-off %zu, pll %zu, timing %zu, otg-on %zu",
	                  otgOff, pllAt, hTotalAt, otgOn);

	// Run it against the GOP-lit pipe: discovery must find the same pipe
	// with the new raster.
	PlanRegs regs;
	OtgTiming::Regs rg {};
	OtgTiming::compute(t1080, rg);
	regs.set(2, 0x1b43, 0x00010001);
	regs.set(2, 0x1b2a, rg.hTotal); regs.set(2, 0x1b2b, rg.hBlankStartEnd); regs.set(2, 0x1b2c, rg.hSyncA);
	regs.set(2, 0x1b2f, rg.vTotal); regs.set(2, 0x1b38, rg.vBlankStartEnd); regs.set(2, 0x1b39, rg.vSyncA);
	const uint32_t d2 = 2 * Pipe::Reg::kDigStride;
	regs.set(2, Pipe::Reg::kDigFeCntl + d2, 0);
	regs.set(2, Pipe::Reg::kDigFeEnCntl + d2, 1);
	regs.set(2, Pipe::Reg::kDigFeClkCntl + d2, 0x13);
	regs.set(2, Pipe::Reg::kStreamMapper + 2, 2);
	regs.set(2, Pipe::Reg::kDigBeCntl + d2, (1u << 10) | (2u << 28));   // DIG_HPD_SELECT 2 = HPD3
	regs.set(2, Pipe::Reg::kDigBeClkCntl + d2, 0x13);
	for (uint32_t m = 0; m < 4; m++)
		regs.set(3, Pipe::Reg::kMpccOppId + m * Pipe::Reg::kMpccStride, m == 0 ? 0 : 0xf);
	regs.set(2, Pipe::Reg::kHubpViewportDim, 1920 | (1080u << 16));
	regs.set(2, Pipe::Reg::kHubpSurfacePitch, 1919);
	regs.run(plan);
	// The model's OTG_CONTROL mirrors MASTER_EN into CURRENT_MASTER_EN_STATE.
	regs.set(2, 0x1b43, regs.get(2, 0x1b43) | ((regs.get(2, 0x1b43) & 1) << 16));

	Pipe::State s;
	Edid::DetailedTiming back {};
	bool found = Pipe::discover(&PlanRegs::read, &regs, s) && Pipe::timingFromOtg(s, back);
	failures += check(found && s.otg == 0 && s.dig == 2 && s.link == 2 && s.hpd == 3 &&
	                  s.opp == 0 && s.hubp == 0 && s.signal == Pipe::Signal::Hdmi,
	                  "modeset: pipe after the plan otg=%u dig=%u link=%u hpd=%u opp=%u hubp=%u",
	                  s.otg, s.dig, s.link, s.hpd, s.opp, s.hubp);
	failures += check(found && back.hActive == 1280 && back.vActive == 720 &&
	                  back.hBlank == 370 && back.hSyncOffset == 110 && back.hSyncWidth == 40 &&
	                  back.vBlank == 30 && back.vSyncOffset == 5 && back.vSyncWidth == 5 &&
	                  s.viewportW == 1280 && s.viewportH == 720 && s.pitchPx == 1920,
	                  "modeset: pipe reads back %ux%u (viewport %ux%u pitch %u)",
	                  back.hActive, back.vActive, s.viewportW, s.viewportH, s.pitchPx);
	failures += check((regs.get(2, 0x1854) & 1) == 0 && (regs.get(2, 0x20a8 + d2) & 1) == 0 &&
	                  (regs.get(2, 0x209b + d2) & 1) == 1 && (regs.get(2, 0x1b89) & 1) == 0,
	                  "modeset: left blanked/muted/locked (dpg 0x%x gc 0x%x fifo 0x%x lock 0x%x)",
	                  regs.get(2, 0x1854), regs.get(2, 0x20a8 + d2), regs.get(2, 0x209b + d2),
	                  regs.get(2, 0x1b89));

	const size_t steps = plan.count, cmds = plan.ncmds;

	// Below 340 MHz the scrambler is turned off, and a sink without SCDC gets
	// no SCDC write.
	auto scdcStep = [&](const ModeSet::Plan &p, size_t *at) -> const ModeSet::Step * {
		for (size_t i = 0; i < p.count; i++)
			if (p.steps[i].op == ModeSet::Op::Scdc) {
				*at = i;
				return &p.steps[i];
			}
		return nullptr;
	};
	size_t at = 0;
	failures += check((regs.get(2, 0x209e + d2) & 0x6) == 0 && !scdcStep(plan, &at),
	                  "modeset: 720p without SCDC: HDMI_CONTROL 0x%x, SCDC step %d",
	                  regs.get(2, 0x209e + d2), scdcStep(plan, &at) != nullptr);

	// HDMI 2.0: 3840x2160@60 (VIC 97, 594 MHz) on a sink with SCDC. The
	// scrambler and the quarter-rate clock go on, and the sink is told (3)
	// before the transmitter is enabled; back at 720p it is told 0.
	static ModeSet::Plan plan2;
	ModeSet::Target hdmi2 = t;
	hdmi2.sinkScdc = true;
	hdmi2.ddcLine = 2;
	failures += check(Edid::vicTiming(97, hdmi2.to) && hdmi2.to.pixelClockKHz == 594000, "VIC 97 is not 594 MHz");
	if (!ModeSet::build(hdmi2, plan2, &why)) {
		failures += check(false, "modeset: 594 MHz plan refused on an SCDC sink: %s", why);
	} else {
		PlanRegs r2;
		r2.run(plan2);
		const ModeSet::Step *sc = scdcStep(plan2, &at);
		size_t txOn = 0;
		for (size_t i = 0; i < plan2.count; i++)
			if (plan2.steps[i].op == ModeSet::Op::Dmub && plan2.steps[i].arg == 3)
				txOn = i;
		failures += check((r2.get(2, 0x209e + d2) & 0x6) == 0x6 && sc && sc->value == 3 && sc->arg == 2 &&
		                  at < txOn && plan2.cmds[1][1] == 5940000 && plan2.cmds[3][2] == 59400,
		                  "modeset: 594 MHz: HDMI_CONTROL 0x%x, SCDC %u on DDC%u at step %zu (transmitter on at "
		                  "%zu), pixel clock %u, symclk %u", r2.get(2, 0x209e + d2), sc ? sc->value : 99,
		                  sc ? sc->arg : 99, at, txOn, plan2.cmds[1][1], plan2.cmds[3][2]);
		hdmi2.from = hdmi2.to;
		hdmi2.to = t720;
		failures += check(ModeSet::build(hdmi2, plan2, &why) && (sc = scdcStep(plan2, &at)) && sc->value == 0,
		                  "modeset: back to 720p on an SCDC sink does not clear TMDS_CONFIG");
	}

	// The surface's pitch, written with the plane's size when the target has one (the boot pipe: the console's).
	{
		PlanRegs before;
		before.run(plan);
		ModeSet::Target pitched = t;
		pitched.pitchPx = 1920;
		static ModeSet::Plan plan3;
		PlanRegs rp;
		const bool built = ModeSet::build(pitched, plan3, &why);
		rp.run(plan3);
		failures += check(built && (rp.get(2, 0x0607) & 0xffff) == 1919 && !before.has(2, 0x0607),
		                  "modeset: surface pitch 0x%x with a 1920-pixel target, written without one %d",
		                  rp.get(2, 0x0607), before.has(2, 0x0607));
	}

	// Refusals: interlaced targets, more than 340 MHz without SCDC, more than
	// HDMI 2.0 TMDS carries.
	ModeSet::Target bad = t;
	bad.to.interlaced = true;
	failures += check(!ModeSet::build(bad, plan, &why), "modeset: interlaced target accepted");
	bad = t;
	bad.to.pixelClockKHz = 594000;
	failures += check(!ModeSet::build(bad, plan, &why), "modeset: 594 MHz accepted for a sink without SCDC");
	bad.sinkScdc = true;
	bad.to.pixelClockKHz = 600001;
	failures += check(!ModeSet::build(bad, plan, &why), "modeset: 600.001 MHz target accepted");

	printf("\nmodeset: 1080p60 -> 720p60 on OTG0/DIG2/UNIPHYC: %zu steps, %zu DMUB commands, "
	       "vstartup %u %s\n", steps, cmds, vstartup, failures ? "MISMATCH" : "ok");
	return failures;
}

// A DisplayPort mode switch retimes the stream on a link that stays trained.
// The reference is what Linux's own functions write for the same job
// (tools/gen/pipegen's "dp" scenario): 3840x2160@60 down to 2560x1440@60 on pipe 0,
// DIG0. Every bit both write has to end up the same.
static int testDpRetime() {
	int failures = 0;
	static const struct { uint8_t seg; uint32_t dw, mask, value; } linux[] = {
#include "ref/dp_retime_linux.inc"
	};
	Edid::DetailedTiming t4k {}, t1440 {};
	t4k.pixelClockKHz = 533250;                 // the GOP's 4K raster (CVT reduced blanking)
	t4k.hActive = 3840; t4k.hBlank = 160; t4k.hSyncOffset = 48; t4k.hSyncWidth = 32;
	t4k.vActive = 2160; t4k.vBlank = 62; t4k.vSyncOffset = 3; t4k.vSyncWidth = 5;
	t4k.hSyncPositive = true;
	t1440.pixelClockKHz = 241500;
	t1440.hActive = 2560; t1440.hBlank = 160; t1440.hSyncOffset = 48; t1440.hSyncWidth = 32;
	t1440.vActive = 1440; t1440.vBlank = 41; t1440.vSyncOffset = 3; t1440.vSyncWidth = 5;
	t1440.hSyncPositive = true;

	// The DTO, from one programmed amdgpu's way for the 4K mode on a 720 MHz
	// reference: exact. From one that counts in other units: by ratio.
	ModeSet::DpDto now { 0, 533250000, 720000000 }, dto {};
	failures += check(ModeSet::scaleDpDto(now, 533250, 241500, dto) && dto.integer == 0 &&
	                  dto.phase == 241500000 && dto.modulo == 720000000,
	                  "dp: DTO in Hz: %u + %u / %u", dto.integer, dto.phase, dto.modulo);
	ModeSet::DpDto ratio { 1, 0x400000, 0x1000000 }, scaled {};     // 1.25 x the reference
	failures += check(ModeSet::scaleDpDto(ratio, 500000, 300000, scaled) && scaled.integer == 0 &&
	                  scaled.phase == 0xc00000 && scaled.modulo == 0x1000000,   // 0.75 x
	                  "dp: DTO by ratio: %u + 0x%x / 0x%x", scaled.integer, scaled.phase, scaled.modulo);
	failures += check(!ModeSet::scaleDpDto(ModeSet::DpDto { 0, 1, 0 }, 533250, 241500, scaled) &&
	                  !ModeSet::scaleDpDto(ratio, 500000, 8000000, scaled),
	                  "dp: a DTO with no modulo or an integer past 15 accepted");

	ModeSet::Target t {};
	t.otg = 0; t.dig = 0; t.link = 0; t.hpd = 1; t.opp = 0; t.hubp = 0;
	t.from = t4k; t.to = t1440;
	t.dp = true;
	t.dpMaxKHz = 533250;
	t.dto = dto;
	t.vidM = static_cast<uint32_t>(0x8000ull * 241500 / 810000);   // four lanes of HBR3: 810 MHz
	static ModeSet::Plan plan;
	const char *why = "";
	if (!ModeSet::build(t, plan, &why))
		return failures + check(false, "dp: 4K -> 1440p plan refused: %s", why);
	failures += check(plan.ncmds == 0, "dp: %zu DMUB commands: the link is not to be touched", plan.ncmds);

	// What each side wrote, and with which bits.
	struct Written { uint8_t seg; uint32_t dw, mask, value; };
	auto apply = [](std::vector<Written> &regs, uint8_t seg, uint32_t dw, uint32_t mask, uint32_t value) {
		for (Written &r : regs)
			if (r.seg == seg && r.dw == dw) {
				r.value = (r.value & ~mask) | (value & mask);
				r.mask |= mask;
				return;
			}
		regs.push_back({ seg, dw, mask, value & mask });
	};
	std::vector<Written> ours, theirs;
	for (size_t i = 0; i < plan.count; i++) {
		const ModeSet::Step &s = plan.steps[i];
		if (s.op == ModeSet::Op::Write)
			apply(ours, s.seg, s.dword, 0xffffffffu, s.value);
		else if (s.op == ModeSet::Op::Update)
			apply(ours, s.seg, s.dword, s.mask, s.value);
	}
	for (const auto &l : linux)
		apply(theirs, l.seg, l.dw, l.mask, l.value);

	// Where the plan knowingly differs from that run of Linux:
	auto differs = [](uint8_t seg, uint32_t dw) -> uint32_t {
		if (seg == 2 && dw >= 0x1b85 && dw <= 0x1b87)
			return 0xffffffffu;      // VSTARTUP, VUPDATE, VREADY: by rule here, from DML there
		if (seg == 2 && dw == 0x0530)
			return 0x00007fffu;      // VTG FP2 follows VSTARTUP
		if (seg == 2 && (dw == 0x1b30 || dw == 0x1b31))
			return 0xffffffffu;      // V_TOTAL_MIN/MAX: unused with V_TOTAL_CONTROL 0; the plan keeps them at v total
		if (seg == 2 && dw >= 0x1854 && dw <= 0x185a)
			return 0xffffffffu;      // the pattern generator: the plan ends unblanked, Linux's stream part blanked
		return 0;
	};
	size_t compared = 0;
	for (const Written &o : ours)
		for (const Written &l : theirs) {
			if (o.seg != l.seg || o.dw != l.dw)
				continue;
			const uint32_t both = o.mask & l.mask & ~differs(o.seg, o.dw);
			compared += both != 0;
			failures += check(((o.value ^ l.value) & both) == 0, "dp: %u:0x%04x: plan 0x%08x, Linux 0x%08x "
			                  "(bits both write: 0x%08x)", o.seg, o.dw, o.value & both, l.value & both, both);
		}
	// The registers a retime is about must be among those compared.
	static const struct { uint8_t seg; uint32_t dw; const char *name; } must[] = {
		{ 1, 0x0081, "DP_DTO0_PHASE" }, { 1, 0x0082, "DP_DTO0_MODULO" }, { 1, 0x006f, "OTG_PIXEL_RATE_DIV" },
		{ 2, 0x1b2a, "OTG0 h total" }, { 2, 0x1b2f, "OTG0 v total" }, { 2, 0x1b2b, "OTG0 h blank" },
		{ 2, 0x1b38, "OTG0 v blank" }, { 2, 0x1b43, "OTG0 control" },
		{ 2, 0x2162, "MSA 1" }, { 2, 0x2163, "MSA 2" }, { 2, 0x2164, "MSA 3" }, { 2, 0x2165, "MSA 4" },
		{ 2, 0x2122, "DP_VID_STREAM_CNTL" }, { 2, 0x2123, "DP_STEER_FIFO" }, { 2, 0x2126, "DP_VID_TIMING" },
		{ 2, 0x2127, "DP_VID_N" }, { 2, 0x2128, "DP_VID_M" }, { 2, 0x209b, "DIG_FIFO_CTRL0" },
	};
	for (const auto &m : must) {
		bool inOurs = false, inTheirs = false;
		for (const Written &o : ours)
			inOurs = inOurs || (o.seg == m.seg && o.dw == m.dw);
		for (const Written &l : theirs)
			inTheirs = inTheirs || (l.seg == m.seg && l.dw == m.dw);
		failures += check(inOurs && inTheirs, "dp: %s is written by the plan %d, by Linux %d", m.name, inOurs, inTheirs);
	}
	// The link encoder and the PHY side of the DIG stay as they are.
	for (const Written &o : ours)
		failures += check(!(o.seg == 2 && o.dw >= 0x20bb && o.dw <= 0x20bd),
		                  "dp: the plan writes the link encoder (0x%04x)", o.dw);

	// Refusals: more than the link was trained for; no DTO.
	ModeSet::Target bad = t;
	bad.to.pixelClockKHz = 533251;
	failures += check(!ModeSet::build(bad, plan, &why), "dp: a pixel clock above the trained one accepted");
	bad = t;
	bad.dto = {};
	failures += check(!ModeSet::build(bad, plan, &why), "dp: a target without a DTO accepted");

	printf("\ndp: 3840x2160@60 -> 2560x1440@60 on OTG0/DIG0: %zu registers written, %zu also by Linux and "
	       "equal %s\n", ours.size(), compared, failures ? "MISMATCH" : "ok");
	return failures;
}

// The second-pipe plan (pipe2.hpp) lights pipe 1 next to a lit pipe 0. What the
// generated table may address is checked here against the block layout, not
// against the register names tools/gen/pipegen/mkinc.py went by: every per-instance
// block is `stride` dwords per instance from `first`, and a step inside a
// family has to be in the instance the plan is for. Outside the families only
// the listed shared registers, and only the listed bits.
// DisplayPort link training against simulated sinks, held against what Linux
// does with the same sinks (tools/gen/pipegen's "dplink" scenario): every DPCD
// transfer with its bytes, every pattern, lane drive, delay and transmitter
// command, in order.
struct TrainEvent { char kind; uint32_t a, b; uint8_t data[6]; };
struct TrainReg { uint8_t seg; uint32_t dword, mask, value; };
struct TrainRun {
	char kind; uint8_t swing, pre, link;
	const TrainEvent *events; size_t count;
	const TrainReg *regs; size_t nregs;
};
#include "ref/dp_train_linux.inc"

// The sink of tools/gen/pipegen/pipegen.c (sink_reset, sink_settle), four HBR3
// lanes: it reports clock recovery on a lane once a pattern is on and the
// lane's swing is what it wants, equalisation, symbol lock and alignment once
// the pattern is TPS2 or later and the pre-emphasis is, and asks for those
// levels until then. Kinds: a DPCD 1.4 with TPS4, b DPCD 1.2 with TPS3 and a
// 4 ms reading interval, c DPCD 1.2 with TPS2 only. `fails`: transfers left
// before the AUX channel stops answering (-1 = never).
struct TrainRig {
	uint8_t dpcd[0x800] {};
	int swing, pre, fails;
	std::vector<TrainEvent> ev;

	TrainRig(char kind, int wantSwing, int wantPre, int failAfter = -1)
		: swing(wantSwing), pre(wantPre), fails(failAfter) {
		dpcd[0x000] = kind == 'a' ? 0x14 : 0x12;
		dpcd[0x001] = 0x1e;
		dpcd[0x002] = kind == 'c' ? 0x84 : 0xc4;
		dpcd[0x003] = kind == 'a' ? 0x81 : 0x01;
		dpcd[0x00e] = kind == 'b' ? 0x01 : 0x00;
	}
	void settle() {
		const int pattern = dpcd[0x102] & 0x0f, lanes = dpcd[0x101] & 0x1f;
		if (!pattern)
			return;
		bool aligned = lanes > 0;
		memset(&dpcd[0x202], 0, 6);
		for (int l = 0; l < lanes; l++) {
			const int s = dpcd[0x103 + l] & 3, p = (dpcd[0x103 + l] >> 3) & 3;
			const int cr = pattern && s >= swing, eq = cr && pattern >= 2 && p >= pre;
			dpcd[0x202 + l / 2] |= (cr | eq << 1 | eq << 2) << (4 * (l & 1));
			dpcd[0x206 + l / 2] |= (swing | (pattern >= 2 ? pre : 0) << 2) << (4 * (l & 1));
			aligned = aligned && eq;
		}
		dpcd[0x204] = aligned;
	}
	void add(char kind, uint32_t a, uint32_t b, const uint8_t *data = nullptr, size_t len = 0) {
		TrainEvent e { kind, a, b, {} };
		for (size_t i = 0; i < len && i < sizeof(e.data); i++)
			e.data[i] = data[i];
		ev.push_back(e);
	}
	bool alive() { return fails < 0 || fails-- > 0; }

	static bool read(void *ctx, uint32_t address, uint8_t *data, size_t len) {
		auto *r = static_cast<TrainRig *>(ctx);
		if (!r->alive())
			return false;
		r->settle();
		memcpy(data, &r->dpcd[address], len);
		r->add('R', address, static_cast<uint32_t>(len), data, len);
		return true;
	}
	static bool write(void *ctx, uint32_t address, const uint8_t *data, size_t len) {
		auto *r = static_cast<TrainRig *>(ctx);
		if (!r->alive())
			return false;
		r->add('W', address, static_cast<uint32_t>(len), data, len);
		memcpy(&r->dpcd[address], data, len);
		if (address <= 0x101 && address + len > 0x100)
			memset(&r->dpcd[0x202], 0, 6);
		return true;
	}
	static bool phyOn(void *ctx, const DpTrain::Link &l) {
		static_cast<TrainRig *>(ctx)->add('X', l.lanes, DpTrain::symbolClockKHz(l.rate));
		return true;
	}
	static bool phyOff(void *ctx) { static_cast<TrainRig *>(ctx)->add('O', 0, 0); return true; }
	static bool pattern(void *ctx, DpTrain::Pattern p) { static_cast<TrainRig *>(ctx)->add('P', p, 0); return true; }
	static bool drive(void *ctx, uint8_t lane, uint8_t s, uint8_t p) {
		static_cast<TrainRig *>(ctx)->add('V', lane, s | (p << 3));
		return true;
	}
	static void delayUs(void *ctx, uint32_t us) { static_cast<TrainRig *>(ctx)->add('D', us, 0); }
	DpTrain::Io io() { return { this, read, write, phyOn, phyOff, pattern, drive, delayUs }; }
};

static int testDpTrain() {
	int failures = 0;
	const DpTrain::Link hbr2x4 { 4, DpTrain::kHbr2 };
	{
		// AW2724DM: the base block says HBR2; the extended receiver advertises HBR3 x4.
		const uint8_t base[16] {0x12, 0x14, 0xc4, 0x81, 0, 0, 1, 0xc0, 2, 2, 0, 0, 0, 0, 0x81, 0};
		const uint8_t ext[16] {0x14, 0x1e, 0xc4, 0x81, 0, 0, 1, 0xc0, 2, 2, 0, 0, 0, 0, 0x81, 0};
		DpTrain::Sink sink {};
		failures += check(DpTrain::parseCaps(base, sizeof(base), sink) && sink.rev == 0x12 &&
		                  sink.maxRate == DpTrain::kHbr2 && sink.maxLanes == 4, "dptrain: AW2724DM base block");
		failures += check(DpTrain::parseCaps(ext, sizeof(ext), sink) && sink.rev == 0x14 &&
		                  sink.maxRate == DpTrain::kHbr3 && sink.maxLanes == 4 && sink.tps4,
		                  "dptrain: AW2724DM extended block");
	}

	size_t events = 0, regWrites = 0;
	for (const TrainRun &run : kTrainRuns) {
		TrainRig rig(run.kind, run.swing, run.pre);
		DpTrain::Sink sink {};
		DpTrain::Report rep {};
		const bool caps = DpTrain::parseCaps(rig.dpcd, 16, sink);
		const DpTrain::Result r = DpTrain::bringUp(rig.io(), sink, hbr2x4, &rep);
		// Past swing 1 the sink of this run asks for more pre-emphasis than its
		// swing allows, so it never equalises: the one run that fails.
		const bool trains = run.pre <= 3 - run.swing;
		failures += check(caps && r == (trains ? DpTrain::Result::Ok : DpTrain::Result::Equalisation) &&
		                  rep.attempts == (trains ? 1 : DpTrain::kAttempts),
		                  "dptrain: sink %c wanting swing %u, pre-emphasis %u: %s after %u attempt(s)", run.kind, run.swing,
		                  run.pre, DpTrain::resultName(r), rep.attempts);
		size_t at = 0;
		const size_t n = rig.ev.size() < run.count ? rig.ev.size() : run.count;
		while (at < n && rig.ev[at].kind == run.events[at].kind && rig.ev[at].a == run.events[at].a &&
		       rig.ev[at].b == run.events[at].b && memcmp(rig.ev[at].data, run.events[at].data, 6) == 0)
			at++;
		const bool same = at == run.count && rig.ev.size() == run.count;
		const TrainEvent none { '-', 0, 0, {} };
		const TrainEvent &ours = at < rig.ev.size() ? rig.ev[at] : none, &theirs = at < run.count ? run.events[at] : none;
		failures += check(same, "dptrain: sink %c %u/%u: event %zu of %zu (Linux has %zu) is %c 0x%x %u [%02x %02x], "
		                  "Linux's is %c 0x%x %u [%02x %02x]", run.kind, run.swing, run.pre, at, rig.ev.size(), run.count,
		                  ours.kind, ours.a, ours.b, ours.data[0], ours.data[1], theirs.kind, theirs.a, theirs.b,
		                  theirs.data[0], theirs.data[1]);
		if (trains)
			failures += check(rep.swing == run.swing && rep.preEmphasis == run.pre,
			                  "dptrain: sink %u/%u: the lanes ended at swing %u, pre-emphasis %u", run.swing, run.pre,
			                  rep.swing, rep.preEmphasis);
		events += run.count;

		// The link encoder registers behind the transmitter and pattern
		// events (DpPhy), against the ones Linux wrote on the way.
		std::vector<TrainReg> wrote;
		for (const TrainEvent &e : rig.ev) {
			ModeSet::Step steps[DpPhy::kMaxSteps];
			const size_t ns = e.kind == 'X' ? DpPhy::configureSteps(run.link, static_cast<uint8_t>(e.a), steps)
			                : e.kind == 'P' ? DpPhy::patternSteps(run.link, static_cast<DpTrain::Pattern>(e.a), steps)
			                : e.kind == 'O' ? DpPhy::offSteps(run.link, steps) : 0;
			for (size_t i = 0; i < ns; i++)
				wrote.push_back({ steps[i].seg, steps[i].dword,
				                 steps[i].op == ModeSet::Op::Write ? 0xffffffffu : steps[i].mask, steps[i].value });
		}
		size_t r0 = 0;
		while (r0 < wrote.size() && r0 < run.nregs && wrote[r0].seg == run.regs[r0].seg &&
		       wrote[r0].dword == run.regs[r0].dword && wrote[r0].mask == run.regs[r0].mask &&
		       wrote[r0].value == run.regs[r0].value)
			r0++;
		failures += check(r0 == run.nregs && wrote.size() == run.nregs, "dpphy: sink %c %u/%u on link %u: register "
		                  "write %zu of %zu (Linux has %zu) differs", run.kind, run.swing, run.pre, run.link, r0,
		                  wrote.size(), run.nregs);
		regWrites += run.nregs;
	}

	// The transmitter commands, as transmitter_control_v1_7 fills them: phy,
	// action, mode (or the drive), lanes; the symbol clock in 10 kHz; the HPD
	// pin and, where amdgpu gives it, the connector.
	{
		Dmub::Cmd on, drive, off;
		DpPhy::buildEnable(on, 1, 2, hbr2x4);
		DpPhy::buildDrive(drive, 1, 2, 0x13, hbr2x4, 2, 1);
		DpPhy::buildDisable(off, 1, 2, 0x13);
		failures += check(on[0] == 0x3c000180 && on[1] == 0x04000101 && on[2] == 54000 && on[3] == 0x00000002,
		                  "dpphy: transmitter enable %08x %08x %08x %08x", on[0], on[1], on[2], on[3]);
		failures += check(drive[0] == 0x3c000180 && drive[1] == 0x040a0b01 && drive[2] == 54000 && drive[3] == 0x00130002,
		                  "dpphy: lane drive %08x %08x %08x %08x", drive[0], drive[1], drive[2], drive[3]);
		failures += check(off[0] == 0x3c000180 && off[1] == 0x00000001 && off[2] == 0 && off[3] == 0x00130002,
		                  "dpphy: transmitter disable %08x %08x %08x %08x", off[0], off[1], off[2], off[3]);
	}

	// What Linux's runs do not cover. A sink that never recovers the clock:
	// the swing goes to its maximum and that attempt ends there.
	{
		TrainRig rig('a', 4, 0);
		DpTrain::Sink sink {};
		DpTrain::parseCaps(rig.dpcd, 16, sink);
		DpTrain::Report rep {};
		rig.swing = 3;                         // it asks for the maximum ...
		const DpTrain::Io io = rig.io();
		struct Never { static bool read(void *ctx, uint32_t a, uint8_t *d, size_t n) {
			const bool ok = TrainRig::read(ctx, a, d, n);
			if (a == 0x202)                    // ... and reports no lock on any lane even there
				d[0] = d[1] = d[2] = 0;
			return ok;
		} };
		DpTrain::Io never = io;
		never.read = Never::read;
		const DpTrain::Result r = DpTrain::bringUp(never, sink, hbr2x4, &rep);
		size_t rounds = 0, offs = 0;
		for (const TrainEvent &e : rig.ev) {
			rounds += e.kind == 'R' && e.a == 0x202;
			offs += e.kind == 'O';
		}
		failures += check(r == DpTrain::Result::ClockRecovery && rep.attempts == DpTrain::kAttempts && rep.swing == 3 &&
		                  rep.tries[0] == r && rep.tries[DpTrain::kAttempts - 1] == r &&
		                  rounds == 2 * DpTrain::kAttempts && offs == DpTrain::kAttempts - 1u,
		                  "dptrain: no clock recovery: %s, %u attempts, %zu status reads, %zu transmitter-offs",
		                  DpTrain::resultName(r), rep.attempts, rounds, offs);
	}
	// A sink that stops answering: no second attempt.
	{
		TrainRig rig('a', 0, 0, 9);
		DpTrain::Sink sink {};
		DpTrain::parseCaps(rig.dpcd, 16, sink);
		DpTrain::Report rep {};
		const DpTrain::Result r = DpTrain::bringUp(rig.io(), sink, hbr2x4, &rep);
		failures += check(r == DpTrain::Result::Io && rep.attempts == 1, "dptrain: AUX failure: %s after %u attempt(s)",
		                  DpTrain::resultName(r), rep.attempts);
	}
	// A link the sink does not have, and the capability field of something that is no sink.
	{
		TrainRig rig('a', 0, 0);
		DpTrain::Sink sink {}, bad {};
		DpTrain::parseCaps(rig.dpcd, 16, sink);
		sink.maxRate = DpTrain::kHbr;
		const uint8_t zeros[16] {};
		failures += check(DpTrain::bringUp(rig.io(), sink, hbr2x4) == DpTrain::Result::BadLink && rig.ev.empty() &&
		                  DpTrain::bringUp(rig.io(), sink, DpTrain::Link { 3, DpTrain::kHbr }) == DpTrain::Result::BadLink &&
		                  !DpTrain::parseCaps(zeros, 16, bad) && !DpTrain::parseCaps(rig.dpcd, 3, bad),
		                  "dptrain: a link beyond the sink, or no sink, was accepted");
	}
	// A DP 1.4 sink's DSC decoder (DPCD 0x060..0x06F), decoded as Linux's dc_dsc_parse_dsc_dpcd does: a typical 4K monitor's
	// (DSC 1.1, 12 KiB rate buffer, 1/2/4 slices, 11-bit line buffer, RGB at 8 and 10 bpc, 340 MPixels/s, slices up to
	// 5120 wide, 1/16 bpp steps), the DP 2.1a throughput delta, a sink without DSC and the values Linux refuses.
	{
		const uint8_t dsc[16] = { 0x01, 0x11, 0x00, 0x0b, 0x0b, 0x02, 0x01, 0x00, 0x00, 0x01, 0x06, 0x11, 0x10, 0x00, 0x00, 0x00 };
		DpTrain::DscCaps c {};
		failures += check(DpTrain::parseDscCaps(dsc, c) && c.version == 0x11 && c.rcBufferBytes == 12288 && c.sliceCaps1 == 0x0b &&
		                  c.lineBufferBits == 11 && c.blockPrediction && c.colorFormats == 1 && c.colorDepths == 6 &&
		                  c.throughputMode0 == 340 && c.throughputMode1 == 340 && c.maxSliceWidth == 5120 && c.bppIncrementDiv == 16,
		                  "dsc caps: a typical DP 1.4 DSC sink decoded wrong");
		uint8_t d2[16];
		memcpy(d2, dsc, 16);
		d2[0x2] = 0x03 | (5 << 3);   // 64 KiB blocks, a mode 0 delta of 5 x 2 MPixels/s
		d2[0xb] = 0xf8;              // mode 0: 700, mode 1: 170
		d2[0xf] = 0x04;              // whole bits per pixel
		failures += check(DpTrain::parseDscCaps(d2, c) && c.rcBufferBytes == 12u * 65536 && c.throughputMode0 == 710 &&
		                  c.throughputMode1 == 170 && c.bppIncrementDiv == 1, "dsc caps: block size, throughput delta or step wrong");
		uint8_t none[16] {}, badDepth[16], badInc[16];
		memcpy(badDepth, dsc, 16), badDepth[0x5] = 9;
		memcpy(badInc, dsc, 16), badInc[0xf] = 5;
		failures += check(!DpTrain::parseDscCaps(none, c) && !DpTrain::parseDscCaps(badDepth, c) && !DpTrain::parseDscCaps(badInc, c),
		                  "dsc caps: no decoder, a line buffer depth of 9 or a bpp increment of 5 was accepted");
	}
	// The link for a stream: the smallest that carries it, lanes before rate.
	// The firmware trains this card's 4K monitor at four HBR2 lanes for
	// 3840x2160@60 at 10 bpc, which is what this gives.
	{
		const DpTrain::Sink sink { 0x14, DpTrain::kHbr3, 4, true, true };
		DpTrain::Link l {};
		failures += check(DpTrain::pickLink(sink, 533250, 30, l) && l.lanes == 4 && l.rate == DpTrain::kHbr2,
		                  "dptrain: link for 4K60 at 10 bpc: %u lanes, rate 0x%02x", l.lanes, l.rate);
		failures += check(DpTrain::pickLink(sink, 148500, 24, l) && l.lanes == 4 && l.rate == DpTrain::kRbr,
		                  "dptrain: link for 1080p60 at 8 bpc: %u lanes, rate 0x%02x", l.lanes, l.rate);
		static const uint8_t up4[3] = { 0x77, 0x77, 0x01 }, lane3[3] = { 0x77, 0x37, 0x01 }, skew[3] = { 0x77, 0x77, 0x80 },
		                     up2[3] = { 0x77, 0x00, 0x81 };
		failures += check(DpTrain::linkUp(up4, 4) && !DpTrain::linkUp(lane3, 4) && !DpTrain::linkUp(skew, 4) &&
		                  DpTrain::linkUp(up2, 2) && !DpTrain::linkUp(up2, 4) && !DpTrain::linkUp(up4, 0),
		                  "dptrain: link status read wrong");
		failures += check(DpTrain::pickLink(sink, 25175, 24, l) && l.lanes == 1 && l.rate == DpTrain::kRbr &&
		                  !DpTrain::pickLink(sink, 1066500, 30, l), "dptrain: smallest and too-large links");
	}
	// DP 2.1 128b/132b UHBR bandwidth, rate helpers, DPCD 0x2215..0x2216 & LTTPR 0xF0000..0xF0007 parsing.
	{
		failures += check(DpTrain::isUhbr(DpTrain::kUhbr10) && DpTrain::isUhbr(DpTrain::kUhbr13_5) &&
		                  DpTrain::isUhbr(DpTrain::kUhbr20) && !DpTrain::isUhbr(DpTrain::kHbr3) &&
		                  !DpTrain::isUhbr(0), "dptrain: isUhbr");
		failures += check(DpTrain::linkRateMbps(DpTrain::kRbr) == 1620 &&
		                  DpTrain::linkRateMbps(DpTrain::kHbr) == 2700 &&
		                  DpTrain::linkRateMbps(DpTrain::kHbr2) == 5400 &&
		                  DpTrain::linkRateMbps(DpTrain::kHbr3) == 8100 &&
		                  DpTrain::linkRateMbps(DpTrain::kUhbr10) == 10000 &&
		                  DpTrain::linkRateMbps(DpTrain::kUhbr13_5) == 13500 &&
		                  DpTrain::linkRateMbps(DpTrain::kUhbr20) == 20000 &&
		                  DpTrain::linkRateMbps(0) == 0, "dptrain: linkRateMbps");
		failures += check(DpTrain::bandwidthKbps(DpTrain::Link { 4, DpTrain::kHbr2 }) == 17280000u &&
		                  DpTrain::bandwidthKbps(DpTrain::Link { 4, DpTrain::kUhbr10 }) == 38564000u &&
		                  DpTrain::bandwidthKbps(DpTrain::Link { 4, DpTrain::kUhbr13_5 }) == 52061400u &&
		                  DpTrain::bandwidthKbps(DpTrain::Link { 4, DpTrain::kUhbr20 }) == 77128000u &&
		                  DpTrain::bandwidthKbps(DpTrain::Link { 1, DpTrain::kUhbr13_5 }) == 13015350u,
		                  "dptrain: UHBR bandwidthKbps");
		DpTrain::Sink s {};
		DpTrain::parseUhbrCaps(0x02, 0x05, 0x81, s);
		failures += check(s.coding128b132b && s.uhbrRates == 0x05 && s.uhbrAuxRdInterval == 0x81,
		                  "dptrain: parseUhbrCaps enabled");
		DpTrain::parseUhbrCaps(0x01, 0x07, 0x02, s);
		failures += check(!s.coding128b132b && s.uhbrRates == 0 && s.uhbrAuxRdInterval == 0,
		                  "dptrain: parseUhbrCaps 8b/10b only");
		DpTrain::parseUhbrCaps(0x03, 0xff, 0x04, s);
		failures += check(s.coding128b132b && s.uhbrRates == 0x07 && s.uhbrAuxRdInterval == 0x04,
		                  "dptrain: parseUhbrCaps masks reserved rate bits");

		static const struct { uint8_t raw; uint8_t count; } lttprCases[] = {
			{ 0x80, 1 }, { 0x40, 2 }, { 0x20, 3 }, { 0x10, 4 },
			{ 0x08, 5 }, { 0x04, 6 }, { 0x02, 7 }, { 0x01, 8 },
			{ 0x00, 0 }, { 0x03, 0 }, { 0xff, 0 },
		};
		for (auto &tc : lttprCases) {
			uint8_t lttpr[8] = { 0x20, 0x1e, tc.raw, 0xaa, 0x04, 0x00, 0x01, 0x07 };
			DpTrain::parseLttprCaps(lttpr, s);
			failures += check(s.lttprRev == 0x20 && s.lttprCount == tc.count && s.lttprUhbrRates == 0x07,
			                  "dptrain: parseLttprCaps raw=0x%02x got count=%u", tc.raw, s.lttprCount);
		}
		DpTrain::parseLttprCaps(nullptr, s);
		failures += check(s.lttprRev == 0 && s.lttprCount == 0 && s.lttprUhbrRates == 0,
		                  "dptrain: parseLttprCaps null");
	}

	printf("\ndptrain: %zu runs, %zu events and %zu register writes as Linux has them %s\n",
	       sizeof(kTrainRuns) / sizeof(kTrainRuns[0]), events, regWrites, failures ? "MISMATCH" : "ok");
	return failures;
}

// One generated table: the one in use (Pipe2::use).
static int testPipe2Table() {
	int failures = 0;
	const Pipe2::Config &c = Pipe2::config();
	// The plan's stream encoder and link encoder registers (DIG0's, by
	// instance), its connector's DDC line and its VBIOS encoder object:
	// UNIPHY, UNIPHY1, UNIPHY2 with two links each.
	const uint32_t kFeCntl = 0x2093 + c.dig * 0x124u, kFeEn = 0x2095 + c.dig * 0x124u;
	const uint32_t kHdmiGc = 0x20a8 + c.dig * 0x124u, kVpgData = 0x2069 + c.dig * 0x124u;
	const uint32_t kBeCntl = 0x20bc + c.link * 0x124u, kBeEn = 0x20bd + c.link * 0x124u;
	const uint32_t kBeFromFe = 1u << (8 + c.dig), kMapper = 0x1f0du + c.dig;
	const uint8_t  kDdcLine = static_cast<uint8_t>(c.hpd - 1);
	const uint16_t kEncoderObj = encoderObjOf(c);
	// The plan's pipe's own registers, from pipe 1's by the blocks' strides
	// (the families below): OTG, HUBP, DSCL, DPG, ODM, MPCC, MPC out mux, DET.
	const uint32_t dp1 = c.pipe - 1u;
	const uint32_t kOtgCtl = 0x1bc3 + dp1 * 0x80, kSurfLo = 0x06e6 + dp1 * 0xdc, kPitch = 0x06e3 + dp1 * 0xdc;
	failures += check(Pipe2::linkOfEncoder(kEncoderObj) == c.link, "pipe2: encoder object 0x%04x is not link %u",
	                  kEncoderObj, c.link);
	enum Who { ThePipe, TheDig, TheLink };
	struct Family { uint8_t seg; uint32_t first, stride; Who who; const char *name; };
	static const Family families[] = {
		{ 2, 0x05e5, 0xdc,  ThePipe, "HUBP" },        { 2, 0x0cc5, 0x16b, ThePipe, "DPP" },
		{ 2, 0x183c, 0x5a,  ThePipe, "OPP" },         { 2, 0x1aca, 0x10,  ThePipe, "ODM" },
		{ 2, 0x1b2a, 0x80,  ThePipe, "OTG" },         { 1, 0x0080, 0x04,  ThePipe, "OTG pixel rate" },
		{ 2, 0x0530, 0x01,  ThePipe, "VTG" },         { 2, 0x2068, 0x124, TheDig,  "DIO" },
		{ 2, 0x1f0d, 0x01,  TheDig,  "stream mapper" }, { 3, 0x0000, 0x15, ThePipe, "MPCC" },
		{ 3, 0x007e, 0x5e,  ThePipe, "MPCC OGAM" },   { 3, 0x0453, 0xb0,  ThePipe, "MPCC MCM" },
		{ 3, 0x02f2, 0x04,  ThePipe, "MPC out mux" }, { 3, 0x030b, 0x0d,  ThePipe, "MPC out CSC" },
		{ 2, 0x0080, 0x02,  ThePipe, "PG domain" },   { 2, 0x04bb, 0x01,  ThePipe, "DET" },
		{ 1, 0x0099, 0x01,  ThePipe, "DPPCLK DTO" },  { 1, 0x0040, 0x01,  TheLink, "PHY PLL resync" },
		{ 3, 0x02d5, 0x02,  ThePipe, "HUBP 3D LUT" },
	};
	struct Shared { uint8_t seg; uint32_t dword, mask, waitMask; const char *name; };
	const Shared shared[] = {
		{ 1, 0x006f, 1u << (5 * c.pipe), 0, "OTG_PIXEL_RATE_DIV" },
		{ 1, 0x0064, 0, 0x00080000, "DENTIST_DISPCLK_CNTL" },
		{ 1, 0x00a8, 1u << (3 * c.pipe), 0, "DPPCLK_CTRL" },
		{ 2, 0x00a0, 0, 1, "DC_IP_REQUEST_CNTL" },             // only required to be open
		{ 2, 0x04fe, 0, 0, "DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A" },
		{ 1, 0x00a0u + c.dig, 0x710, 0, "SYMCLKn_CLOCK_ENABLE, the stream encoder's half" },
		// A DisplayPort stream's pixel-rate DTO: its integer part, clock source and gates
		{ 1, 0x006f, c.dp ? 0xfu << (1 + 5 * c.pipe) : 0, 0, "OTG_PIXEL_RATE_DIV, DPDTOn_INT" },
		{ 1, 0x0068, c.dp ? 0x7u << (3 * c.pipe) : 0, 0, "DTBCLK_P_CNTL" },
		{ 1, 0x0069, c.dp ? 1u << c.pipe : 0, 0, "DCCG_GATE_DISABLE_CNTL5" },
		{ 2, 0x005a, c.dp ? (0x3u << (8 + 2 * c.pipe)) | (0x3u << (20 + 2 * c.pipe)) : 0, 0, "DCCG_GATE_DISABLE_CNTL3" },
		{ 3, 0x030a, 1u << c.pipe, 0, "MPC_OUT_CSC_COEF_FORMAT" },
	};
	// The instance of a family a register is in, or -1; -2 if in no family.
	auto instanceOf = [&](uint8_t seg, uint32_t dw, const Family **fam) -> int {
		for (const Family &f : families)
			if (seg == f.seg && dw >= f.first && dw < f.first + 4 * f.stride) {
				*fam = &f;
				return static_cast<int>((dw - f.first) / f.stride);
			}
		return -2;
	};
	auto own = [&](const Family &f) -> int { return f.who == ThePipe ? c.pipe : f.who == TheDig ? c.dig : c.link; };

	Pipe2::Target t {};
	t.litHubp = 0;
	// Pipe 0 lit again (rdna4-dcninit) has no lit pipe beside it: its VM aperture is left alone
	t.alone = c.pipe == 0;
	t.encoderObjId = kEncoderObj;
	t.surface = 0x8002100000ull;
	t.depth = Pipe2::Depth::Plane;
	t.linkRate = DpTrain::kHbr2;       // DisplayPort: the rate Linux's own run trained at
	static Pipe2::Plan plan, stream;
	const char *why = "";
	if (!Pipe2::build(t, plan, &why))
		return check(false, "pipe2: plan refused: %s", why);

	size_t requires = 0, writes = 0, outside = 0, vmWrites = 0;
	bool wrote = false;
	// Every register step of a plan stays in the pipe's blocks.
	auto stepsInBlocks = [&](const ModeSet::Step *steps, size_t count) {
	for (size_t i = 0; i < count; i++) {
		const ModeSet::Step &s = steps[i];
		if (s.op == ModeSet::Op::Dmub || s.op == ModeSet::Op::Delay || s.op == ModeSet::Op::Scdc ||
		    s.op == ModeSet::Op::WaitFrames || s.op == ModeSet::Op::Aux || s.op == ModeSet::Op::Train)
			continue;
		if (s.op == ModeSet::Op::Require) {
			requires++;
			failures += check(!wrote, "pipe2: step %zu: a requirement after the first write", i);
		} else if (s.op != ModeSet::Op::WaitValue) {
			wrote = true;
			writes++;
		}
		const bool reads = s.op == ModeSet::Op::Require || s.op == ModeSet::Op::WaitValue;
		const Family *fam = nullptr;
		const int inst = instanceOf(s.seg, s.dword, &fam);
		if (inst >= 0) {
			if (inst != own(*fam)) {
				outside++;
				failures += check(false, "pipe2: step %zu (%s) is in %s instance %d, the plan's is %d", i,
				                  s.what, fam->name, inst, own(*fam));
			}
		} else {
			bool known = false;
			uint32_t allowed = 0;
			for (const Shared &x : shared)
				if (x.seg == s.seg && x.dword == s.dword) {
					known = true;
					allowed |= reads ? x.waitMask : x.mask;
				}
			const uint32_t mask = s.op == ModeSet::Op::Write || s.op == ModeSet::Op::Copy ? 0xffffffffu : s.mask;
			if (!known || (mask & ~allowed)) {
				outside++;
				failures += check(false, "pipe2: step %zu (%s) touches %u:0x%04x mask 0x%08x: not the pipe's "
				                  "and not an allowed shared bit", i, s.what, s.seg, s.dword, mask);
			}
		}
		if (s.seg == 2 && (s.dword == 0x062c + 0xdcu * c.pipe || s.dword == 0x062d + 0xdcu * c.pipe ||
		                   s.dword == 0x063a + 0xdcu * c.pipe))   // HUBPREQn_DCN_VM_SYSTEM_APERTURE_*, _MX_L1_TLB_CNTL
			vmWrites++;
		if (s.op == ModeSet::Op::Copy) {
			const Family *src = nullptr;
			failures += check(instanceOf(s.seg, s.arg, &src) == t.litHubp && src == &families[0] &&
			                  s.arg + (c.pipe - t.litHubp) * 0xdc == s.dword,
			                  "pipe2: step %zu copies from 0x%04x, not the lit HUBP's twin of 0x%04x", i,
			                  s.arg, s.dword);
		}
	}
	};
	auto inBlocks = [&](const Pipe2::Plan &p) { stepsInBlocks(p.steps, p.count); };
	inBlocks(plan);
	const size_t lightWrites = writes;
	failures += check(vmWrites == (t.alone ? 0u : 3u), "pipe2: the plan touches the VM aperture %zu times, expected %u",
	                  vmWrites, t.alone ? 0u : 3u);
	failures += check(requires == 5, "pipe2: %zu requirements, expected 5", requires);

	if (!c.dp) {
	// A sink with SCDC is told whether the link is scrambled (above 340 MHz:
	// scrambling and the 1/40 clock ratio, 3), last before the transmitter is
	// enabled; one without is left alone (above).
	const uint32_t scrambled = ModeSet::tmdsKHz(c.timing.pixelClockKHz, c.y420) > ModeSet::kScrambleFromKHz ? 3 : 0;
	Pipe2::Target scdc = t;
	scdc.sinkScdc = true;
	scdc.ddcLine = kDdcLine;
	bool told = false, before = false;
	size_t scdcSteps = 0;
	if (Pipe2::build(scdc, stream, &why))
		for (size_t i = 0; i < stream.count; i++) {
			const ModeSet::Step &s = stream.steps[i];
			if (s.op == ModeSet::Op::Scdc) {
				scdcSteps++;
				told = s.value == scrambled && s.arg == kDdcLine && !before;
			}
			before = before || (s.op == ModeSet::Op::Dmub && s.arg == 2);
		}
	failures += check(told && scdcSteps >= 1 && stream.count == plan.count + scdcSteps,
	                  "pipe2: SCDC step for a sink with SCDC: %d, %zu steps", told, stream.count);

	// The three kinds of DMUB command, as amdgpu sends them for OTG1 on the link's PLL, with its UNIPHY encoder object.
	failures += check(plan.ncmds == 4, "pipe2: %zu DMUB commands, expected 4", plan.ncmds);
	if (plan.ncmds == 4) {
		const Dmub::Cmd &pll = plan.cmds[0], &enc = plan.cmds[1], &on = plan.cmds[2], &enc2 = plan.cmds[3];
		// In YCbCr 4:2:0 the link runs at half the pixel clock, the PLL told so (YUV420 in miscinfo).
		const uint32_t khz = ModeSet::tmdsKHz(c.timing.pixelClockKHz, c.y420);
		const uint32_t misc = c.y420 ? uint32_t(Dmub::kPixelClockMiscYuv420) << 24 : 0;
		failures += check(pll[0] == 0x10000280 && pll[1] == khz * 10 &&
		                  pll[2] == (0x00030014u + c.link + ((kEncoderObj & 0xffu) << 8) + misc) &&
		                  (pll[3] & 0xffff) == c.pipe,
		                  "pipe2: set pixel clock %08x %08x %08x %08x", pll[0], pll[1], pll[2], pll[3]);
		failures += check(enc[0] == 0x0c000080 && enc[1] == (0x04030f00u | c.dig) && enc[2] == khz / 10 &&
		                  memcmp(enc, enc2, sizeof(Dmub::Cmd)) == 0,
		                  "pipe2: stream setup %08x %08x %08x", enc[0], enc[1], enc[2]);
		failures += check(on[0] == 0x3c000180 && on[1] == (0x04030100u | c.link) && on[2] == khz / 10 && (on[3] & 0xff) == c.hpd,
		                  "pipe2: transmitter enable %08x %08x %08x %08x", on[0], on[1], on[2], on[3]);
	}
	}

	// What the registers hold afterwards: the plan's timing (VIC 16 or 97), the
	// surface, the blender feeding the pipe's OPP from its DPP, the OTG enabled
	// and the lock released (names are pipe 1's, addresses the plan's pipe's).
	// Blank is end << 16 | start: sync and back porch, total less front porch.
	PlanRegs regs;
	regs.run(plan);
	const Edid::DetailedTiming &pt = c.timing;
	const uint32_t hBlank = uint32_t(pt.hBlank - pt.hSyncOffset) << 16 | (pt.hTotal() - pt.hSyncOffset);
	const uint32_t vBlank = uint32_t(pt.vBlank - pt.vSyncOffset) << 16 | (pt.vTotal() - pt.vSyncOffset);
	const uint32_t size = uint32_t(pt.vActive) << 16 | pt.hActive;
	struct { uint8_t seg; uint32_t dw, mask, want; const char *name; } after[] = {
		{ 2, 0x1baa + dp1 * 0x80, 0xffffffff, pt.hTotal() - 1, "OTG1 h total" }, { 2, 0x1baf + dp1 * 0x80, 0xffffffff, pt.vTotal() - 1, "OTG1 v total" },
		{ 2, 0x1bab + dp1 * 0x80, 0x7fff7fff, hBlank, "OTG1 h blank" },         { 2, 0x1bb8 + dp1 * 0x80, 0x7fff7fff, vBlank, "OTG1 v blank" },
		{ 2, 0x1c05 + dp1 * 0x80, 0x3ff, c.vstartup, "OTG1 vstartup" },       { 2, kOtgCtl, 0x1, 0x1, "OTG1 master enable" },
		{ 2, 0x1c09 + dp1 * 0x80, 0x1, 0x0, "OTG1 update lock released" },    { 2, 0x1adb + dp1 * 0x10, 0xf0000, uint32_t(c.pipe) << 16, "ODM1 source OPP1" },
		{ 2, kSurfLo, 0xffffffff, 0x02100000, "surface low" },    { 2, 0x06e7 + dp1 * 0xdc, 0xffffffff, 0x80, "surface high" },
		{ 2, kPitch, 0xffff, pt.hActive - 1u, "pitch" },         { 2, 0x06c7 + dp1 * 0xdc, 0xffffffff, size, "viewport" },
		// The scaler's output rectangle and the blender's size: 0x0 (a table generated
		// without Linux's scaler library) lights the plane and shows black, as on the
		// card on 2026-10-04.
		{ 2, 0x0e8a + dp1 * 0x16b, 0xffffffff, size, "DSCL1 recout size" }, { 2, 0x0e8b + dp1 * 0x16b, 0xffffffff, size, "DSCL1 MPC size" },
		{ 3, 0x0015 + dp1 * 0x15, 0xf, uint32_t(c.pipe), "MPCC1 top = DPP1" },               { 3, 0x0017 + dp1 * 0x15, 0xf, uint32_t(c.pipe), "MPCC1 OPP id" },
		{ 3, 0x02f6 + dp1 * 0x4, 0xf, uint32_t(c.pipe), "OPP1 out mux = MPCC1" },           { 2, 0x18ae + dp1 * 0x5a, 0x1, 0, "DPG1 off (video)" },
		{ 2, kFeEn, 0x1, 1, "DIG front-end enabled" },           { 2, kBeEn, 0x1, 1, "DIG back-end enabled" },
		{ 2, kMapper, 0x7, c.link, "DIG mapped to its link" },   { 2, kFeCntl, 0x7, c.pipe, "DIG sourced by the OTG" },
		{ 2, 0x04bc + dp1, 0x1f, c.detSegments, "DET1 segments" },
		// HDMI: the PHY's clock / 4. DisplayPort: the pixel-rate DTO, in Hz against the 720 MHz reference
		// (how the firmware programs the boot display's), with no integer part.
		// OTGn_TMDS_PIXEL_RATE_DIV: Linux leaves it alone in 4:2:0
		{ 1, 0x006f, c.dp ? 0xfu << (1 + 5 * c.pipe) : 1u << (5 * c.pipe), c.dp || c.y420 ? 0 : 1u << (5 * c.pipe), "OTG1 pixel rate divider" },
		{ 1, 0x0085 + dp1 * 4, c.dp ? 0xffffffffu : 0, c.dp ? pt.pixelClockKHz * 1000 : 0, "DP_DTO1 phase" },
		{ 1, 0x0086 + dp1 * 4, c.dp ? 0xffffffffu : 0, c.dp ? 720000000u : 0, "DP_DTO1 modulo" },
	};
	for (const auto &e : after)
		failures += check((regs.get(e.seg, e.dw) & e.mask) == e.want, "pipe2: %s: %u:0x%04x = 0x%08x, want 0x%08x "
		                  "under 0x%08x", e.name, e.seg, e.dw, regs.get(e.seg, e.dw), e.want, e.mask);

	// Lit, every register that changes with the mode holds what Linux leaves
	// in it for the plan's mode (on DisplayPort the MSA is worked out, not copied).
	{
		static ModeSet::Step litWant[Pipe2::kMaxModeSteps];
		const size_t n = Pipe2::modeSteps(c.timing, litWant, Pipe2::kMaxModeSteps, Pipe2::ModeRegs::All);
		failures += check(n > 0, "pipe2: no mode table row for the plan's mode");
		for (size_t i = 0; i < n; i++)
			failures += check((regs.get(litWant[i].seg, litWant[i].dword) & litWant[i].mask) == litWant[i].value,
			                  "pipe2: lit, %s = 0x%08x, the mode table has 0x%08x", litWant[i].what,
			                  regs.get(litWant[i].seg, litWant[i].dword), litWant[i].value);
	}

	// The switch itself is the boot display's mode-set engine pointed at this
	// pipe, with the registers of the mode table added inside its update lock.
	// For every mode Linux was asked about: the plan stays in the pipe's
	// blocks, and afterwards every register that changes with the mode holds
	// what Linux leaves in it when it lights the pipe in that mode. That also
	// holds the engine's own timing arithmetic against Linux, mode by mode.
	static ModeSet::Plan ms;
	static ModeSet::Step extra[Pipe2::kMaxModeSteps], want[Pipe2::kMaxModeSteps];
	ModeSet::Target mt {};
	mt.otg = mt.opp = mt.hubp = c.pipe;
	mt.dig = c.dig;
	mt.link = c.link;
	mt.hpd = c.hpd;
	mt.encoderObjId = kEncoderObj;
	mt.connectorObjId = 0x330c;
	mt.extra = extra;
	// A sink a pipe is lit at 3840x2160 for has SCDC.
	mt.sinkScdc = Pipe2::isUhd(c) && !c.dp;
	mt.y420 = c.y420;
	mt.ddcLine = kDdcLine;
	size_t nmodes = 0;
	const Edid::DetailedTiming *known = Pipe2::knownModes(nmodes);
	// From `from` (the registers in `r`) to `to`; the number of registers that do not end as Linux has them.
	auto switchTo = [&](PlanRegs &r, const Edid::DetailedTiming &from, const Edid::DetailedTiming &to) -> size_t {
		mt.from = from;
		mt.to = to;
		if (c.dp) {
			// As the device does: the DTO the pipe runs on, scaled; the first Mvid of the link.
			const ModeSet::DpDto now { (r.get(1, 0x006f) >> (1 + 5 * c.pipe)) & 0xf, r.get(1, 0x0081 + 4 * c.pipe),
			                           r.get(1, 0x0082 + 4 * c.pipe) };
			mt.dp = true;
			mt.dpMaxKHz = DpTrain::bandwidthKbps(DpTrain::Link { 4, DpTrain::kHbr2 }) / 24;   // as the device, on this link
			mt.vidM = ModeSet::dpVidM(to.pixelClockKHz, DpTrain::symbolClockKHz(DpTrain::kHbr2));
			if (!ModeSet::scaleDpDto(now, from.pixelClockKHz, to.pixelClockKHz, mt.dto))
				return check(false, "pipe2: no DP DTO for %u kHz from %u + %u / %u", to.pixelClockKHz, now.integer,
				             now.phase, now.modulo);
		}
		mt.nextra = Pipe2::modeSteps(to, extra, Pipe2::kMaxModeSteps);
		if (!ModeSet::build(mt, ms, &why))
			return check(false, "pipe2: mode switch to %ux%u at %u kHz refused: %s", to.hActive, to.vActive,
			             to.pixelClockKHz, why);
		stepsInBlocks(ms.steps, ms.count);
		r.run(ms);
		size_t wrong = 0;
		const size_t n = Pipe2::modeSteps(to, want, Pipe2::kMaxModeSteps, Pipe2::ModeRegs::All);
		// The DisplayPort pixel-rate DTO is held as the clock it makes: Linux programs
		// the video rates a hair under their nominal clock (25.175 MHz is one) as an
		// exact 1000/1001 of that, the engine the timing's own clock, within 10 ppm.
		const uint32_t kPhase = 0x0081 + 4u * c.pipe, kModulo = kPhase + 1;
		double linuxPhase = r.get(1, kPhase), linuxModulo = r.get(1, kModulo);
		for (size_t i = 0; i < n; i++) {
			if (c.dp && want[i].seg == 1 && (want[i].dword == kPhase || want[i].dword == kModulo)) {
				(want[i].dword == kPhase ? linuxPhase : linuxModulo) = want[i].value;
				continue;
			}
			wrong += check((r.get(want[i].seg, want[i].dword) & want[i].mask) == want[i].value,
			               "pipe2: after a switch to %ux%u at %u kHz %s = 0x%08x, Linux has 0x%08x under 0x%08x",
			               to.hActive, to.vActive, to.pixelClockKHz, want[i].what, r.get(want[i].seg, want[i].dword),
			               want[i].value, want[i].mask);
		}
		if (c.dp) {
			const double ours = static_cast<double>(r.get(1, kPhase)) / r.get(1, kModulo);
			wrong += check(fabs(ours / (linuxPhase / linuxModulo) - 1) < 1e-5,
			               "pipe2: after a switch to %u kHz the DP DTO is %u / %u, Linux has %.0f / %.0f",
			               to.pixelClockKHz, r.get(1, kPhase), r.get(1, kModulo), linuxPhase, linuxModulo);
		}
		return wrong;
	};
	// The number of registers that do not end as Linux has them, over all modes.
	auto modeSwitches = [&](const PlanRegs &lit) -> size_t {
	size_t modeMismatch = 0;
	const size_t outsideBefore = outside;
	failures += check(nmodes >= 2 && Edid::sameTiming(known[0], c.timing), "pipe2: the mode table has %zu modes",
	                  nmodes);
	PlanRegs chain = lit;                              // one mode after the other: nothing is left over from the last
	for (size_t i = 0; i < nmodes; i++) {
		PlanRegs direct = lit;                         // straight from the lit state
		modeMismatch += switchTo(direct, c.timing, known[i]);
		modeMismatch += switchTo(chain, i ? known[i - 1] : c.timing, known[i]);
		failures += check((direct.get(2, kFeEn) & 1) == 1 && (direct.get(2, kOtgCtl) & 1) == 1 &&
		                  direct.get(2, kSurfLo) == lit.get(2, kSurfLo) && direct.get(2, kPitch) == lit.get(2, kPitch),
		                  "pipe2: after a switch to mode %zu the stream is off or the surface moved", i);
	}
	modeMismatch += switchTo(chain, known[nmodes - 1], c.timing);       // and back to the lit mode
	// A timing Linux was not asked about keeps the lit mode's request timing
	// and gets the engine's rule for the rest.
	Edid::DetailedTiming other = c.timing;
	other.hBlank += 8;
	// One whose syncs alone sit elsewhere is the same mode for the request timing.
	Edid::DetailedTiming moved = known[1];
	moved.hSyncOffset += 8;
	moved.vSyncPositive = !moved.vSyncPositive;
	failures += check(Pipe2::modeKnown(moved) && Pipe2::modeDetSegments(moved) == Pipe2::modeDetSegments(known[1]),
	                  "pipe2: a known mode with its syncs elsewhere is not found");
	const size_t nOther = Pipe2::modeSteps(other, extra, Pipe2::kMaxModeSteps);
	const size_t nKnown = Pipe2::modeSteps(known[1], want, Pipe2::kMaxModeSteps);
	bool otherIsLit = !Pipe2::modeKnown(other) && nOther > 0 && nOther < nKnown &&
	                  Pipe2::modeSteps(other, want, Pipe2::kMaxModeSteps, Pipe2::ModeRegs::All) == 0;
	for (size_t i = 0; i < nOther; i++)
		otherIsLit = otherIsLit && (lit.get(extra[i].seg, extra[i].dword) & extra[i].mask) == extra[i].value;
	failures += check(otherIsLit, "pipe2: a mode outside the table: %zu steps (a known one %zu)", nOther, nKnown);
	failures += check(outside == outsideBefore, "pipe2: a mode switch leaves the pipe's blocks");
	// DML gives the 144 Hz mode more of the DET buffer than the lit one.
	failures += check(Pipe2::modeDetSegments(c.timing) == c.detSegments && Pipe2::modeDetSegments(other) == c.detSegments &&
	                  Pipe2::modeDetSegments(known[1]) == 7, "pipe2: DET segments: lit %u, 1080p144 %u",
	                  Pipe2::modeDetSegments(c.timing), Pipe2::modeDetSegments(known[1]));
	// A console the firmware stretches onto a larger timing (seen on the card
	// 2026-10-06: 1920x1080 on the 4K timing) has the scaler on, working out its
	// own ratio. A switch leaves the scaler as Linux does for a 1:1 plane.
	{
		const uint32_t dscl[3] = { 0x0d08 + c.pipe * 0x16bu, 0x0d0a + c.pipe * 0x16bu, 0x0d19 + c.pipe * 0x16bu };
		PlanRegs stretched = lit;
		for (uint32_t r : dscl)
			stretched.set(2, r, 1);
		mt.scalerOff = true;
		modeMismatch += switchTo(stretched, c.timing, known[1]);
		for (uint32_t r : dscl)
			modeMismatch += check(stretched.get(2, r) == lit.get(2, r), "pipe2: after a switch from a stretched console "
			                      "2:0x%04x = 0x%08x, Linux leaves 0x%08x", r, stretched.get(2, r), lit.get(2, r));
		// Not otherwise: at its native size the firmware runs the scaler 1:1 (DSCL_MODE 1) and
		// the switch leaves it so, as on every card run before 2026-10-06.
		PlanRegs native = lit;
		native.set(2, dscl[0], 1);
		mt.scalerOff = false;
		modeMismatch += switchTo(native, c.timing, known[1]);
		modeMismatch += check(native.get(2, dscl[0]) == 1, "pipe2: a switch changed the scaler mode of a console that "
		                      "was not stretched: 0x%08x", native.get(2, dscl[0]));
	}
	return modeMismatch;
	};

	// DisplayPort: where Linux trains the link the plan has one step, after
	// the source's OUI went to the sink, and no VBIOS-style command. Sleep
	// sends the sink to D3 and turns the transmitter off; wake trains again;
	// afterwards every register lighting set holds the same.
	if (c.dp) {
		static const uint8_t oui[3] = { 0x00, 0x00, 0x1a };
		auto count = [](const Pipe2::Plan &p, ModeSet::Op op) {
			size_t n = 0;
			for (size_t i = 0; i < p.count; i++)
				n += p.steps[i].op == op;
			return n;
		};
		size_t trainAt = 0, auxAt = 0;
		for (size_t i = 0; i < plan.count; i++) {
			if (plan.steps[i].op == ModeSet::Op::Train)
				trainAt = i;
			if (plan.steps[i].op == ModeSet::Op::Aux && plan.steps[i].arg == 0)
				auxAt = i;
		}
		failures += check(count(plan, ModeSet::Op::Train) == 1 && plan.ncmds == 0 && plan.naux == 2 && auxAt < trainAt &&
		                  plan.aux[0].address == 0x300 && plan.aux[0].len == 3 && memcmp(plan.aux[0].data, oui, 3) == 0 &&
		                  plan.aux[1].address == 0x303 && plan.aux[1].len == 9,
		                  "pipe2: DisplayPort lighting: %zu training step(s), %zu DMUB commands, %zu AUX writes",
		                  count(plan, ModeSet::Op::Train), plan.ncmds, plan.naux);
		const PlanRegs lit = regs;
		static Pipe2::Plan dpms;
		Pipe2::Target power {};
		power.connectorObjId = 0x13;
		power.linkRate = DpTrain::kHbr2;
		power.part = Pipe2::Part::Sleep;
		Dmub::Cmd off;
		DpPhy::buildDisable(off, c.link, c.hpd, 0x13);
		const bool slept = Pipe2::build(power, dpms, &why);
		inBlocks(dpms);
		regs.run(dpms);
		const size_t sleepSteps = dpms.count;
		failures += check(slept && dpms.naux == 1 && dpms.aux[0].address == 0x600 && dpms.aux[0].len == 1 &&
		                  dpms.aux[0].data[0] == 0x02 &&
		                  // the transmitter disable only on link 0 (pipe2.cpp 'O': on link 1 it stopped the card)
		                  (c.link != 0 ? dpms.ncmds == 0 : dpms.ncmds == 1 && memcmp(dpms.cmds[0], off, sizeof(off)) == 0) &&
		                  count(dpms, ModeSet::Op::Train) == 0 && (regs.get(2, kFeEn) & 1) == 0 &&
		                  (regs.get(2, kOtgCtl) & 1) == 1 && regs.get(2, kSurfLo) == lit.get(2, kSurfLo),
		                  "pipe2: DisplayPort sleep: %s, %zu AUX writes, %zu DMUB commands, DIG FE %08x",
		                  slept ? "built" : why, dpms.naux, dpms.ncmds, regs.get(2, kFeEn));
		power.part = Pipe2::Part::Wake;
		const bool woke = Pipe2::build(power, dpms, &why);
		inBlocks(dpms);
		regs.run(dpms);
		const size_t wakeSteps = dpms.count;
		failures += check(woke && count(dpms, ModeSet::Op::Train) == 1 && dpms.ncmds == 0 && dpms.naux == 2 &&
		                  dpms.aux[0].address == 0x300, "pipe2: DisplayPort wake: %s, %zu training step(s), %zu AUX "
		                  "writes", woke ? "built" : why, count(dpms, ModeSet::Op::Train), dpms.naux);
		for (const PlanRegs::R &r : lit.regs)
			failures += check(regs.get(r.seg, r.dw) == r.v, "pipe2: after sleep and wake %u:0x%04x = 0x%08x, lit it "
			                  "was 0x%08x", r.seg, r.dw, regs.get(r.seg, r.dw), r.v);
		failures += check(requires == 5, "pipe2: a sleep or wake plan has a requirement");

		// What ties the stream encoder to the trained link (DpPhy::streamSteps,
		// for a retrain outside these tables): each step is one Linux makes
		// in the wake part, after the training step.
		{
			ModeSet::Step tie[DpPhy::kMaxSteps];
			const size_t ntie = DpPhy::streamSteps(c.dig, c.link, tie);
			size_t trained = 0, found = 0;
			for (size_t i = 0; i < dpms.count; i++)
				if (dpms.steps[i].op == ModeSet::Op::Train)
					trained = i;
			for (size_t k = 0; k < ntie; k++) {
				bool there = false;
				for (size_t i = trained; i < dpms.count && !there; i++) {
					const ModeSet::Step &x = dpms.steps[i];
					// Linux clears a field and sets a bit of one register in two updates where streamSteps has one.
					there = x.op == ModeSet::Op::Update && x.seg == tie[k].seg && x.dword == tie[k].dword &&
					        (x.mask & tie[k].mask) == x.mask && (tie[k].value & x.mask) == x.value;
				}
				found += there;
				failures += check(there, "dpphy: stream step %zu (%s, %u:0x%04x mask 0x%x = 0x%x) is not in Linux's wake",
				                  k, tie[k].what, tie[k].seg, tie[k].dword, tie[k].mask, tie[k].value);
			}
			failures += check(ntie == 8 && found == ntie && trained > 0, "dpphy: %zu of %zu stream steps in Linux's wake",
			                  found, ntie);
		}

		// The first Mvid follows the rate the link is trained at: what Linux
		// writes when its link is at that rate (pipegen with PIPEGEN_DP_LINK).
		const uint32_t kVidM = 0x2128 + c.dig * 0x124u;
		auto vidM = [&](const Pipe2::Plan &p) {
			uint32_t v = 0;
			for (size_t i = 0; i < p.count; i++)
				if (p.steps[i].op == ModeSet::Op::Update && p.steps[i].seg == 2 && p.steps[i].dword == kVidM)
					v = p.steps[i].value;
			return v;
		};
		// The 1080p tables, and the 3840x2160 ones (533.25 MHz).
		static const struct { uint32_t khz; uint8_t rate; uint32_t m; } mvid[] = {
			{ 148500, DpTrain::kRbr, 0x7555 }, { 148500, DpTrain::kHbr, 0x4666 },
			{ 148500, DpTrain::kHbr2, 0x2333 }, { 148500, DpTrain::kHbr3, 0x1777 },
			{ 533250, DpTrain::kRbr, 0x1a555 }, { 533250, DpTrain::kHbr, 0xfccc },
			{ 533250, DpTrain::kHbr2, 0x7e66 }, { 533250, DpTrain::kHbr3, 0x5444 } };

		for (const auto &e : mvid) {
			if (e.khz != c.timing.pixelClockKHz)
				continue;


			Pipe2::Target at = t;
			at.linkRate = e.rate;
			failures += check(Pipe2::build(at, stream, &why) && vidM(stream) == e.m,
			                  "pipe2: first Mvid at rate 0x%02x is 0x%x, Linux writes 0x%x", e.rate, vidM(stream), e.m);
		}
		Pipe2::Target norate = t;
		norate.linkRate = 0;
		failures += check(!Pipe2::build(norate, stream, &why), "pipe2: a DisplayPort plan without a link rate accepted");

		// Mode switching: the engine's DisplayPort retime (DTO, MSA, Mvid)
		// pointed at this pipe, held against Linux mode by mode. Then sleep and
		// wake in a mode the pipe was switched to: the MSA and Mvid wake sends
		// are that mode's, on the link it was trained at for it.
		const size_t modeMismatch = modeSwitches(lit);
		failures += static_cast<int>(modeMismatch);
		{
			PlanRegs at = lit;
			size_t wrong = switchTo(at, c.timing, known[1]);
			power.now = known[1];
			power.linkRate = DpTrain::kHbr;
			bool parts = true;
			for (Pipe2::Part part : { Pipe2::Part::Sleep, Pipe2::Part::Wake }) {
				power.part = part;
				parts = parts && Pipe2::build(power, dpms, &why);
				at.run(dpms);
			}
			const size_t n = Pipe2::modeSteps(known[1], want, Pipe2::kMaxModeSteps, Pipe2::ModeRegs::All);
			for (size_t i = 0; i < n; i++)
				wrong += check((at.get(want[i].seg, want[i].dword) & want[i].mask) == want[i].value,
				               "pipe2: after sleep and wake at %u kHz %s = 0x%08x, Linux has 0x%08x", known[1].pixelClockKHz,
				               want[i].what, at.get(want[i].seg, want[i].dword), want[i].value);
			failures += check(parts && wrong == 0 && vidM(dpms) == ModeSet::dpVidM(known[1].pixelClockKHz, 270000),
			                  "pipe2: DisplayPort sleep and wake at %u kHz: %s, %zu mode registers not Linux's, Mvid 0x%x",
			                  known[1].pixelClockKHz, parts ? "built" : why, wrong, vidM(dpms));
			power.now = {};
			power.linkRate = DpTrain::kHbr2;
		}

		// Stream only: stops before the plane, with the link trained.
		t.depth = Pipe2::Depth::Stream;
		t.surface = 0;
		const bool ok = Pipe2::build(t, stream, &why);
		failures += check(ok && stream.count < plan.count && count(stream, ModeSet::Op::Train) == 1,
		                  "pipe2: DisplayPort stream-only plan: %s, %zu steps", ok ? "built" : why, stream.count);
		printf("\npipe2: pipe %u DIG%u link %u HPD%u %ux%u at %u kHz, DisplayPort: %zu steps (%zu register writes, "
		       "%zu requirements), the link trained in one; sleep %zu steps, wake %zu; %zu modes to switch to, %zu "
		       "registers not as Linux has them; %zu outside the pipe %s\n",
		       c.pipe, c.dig, c.link, c.hpd, c.timing.hActive, c.timing.vActive, c.timing.pixelClockKHz, plan.count,
		       lightWrites, requires, sleepSteps, wakeSteps, nmodes, modeMismatch, outside, failures ? "MISMATCH" : "ok");
		return failures;
	}

	// Display sleep, then wake, of the lit pipe: no requirements, nothing
	// outside the pipe's blocks. Sleep takes the stream encoder away and leaves
	// the timing generator and the plane running; wake sends the encoder and
	// transmitter commands of lighting again, and afterwards every register
	// lighting set holds the same again.
	const PlanRegs lit = regs;
	static Pipe2::Plan dpms;
	Pipe2::Target power {};
	power.encoderObjId = t.encoderObjId;
	power.part = Pipe2::Part::Sleep;
	bool slept = Pipe2::build(power, dpms, &why);
	failures += check(slept && dpms.ncmds == 1 && memcmp(dpms.cmds[0], plan.cmds[0], sizeof(Dmub::Cmd)) == 0,
	                  "pipe2: sleep plan: %s, %zu DMUB commands", slept ? "built" : why, dpms.ncmds);
	inBlocks(dpms);
	regs.run(dpms);
	const size_t sleepSteps = dpms.count;
	failures += check((regs.get(2, kFeEn) & 1) == 0 && (regs.get(2, kBeCntl) & kBeFromFe) == 0 &&
	                  (regs.get(2, kHdmiGc) & 1) == 1 && (regs.get(2, kOtgCtl) & 1) == 1 &&
	                  regs.get(2, kSurfLo) == lit.get(2, kSurfLo),
	                  "pipe2: asleep: DIG FE %08x, BE %08x, HDMI_GC %08x, OTG1 %08x", regs.get(2, kFeEn),
	                  regs.get(2, kBeCntl), regs.get(2, kHdmiGc), regs.get(2, kOtgCtl));
	power.part = Pipe2::Part::Wake;
	bool woke = Pipe2::build(power, dpms, &why);
	// HDMI: the PHY PLL first, then lighting's encoder and transmitter commands.
	failures += check(woke && dpms.ncmds == 4 && memcmp(dpms.cmds, plan.cmds, 4 * sizeof(Dmub::Cmd)) == 0,
	                  "pipe2: wake plan: %s, %zu DMUB commands", woke ? "built" : why, dpms.ncmds);
	inBlocks(dpms);
	regs.run(dpms);
	const size_t wakeSteps = dpms.count;
	for (const PlanRegs::R &r : lit.regs)
		failures += check(regs.get(r.seg, r.dw) == r.v, "pipe2: after sleep and wake %u:0x%04x = 0x%08x, lit it "
		                  "was 0x%08x", r.seg, r.dw, regs.get(r.seg, r.dw), r.v);
	failures += check(requires == 5, "pipe2: a sleep or wake plan has a requirement");

	// A mode switch on the lit pipe. The AVI infoframe follows the timing: the
	// words are what Linux sends (tools/gen/pipegen run for each of these modes),
	// for the plan's mode in the lighting plan itself.
	const auto aviWords = [&](const Pipe2::Plan &p, uint32_t *w) {
		size_t n = 0;
		for (size_t i = 0; i < p.count; i++)
			if (p.steps[i].op == ModeSet::Op::Write && p.steps[i].seg == 2 && p.steps[i].dword == kVpgData)
				w[n++ % 9] = p.steps[i].value;     // the last infoframe of the plan
		return n;
	};
	const bool uhd = Pipe2::isUhd(c);
	// In YCbCr 4:2:0 Linux sends Y = 3 and BT.709 instead of the RGB range.
	const uint32_t avi1 = c.y420 ? 0x80a87e53 : uhd ? 0x88281e2b : 0x88281e86;
	struct { Edid::DetailedTiming t; uint32_t w[4]; } avi[] = {
		{ c.timing, { avi1, uhd ? 0x61u : 0x10u, uhd ? 0x8cbu : 0x466u, uhd ? 0x1131u : 0x899u } },
		{ { 108000, 1600, 200, 24, 80, 900, 100, 1, 3, true, true, false },   { 0x88281ea5, 0x00, 0x3e9, 0x709 } },
		{ { 74250, 1280, 370, 110, 40, 720, 30, 5, 5, true, true, false },    { 0x88281e33, 0x04, 0x2ef, 0x673 } },
		{ { 108000, 1280, 408, 48, 112, 1024, 42, 1, 3, true, true, false },  { 0x88081ef3, 0x00, 0x42b, 0x699 } },
		{ { 148500, 1920, 720, 528, 44, 1080, 45, 4, 5, true, true, false },  { 0x88281ebd, 0x1f, 0x466, 0xa51 } },
		{ { 333070, 1920, 136, 24, 32, 1080, 45, 3, 5, true, false, false },  { 0x88281e26, 0x00, 0x466, 0x809 } },
		{ { 25175, 640, 160, 16, 96, 480, 45, 10, 2, false, false, false },   { 0x88181e7c, 0x01, 0x20e, 0x321 } },
	};
	uint32_t w[9] {};
	failures += check(aviWords(plan, w) == 18 && w[0] == 0x000d0282 && memcmp(w + 1, avi[0].w, sizeof(avi[0].w)) == 0,
	                  "pipe2: the lighting plan's AVI infoframe is %08x %08x %08x %08x %08x", w[0], w[1], w[2], w[3], w[4]);
	for (const auto &a : avi) {
		// A pipe in 4:2:0 runs only formats the sink takes so: the plan's.
		if (c.y420 && &a != &avi[0])
			continue;

		power.part = Pipe2::Part::Avi;
		power.now = a.t;
		const bool built = Pipe2::build(power, dpms, &why);
		const size_t before = outside;
		inBlocks(dpms);
		failures += check(built && dpms.count == 13 && dpms.ncmds == 0 && outside == before && aviWords(dpms, w) == 9 &&
		                  w[0] == 0x000d0282 && memcmp(w + 1, a.w, sizeof(a.w)) == 0 && w[5] == 0,
		                  "pipe2: AVI infoframe for %ux%u at %u kHz: %08x %08x %08x %08x, Linux sends %08x %08x %08x %08x",
		                  a.t.hActive, a.t.vActive, a.t.pixelClockKHz, w[1], w[2], w[3], w[4], a.w[0], a.w[1], a.w[2], a.w[3]);
	}
	// Sleep and wake after a switch carry the running pixel clock, not the
	// plan's; on the plan's side of 340 MHz only (the scrambler is the plan's).
	power.now = avi[1].t;
	power.part = Pipe2::Part::Sleep;
	if (uhd && !c.y420) {
		failures += check(!Pipe2::build(power, dpms, &why),
		                  "pipe2: a 3840x2160 plan builds sleep for 108 MHz, below the scrambling threshold");
	} else if (c.y420) {
		failures += check(Pipe2::build(power, dpms, &why) && dpms.ncmds == 1 && dpms.cmds[0][1] == 540000,
		                  "pipe2: a 4:2:0 plan sleeps at 108 MHz with the PLL at 54 MHz: %u x 100 Hz", dpms.cmds[0][1]);
	} else {
		failures += check(Pipe2::build(power, dpms, &why) && dpms.ncmds == 1 && dpms.cmds[0][1] == 1080000,
		                  "pipe2: sleep at 108 MHz sets the pixel clock to %u x 100 Hz", dpms.cmds[0][1]);
		power.part = Pipe2::Part::Wake;
		failures += check(Pipe2::build(power, dpms, &why) && dpms.ncmds == 4 && dpms.cmds[0][1] == 1080000 &&
		                  dpms.cmds[1][2] == 10800 && dpms.cmds[2][2] == 10800,
		                  "pipe2: wake at 108 MHz: pixel clock %u x 100 Hz, encoder %u, transmitter %u x 10 kHz",
		                  dpms.cmds[0][1], dpms.cmds[1][2], dpms.cmds[2][2]);
	}
	const size_t modeMismatch = modeSwitches(lit);
	failures += static_cast<int>(modeMismatch);

	// The boot display's own sleep (ModeSet::buildSleep) is that sleep part
	// shortened: on this pipe it sends the same SET_PIXEL_CLOCK and leaves every
	// register it touches as Linux's does, and the mode set to the running
	// timing brings the stream back.
	{
		static ModeSet::Plan sl;
		static Pipe2::Plan linuxSleep;
		ModeSet::Target st = mt;
		st.extra = nullptr;
		st.nextra = 0;
		st.from = st.to = c.timing;
		power.part = Pipe2::Part::Sleep;
		power.now = c.timing;
		PlanRegs ours = lit, theirs = lit;
		const size_t before = outside;
		const bool ok = ModeSet::buildSleep(st, sl, &why) && Pipe2::build(power, linuxSleep, &why);
		stepsInBlocks(sl.steps, sl.count);
		ours.run(sl);
		theirs.run(linuxSleep);
		size_t differ = 0;
		for (size_t i = 0; ok && i < sl.count; i++)
			if (sl.steps[i].op == ModeSet::Op::Write || sl.steps[i].op == ModeSet::Op::Update)
				differ += ours.get(sl.steps[i].seg, sl.steps[i].dword) != theirs.get(sl.steps[i].seg, sl.steps[i].dword);
		failures += check(ok && sl.ncmds == 1 && linuxSleep.ncmds == 1 &&
		                  memcmp(sl.cmds[0], linuxSleep.cmds[0], sizeof(Dmub::Cmd)) == 0 && differ == 0 &&
		                  outside == before && (ours.get(2, kFeEn) & 1) == 0 && (ours.get(2, kOtgCtl) & 1) == 1,
		                  "modeset: HDMI sleep: %s, %zu registers not as Linux's sleep leaves them", ok ? "built" : why,
		                  differ);
		const bool back = ModeSet::build(st, ms, &why);
		ours.run(ms);
		failures += check(back && (ours.get(2, kFeEn) & 1) == 1 && (ours.get(2, kBeCntl) & kBeFromFe) == kBeFromFe &&
		                  (ours.get(2, kHdmiGc) & 1) == 0 && (ours.get(2, kOtgCtl) & 1) == 1,
		                  "modeset: HDMI wake by mode set: FE %08x BE %08x GC %08x", ours.get(2, kFeEn),
		                  ours.get(2, kBeCntl), ours.get(2, kHdmiGc));
		Edid::DetailedTiming none = c.timing;
		none.pixelClockKHz = 0;
		st.to = none;
		failures += check(!ModeSet::buildSleep(st, sl, &why), "modeset: HDMI sleep without a pixel clock accepted");
	}

	// Stream only: stops before the plane, shows the pattern colour, and never
	// reaches the HUBP.
	t.depth = Pipe2::Depth::Stream;
	t.surface = 0;
	bool ok = Pipe2::build(t, stream, &why);
	failures += check(ok && stream.count < plan.count && stream.ncmds == 4, "pipe2: stream-only plan: %s, %zu steps",
	                  ok ? "built" : why, stream.count);
	bool hubp = false, colour = false;
	for (size_t i = 0; ok && i < stream.count; i++) {
		const ModeSet::Step &s = stream.steps[i];
		const Family *fam = nullptr;
		if (s.op != ModeSet::Op::Dmub && s.op != ModeSet::Op::Delay && instanceOf(s.seg, s.dword, &fam) >= 0 &&
		    fam == &families[0])
			hubp = true;
		if (s.op == ModeSet::Op::Write && s.dword == 0x18b2 + dp1 * 0x5a)   // DPGn_DPG_COLOUR_G_Y
			colour = s.value == ((static_cast<uint32_t>(Pipe2::kPatternColour[1]) << 16) | Pipe2::kPatternColour[1]);
	}
	failures += check(!hubp && colour, "pipe2: stream-only plan: HUBP touched %d, pattern colour %d", hubp, colour);

	// Refusals: the lit pipe on the plan's HUBP, no surface for a plane.
	Pipe2::Target bad = t;
	bad.litHubp = c.pipe;
	failures += check(!Pipe2::build(bad, stream, &why), "pipe2: lit pipe on the plan's HUBP accepted");
	bad = t;
	bad.depth = Pipe2::Depth::Plane;
	failures += check(!Pipe2::build(bad, stream, &why), "pipe2: plane without a surface accepted");

	printf("\npipe2: pipe %u DIG%u link %u HPD%u %ux%u at %u kHz: %zu steps (%zu register writes, %zu "
	       "requirements), %zu DMUB commands; sleep %zu steps, wake %zu; %zu modes to switch to, %zu registers "
	       "not as Linux has them; %zu outside the pipe %s\n", c.pipe, c.dig, c.link, c.hpd, c.timing.hActive,
	       c.timing.vActive, c.timing.pixelClockKHz, plan.count, lightWrites, requires, plan.ncmds, sleepSteps,
	       wakeSteps, nmodes, modeMismatch, outside, failures ? "MISMATCH" : "ok");
	return failures;
}

// The second display moved to another connector while its pipe runs (hot-plug:
// unplugged from one HDMI port, plugged into the other). The pipe was lit by
// table `from`; the old link went down with its sleep part. Then, with table
// `to` in use: the mode-set engine to the running timing on the new
// connector's encoder and link (the pipe's clock from that PHY's PLL), and
// that table's sleep, wake and infoframe parts. Afterwards every register
// that lighting on `to` sets holds what lighting there would have left.
static int testPipe2Move(uint8_t from, uint8_t to) {
	int failures = 0;
	static Pipe2::Plan plan, lightTo;
	static ModeSet::Plan ms;
	static ModeSet::Step extra[Pipe2::kMaxModeSteps];
	const char *why = "";
	auto target = [&](Pipe2::Part part) {
		Pipe2::Target t {};
		t.litHubp = 0;
		t.encoderObjId = encoderObjOf(Pipe2::config());
		t.surface = 0x8002100000ull;
		t.depth = Pipe2::Depth::Plane;
		t.part = part;
		return t;
	};
	PlanRegs moved, lit;
	bool ok = Pipe2::use(from) && Pipe2::build(target(Pipe2::Part::Light), plan, &why);
	moved.run(plan);
	ok = ok && Pipe2::build(target(Pipe2::Part::Sleep), plan, &why);
	moved.run(plan);

	ok = ok && Pipe2::use(to);
	const Pipe2::Config &c = Pipe2::config();
	ModeSet::Target mt {};
	mt.otg = mt.opp = mt.hubp = c.pipe;
	mt.dig = c.dig;
	mt.link = c.link;
	mt.hpd = c.hpd;
	mt.encoderObjId = encoderObjOf(c);
	mt.connectorObjId = 0x330c;
	mt.from = mt.to = c.timing;
	mt.extra = extra;
	mt.nextra = Pipe2::modeSteps(c.timing, extra, Pipe2::kMaxModeSteps);
	ok = ok && ModeSet::build(mt, ms, &why);
	moved.run(ms);
	for (Pipe2::Part part : { Pipe2::Part::Sleep, Pipe2::Part::Wake, Pipe2::Part::Avi }) {
		ok = ok && Pipe2::build(target(part), plan, &why);
		moved.run(plan);
	}
	ok = ok && Pipe2::build(target(Pipe2::Part::Light), lightTo, &why);
	lit.run(lightTo);
	failures += check(ok, "pipe2: move HPD%u -> HPD%u: a plan was refused: %s", from, to, why);

	size_t differ = 0;
	for (const PlanRegs::R &r : lit.regs) {
		// OTG_V_TOTAL_MIN and _MAX: the engine sets them to the frame length on every
		// mode switch, lighting leaves 0; without variable refresh they are not used.
		const bool vTotalRange = r.seg == 2 && (r.dw == 0x1b30 + c.pipe * 0x80u || r.dw == 0x1b31 + c.pipe * 0x80u);
		if (moved.get(r.seg, r.dw) == r.v || vTotalRange)
			continue;
		const char *what = "?";
		for (size_t i = 0; i < lightTo.count; i++)
			if (lightTo.steps[i].seg == r.seg && lightTo.steps[i].dword == r.dw)
				what = lightTo.steps[i].what;
		differ++;
		failures += check(false, "pipe2: moved HPD%u -> HPD%u: %u:0x%04x = 0x%08x, lit there it is 0x%08x (%s)", from, to,
		                  r.seg, r.dw, moved.get(r.seg, r.dw), r.v, what);
	}
	printf("pipe2: moved from HPD%u to HPD%u: %zu of %zu registers differ from lighting there %s\n", from, to, differ,
	       lit.regs.size(), failures ? "MISMATCH" : "ok");
	return failures;
}

// The kernel half of the Vulkan interface (src/n48n.cpp) and its page table (src/vmtree.cpp), over
// ordinary memory: what each call accepts and refuses, and what a mapping leaves in the table, read
// back with the walk the runtime's own tests use.
static int testN48N() {
	int failures = 0;
	HostBackend host;
	static N48N::Client c;
	failures += check(c.open(host.backend(), 8, 1, (12u << 16) | 1) && host.tablePages == 1, "n48n: open");
	uint64_t out[4] {};
	uint32_t n = 4;
	auto call = [&](uint32_t sel, const uint64_t *in, uint32_t nIn, const void *sin, size_t sinSize, uint32_t nOut,
	                void *sout, size_t soutSize) {
		n = nOut;
		size_t size = soutSize;
		return c.call(sel, in, nIn, sin, sinSize, nOut ? out : nullptr, nOut ? &n : nullptr, sout, soutSize ? &size : nullptr);
	};
	n48n_info info {};
	const uint64_t hello[2] = { N48N_ABI_VERSION, N48N_HELLO_F_MINOR }, old[2] = { 2, 0 };
	failures += check(call(N48N_SEL_QUERYINFO, nullptr, 0, nullptr, 0, 0, &info, sizeof(info)) == N48N::kNotReady,
	                  "n48n: a call before Hello accepted");
	failures += check(call(N48N_SEL_HELLO, hello, 2, nullptr, 0, 3, nullptr, 0) == N48N::kBadArgument &&
	                  call(N48N_SEL_HELLO, old, 2, nullptr, 0, 4, nullptr, 0) == N48N::kUnsupported,
	                  "n48n: Hello with the wrong shape or version accepted");
	failures += check(call(N48N_SEL_HELLO, hello, 2, nullptr, 0, 4, nullptr, 0) == N48N::kSuccess &&
	                  out[0] == (N48N_ABI_VERSION | (static_cast<uint64_t>(N48N_ABI_MINOR) << 16)) && out[3] == 8,
	                  "n48n: Hello -> %llx, vmid %llu", (unsigned long long)out[0], (unsigned long long)out[3]);
	failures += check(call(N48N_SEL_QUERYINFO, nullptr, 0, nullptr, 0, 0, &info, sizeof(info)) == N48N::kSuccess &&
	                  info.vmid == 8 && info.vram_vis_total == HostBackend::kVisible && info.gb_addr_config == 0x08200545 &&
	                  info.va_low_first == 0x10000 && info.va_high_last == ~0ull && info.max_bos == N48N_MAX_BOS &&
	                  info.reserved[2] == N48N_ABI_MINOR, "n48n: QueryInfo");
	uint32_t regs[4] {};
	const uint64_t reg[3] = { 0x263e, 1, 0xffffffff }, other[3] = { 0x1000, 1, 0xffffffff };
	const uint64_t wrap[3] = { ~0ull, 2, 0xffffffff }, past[3] = { 0x2641, 2, 0xffffffff };
	failures += check(call(N48N_SEL_READREGS, reg, 3, nullptr, 0, 0, regs, 4) == N48N::kSuccess && regs[0] == 0x08200545 &&
	                  call(N48N_SEL_READREGS, other, 3, nullptr, 0, 0, regs, 4) == N48N::kBadArgument &&
	                  call(N48N_SEL_READREGS, wrap, 3, nullptr, 0, 0, regs, 8) == N48N::kBadArgument &&
	                  call(N48N_SEL_READREGS, past, 3, nullptr, 0, 0, regs, 8) == N48N::kBadArgument,
	                  "n48n: ReadRegs reads GB_ADDR_CONFIG and nothing else");

	// Buffers: VRAM the CPU can reach, then the pool it cannot once that is full, system memory within its caps.
	auto create = [&](uint64_t bytes, uint64_t align, uint64_t domains, uint64_t flags) {
		const n48n_gem_create_in in { bytes, align, domains, flags };
		return call(N48N_SEL_BOCREATE, nullptr, 0, &in, sizeof(in), 4, nullptr, 0);
	};
	failures += check(create(0x2345, 0, N48N_GEM_DOMAIN_VRAM, 0) == N48N::kSuccess && out[0] == 1 && out[1] == 0x3000 &&
	                  out[2] == N48N_GEM_DOMAIN_VRAM && out[3] == (N48N_PLACED_CPU_MAPPABLE | N48N_PLACED_ZEROED),
	                  "n48n: a VRAM buffer: handle %llu, %llu bytes, bits %llx", (unsigned long long)out[0],
	                  (unsigned long long)out[1], (unsigned long long)out[3]);
	const uint32_t vram = 1;
	failures += check(create(0x4000, 0, N48N_GEM_DOMAIN_GTT, N48N_GEM_UNCACHED) == N48N::kSuccess && out[0] == 2 &&
	                  out[2] == N48N_GEM_DOMAIN_GTT && out[3] == N48N_PLACED_ZEROED, "n48n: a system-memory buffer");
	const uint32_t sys = 2;
	// One the CPU must reach goes to system memory instead, as amdgpu retries VRAM in GTT (and is let go again here).
	const uint64_t freeSpill[1] = { 3 };
	failures += check(create(HostBackend::kVisible, 0, N48N_GEM_DOMAIN_VRAM, 0) == N48N::kSuccess && out[0] == 3 &&
	                  out[2] == N48N_GEM_DOMAIN_GTT && call(N48N_SEL_BOFREE, freeSpill, 1, nullptr, 0, 0, nullptr, 0) == N48N::kSuccess &&
	                  create(N48N::kSystemMaxBuffer + 4096, 0, N48N_GEM_DOMAIN_VRAM, 0) == N48N::kNoMemory,
	                  "n48n: a VRAM buffer the CPU must reach and the visible pool cannot hold goes to system memory, within its caps");
	failures += check(create(HostBackend::kVisible, 0, N48N_GEM_DOMAIN_VRAM, N48N_GEM_NO_CPU_ACCESS) == N48N::kSuccess &&
	                  out[3] == N48N_PLACED_HI_POOL && !c.buffer(3)->memory.cpuVisible,
	                  "n48n: a buffer too large for the visible pool goes to the other only if the CPU need not reach it");
	failures += check(create(0, 0, N48N_GEM_DOMAIN_VRAM, 0) == N48N::kBadArgument &&
	                  create(4096, 3000, N48N_GEM_DOMAIN_VRAM, 0) == N48N::kBadArgument &&
	                  create(4096, 0, N48N_GEM_DOMAIN_CPU, 0) == N48N::kUnsupported &&
	                  create(4096, 0, N48N_GEM_DOMAIN_VRAM, N48N_GEM_ENCRYPTED) == N48N::kUnsupported &&
	                  create(N48N::kSystemMaxBuffer + 4096, 0, N48N_GEM_DOMAIN_GTT, 0) == N48N::kNoMemory,
	                  "n48n: a malformed or unsupported buffer request accepted");

	// Mappings, where the caller says: read back through the table.
	auto mapping = [&](uint32_t op, uint32_t handle, uint64_t va, uint64_t offset, uint64_t bytes, uint32_t flags) {
		n48n_gem_va v {};
		v.handle = handle; v.operation = op; v.flags = flags; v.va_address = va; v.offset_in_bo = offset; v.map_size = bytes;
		return call(N48N_SEL_GEMVA, nullptr, 0, &v, sizeof(v), 0, nullptr, 0);
	};
	auto readEntry = [](void *ctx, uint64_t address, uint64_t &entry) {
		auto *h = static_cast<HostBackend *>(ctx);
		const uint64_t page = address & ~4095ull;
		if (!h->memory.count(page))
			return false;
		entry = static_cast<uint64_t *>(h->memory[page])[(address & 4095) / 8];
		return true;
	};
	auto walk = [&](uint64_t va, uint64_t &physical, uint64_t &flags) {
		return GpuVm::walk(c.root(), va, readEntry, &host, physical, flags);
	};
	const uint32_t rw = N48N_VM_PAGE_READABLE | N48N_VM_PAGE_WRITEABLE, rx = N48N_VM_PAGE_READABLE | N48N_VM_PAGE_EXECUTABLE;
	const uint64_t low = 0x7fff00000000ull - 0x1000, high = 0xffff800000200000ull, flushesBefore = host.flushes;
	uint64_t phys = 0, flags = 0;
	failures += check(mapping(N48N_VA_OP_MAP, vram, low, 0x1000, 0x2000, rw) == N48N::kSuccess && host.flushes == flushesBefore + 1 &&
	                  walk(low + 0x1004, phys, flags) && phys == c.buffer(vram)->memory.physical + 0x2004 &&
	                  (flags & ~GpuVm::kPhysicalMask) == (GpuVm::kValid | GpuVm::kReadable | GpuVm::kWritable | GpuVm::kIsPte) &&
	                  !walk(low + 0x2000, phys, flags) && !walk(low - 0x1000, phys, flags),
	                  "n48n: a VRAM mapping at 0x%llx: physical 0x%llx flags 0x%llx", (unsigned long long)low,
	                  (unsigned long long)phys, (unsigned long long)flags);
	// The upper half of the address space, system memory (each page on its own), uncached from the buffer.
	failures += check(mapping(N48N_VA_OP_MAP, sys, high, 0, 0x4000, rx) == N48N::kSuccess &&
	                  walk((high & 0xffffffffffffull) + 0x3000, phys, flags) && phys == c.buffer(sys)->memory.token + 0x3000 &&
	                  (flags & ~GpuVm::kPhysicalMask) == (GpuVm::kValid | GpuVm::kReadable | GpuVm::kExecutable | GpuVm::kSystem |
	                                                      GpuVm::kSnooped | (2ull << 54) | GpuVm::kIsPte),
	                  "n48n: a system-memory mapping in the upper half: physical 0x%llx flags 0x%llx",
	                  (unsigned long long)phys, (unsigned long long)flags);
	failures += check(mapping(N48N_VA_OP_MAP, vram, low + 0x1000, 0, 0x1000, rw) == N48N::kBadArgument &&      // over a mapping
	                  mapping(N48N_VA_OP_MAP, vram, 0x8000, 0, 0x1000, rw) == N48N::kBadArgument &&            // below the first address
	                  mapping(N48N_VA_OP_MAP, vram, 0x0000900000000000ull, 0, 0x1000, rw) == N48N::kBadArgument &&   // not canonical
	                  mapping(N48N_VA_OP_MAP, vram, 0x7ffffffff000ull, 0, 0x2000, rw) == N48N::kBadArgument &&    // across the seam
	                  mapping(N48N_VA_OP_MAP, vram, 0x200000, 0x2000, 0x2000, rw) == N48N::kBadArgument &&        // past the buffer's end
	                  mapping(N48N_VA_OP_MAP, vram, 0x200800, 0, 0x1000, rw) == N48N::kBadArgument &&             // not page aligned
	                  mapping(N48N_VA_OP_MAP, 77, 0x200000, 0, 0x1000, rw) == N48N::kNotFound &&
	                  mapping(N48N_VA_OP_MAP, vram, 0x200000, 0, 0x1000, N48N_VM_PAGE_PRT) == N48N::kBadArgument &&   // PRT of a buffer
	                  mapping(N48N_VA_OP_CLEAR, vram, 0x200000, 0, 0x1000, 0) == N48N::kBadArgument &&             // CLEAR of a buffer
	                  mapping(N48N_VA_OP_MAP, 0, 0x200000, 0x1000, 0x1000, N48N_VM_PAGE_PRT) == N48N::kBadArgument &&  // PRT at an offset
	                  mapping(N48N_VA_OP_UNMAP, 0, 0x200000, 0, 0x1000, N48N_VM_PAGE_PRT) == N48N::kBadArgument &&
	                  mapping(N48N_VA_OP_CLEAR, 0, 0x200000, 0, 0x1000, rw) == N48N::kBadArgument &&
	                  mapping(N48N_VA_OP_REPLACE, vram, 0x200000, 0x2000, 0x2000, rw) == N48N::kBadArgument &&     // past the buffer's end
	                  mapping(5, vram, 0x200000, 0, 0x1000, rw) == N48N::kBadArgument &&
	                  mapping(N48N_VA_OP_UNMAP, vram, low, 0x1000, 0x1000, 0) == N48N::kBadArgument,              // not the mapping that is there
	                  "n48n: a mapping request that must be refused was accepted");
	failures += check(mapping(N48N_VA_OP_UNMAP, vram, low, 0x1000, 0x2000, 0) == N48N::kSuccess && !walk(low, phys, flags) &&
	                  mapping(N48N_VA_OP_MAP, vram, low, 0, 0x3000, rw) == N48N::kSuccess && walk(low + 0x2000, phys, flags),
	                  "n48n: unmap, then the range mapped again");
	// Sparse binding: a PRT range, buffers put over parts of it and taken off again, a hole cleared in it.
	auto leaf = [&](uint64_t va) {
		uint64_t table = c.root(), entry = 0;
		for (uint32_t level = 0; level < GpuVm::kLevels; level++) {
			if (!readEntry(&host, table + GpuVm::index(va, level) * 8, entry))
				return 0ull;
			if (level + 1 < GpuVm::kLevels)
				table = GpuVm::entryPhysical(entry);
		}
		return entry;
	};
	const uint64_t prtLeaf = GpuVm::kPrt | GpuVm::kSnooped | GpuVm::kSystem | GpuVm::kIsPte, sp = 0x500000000ull;
	const uint32_t prt = N48N_VM_PAGE_PRT;
	failures += check(mapping(N48N_VA_OP_MAP, 0, sp, 0, 0x10000, prt) == N48N::kSuccess && leaf(sp + 0x3000) == prtLeaf &&
	                  !walk(sp + 0x3000, phys, flags) && mapping(N48N_VA_OP_MAP, 0, sp + 0xf000, 0, 0x2000, prt) == N48N::kBadArgument &&
	                  mapping(N48N_VA_OP_REPLACE, vram, sp + 0x4000, 0x1000, 0x2000, rw) == N48N::kSuccess &&
	                  walk(sp + 0x5008, phys, flags) && phys == c.buffer(vram)->memory.physical + 0x2008 &&
	                  leaf(sp + 0x3000) == prtLeaf && leaf(sp + 0x6000) == prtLeaf,
	                  "n48n: a PRT range (leaf 0x%llx) and a buffer bound inside it", (unsigned long long)leaf(sp + 0x3000));
	failures += check(mapping(N48N_VA_OP_REPLACE, 0, sp + 0x4000, 0, 0x2000, prt) == N48N::kSuccess && leaf(sp + 0x4000) == prtLeaf &&
	                  mapping(N48N_VA_OP_CLEAR, 0, sp + 0x2000, 0, 0x1000, 0) == N48N::kSuccess && leaf(sp + 0x2000) == 0 &&
	                  leaf(sp + 0x1000) == prtLeaf && leaf(sp + 0x3000) == prtLeaf &&
	                  mapping(N48N_VA_OP_MAP, sys, sp + 0x2000, 0, 0x1000, rw) == N48N::kSuccess &&      // the hole is free
	                  mapping(N48N_VA_OP_MAP, sys, sp + 0x3000, 0, 0x1000, rw) == N48N::kBadArgument &&  // its sides are not
	                  mapping(N48N_VA_OP_MAP, sys, sp + 0x1000, 0, 0x1000, rw) == N48N::kBadArgument &&
	                  mapping(N48N_VA_OP_CLEAR, 0, sp, 0, 0x10000, 0) == N48N::kSuccess && leaf(sp + 0x2000) == 0 &&
	                  leaf(sp + 0x8000) == 0 && mapping(N48N_VA_OP_MAP, sys, sp, 0, 0x4000, rw) == N48N::kSuccess &&
	                  mapping(N48N_VA_OP_UNMAP, sys, sp, 0, 0x4000, 0) == N48N::kSuccess,
	                  "n48n: unbinding, a hole cleared in a PRT range, the range cleared");
	// Every slot taken by PRT ranges with gaps between: a bind that would need one more is refused with nothing
	// changed; one over a range, the gap and the next range joins them and frees a slot for it.
	uint32_t ranges = 0;
	while (mapping(N48N_VA_OP_MAP, 0, sp + ranges * 0x3000ull, 0, 0x2000, prt) == N48N::kSuccess)
		ranges++;
	failures += check(ranges > 4000 && mapping(N48N_VA_OP_REPLACE, sys, sp + 0x1000, 0, 0x1000, rw) == N48N::kNoMemory &&
	                  leaf(sp + 0x1000) == prtLeaf && mapping(N48N_VA_OP_REPLACE, 0, sp + 0x1000, 0, 0x4000, prt) == N48N::kSuccess &&
	                  mapping(N48N_VA_OP_REPLACE, sys, sp + 0x4000, 0, 0x1000, rw) == N48N::kSuccess &&
	                  walk(sp + 0x4000, phys, flags) && phys == c.buffer(sys)->memory.token &&
	                  mapping(N48N_VA_OP_CLEAR, 0, sp, 0, ranges * 0x3000ull, 0) == N48N::kSuccess && leaf(sp) == 0 &&
	                  mapping(N48N_VA_OP_MAP, 0, sp, 0, 0x2000, prt) == N48N::kSuccess &&
	                  mapping(N48N_VA_OP_CLEAR, 0, sp, 0, 0x2000, 0) == N48N::kSuccess,
	                  "n48n: %u PRT ranges fill the slots; binds refused and joined as room allows", ranges);
	// Freeing a buffer takes its mappings with it, and the GPU is told before the memory is reused.
	const uint64_t flushes = host.flushes;
	const uint64_t free1[1] = { vram }, free9[1] = { 9 };
	failures += check(call(N48N_SEL_BOFREE, free1, 1, nullptr, 0, 0, nullptr, 0) == N48N::kSuccess && !walk(low, phys, flags) &&
	                  host.flushes == flushes + 1 && !c.buffer(vram) &&
	                  call(N48N_SEL_BOFREE, free9, 1, nullptr, 0, 0, nullptr, 0) == N48N::kNotFound &&
	                  mapping(N48N_VA_OP_MAP, vram, low, 0, 0x1000, rw) == N48N::kNotFound, "n48n: BoFree");

	// Contexts: 64 of them, numbered from 1.
	n48n_ctx ctx { N48N_CTX_OP_ALLOC, 0, 0, 0 }, reply {};
	uint32_t last = 0, allocated = 0;
	while (call(N48N_SEL_CTX, nullptr, 0, &ctx, sizeof(ctx), 0, &reply, sizeof(reply)) == N48N::kSuccess && allocated < 100) {
		last = reply.op;
		allocated++;
	}
	const n48n_ctx drop { N48N_CTX_OP_FREE, 0, 5, 0 }, query { N48N_CTX_OP_QUERY_STATE2, 0, 1, 0 }, bad { 9, 0, 1, 0 };
	failures += check(allocated == N48N_MAX_CTX && last == N48N_MAX_CTX &&
	                  call(N48N_SEL_CTX, nullptr, 0, &drop, sizeof(drop), 0, &reply, sizeof(reply)) == N48N::kSuccess &&
	                  call(N48N_SEL_CTX, nullptr, 0, &drop, sizeof(drop), 0, &reply, sizeof(reply)) == N48N::kNotFound &&
	                  call(N48N_SEL_CTX, nullptr, 0, &ctx, sizeof(ctx), 0, &reply, sizeof(reply)) == N48N::kSuccess && reply.op == 5 &&
	                  call(N48N_SEL_CTX, nullptr, 0, &query, sizeof(query), 0, &reply, sizeof(reply)) == N48N::kSuccess &&
	                  call(N48N_SEL_CTX, nullptr, 0, &bad, sizeof(bad), 0, &reply, sizeof(reply)) == N48N::kBadArgument,
	                  "n48n: contexts: %u allocated, last id %u", allocated, last);
	// Work. Two executable mappings side by side and one that is not; a fence in system memory.
	const uint64_t code = 0x70000000, plain = 0x70100000;
	failures += check(create(0x2000, 0, N48N_GEM_DOMAIN_VRAM, 0) == N48N::kSuccess && out[0] == 1 &&
	                  create(0x1000, 0, N48N_GEM_DOMAIN_GTT, 0) == N48N::kSuccess && out[0] == 4 &&
	                  mapping(N48N_VA_OP_MAP, 1, code, 0, 0x1000, rw | N48N_VM_PAGE_EXECUTABLE) == N48N::kSuccess &&
	                  mapping(N48N_VA_OP_MAP, 1, code + 0x1000, 0x1000, 0x1000, rw | N48N_VM_PAGE_EXECUTABLE) == N48N::kSuccess &&
	                  mapping(N48N_VA_OP_MAP, 4, plain, 0, 0x1000, rw) == N48N::kSuccess, "n48n: buffers for the work checks");
	const uint32_t fenceBo = 4;
	struct Cs { n48n_cs_in h; n48n_cs_ib ib[2]; };
	const Cs good { { N48N_ABI_VERSION, 1, 1, N48N_CS_HAS_FENCE, fenceBo, 16, 0 },
	                { { 0, N48N_IB_FLAG_PREAMBLE, code + 0xff0, 0x40, N48N_HW_IP_GFX, 0, 0 }, {} } };
	auto submit = [&](const Cs &cs) { return call(N48N_SEL_SUBMIT, nullptr, 0, &cs, 32 + 32 * cs.h.num_ibs, 1, nullptr, 0); };
	auto changed = [&](void (*change)(Cs &)) {
		Cs cs = good;
		change(cs);
		return submit(cs);
	};
	failures += check(changed([](Cs &c) { c.h.abi = 2; }) == N48N::kBadArgument &&
	                  changed([](Cs &c) { c.h.num_ibs = 0; }) == N48N::kBadArgument &&
	                  changed([](Cs &c) { c.h.flags = 2; }) == N48N::kBadArgument &&
	                  changed([](Cs &c) { c.h.ctx_id = 0; }) == N48N::kNotFound &&
	                  call(N48N_SEL_SUBMIT, nullptr, 0, &good, 96, 1, nullptr, 0) == N48N::kBadArgument &&
	                  call(N48N_SEL_SUBMIT, nullptr, 0, &good, 64, 0, nullptr, 0) == N48N::kBadArgument,
	                  "n48n: a malformed submission accepted");
	failures += check(changed([](Cs &c) { c.ib[0].ip_type = 1; }) == N48N::kBadArgument &&
	                  changed([](Cs &c) { c.ib[0].ib_bytes = 0x42; }) == N48N::kBadArgument &&
	                  changed([](Cs &c) { c.ib[0].va_start |= 1ull << 50; }) == N48N::kBadArgument &&
	                  changed([](Cs &c) { c.ib[0].flags = N48N_IB_FLAG_CE; }) == N48N::kUnsupported &&
	                  changed([](Cs &c) { c.ib[0].flags = 1u << 9; }) == N48N::kBadArgument &&
	                  changed([](Cs &c) { c.ib[0].va_start = 0x70100000; }) == N48N::kBadArgument &&    // mapped, not executable
	                  changed([](Cs &c) { c.ib[0].ib_bytes = 0x1014; }) == N48N::kBadArgument &&        // runs off the second mapping
	                  changed([](Cs &c) { c.ib[0].va_start = 0x60000000; }) == N48N::kBadArgument,      // not mapped
	                  "n48n: a command buffer the card could not run accepted");
	failures += check(changed([](Cs &c) { c.h.fence_handle = 9; }) == N48N::kNotFound &&
	                  changed([](Cs &c) { c.h.fence_offset = 12; }) == N48N::kBadArgument &&
	                  changed([](Cs &c) { c.h.fence_offset = 0xffc; }) == N48N::kBadArgument &&
	                  changed([](Cs &c) { c.h.fence_handle = 3; }) == N48N::kBadArgument &&             // VRAM the CPU cannot reach
	                  changed([](Cs &c) { c.h.flags = 0; }) == N48N::kBadArgument && host.lastSequence == 0,
	                  "n48n: a bad fence accepted, or a refused submission reached the queue");

	// A good one: across the two mappings, the card slow to finish. The fence appears when it has.
	host.finishAt = ~0ull;
	uint64_t fence = 0;
	auto fenceNow = [&] {
		memcpy(&fence, static_cast<uint8_t *>(host.bytesOf(c.buffer(fenceBo)->memory)) + 16, 8);
		return fence;
	};
	const uint64_t now1[3] = { 1, 0, 0 }, newest[3] = { N48N_SEQ_LAST, 5000000, 0 }, ahead[3] = { 2, 0, 0 };
	failures += check(submit(good) == N48N::kSuccess && out[0] == 1 && host.lastSequence == 1 && host.lastCount == 1 &&
	                  host.lastIbs[0].va == code + 0xff0 && host.lastIbs[0].dwords == 0x10,
	                  "n48n: Submit -> sequence %llu, %u dwords at 0x%llx", (unsigned long long)out[0], host.lastIbs[0].dwords,
	                  (unsigned long long)host.lastIbs[0].va);
	failures += check(call(N48N_SEL_WAITSEQ, now1, 3, nullptr, 0, 3, nullptr, 0) == N48N::kSuccess && out[0] == 1 && out[1] == 0 &&
	                  out[2] == 1 && fenceNow() == 0 && call(N48N_SEL_WAITSEQ, ahead, 3, nullptr, 0, 3, nullptr, 0) == N48N::kBadArgument,
	                  "n48n: WaitSeq on unfinished work: busy %llu", (unsigned long long)out[0]);
	const uint64_t before = host.clockNs;
	failures += check(call(N48N_SEL_WAITSEQ, newest, 3, nullptr, 0, 3, nullptr, 0) == N48N::kSuccess && out[0] == 1 &&
	                  host.clockNs - before == 5000000, "n48n: WaitSeq gives up after its timeout, still busy");
	host.finishAt = host.pauses + 3;
	failures += check(call(N48N_SEL_WAITSEQ, newest, 3, nullptr, 0, 3, nullptr, 0) == N48N::kSuccess && out[0] == 0 && out[1] == 1 &&
	                  fenceNow() == 1, "n48n: WaitSeq sees the work finish; fence %llu", (unsigned long long)fence);

	// More than the queue holds at once, a queue with no room, and freeing a buffer under work in flight: each waits.
	host.finishAt = 4;
	bool many = true;
	for (uint32_t i = 0; i < N48N_FENCE_SLOTS + 2; i++)
		many &= submit(good) == N48N::kSuccess;
	host.busyReplies = 1;
	const uint64_t free4[1] = { fenceBo };
	failures += check(many && submit(good) == N48N::kSuccess && out[0] == N48N_FENCE_SLOTS + 4 && host.busyReplies == 0 &&
	                  host.finishedSequence == N48N_FENCE_SLOTS + 3, "n48n: a full queue is waited out; sequence %llu",
	                  (unsigned long long)out[0]);
	failures += check(call(N48N_SEL_BOFREE, free4, 1, nullptr, 0, 0, nullptr, 0) == N48N::kSuccess &&
	                  host.finishedSequence == N48N_FENCE_SLOTS + 4 && !c.buffer(fenceBo),
	                  "n48n: a buffer freed before the work on the queue had finished");

	// The video queue: refused while the backend has none; then a graphics job and a video job behind it, the video one
	// finished first: a wait for it is still busy until the graphics one is, as submissions retire in order.
	{
		Cs gfx = good, vcn = good;
		gfx.h.flags = vcn.h.flags = 0, gfx.h.fence_handle = vcn.h.fence_handle = 0, gfx.h.fence_offset = vcn.h.fence_offset = 0;
		vcn.ib[0].flags = 0, vcn.ib[0].ip_type = N48N_HW_IP_VCN_ENC;
		const bool refused = submit(vcn) == N48N::kUnsupported;
		host.videoOn = true;
		n48n_info vi {};
		size_t viSize = sizeof(vi);
		uint32_t viN = 0;
		const bool reported = c.call(N48N_SEL_QUERYINFO, nullptr, 0, nullptr, 0, nullptr, &viN, &vi, &viSize) == N48N::kSuccess &&
		                      (vi.flags & N48N_INFO_VCN) && vi.reserved[3] == 0x0910c01a && vi.reserved[4] == 5u << 16;
		host.finishAt = ~0ull;
		const bool both = submit(gfx) == N48N::kSuccess && host.lastQueue == N48N::kQueueGfx &&
		                  submit(vcn) == N48N::kSuccess && host.lastQueue == N48N::kQueueVcn;
		const uint64_t gfxSeq = out[0] - 1, vcnSeq = out[0], waitVcn[3] = { vcnSeq, 0, 0 };
		host.vcnFinished = static_cast<uint32_t>(vcnSeq);
		const bool held = call(N48N_SEL_WAITSEQ, waitVcn, 3, nullptr, 0, 3, nullptr, 0) == N48N::kSuccess && out[0] == 1 &&
		                  out[1] == gfxSeq - 1;
		host.finishedSequence = static_cast<uint32_t>(gfxSeq);
		const bool through = call(N48N_SEL_WAITSEQ, waitVcn, 3, nullptr, 0, 3, nullptr, 0) == N48N::kSuccess && out[0] == 0 &&
		                     out[1] == vcnSeq;
		host.finishAt = 0;
		failures += check(refused && reported && both && held && through,
		                  "n48n: the video queue (refused %d, reported %d, both %d, held %d, through %d)", refused, reported, both,
		                  held, through);
	}

	// The JPEG queue: refused while the backend has none; then a command buffer read through the CPU and copied (a pitch write
	// and a no-op), and the ones refused: what amdgpu_jpeg_dec_parse_cs refuses (a register outside the decoder, a write with a
	// condition, the atomic range, a reserved bit), the decoder's address-space, IB, fence, ring-status and memory-interface
	// registers, two command buffers, an odd length, a range that leaves the mapping.
	{
		uint32_t *ib = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(host.bytesOf(c.buffer(1)->memory)) + 0x100);
		auto put = [&](std::initializer_list<uint32_t> w) { std::copy(w.begin(), w.end(), ib); };
		Cs jpeg = good;
		jpeg.h.flags = 0, jpeg.h.fence_handle = 0, jpeg.h.fence_offset = 0;
		jpeg.ib[0] = { 0, 0, code + 0x100, 16, N48N_HW_IP_VCN_JPEG, 0, 0 };
		put({ 0x4043, 0xdeadbeef, 0x60000000, 0, 0x33004003, 0x2, 0x60000000, 0 });
		host.jpegOn = false;
		const bool refused = submit(jpeg) == N48N::kUnsupported;
		host.jpegOn = true;
		n48n_info ji {};
		size_t jiSize = sizeof(ji);
		uint32_t jiN = 0;
		const bool reported = c.call(N48N_SEL_QUERYINFO, nullptr, 0, nullptr, 0, nullptr, &jiN, &ji, &jiSize) == N48N::kSuccess &&
		                      (ji.flags & N48N_INFO_JPEG);
		jpeg.ib[0].ib_bytes = 32;
		bool copied = submit(jpeg) == N48N::kSuccess && host.lastQueue == N48N::kQueueJpeg && host.lastIbs[0].dwords == 256 &&
		              host.lastWords[1] == 0xdeadbeef && host.lastWords[254] == 0x60000000;
		// The copy that runs (jpegLengthenWaits): the wait timer at its longest, the one wait repeated to fill 256 dwords.
		put({ 0x408e, 0x01400200, 0x4043, 0xdeadbeef, 0x33004003, 0x2, 0x60000000, 0 });
		copied &= submit(jpeg) == N48N::kSuccess && host.lastIbs[0].dwords == 256 && host.lastWords[1] == 0x00ffffff &&
		          host.lastWords[3] == 0xdeadbeef && host.lastWords[254] == 0x60000000;
		for (uint32_t k = 0; k < 125; k++)
			copied &= host.lastWords[4 + 2 * k] == 0x33004003 && host.lastWords[5 + 2 * k] == 0x2;
		bool checks = true;
		for (uint32_t bad : { 0x1bfffu, 0x01004043u, 0x00004120u, 0x00044043u, 0x30004043u, 0x00003fffu, 0x000041c3u, 0x000040a6u, 0x000040a4u,
		                      0x000040abu, 0x000040b6u, 0x00004089u, 0x0000410eu,
		                      0x0000404du, 0x0000404eu, 0x0000404fu, 0x000040b8u }) {
			put({ 0x4043, 1, bad, 0 });
			jpeg.ib[0].ib_bytes = 16;
			checks &= submit(jpeg) == N48N::kBadArgument;
		}
		put({ 0x4043, 1, 0x60000000, 0 });
		Cs two = jpeg;
		two.h.num_ibs = 2, two.ib[1] = jpeg.ib[0];
		Cs odd = jpeg, beyond = jpeg, flagged = jpeg;
		odd.ib[0].ib_bytes = 12;
		beyond.ib[0].va_start = code + 0xff8;   // (into the next mapping: one mapping only)
		flagged.ib[0].flags = N48N_IB_FLAG_PREAMBLE;
		checks &= submit(two) == N48N::kBadArgument && submit(odd) == N48N::kBadArgument && submit(beyond) == N48N::kBadArgument &&
		          submit(flagged) == N48N::kBadArgument && submit(jpeg) == N48N::kSuccess;
		host.jpegOn = false;
		failures += check(refused && reported && copied && checks, "n48n: the JPEG queue (refused %d, reported %d, copied %d, checks %d)",
		                  refused, reported, copied, checks);
	}

	// The display. Handle 3 is 168 MiB of VRAM past the BAR: room for three pictures of 2560x1440.
	const uint64_t picture = 2560ull * 1440 * 4, zero1[1] = { 0 }, one1[1] = { 1 };
	n48n_scan_query sq {};
	n48n_scan_status ss {};
	auto show = [&](uint32_t handle, uint64_t offset, uint32_t width = 2560, uint32_t format = N48N_SCAN_FMT_ARGB8888) {
		const n48n_scan_reg r { handle, 0, offset, width * 4, 1440, width, format };
		return call(N48N_SEL_SCAN_REGISTER, nullptr, 0, &r, sizeof(r), 2, nullptr, 0);
	};
	auto present = [&](uint64_t slot, uint64_t flags = 0) {
		const uint64_t in[2] = { slot, flags };
		return call(N48N_SEL_SCAN_PRESENT, in, 2, nullptr, 0, 3, nullptr, 0);
	};
	auto scanRelease = [&] { return call(N48N_SEL_SCAN_RELEASE, nullptr, 0, nullptr, 0, 2, nullptr, 0); };
	failures += check(call(N48N_SEL_SCAN_QUERY, nullptr, 0, nullptr, 0, 0, &sq, sizeof(sq)) == N48N::kSuccess && !sq.acquired &&
	                  sq.plane_w == 2560 && sq.plane_mc == HostBackend::kConsole && show(3, 0) == N48N::kNotReady &&
	                  present(0) == N48N::kNotReady && scanRelease() == N48N::kSuccess && out[0] == 1 &&
	                  out[1] == HostBackend::kConsole && !host.displayTaken, "n48n: the display before it is taken");
	host.displayElsewhere = true;
	const uint32_t elsewhere = call(N48N_SEL_SCAN_ACQUIRE, zero1, 1, nullptr, 0, 2, nullptr, 0);
	host.displayElsewhere = false;
	failures += check(elsewhere == N48N::kBusy && call(N48N_SEL_SCAN_ACQUIRE, one1, 1, nullptr, 0, 2, nullptr, 0) == N48N::kBadArgument &&
	                  call(N48N_SEL_SCAN_ACQUIRE, zero1, 1, nullptr, 0, 2, nullptr, 0) == N48N::kSuccess &&
	                  out[0] == HostBackend::kConsole && out[1] == 100 && host.displayTaken &&
	                  call(N48N_SEL_SCAN_ACQUIRE, zero1, 1, nullptr, 0, 2, nullptr, 0) == N48N::kBusy, "n48n: taking the display");
	// Each rule by itself: one field off at a time, and a system buffer that is large enough.
	auto showRaw = [&](void (*change)(n48n_scan_reg &)) {
		n48n_scan_reg r { 3, 0, 0, 2560 * 4, 1440, 2560, N48N_SCAN_FMT_ARGB8888 };
		change(r);
		return call(N48N_SEL_SCAN_REGISTER, nullptr, 0, &r, sizeof(r), 2, nullptr, 0);
	};
	failures += check(create(picture, 0, N48N_GEM_DOMAIN_GTT, 0) == N48N::kSuccess && out[0] == 4 &&
	                  show(4, 0) == N48N::kBadArgument &&                                         // system memory cannot be shown
	                  showRaw([](n48n_scan_reg &r) { r.width = 1920; }) == N48N::kBadArgument &&
	                  showRaw([](n48n_scan_reg &r) { r.height = 1080; }) == N48N::kBadArgument &&
	                  showRaw([](n48n_scan_reg &r) { r.pitch_bytes = 2568 * 4; }) == N48N::kBadArgument &&
	                  showRaw([](n48n_scan_reg &r) { r.reserved0 = 1; }) == N48N::kBadArgument,
	                  "n48n: system memory, or a buffer of another shape than the plane, registered");
	failures += check(show(3, 0, 2560, 10) == N48N::kBadArgument && show(9, 0) == N48N::kNotFound &&
	                  show(1, 0) == N48N::kBadArgument &&                                        // too small
	                  show(3, 0x100) == N48N::kBadArgument &&                                    // not on a page
	                  show(3, HostBackend::kVisible - picture + 4096) == N48N::kBadArgument,     // runs off the buffer
	                  "n48n: a buffer that cannot be shown registered");
	const uint64_t base3 = c.buffer(3)->memory.scanout;
	failures += check(show(3, 0) == N48N::kSuccess && out[0] == 0 && out[1] == base3 && show(3, 0) == N48N::kBadArgument &&
	                  show(3, 16ull << 20) == N48N::kSuccess && out[0] == 1 && show(3, 32ull << 20) == N48N::kSuccess &&
	                  out[0] == 2 && show(3, 48ull << 20) == N48N::kNoResources, "n48n: three buffers registered, no fourth");
	failures += check(present(5) == N48N::kBadArgument && present(0, 1) == N48N::kBadArgument && host.shown == HostBackend::kConsole &&
	                  present(1) == N48N::kSuccess && out[0] == 1 && out[1] == 101 && host.shown == base3 + (16ull << 20),
	                  "n48n: Present -> id %llu in frame %llu", (unsigned long long)out[0], (unsigned long long)out[1]);
	host.planeWidth = 1920;                    // the mode changed under the client
	const uint32_t stale = present(2);
	host.planeWidth = 2560;
	failures += check(stale == N48N::kNotReady && host.shown == base3 + (16ull << 20) &&
	                  call(N48N_SEL_SCAN_STATUS, nullptr, 0, nullptr, 0, 0, &ss, sizeof(ss)) == N48N::kSuccess && ss.acquired &&
	                  ss.front_slot == 1 && ss.pending_slot == N48N_SCAN_NO_SLOT && ss.presents == 1 && ss.refused == 3 &&
	                  ss.console_mc == HostBackend::kConsole && ss.plane_mc == base3 + (16ull << 20) &&
	                  ss.slot[1].flags == N48N_SCANSLOT_INUSE && ss.slot[1].latched_frame == 101 &&
	                  ss.slot[0].flags == N48N_SCANSLOT_REUSABLE && ss.slot[2].used,
	                  "n48n: a present after the plane changed shape is refused; status: front %u, %llu refused", ss.front_slot,
	                  (unsigned long long)ss.refused);
	// Freeing the buffer on the display gives the display back first; so does a release, and so does the close.
	const uint64_t free3[1] = { 3 };
	failures += check(call(N48N_SEL_BOFREE, free3, 1, nullptr, 0, 0, nullptr, 0) == N48N::kSuccess &&
	                  host.shown == HostBackend::kConsole && !host.displayTaken && present(1) == N48N::kNotReady &&
	                  call(N48N_SEL_SCAN_STATUS, nullptr, 0, nullptr, 0, 0, &ss, sizeof(ss)) == N48N::kSuccess && !ss.acquired &&
	                  !ss.slot[1].used && ss.front_slot == N48N_SCAN_NO_SLOT, "n48n: the shown buffer freed: the display goes back");
	failures += check(create(picture, 0, N48N_GEM_DOMAIN_VRAM, 0) == N48N::kSuccess && out[0] == 3 &&
	                  call(N48N_SEL_SCAN_ACQUIRE, zero1, 1, nullptr, 0, 2, nullptr, 0) == N48N::kSuccess && show(3, 0) == N48N::kSuccess &&
	                  present(0) == N48N::kSuccess && host.shown == c.buffer(3)->memory.scanout &&
	                  scanRelease() == N48N::kSuccess && out[0] == 1 && out[1] == HostBackend::kConsole && !host.displayTaken &&
	                  call(N48N_SEL_SCAN_ACQUIRE, zero1, 1, nullptr, 0, 2, nullptr, 0) == N48N::kSuccess && show(3, 0) == N48N::kSuccess &&
	                  present(0) == N48N::kSuccess && host.displayTaken, "n48n: release, and the display taken again for the close");

	// Work that never finishes: ten seconds without progress and it is lost, for good; the backend is told which queue
	// (a JPEG job here: until 2026-11-29 every loss was reported as the graphics queue's).
	Cs plainCs = good;
	plainCs.h.flags = plainCs.h.fence_handle = plainCs.h.fence_offset = 0;
	plainCs.ib[0] = { 0, 0, code + 0x100, 16, N48N_HW_IP_VCN_JPEG, 0, 0 };
	host.jpegOn = host.jpegHold = true;
	host.finishAt = ~0ull;
	const uint64_t two[3] = { N48N_SEQ_LAST, ~0ull, 0 };
	uint32_t waits = 0, r = submit(plainCs);
	const uint64_t lostFrom = host.clockNs;
	while (r == N48N::kSuccess && waits++ < 10)
		r = call(N48N_SEL_WAITSEQ, two, 3, nullptr, 0, 3, nullptr, 0);
	failures += check(r == N48N::kTimeout && waits == 5 && host.clockNs - lostFrom == N48N::kLostAfterNs && host.lostCalls == 1 &&
	                  host.lostQueue == N48N::kQueueJpeg,
	                  "n48n: lost work noticed after %llu ms, in wait %u, on queue %u", (unsigned long long)((host.clockNs - lostFrom) / 1000000),
	                  waits, host.lostQueue);
	const uint64_t free1b[1] = { 1 };
	failures += check(submit(plainCs) == N48N::kAborted && call(N48N_SEL_WAITSEQ, two, 3, nullptr, 0, 3, nullptr, 0) == N48N::kAborted &&
	                  call(N48N_SEL_QUERYINFO, nullptr, 0, nullptr, 0, 0, &info, sizeof(info)) == N48N::kSuccess &&
	                  (info.flags & N48N_INFO_HUNG) && info.seq_emitted == info.seq_retired + 1 && host.lostCalls == 1 &&
	                  call(N48N_SEL_BOFREE, free1b, 1, nullptr, 0, 0, nullptr, 0) == N48N::kSuccess,
	                  "n48n: after lost work: submit and wait refused, freeing still works");

	// Closing gives everything back: buffers, every table page, the root.
	c.close();

	failures += check(host.memory.empty() && host.tablePages == 0 && host.visibleUsed == 0 && host.highUsed == 0 &&
	                  host.shown == HostBackend::kConsole && !host.displayTaken,
	                  "n48n: close left %zu allocation(s), %llu table page(s), the display %s", host.memory.size(),
	                  (unsigned long long)host.tablePages, host.displayTaken ? "taken" : "given back");

	// The table by itself: three pages across a 2 MiB boundary need two last-level tables.
	uint64_t root = 0;
	const VmTree::Pages pages = host.backend().tables;
	bool ok = pages.alloc(pages.context, root) && VmTree::map(pages, root, 0x1ff000, 0xabc000, 3, GpuVm::kValid);
	uint64_t entry = 0;
	ok = ok && host.tablePages == 5 && GpuVm::walk(root, 0x201000, readEntry, &host, phys, entry) && phys == 0xabe000;
	VmTree::unmap(pages, root, 0x200000, 1);
	ok = ok && !GpuVm::walk(root, 0x200000, readEntry, &host, phys, entry) && GpuVm::walk(root, 0x1ff000, readEntry, &host, phys, entry);
	VmTree::destroy(pages, root);
	failures += check(ok && host.tablePages == 0 && host.memory.empty(), "vmtree: map, unmap and destroy across a table boundary");
	printf("n48n: the Vulkan interface (memory, work, display) and its page table %s\n", failures ? "MISMATCH" : "ok");
	return failures;
}

// Every table, in turn the one in use; the first is in use again afterwards.
static int testPipe2() {
	int failures = 0;
	const uint8_t first = Pipe2::config().hpd;
	failures += check(Pipe2::configCount() == 43 && !Pipe2::use(5) && !Pipe2::use(3, false, 4) &&
	                  Pipe2::config().hpd == first,
	                  "pipe2: %zu tables, the one in use is for HPD%u", Pipe2::configCount(), Pipe2::config().hpd);
	// A DisplayPort connector has its DisplayPort table and an HDMI one (a passive DP++ adapter); an HDMI
	// connector's only table is taken whatever is asked for.
	failures += check(Pipe2::use(2) && Pipe2::config().dp &&
	                  Pipe2::use(2, true) && !Pipe2::config().dp && Pipe2::config().link == 1 &&
	                  Pipe2::use(3, false) && !Pipe2::config().dp,
	                  "pipe2: HPD2 has a DisplayPort and an HDMI table, HPD3 its HDMI one");
	// Each set is for its own pipe, on the connector's own stream encoder and link.
	failures += check(Pipe2::use(3, false, 2) && Pipe2::config().pipe == 2 && Pipe2::config().dig == 2 &&
	                  Pipe2::config().link == 2 && Pipe2::use(1, true, 3) && Pipe2::config().pipe == 3 &&
	                  !Pipe2::config().dp && Pipe2::config().link == 0,
	                  "pipe2: the tables of pipes 2 and 3");
	failures += check(Pipe2::hasDpTable(1) && Pipe2::hasDpTable(2) && !Pipe2::hasDpTable(3) &&
	                  !Pipe2::hasDpTable(4) && !Pipe2::hasDpTable(5),
	                  "pipe2: DisplayPort connectors on HPD1 and HPD2 only");
	// Every connector has a table lit at CEA 3840x2160@60 on each pipe (on DisplayPort for an HDMI sink behind
	// a DP++ adapter), taken only when asked for.
	// A switch down from 3840x2160 leaves the scrambler to the mode set: a mode
	// table row of the lit mode must not turn it on again (the TV, 2026-11-03).
	{
		static ModeSet::Step steps[Pipe2::kMaxModeSteps];
		const Edid::DetailedTiming fhd { 148500, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true, false };
		size_t scramblerWrites = 0;
		Pipe2::use(3, false, 2, true);
		const size_t n = Pipe2::modeSteps(fhd, steps, Pipe2::kMaxModeSteps);
		for (size_t i = 0; i < n; i++)
			scramblerWrites += steps[i].seg == 2 && steps[i].dword == 0x209e + 2 * 0x124u && (steps[i].mask & 0x6);
		failures += check(n > 0 && scramblerWrites == 0, "pipe2: a switch from 3840x2160 to 1080p writes the "
		                  "scrambler bits %zu time(s)", scramblerWrites);
	}
	failures += check(Pipe2::hasUhdTable(3) && Pipe2::hasUhdTable(4) && Pipe2::hasUhdTable(1) &&
	                  Pipe2::hasUhdTable(2) && !Pipe2::hasUhdTable(5) && Pipe2::use(3, false, 2) &&
	                  !Pipe2::isUhd(Pipe2::config()) &&
	                  Pipe2::use(3, false, 2, true) && Pipe2::config().pipe == 2 && Pipe2::config().dig == 2 &&
	                  Pipe2::config().timing.hActive == 3840 && Pipe2::config().timing.vActive == 2160 &&
	                  Pipe2::config().timing.pixelClockKHz == 594000 && Edid::vicOf(Pipe2::config().timing) == 97 &&
	                  Pipe2::config().detSegments == 10 && Pipe2::use(4, false, 3, true) &&
	                  Pipe2::config().link == 3 && Pipe2::use(2, true, 1, true) && !Pipe2::config().dp &&
	                  Pipe2::config().link == 1 && Pipe2::config().timing.pixelClockKHz == 594000,
	                  "pipe2: 3840x2160@60 tables for the HDMI connectors and DP++");
	// The DisplayPort connectors again for a DisplayPort sink, at CVT-RB 3840x2160@60.
	failures += check(Pipe2::use(2, false, 1, true) && Pipe2::config().dp && Pipe2::config().link == 1 &&
	                  Pipe2::config().timing.pixelClockKHz == 533250 && Edid::vicOf(Pipe2::config().timing) == 0 &&
	                  Pipe2::use(1, false, 3, true) && Pipe2::config().dp && Pipe2::config().pipe == 3,
	                  "pipe2: 3840x2160@60 tables for DisplayPort sinks");

	for (size_t i = 0; i < Pipe2::configCount(); i++) {
		const Pipe2::Config &c = Pipe2::configAt(i);
		failures += check(Pipe2::use(c.hpd, !c.dp, c.pipe, Pipe2::isUhd(c), c.y420) && Pipe2::config().hpd == c.hpd &&
		                  Pipe2::config().dp == c.dp && Pipe2::config().pipe == c.pipe &&
		                  Pipe2::config().timing.pixelClockKHz == c.timing.pixelClockKHz,
		                  "pipe2: no %s table for HPD%u on pipe %u", c.dp ? "DisplayPort" : "HDMI", c.hpd, c.pipe);
		failures += testPipe2Table();
	}
	failures += testPipe2Move(3, 4);
	failures += testPipe2Move(4, 3);

	// An RGB table above 720 MHz (the DSC 4K144 one) keeps Linux's two pixels a cycle in the DIG FIFO: only a 4:2:0
	// table's pipe is set to the encoding it runs (card, 2026-11-26: forced to one, the FIFO overflowed).
	{
		Pipe2::useDsc(1);
		Pipe2::Target t {};
		t.alone = true;
		t.encoderObjId = encoderObjOf(Pipe2::config());
		t.surface = 0x8002100000ull;
		t.depth = Pipe2::Depth::Plane;
		t.linkRate = DpTrain::kHbr3;
		t.part = Pipe2::Part::Light;
		static Pipe2::Plan dsc;
		const char *why = "";
		uint32_t ppc = ~0u;
		const bool built = Pipe2::build(t, dsc, &why);
		for (size_t i = 0; built && i < dsc.count; i++)
			if (dsc.steps[i].dword == 0x209b && (dsc.steps[i].mask & 0x300))
				ppc = dsc.steps[i].value & 0x300;
		failures += check(built && ppc == 0x100, "pipe2: the DSC 4K144 plan's DIG FIFO pixels a cycle 0x%x (%s)", ppc, why);
		// The way out of the stream (relightBootPipe): the 10 bpc table's sleep part builds at its own timing and
		// turns the DSC engine off (DSC_TOP0_DSC_TOP_CONTROL), so the 3840x2160 table can light the pipe after it.
		Pipe2::useDsc(4);
		t.part = Pipe2::Part::Sleep;
		t.now = Pipe2::dscTiming();
		bool off = false;
		const bool down = Pipe2::build(t, dsc, &why);
		for (size_t i = 0; down && i < dsc.count; i++)
			off = off || (dsc.steps[i].seg == 2 && dsc.steps[i].dword == 0x3000 && (dsc.steps[i].mask & 1) &&
			              !(dsc.steps[i].value & 1));
		failures += check(down && off && Edid::sameTiming(Pipe2::config().timing, Pipe2::dscTiming()),
		                  "pipe2: the DSC table's sleep part turns DSC off (%s)", why);

		// Dynamic DSC substitution: feeding Samsung's 10 bpc 4K144 timing and DPCD caps through Dsc::choose +
		// Pipe2::build must reproduce pipe2_linux_p0_dp1_dsc144_10.inc's Light plan step-for-step, and TCL 32X3B's
		// 4K120 (1066.56 MHz) and 4K144 (1333.33 MHz) timings must build cleanly with updated DTO/OTG/OPTC/PPS.
		Pipe2::useDsc(4);
		t.part = Pipe2::Part::Light;
		t.now = {};
		t.dsc = {};
		static Pipe2::Plan refPlan, dynPlan;
		const bool refOk = Pipe2::build(t, refPlan, &why);
		static constexpr uint8_t kSamsungDsc[16] = {
			0x01, 0x21, 0x00, 0x76, 0x2b, 0x01, 0x01, 0x00, 0x00, 0x0f, 0x0e, 0x01, 0x08, 0x00, 0x00, 0x00
		};
		DpTrain::DscCaps samCaps {};
		Dsc::Config samCfg {};
		Dsc::Pps samPps {};
		const Edid::DetailedTiming &samT = Pipe2::dscTiming();
		const Dsc::Timing samDt { samT.hActive, samT.vActive, samT.hTotal(), samT.vTotal(), samT.pixelClockKHz, 10 };
		const bool samChosen = DpTrain::parseDscCaps(kSamsungDsc, samCaps) &&
		                       Dsc::choose(samCaps, samDt, Dsc::linkKbps(4, DpTrain::kHbr3, true),
		                                   Dsc::Source { 1400000 / 3, 1400000 }, samCfg) &&
		                       Dsc::pps(samCfg, samDt, samPps);
		t.now = samT;
		t.dsc = Pipe2::Target::DscStream { true, false, 10, samCfg, samPps };
		const bool dynOk = samChosen && Pipe2::build(t, dynPlan, &why);
		size_t diffs = 0;
		if (refOk && dynOk && refPlan.count == dynPlan.count) {
			for (size_t i = 0; i < refPlan.count; i++) {
				const auto &a = refPlan.steps[i], &b = dynPlan.steps[i];
				if (a.op != b.op || a.seg != b.seg || a.dword != b.dword || a.mask != b.mask || a.value != b.value) {
					if (!diffs)
						fprintf(stderr, "pipe2: dynamic DSC diff at step %zu (%u:0x%04x %s): got 0x%08x, ref 0x%08x\n",
						        i, a.seg, a.dword, a.what, b.value, a.value);
					diffs++;
				}
			}
		}
		failures += check(refOk && dynOk && refPlan.count == dynPlan.count && diffs == 0,
		                  "pipe2: dynamic DSC 4K144 matches Linux table (%zu diff(s), %s)", diffs, why);

		// TCL 32X3B DPCD 0x060..0x06F: 4K@120 (1066.56 MHz) and 4K@144.05 (1333.33 MHz) over 4x HBR3 10 bpc DSC.
		static constexpr uint8_t kTclDsc[16] = {
			0x01, 0x21, 0x03, 0x7f, 0x3b, 0x07, 0x01, 0x00, 0x00, 0x1f, 0x0e, 0x11, 0x08, 0x00, 0x00, 0x04
		};
		DpTrain::DscCaps tclCaps {};
		const bool tclParsed = DpTrain::parseDscCaps(kTclDsc, tclCaps);
		const Edid::DetailedTiming tclModes[2] = {
			{ 1066560, 3840, 160, 32, 64, 2160, 62, 8, 10, true, false, false },
			{ 1333330, 3840, 160, 8, 32, 2160, 154, 8, 10, true, false, false },
		};
		for (const Edid::DetailedTiming &tm : tclModes) {
			Dsc::Config cfg {};
			Dsc::Pps pps {};
			const Dsc::Timing dt { tm.hActive, tm.vActive, tm.hTotal(), tm.vTotal(), tm.pixelClockKHz, 10 };
			const uint32_t dispclk = tm.pixelClockKHz > 1100000 ? 1400000 : 1200000;
			const bool ok = tclParsed &&
			                Dsc::choose(tclCaps, dt, Dsc::linkKbps(4, DpTrain::kHbr3, true),
			                            Dsc::Source { dispclk / 3, dispclk }, cfg) &&
			                Dsc::pps(cfg, dt, pps);
			t.now = tm;
			t.dsc = Pipe2::Target::DscStream { true, false, 10, cfg, pps };
			const bool builtDyn = ok && Pipe2::build(t, dynPlan, &why);
			uint32_t dtoPhase = 0, vtotal = 0, optcBpp = 0, vstartup = 0, vtg = 0;
			for (size_t i = 0; builtDyn && i < dynPlan.count; i++) {
				const auto &s = dynPlan.steps[i];
				if (s.seg == 1 && s.dword == 0x0081) dtoPhase = s.value;
				if (s.seg == 2 && s.dword == 0x1b2f) vtotal = s.value;
				if (s.seg == 2 && s.dword == 0x1acd) optcBpp = s.value;
				if (s.seg == 2 && s.dword == 0x1b85) vstartup = s.value;
				if (s.seg == 2 && s.dword == 0x0530 && s.mask == 0x7fff7fffu) vtg = s.value;
			}
			const uint32_t wantPhase = static_cast<uint32_t>((static_cast<uint64_t>(tm.pixelClockKHz) * 1000ULL) % 720000000ULL);
			const uint32_t wantFp2 = (tm.vBlank - 1u) - ((tm.vBlank - tm.vSyncOffset) + 1u);
			failures += check(builtDyn && dtoPhase == wantPhase && vtotal == tm.vTotal() - 1u &&
			                  optcBpp == pps.bytesPerPixel && vstartup == tm.vBlank - 1u && (vtg & 0x7fffu) == wantFp2,
			                  "pipe2: dynamic DSC %ux%u %u kHz (dto 0x%x/0x%x, vt %u, bpp 0x%x, vs %u, fp2 %u/%u)",
			                  tm.hActive, tm.vActive, tm.pixelClockKHz, dtoPhase, wantPhase, vtotal, optcBpp, vstartup,
			                  vtg & 0x7fffu, wantFp2);
		}

		// TCL 32X3B 4K@239.870 (2418.37 MHz) ODM 2:1 + Dual DSC (8 slices, 9.0 bpp, 10 bpc):
		// dynamic substitution must reproduce pipe2_linux_p01_dp1_dsc240_10.inc's Light plan step-for-step.
		Pipe2::useDsc(5);
		t.part = Pipe2::Part::Light;
		t.now = {};
		t.dsc = {};
		const bool ref240Ok = Pipe2::build(t, refPlan, &why);
		const Edid::DetailedTiming tcl240 { 2418370, 3840, 414, 176, 88, 2160, 210, 127, 8, true, false, false };
		Dsc::Config cfg240 {};
		Dsc::Pps pps240 {};
		const Dsc::Timing dt240 { tcl240.hActive, tcl240.vActive, tcl240.hTotal(), tcl240.vTotal(), tcl240.pixelClockKHz, 10 };
		const bool chosen240 = tclParsed &&
		                       Dsc::choose(tclCaps, dt240, Dsc::linkKbps(4, DpTrain::kHbr3, true),
		                                   Dsc::Source { 1300000 / 3, 1300000 }, cfg240) &&
		                       Dsc::pps(cfg240, dt240, pps240);
		t.now = tcl240;
		t.dsc = Pipe2::Target::DscStream { true, true, 10, cfg240, pps240 };
		const bool dyn240Ok = chosen240 && Pipe2::build(t, dynPlan, &why);
		size_t diffs240 = 0;
		if (ref240Ok && dyn240Ok && refPlan.count == dynPlan.count) {
			for (size_t i = 0; i < refPlan.count; i++) {
				const auto &a = refPlan.steps[i], &b = dynPlan.steps[i];
				if (a.op != b.op || a.seg != b.seg || a.dword != b.dword || a.mask != b.mask || a.value != b.value) {
					if (diffs240 < 5)
						fprintf(stderr, "pipe2: dynamic ODM2 DSC240 diff at step %zu (%u:0x%04x %s): got 0x%08x, ref 0x%08x\n",
						        i, a.seg, a.dword, a.what, b.value, a.value);
					diffs240++;
				}
			}
		}
		failures += check(ref240Ok && dyn240Ok && refPlan.count == dynPlan.count && diffs240 == 0,
		                  "pipe2: dynamic ODM2 DSC 4K240 matches Linux table (%zu diff(s), ref=%zu dyn=%zu, %s)",
		                  diffs240, refPlan.count, dynPlan.count, why);

		// Arbitrary resolution dynamic DSC geometry: 1920x1080@480Hz on the single-pipe 10 bpc DSC table
		// must overwrite all DPG/DSCL/HUBP/pitch/OPTC/MSA 3840x2160 geometry registers.
		Pipe2::useDsc(4);
		t.part = Pipe2::Part::Light;
		const Edid::DetailedTiming fhd480 { 1185000, 1920, 80, 8, 32, 1080, 160, 3, 5, true, false, false };
		Dsc::Config cfg480 {};
		Dsc::Pps pps480 {};
		const Dsc::Timing dt480 { fhd480.hActive, fhd480.vActive, fhd480.hTotal(), fhd480.vTotal(), fhd480.pixelClockKHz, 10 };
		const bool chosen480 = tclParsed &&
		                       Dsc::choose(tclCaps, dt480, Dsc::linkKbps(4, DpTrain::kHbr3, true),
		                                   Dsc::Source { 1300000 / 3, 1300000 }, cfg480) &&
		                       Dsc::pps(cfg480, dt480, pps480);
		t.now = fhd480;
		t.dsc = Pipe2::Target::DscStream { true, false, 10, cfg480, pps480 };
		const bool dyn480Ok = chosen480 && Pipe2::build(t, dynPlan, &why);
		uint32_t dpgDim = 0, dsclRec = 0, dsclMpc = 0, hubpDim = 0, hubpPitch = 0;
		uint32_t optcBpp480 = 0, optcSlice480 = 0, msa480 = 0;
		size_t stale4k = 0;
		for (size_t i = 0; dyn480Ok && i < dynPlan.count; i++) {
			const auto &s = dynPlan.steps[i];
			if (s.seg == 2) {
				if (s.dword == 0x1856) dpgDim = s.value;
				if (s.dword == 0x0d1f) dsclRec = s.value;
				if (s.dword == 0x0d20) dsclMpc = s.value;
				if (s.dword == 0x05eb) hubpDim = s.value;
				if (s.dword == 0x0607 && s.mask == 0xffffu) hubpPitch = s.value;
				if (s.dword == 0x1acd) optcBpp480 = s.value;
				if (s.dword == 0x1ace && s.mask == 0x1fff0000u) optcSlice480 = s.value;
				if (s.dword == 0x2165) msa480 = s.value;
			}
			if (s.value == 0x08700f00u || s.value == 0x0f000870u || (s.mask == 0xffffu && s.value == 0x0effu))
				stale4k++;
		}
		const uint32_t wantHV = (1920u << 16) | 1080u;
		const uint32_t wantVH = (1080u << 16) | 1920u;
		failures += check(chosen480 && dyn480Ok && dpgDim == wantHV && dsclRec == wantVH && dsclMpc == wantVH &&
		                  hubpDim == wantVH && hubpPitch == 1919u && optcBpp480 == pps480.bytesPerPixel &&
		                  optcSlice480 == ((cfg480.sliceWidth & 0x1fffu) << 16) && msa480 == wantHV && stale4k == 0,
		                  "pipe2: dynamic DSC 1080p@480Hz geometry (dpg 0x%x, dscl 0x%x/0x%x, hubp 0x%x, pitch %u, "
		                  "bpp 0x%x, slice 0x%x, msa 0x%x, stale4k %zu, %s)",
		                  dpgDim, dsclRec, dsclMpc, hubpDim, hubpPitch, optcBpp480, optcSlice480, msa480, stale4k, why);
	}
	Pipe2::use(first);
	return failures;
}

struct FakeBackend {
	uint64_t base = 0xc0000000ull;
	uint32_t pitch = 1920 * 4, w = 1920, h = 1080;
	int      switches = 0;
	int32_t  switchRet = Ndrv::kSuccess;
	int      powerCalls = 0;
	bool     powerOn = true;
	int      refreshCalls = 0;
	uint32_t refreshExt = 0;
	Modes::Mode lastRefresh {};
	int      hdrCalls = 0;
	bool     hdrOn = false;
	Modes::Mode lastSwitch {};

	static bool surfaceFor(void *ctx, const Modes::Mode &m, bool, Ndrv::Surface &out) {
		auto *b = static_cast<FakeBackend *>(ctx);
		if (m.t.hActive > b->w || m.t.vActive > b->h)
			return false;
		out = { b->base, b->pitch, m.t.hActive, m.t.vActive };
		return true;
	}
	static int32_t switchTo(void *ctx, const Modes::Mode &m, bool) {
		auto *b = static_cast<FakeBackend *>(ctx);
		b->switches++;
		b->lastSwitch = m;
		return b->switchRet;
	}
	static void setPower(void *ctx, bool on) {
		auto *b = static_cast<FakeBackend *>(ctx);
		b->powerCalls++;
		b->powerOn = on;
	}
	static int32_t setRefresh(void *ctx, const Modes::Mode &m, uint32_t ext) {
		auto *b = static_cast<FakeBackend *>(ctx);
		b->refreshCalls++;
		b->refreshExt = ext;
		b->lastRefresh = m;
		return Ndrv::kSuccess;
	}
	static int32_t setHdr(void *ctx, bool on) {
		auto *b = static_cast<FakeBackend *>(ctx);
		b->hdrCalls++;
		b->hdrOn = on;
		return Ndrv::kSuccess;
	}
	Ndrv::Backend backend() {
		Ndrv::Backend be { this, surfaceFor, switchTo, setPower };
		be.setRefresh = setRefresh;
		be.setHdr = setHdr;
		return be;
	}
};

// "Looks like" frames: sizes, the base they scale to, where they are listed, and that a switch to one is told apart from a real mode.
static int testScaledModes() {
	int failures = 0;
	const auto mode = [](uint32_t id, uint16_t w, uint16_t h, uint32_t milliHz) {
		Modes::Mode m {};
		m.id = id;
		m.t.hActive = w;
		m.t.hBlank = 160;
		m.t.vActive = h;
		m.t.vBlank = 62;
		m.t.pixelClockKHz = static_cast<uint32_t>(static_cast<uint64_t>(w + 160u) * (h + 62u) * milliHz / 1000000);
		m.refreshMilliHz = milliHz;
		m.source = Modes::SourceDtd;
		return m;
	};
	const Modes::Mode table[] = { mode(1, 3840, 2160, 30000), mode(2, 3840, 2160, 60000), mode(3, 1920, 1080, 60000) };
	const Modes::Mode small[] = { mode(1, 2560, 1440, 60000), mode(2, 1920, 1080, 60000) };
	const Modes::Mode *base = Modes::scaleBase(table, 3);
	failures += check(base == &table[1], "scaled: the base is not 3840x2160 nearest 60 Hz");
	failures += check(!Modes::scaleBase(small, 2), "scaled: a head below 3840 wide has a base");
	Modes::Mode s[Modes::MaxScaled];
	const size_t n = Modes::buildScaled(table, 3, s, Modes::MaxScaled);
	static constexpr uint16_t kSizes[][2] = { {4096, 2304}, {4608, 2592}, {5120, 2880}, {6016, 3384}, {6400, 3600}, {6720, 3780} };
	failures += check(n == 6, "scaled: %zu frames", n);
	for (size_t i = 0; i < n && i < 6; i++) {
		failures += check(s[i].t.hActive == kSizes[i][0] && s[i].t.vActive == kSizes[i][1] && s[i].source == Modes::SourceScaled &&
		                  !s[i].native && s[i].id == Modes::ScaledIdBase + i, "scaled: frame %zu is %ux%u", i, s[i].t.hActive, s[i].t.vActive);
		const uint32_t hz = Modes::refresh1616(s[i].t) >> 16;
		failures += check(hz >= 59 && hz <= 60, "scaled: frame %zu refreshes at %u Hz", i, hz);
	}

	{   // with `fast`: the sizes again on the base size's top-refresh mode, IDs going on
		const Modes::Mode two[] = { mode(1, 3840, 2160, 60000), mode(2, 3840, 2160, 144000), mode(3, 1920, 1080, 60000) };
		Modes::Mode f[Modes::MaxScaledAll];
		const size_t fn = Modes::buildScaled(two, 3, f, Modes::MaxScaledAll, true);
		const bool sets = fn == 2 * Modes::MaxScaled && f[0].refreshMilliHz == 60000 && f[Modes::MaxScaled].refreshMilliHz == 144000 &&
		                  f[Modes::MaxScaled + 2].t.hActive == 5120 && f[fn - 1].id == Modes::ScaledIdBase + fn - 1 &&
		                  (Modes::refresh1616(f[fn - 1].t) >> 16) >= 143;
		failures += check(sets && Modes::buildScaled(two, 3, f, Modes::MaxScaledAll) == Modes::MaxScaled,
		                  "scaled: with the 144 Hz base: %zu frames, the last %u Hz", fn, Modes::refresh1616(f[fn - 1].t) >> 16);
	}

	FakeBackend fb;
	fb.w = 6720, fb.h = 3780, fb.pitch = 6720 * 4;
	Ndrv::Translator tr;
	tr.init(table, 3, 2, nullptr, 0, fb.backend());
	tr.setScaled(s, n);
	int32_t ret = 0;
	Ndrv::VDResolutionInfoRec res {};
	res.csPreviousDisplayModeID = Ndrv::kDisplayModeIDFindFirst;
	size_t walked = 0;
	uint32_t lastW = 0;
	while (tr.status(Ndrv::cscGetNextResolution, &res, ret) && ret == Ndrv::kSuccess && res.csDisplayModeID > 0 && walked < 12) {
		lastW = res.csHorizontalPixels;
		walked++;
		res.csPreviousDisplayModeID = res.csDisplayModeID;
	}
	failures += check(walked == 9 && lastW == 6720, "scaled: %zu modes listed, the last %u wide", walked, lastW);
	failures += check(tr.modeCount() == 3, "scaled: they count as the head's own modes");
	uint32_t w = 0, h = 0;
	failures += check(!tr.scaledFrame(w, h), "scaled: the boot mode reads as scaled");
	Ndrv::VDSwitchInfoRec sw {};
	sw.csData = tr.idFor(s[2]);
	sw.csMode = Ndrv::kDepthMode1;
	failures += check(tr.control(Ndrv::cscSwitchMode, &sw, ret) && ret == Ndrv::kSuccess && fb.switches == 1, "scaled: the switch to 5120x2880");
	failures += check(tr.scaledFrame(w, h) && w == 5120 && h == 2880, "scaled: the frame is %ux%u", w, h);
	sw = {};
	sw.csData = tr.idFor(table[2]);
	sw.csMode = Ndrv::kDepthMode1;
	failures += check(tr.control(Ndrv::cscSwitchMode, &sw, ret) && ret == Ndrv::kSuccess && !tr.scaledFrame(w, h), "scaled: back to a real mode");
	{   // HDR (docs/hdr-plan.md): a twin below the base runs as a frame of its size on the base mode; the base's own twin as itself
		Ndrv::Translator ht;
		ht.init(table, 3, 2, nullptr, 0, fb.backend());
		ht.hdr = true;
		Ndrv::VDSwitchInfoRec hs {};
		hs.csMode = Ndrv::kDepthMode1;
		hs.csData = ht.idFor(table[2]);
		const bool real = ht.control(Ndrv::cscSwitchMode, &hs, ret) && ret == Ndrv::kSuccess &&
		                  fb.lastSwitch.source != Modes::SourceScaled && !ht.scaledFrame(w, h);
		const int before = fb.switches;
		hs.csData = ht.idFor(table[2]) | Ndrv::Translator::kHdrIdBit;
		const bool twin = ht.control(Ndrv::cscSwitchMode, &hs, ret) && ret == Ndrv::kSuccess && fb.switches == before + 1 &&
		                  fb.lastSwitch.source == Modes::SourceScaled && fb.lastSwitch.t.hActive == 1920 &&
		                  ht.scaledFrame(w, h) && w == 1920 && h == 1080;
		Ndrv::VDDetailedTimingRec dt {};
		dt.csDisplayModeID = hs.csData;
		const bool listed = ht.status(Ndrv::cscGetDetailedTiming, &dt, ret) && ret == Ndrv::kSuccess &&
		                    dt.csHorizontalActive == 1920 && dt.csPixelClock == table[2].t.pixelClockKHz * 1000ull;
		hs.csData = ht.idFor(table[1]) | Ndrv::Translator::kHdrIdBit;
		const bool native = ht.control(Ndrv::cscSwitchMode, &hs, ret) && ret == Ndrv::kSuccess &&
		                    fb.lastSwitch.source != Modes::SourceScaled && fb.lastSwitch.t.hActive == 3840 && !ht.scaledFrame(w, h);
		failures += check(real && twin && listed && native, "scaled: HDR twins: real %d, twin %d, listed %d, native %d", real, twin,
		                  listed, native);
		// a "looks like" frame's HDR twin: listed, described as HDR10, switched to as the frame
		ht.setScaled(s, n);
		const int32_t looks = ht.idFor(s[2]) | Ndrv::Translator::kHdrIdBit;
		Ndrv::VDResolutionInfoRec lr {};
		lr.csPreviousDisplayModeID = Ndrv::kDisplayModeIDFindFirst;
		bool seen = false;
		for (int k = 0; k < 40 && ht.status(Ndrv::cscGetNextResolution, &lr, ret) && ret == Ndrv::kSuccess && lr.csDisplayModeID > 0; k++) {
			seen = seen || lr.csDisplayModeID == looks;
			lr.csPreviousDisplayModeID = lr.csDisplayModeID;
		}
		Ndrv::VDDetailedTimingRec lt {};
		lt.csDisplayModeID = looks;
		const bool described = ht.status(Ndrv::cscGetDetailedTiming, &lt, ret) && ret == Ndrv::kSuccess && lt.csHorizontalActive == 5120 &&
		                       lt.csDynamicRange == Ndrv::kRangeDynamicHDR10;
		hs.csData = looks;
		const bool ran = ht.control(Ndrv::cscSwitchMode, &hs, ret) && ret == Ndrv::kSuccess && ht.scaledFrame(w, h) && w == 5120 &&
		                 h == 2880 && fb.hdrOn;
		failures += check(seen && described && ran, "scaled: a looks-like frame's HDR twin: listed %d, described %d, runs %d", seen,
		                  described, ran);
	}
	{   // HDR twins below the base run on the base of their refresh, and the refresh is set on the timing that runs (the base's)
		const Modes::Mode vt[] = { mode(1, 3840, 2160, 60000), mode(2, 3840, 2160, 144000), mode(3, 2560, 1440, 144000),
		                           mode(4, 2560, 1440, 60000) };
		FakeBackend vb;
		vb.w = 3840, vb.h = 2160, vb.pitch = 3840 * 4;
		Ndrv::Translator vr;
		vr.init(vt, 4, 1, nullptr, 0, vb.backend());
		vr.hdr = true;
		vr.adaptiveSync = true;
		Ndrv::VDDetailedTimingRec slot {};
		slot.csTimingSize = sizeof(slot);
		slot.csDisplayModeID = 0x40000000;   // the first slot (Translator::kSlotIdBase)
		slot.csDisplayModeState = 0;         // kDMSModeReady
		slot.csDisplayModeAlias = 0x80001000;
		slot.csPixelClock = vt[2].t.pixelClockKHz * 1000ull;
		slot.csHorizontalActive = 2560, slot.csHorizontalBlanking = 160;
		slot.csVerticalActive = 1440, slot.csVerticalBlanking = 62;
		slot.csReserved2 = (1440 + 62) * 2;   // down to 48 Hz
		const bool installed = vr.control(Ndrv::cscSetDetailedTiming, &slot, ret) && ret == Ndrv::kSuccess;
		Ndrv::VDSwitchInfoRec vs {};
		vs.csMode = Ndrv::kDepthMode1;
		vs.csData = static_cast<int32_t>(0x80001000);
		const bool variable = vr.control(Ndrv::cscSwitchMode, &vs, ret) && ret == Ndrv::kSuccess && vb.refreshExt == slot.csReserved2 &&
		                      vb.lastRefresh.t.vActive == 1440;
		vs.csData = vr.idFor(vt[2]) | Ndrv::Translator::kHdrIdBit;
		const uint32_t vRun = 2160 + 62;
		const bool twin = vr.control(Ndrv::cscSwitchMode, &vs, ret) && ret == Ndrv::kSuccess && vb.lastSwitch.refreshMilliHz == 144000 &&
		                  vb.lastRefresh.t.vActive == 2160 && vb.lastRefresh.refreshMilliHz == 144000 && vb.refreshExt == 0;
		const uint32_t carried = vb.refreshExt;
		vs.csData = vr.idFor(vt[2]);   // HDR off: the fixed mode, still fixed
		const bool fixed = vr.control(Ndrv::cscSwitchMode, &vs, ret) && ret == Ndrv::kSuccess && vb.refreshExt == 0;
		vs.csData = vr.idFor(vt[2]) | Ndrv::Translator::kHdrIdBit;   // and from the fixed mode the twin stays fixed
		const int calls = vb.refreshCalls;
		const bool twinFixed = vr.control(Ndrv::cscSwitchMode, &vs, ret) && ret == Ndrv::kSuccess && vb.refreshCalls == calls;
		vs.csData = vr.idFor(vt[3]) | Ndrv::Translator::kHdrIdBit;   // the 60 Hz twin on the 60 Hz base
		const bool sixty = vr.control(Ndrv::cscSwitchMode, &vs, ret) && ret == Ndrv::kSuccess && vb.lastSwitch.refreshMilliHz == 60000;
		failures += check(installed && variable && twin && fixed && twinFixed && sixty,
		                  "hdr base: installed %d, variable %d, twin on the 4K144 base and fixed %d (ext %u, %u lines), back to the mode %d, twin from fixed %d, 60 Hz base %d",
		                  installed, variable, twin, carried, vRun, fixed, twinFixed, sixty);
	}
	{   // driver-made variable modes (rdna4-vrrmodes=1): a copy of the top-refresh mode with the extension to the EDID's lowest
		// refresh (the Lenovo fixture: 48-144 Hz), with HDR its twin too; switching runs it variable, the plain mode fixed
		uint8_t ed[128];
		const bool edOk = hexToBytes(kLenovoEdidHex, ed, sizeof(ed));
		const Modes::Mode lt[] = { mode(1, 1920, 1080, 144000), mode(2, 1920, 1080, 60000) };
		FakeBackend lb;
		Ndrv::Translator lr;
		lr.init(lt, 2, 1, ed, sizeof(ed), lb.backend());
		lr.adaptiveSync = true;
		lr.vrrModes = true;
		const int32_t vid = lr.idFor(lt[0]) | Ndrv::Translator::kVrrIdBit;
		Ndrv::VDResolutionInfoRec rr {};
		rr.csPreviousDisplayModeID = Ndrv::kDisplayModeIDFindFirst;
		size_t listed = 0;
		bool sawVrr = false;
		while (lr.status(Ndrv::cscGetNextResolution, &rr, ret) && ret == Ndrv::kSuccess && rr.csDisplayModeID > 0 && listed < 10) {
			sawVrr = sawVrr || rr.csDisplayModeID == vid;
			listed++;
			rr.csPreviousDisplayModeID = rr.csDisplayModeID;
		}
		Ndrv::VDDetailedTimingRec dt {};
		dt.csDisplayModeID = vid;
		const uint32_t vTot = 1080 + 62, want = vTot * 3 - vTot;   // 144 -> 48 Hz: three times the lines
		const bool timing = lr.status(Ndrv::cscGetDetailedTiming, &dt, ret) && ret == Ndrv::kSuccess && dt.csReserved2 + 2 >= want &&
		                    dt.csReserved2 <= want + 2;
		Ndrv::VDSwitchInfoRec ls {};
		ls.csMode = Ndrv::kDepthMode1;
		ls.csData = vid;
		const bool on = lr.control(Ndrv::cscSwitchMode, &ls, ret) && ret == Ndrv::kSuccess && lb.refreshExt == dt.csReserved2;
		ls.csData = lr.idFor(lt[0]);
		const bool off = lr.control(Ndrv::cscSwitchMode, &ls, ret) && ret == Ndrv::kSuccess && lb.refreshExt == 0;
		lr.hdr = true;
		ls.csData = vid | Ndrv::Translator::kHdrIdBit;
		const bool hdrVrr = lr.control(Ndrv::cscSwitchMode, &ls, ret) && ret == Ndrv::kSuccess && lb.refreshExt == dt.csReserved2 &&
		                    lb.hdrOn;
		failures += check(edOk && listed == 3 && sawVrr && timing && on && off && hdrVrr,
		                  "vrrmodes: listed %zu (copy %d), extension %u (want %u), on %d, off %d, HDR twin variable %d", listed, sawVrr,
		                  dt.csReserved2, want, on, off, hdrVrr);
	}
	tr.init(table, 3, 2, nullptr, 0, fb.backend());
	sw = {};
	sw.csData = Ndrv::kBootModeId + static_cast<int32_t>(s[2].id);
	sw.csMode = Ndrv::kDepthMode1;
	failures += check(tr.control(Ndrv::cscSwitchMode, &sw, ret) && ret == Ndrv::kBadArgument, "scaled: init left the frames offered");
	return failures;
}

// Audio (docs/audio-plan.md): the endpoint's sink description encoded from a monitor's EDID (Audio::sinkFromEdid,
// Audio::sinkValue) as Linux writes it. The Samsung's must give DIG0's table values (made with its audio); the Lenovo's
// what Linux wrote for it (pipegen audio, PIPEGEN_AUDIO="ae30 65fe 097f07 01 LEN G25-10", on DIG1).
static int testAudio() {
	int failures = 0;
	uint8_t lenovo[256] {}, samsung[256] {};
	if (!hexToBytes(kLenovoEdidHex, lenovo, 128))
		return check(false, "audio: Lenovo fixture");
	const auto cta = [](uint8_t *b, const uint8_t (&sad)[3]) {
		const uint8_t blocks[] = { 0x23, sad[0], sad[1], sad[2], 0x83, 0x01, 0x00, 0x00 };   // audio, speaker allocation
		b[0] = 0x02, b[1] = 0x03, b[2] = 4 + sizeof(blocks);
		memcpy(b + 4, blocks, sizeof(blocks));
	};
	cta(lenovo + 128, { 0x09, 0x7f, 0x07 });
	memcpy(samsung, lenovo, 128);
	const uint8_t ids[4] = { 0x4c, 0x2d, 0x6f, 0xe0 };
	memcpy(samsung + 8, ids, 4);
	for (size_t d = 54; d + 18 <= 126; d += 18)
		if (samsung[d + 3] == 0xfc)
			memcpy(samsung + d + 5, "Odyssey G70D\n", 13);
	cta(samsung + 128, { 0x09, 0x07, 0x07 });

	for (int d = 0; d < 4; d++) {   // DCCG_AUDIO_DTO1_MODULE (DMU segment 1, 0xaf): DPREFCLK, never 0 (a stopped DTO: no sound)
		uint32_t module = 0;
		for (size_t i = 0; i < Audio::kDigCount[d]; i++)
			if (Audio::kDigSteps[d][i].seg == 1 && Audio::kDigSteps[d][i].reg == 0xaf)
				module = Audio::kDigSteps[d][i].value;
		failures += check(module == 7200000, "audio: DIG%d DP audio DTO module %u (720 MHz DPREFCLK)", d, module);
	}

	Audio::Sink s {};
	failures += check(Audio::sinkFromEdid(samsung, sizeof(samsung), s) && s.sadCount == 1 && !strcmp(s.name, "Odyssey G70D") &&
	                  s.manufacturer == 0x2d4c && s.speakers == 1, "audio: Samsung sink %s, %u SADs", s.name, s.sadCount);
	uint32_t index = 0, checked = 0, wrong = 0;
	for (size_t i = 0; i < Audio::kDigCount[0]; i++) {
		const Audio::Step &st = Audio::kDigSteps[0][i];
		uint32_t v = 0;
		if (st.seg == 2 && st.reg == Audio::kEndpointIndex[0])
			index = st.value;
		else if (st.seg == 2 && st.reg == Audio::kEndpointIndex[0] + 1 && Audio::sinkValue(index, s, v)) {
			checked++;
			if ((v & st.mask) != st.value) {
				wrong++;
				fprintf(stderr, "  audio: Samsung 0x%02x: 0x%08x, Linux 0x%08x\n", index, v & st.mask, st.value);
			}
		}
	}
	failures += check(checked == 21 && !wrong, "audio: Samsung, %u sink registers, %u not Linux's", checked, wrong);

	static const struct { uint32_t index, mask, value; } kLenovo[] = {
		{ 0x25, 0x0307007f, 0x00020001 }, { 0x27, 0x00000040, 0x00000000 }, { 0x28, 0xffffffff, 0x7f077f01 },
		{ 0x29, 0xffffffff, 0 }, { 0x2a, 0xffffffff, 0 }, { 0x2b, 0xffffffff, 0 }, { 0x2c, 0xffffffff, 0 },
		{ 0x2d, 0xffffffff, 0 }, { 0x2e, 0xffffffff, 0 }, { 0x2f, 0xffffffff, 0 }, { 0x31, 0xffffffff, 0 },
		{ 0x32, 0xffffffff, 0 }, { 0x33, 0xffffffff, 0 }, { 0x35, 0xffffffff, 0 }, { 0x3a, 0xffffffff, 0x65feae30 },
		{ 0x3b, 0xffffffff, 0x0000000b }, { 0x3e, 0xffffffff, 0x204e454c }, { 0x3f, 0xffffffff, 0x2d353247 },
		{ 0x40, 0xffffffff, 0x00003031 }, { 0x41, 0xffffffff, 0 }, { 0x42, 0xffffffff, 0 },
	};
	failures += check(Audio::sinkFromEdid(lenovo, sizeof(lenovo), s) && !strcmp(s.name, "LEN G25-10"), "audio: Lenovo sink %s", s.name);
	wrong = 0;
	for (const auto &e : kLenovo) {
		uint32_t v = 0;
		if (!Audio::sinkValue(e.index, s, v) || (v & e.mask) != e.value) {
			wrong++;
			fprintf(stderr, "  audio: Lenovo 0x%02x: 0x%08x, Linux 0x%08x\n", e.index, v & e.mask, e.value);
		}
	}
	failures += check(!wrong, "audio: Lenovo, %u of 21 sink registers not Linux's", wrong);
	failures += check(Audio::kEndpointIndex[1] == 0x038c && Audio::kDigCount[1] && Audio::kInitCount, "audio: tables");
	return failures;
}

static int testNdrv() {
	int failures = 0;

	// Record layouts (LP64; the kext build also static_asserts them against
	// the SDK types).
	failures += check(sizeof(Ndrv::VPBlock) == 44, "VPBlock size %zu", sizeof(Ndrv::VPBlock));
	failures += check(sizeof(Ndrv::VDSwitchInfoRec) == 32, "VDSwitchInfoRec size %zu",
	                  sizeof(Ndrv::VDSwitchInfoRec));
	failures += check(sizeof(Ndrv::VDTimingInfoRec) == 32, "VDTimingInfoRec size %zu",
	                  sizeof(Ndrv::VDTimingInfoRec));
	failures += check(sizeof(Ndrv::VDDisplayConnectInfoRec) == 24, "VDDisplayConnectInfoRec size %zu",
	                  sizeof(Ndrv::VDDisplayConnectInfoRec));
	failures += check(sizeof(Ndrv::VDResolutionInfoRec) == 40 &&
	                  offsetof(Ndrv::VDResolutionInfoRec, csResolutionFlags) == 24,
	                  "VDResolutionInfoRec size %zu", sizeof(Ndrv::VDResolutionInfoRec));
	failures += check(sizeof(Ndrv::VDVideoParametersInfoRec) == 32 &&
	                  offsetof(Ndrv::VDVideoParametersInfoRec, csVPBlockPtr) == 8,
	                  "VDVideoParametersInfoRec size %zu", sizeof(Ndrv::VDVideoParametersInfoRec));
	failures += check(sizeof(Ndrv::VDDDCBlockRec) == 144, "VDDDCBlockRec size %zu",
	                  sizeof(Ndrv::VDDDCBlockRec));
	failures += check(sizeof(Ndrv::VDDetailedTimingRec) == 160, "VDDetailedTimingRec size %zu",
	                  sizeof(Ndrv::VDDetailedTimingRec));

	// The VM test path of RDNA4Device::buildModeTable: Lenovo fixture, 1080p
	// console, the EDID's preferred timing as the live mode.
	uint8_t lenovo[128];
	if (!hexToBytes(kLenovoEdidHex, lenovo, sizeof(lenovo)))
		return failures + check(false, "Lenovo fixture is malformed");
	Modes::Limits lim { 1920, 1080, 340000 };
	Modes::Mode table[Modes::MaxModes];
	size_t n = Modes::build(lenovo, sizeof(lenovo), lim, table, Modes::MaxModes);
	Edid::DetailedTiming pref {};
	if (!Edid::preferredTiming(lenovo, sizeof(lenovo), pref))
		return failures + check(false, "Lenovo preferred timing");
	int bootIdx = Modes::match(table, n, pref);
	if (bootIdx < 0)
		bootIdx = Modes::ensure(table, n, Modes::MaxModes, pref, Modes::SourceBoot);
	if (bootIdx < 0 || n < 2)
		return failures + check(false, "Lenovo table: %zu modes, boot %d", n, bootIdx);
	const uint32_t bootId = table[bootIdx].id;

	FakeBackend fb;
	Ndrv::Translator tr;
	tr.init(table, n, bootId, lenovo, sizeof(lenovo), fb.backend());
	int32_t ret = 0;

	// Mode list: FindFirst walks every table entry once, boot mode as 100.
	Ndrv::VDResolutionInfoRec res {};
	res.csPreviousDisplayModeID = Ndrv::kDisplayModeIDFindFirst;
	size_t walked = 0;
	bool sawBoot = false, idsOk = true;
	while (tr.status(Ndrv::cscGetNextResolution, &res, ret) && ret == Ndrv::kSuccess &&
	       res.csDisplayModeID > 0 && walked <= n) {
		const Modes::Mode &m = table[walked];
		idsOk &= res.csDisplayModeID == tr.idFor(m) && res.csHorizontalPixels == m.t.hActive &&
		         res.csVerticalLines == m.t.vActive && res.csMaxDepthMode == Ndrv::kDepthMode1 &&
		         res.csRefreshRate == Modes::refresh1616(m.t);
		sawBoot |= res.csDisplayModeID == Ndrv::kBootModeId;
		idsOk &= res.csDisplayModeID == Ndrv::kBootModeId ||
		         (res.csDisplayModeID > Ndrv::kBootModeId && res.csDisplayModeID < 0x10000);
		res.csPreviousDisplayModeID = res.csDisplayModeID;
		walked++;
	}
	failures += check(walked == n && sawBoot && idsOk && ret == Ndrv::kSuccess &&
	                  res.csDisplayModeID == Ndrv::kDisplayModeIDNoMore,
	                  "ndrv: resolution walk %zu/%zu modes, boot %d, ids %d, end 0x%x", walked, n,
	                  sawBoot, idsOk, res.csDisplayModeID);
	res.csPreviousDisplayModeID = Ndrv::kDisplayModeIDCurrent;
	failures += check(tr.status(Ndrv::cscGetNextResolution, &res, ret) && ret == Ndrv::kSuccess &&
	                  res.csDisplayModeID == Ndrv::kBootModeId && res.csHorizontalPixels == 1920,
	                  "ndrv: kDisplayModeIDCurrent -> 0x%x", res.csDisplayModeID);
	res.csPreviousDisplayModeID = -4;   // kDisplayModeIDFindFirstProgrammable
	failures += check(tr.status(Ndrv::cscGetNextResolution, &res, ret) && ret == Ndrv::kBadArgument &&
	                  res.csDisplayModeID == Ndrv::kDisplayModeIDInvalid,
	                  "ndrv: programmable iteration not refused");
	res.csPreviousDisplayModeID = 99;
	failures += check(tr.status(Ndrv::cscGetNextResolution, &res, ret) && ret == Ndrv::kBadArgument,
	                  "ndrv: unknown previous mode not refused");

	// HDR (docs/hdr-plan.md): every table mode once more as an HDR10 twin, after the modes; the twins' timings say
	// 10 bpc, BT.2020, HDR10, the modes' 8 bpc, sRGB, SDR; a twin switches like its mode and is never the default.
	{
		Ndrv::Translator ht;
		ht.init(table, n, bootId, lenovo, sizeof(lenovo), fb.backend());
		ht.hdr = true;
		Ndrv::VDResolutionInfoRec hr {};
		hr.csPreviousDisplayModeID = Ndrv::kDisplayModeIDFindFirst;
		size_t seen = 0;
		bool twinsOk = true;
		while (ht.status(Ndrv::cscGetNextResolution, &hr, ret) && ret == Ndrv::kSuccess && hr.csDisplayModeID > 0 &&
		       seen <= 2 * n) {
			const bool twin = seen >= n;
			const Modes::Mode &m = table[twin ? seen - n : seen];
			Ndrv::VDDetailedTimingRec dt {};
			dt.csDisplayModeID = hr.csDisplayModeID;
			twinsOk &= hr.csDisplayModeID == (twin ? ht.idFor(m) | Ndrv::Translator::kHdrIdBit : ht.idFor(m)) &&
			           hr.csHorizontalPixels == m.t.hActive &&
			           ht.status(Ndrv::cscGetDetailedTiming, &dt, ret) && ret == Ndrv::kSuccess &&
			           dt.csHorizontalActive == m.t.hActive && dt.csPixelEncoding == 0x01 &&
			           dt.csBitsPerColorComponent == (twin ? 0x04 : 0x02) &&
			           dt.csColorimetry == (twin ? 0x100 : 0x02) && dt.csDynamicRange == (twin ? 0x02 : 0x01);
			hr.csPreviousDisplayModeID = hr.csDisplayModeID;
			seen++;
		}
		failures += check(seen == 2 * n && twinsOk && hr.csDisplayModeID == Ndrv::kDisplayModeIDNoMore,
		                  "ndrv: HDR walk %zu/%zu entries, twins %d, end 0x%x", seen, 2 * n, twinsOk, hr.csDisplayModeID);
		const int32_t bootTwin = Ndrv::kBootModeId | Ndrv::Translator::kHdrIdBit;
		Ndrv::VDTimingInfoRec ti {};
		ti.csTimingMode = bootTwin;
		Ndrv::VDSwitchInfoRec sw {};
		sw.csData = bootTwin;
		sw.csMode = Ndrv::kDepthMode1;
		const int hdrBefore = fb.hdrCalls;
		failures += check(ht.status(Ndrv::cscGetModeTiming, &ti, ret) && ret == Ndrv::kSuccess &&
		                  !(ti.csTimingFlags & Ndrv::kDisplayModeDefaultFlag) &&
		                  ht.control(Ndrv::cscSwitchMode, &sw, ret) && ret == Ndrv::kSuccess &&
		                  ht.currentModeId() == bootTwin && fb.hdrOn && fb.hdrCalls == hdrBefore + 1,
		                  "ndrv: HDR twin of the boot mode: flags 0x%x, switch 0x%x, hdr %d", ti.csTimingFlags, ret, fb.hdrOn);
		sw.csData = Ndrv::kBootModeId;
		failures += check(ht.control(Ndrv::cscSwitchMode, &sw, ret) && ret == Ndrv::kSuccess && !fb.hdrOn &&
		                  fb.hdrCalls == hdrBefore + 2, "ndrv: back from the HDR twin: hdr %d", fb.hdrOn);
		uint32_t sdp[9];
		Hdr::staticMetadataSdp(sdp);
		failures += check(sdp[0] == 0x4c1d8700 && sdp[1] == 0x00021a01 && !sdp[2] && !sdp[8],
		                  "hdr: static metadata SDP 0x%08x 0x%08x", sdp[0], sdp[1]);
		Hdr::vscBt2020Sdp(sdp);   // Linux's rev 5 header; DB16 0x06 (RGB, BT.2020 RGB), DB17 0x01 (8 bpc, full range)
		failures += check(sdp[0] == 0x13050700 && sdp[5] == 0x00000106 && !sdp[1] && !sdp[4] && !sdp[6],
		                  "hdr: VSC SDP 0x%08x 0x%08x", sdp[0], sdp[5]);
		// Edid::takesPq: a CTA block with an HDR Static Metadata block whose EOTFs include PQ (the Samsung's bytes).
		uint8_t pq[256] {};
		memcpy(pq, lenovo, 128);
		const uint8_t cta[] = { 0x02, 0x03, 0x0a, 0x00, 0xe5, 0x06, 0x05, 0x01, 0x60, 0x5b };
		memcpy(pq + 128, cta, sizeof(cta));
		auto fixSum = [&pq] {
			uint8_t sum = 0;
			for (size_t i = 128; i < 255; i++)
				sum = static_cast<uint8_t>(sum + pq[i]);
			pq[255] = static_cast<uint8_t>(0x100 - sum);
		};
		fixSum();
		const bool withPq = Edid::takesPq(pq, sizeof(pq));
		const bool sdrOnly = Edid::takesPq(lenovo, sizeof(lenovo));
		pq[134] = 0x01;   // traditional SDR only
		fixSum();
		failures += check(withPq && !sdrOnly && !Edid::takesPq(pq, sizeof(pq)), "edid: takesPq %d, Lenovo %d", withPq,
		                  sdrOnly);
	}

	// Pick a non-boot mode for the per-mode checks.
	const Modes::Mode *other = nullptr;
	for (size_t i = 0; i < n && !other; i++)
		if (table[i].id != bootId)
			other = &table[i];
	const int32_t otherId = tr.idFor(*other);

	// Video parameters: boot pitch, the mode's size, 32 bpp direct.
	Ndrv::VPBlock vp;
	memset(&vp, 0xa5, sizeof(vp));
	Ndrv::VDVideoParametersInfoRec vpr {};
	vpr.csDisplayModeID = otherId;
	vpr.csDepthMode = Ndrv::kDepthMode1;
	vpr.csVPBlockPtr = &vp;
	failures += check(tr.status(Ndrv::cscGetVideoParameters, &vpr, ret) && ret == Ndrv::kSuccess &&
	                  vp.vpBounds.right == other->t.hActive && vp.vpBounds.bottom == other->t.vActive &&
	                  vp.vpBounds.left == 0 && vp.vpRowBytes == fb.pitch && vp.vpPixelSize == 32 &&
	                  vp.vpPixelType == Ndrv::kRGBDirectPixels && vp.vpCmpCount == 3 &&
	                  vp.vpCmpSize == 8 && vp.vpPlaneBytes == 0,
	                  "ndrv: video parameters for mode %d", otherId);
	vpr.csDepthMode = Ndrv::kDepthMode1 + 1;
	failures += check(tr.status(Ndrv::cscGetVideoParameters, &vpr, ret) && ret == Ndrv::kBadArgument,
	                  "ndrv: second depth not refused");

	// Mode timing: valid + safe everywhere, default on the boot mode only
	// (without "safe", macOS 26 scales the default mode instead of switching).
	Ndrv::VDTimingInfoRec ti {};
	ti.csTimingMode = Ndrv::kBootModeId;
	failures += check(tr.status(Ndrv::cscGetModeTiming, &ti, ret) && ret == Ndrv::kSuccess &&
	                  ti.csTimingFormat == Ndrv::kDeclROMtables &&
	                  ti.csTimingFlags == (Ndrv::kDisplayModeValidFlag | Ndrv::kDisplayModeSafeFlag |
	                                       Ndrv::kDisplayModeDefaultFlag),
	                  "ndrv: boot mode timing flags 0x%x", ti.csTimingFlags);
	ti.csTimingMode = otherId;
	failures += check(tr.status(Ndrv::cscGetModeTiming, &ti, ret) && ret == Ndrv::kSuccess &&
	                  ti.csTimingFlags == (Ndrv::kDisplayModeValidFlag | Ndrv::kDisplayModeSafeFlag),
	                  "ndrv: mode %d timing flags 0x%x", otherId, ti.csTimingFlags);

	// Detailed timing mirrors the table entry.
	Ndrv::VDDetailedTimingRec dt {};
	dt.csTimingSize = sizeof(dt);
	dt.csDisplayModeID = Ndrv::kBootModeId;
	const Edid::DetailedTiming &bt = table[bootIdx].t;
	failures += check(tr.status(Ndrv::cscGetDetailedTiming, &dt, ret) && ret == Ndrv::kSuccess &&
	                  dt.csPixelClock == 148500000ull && dt.csHorizontalActive == 1920 &&
	                  dt.csHorizontalBlanking == bt.hBlank && dt.csHorizontalSyncOffset == bt.hSyncOffset &&
	                  dt.csHorizontalSyncPulseWidth == bt.hSyncWidth && dt.csVerticalActive == 1080 &&
	                  dt.csVerticalBlanking == bt.vBlank && dt.csVerticalSyncOffset == bt.vSyncOffset &&
	                  dt.csVerticalSyncPulseWidth == bt.vSyncWidth &&
	                  dt.csHorizontalSyncConfig == (bt.hSyncPositive ? 1u : 0u) &&
	                  dt.csDisplayModeID == Ndrv::kBootModeId && dt.csTimingSize == sizeof(dt),
	                  "ndrv: detailed timing of the boot mode (%llu Hz)",
	                  static_cast<unsigned long long>(dt.csPixelClock));
	dt = Ndrv::VDDetailedTimingRec {};
	dt.csDisplayModeID = -5;   // kDisplayModeIDBootProgrammable
	failures += check(tr.status(Ndrv::cscGetDetailedTiming, &dt, ret) && ret == Ndrv::kBadArgument,
	                  "ndrv: boot-programmable detailed timing not refused");

	// Current mode: boot, physical base with the low bit set, page 1.
	Ndrv::VDSwitchInfoRec sw {};
	failures += check(tr.status(Ndrv::cscGetCurMode, &sw, ret) && ret == Ndrv::kSuccess &&
	                  sw.csData == Ndrv::kBootModeId && sw.csMode == Ndrv::kDepthMode1 &&
	                  sw.csPage == 1 && sw.csBaseAddr == (1 | fb.base),
	                  "ndrv: current mode 0x%x base 0x%llx", sw.csData,
	                  static_cast<unsigned long long>(sw.csBaseAddr));

	// Connection and EDID.
	Ndrv::VDDisplayConnectInfoRec ci {};
	const uint32_t ddc = Ndrv::kReportsDDCConnection | Ndrv::kHasDDCConnection;
	failures += check(tr.status(Ndrv::cscGetConnection, &ci, ret) && ret == Ndrv::kSuccess &&
	                  (ci.csConnectFlags & ddc) == ddc, "ndrv: connection flags 0x%x",
	                  ci.csConnectFlags);
	// Nothing on the connector: the connection is inactive and has no DDC
	// block, which is what takes IONDRVFramebuffer offline; and back.
	Ndrv::VDDDCBlockRec gone {};
	gone.ddcBlockNumber = 1;
	tr.setConnected(false);
	failures += check(tr.status(Ndrv::cscGetConnection, &ci, ret) && ret == Ndrv::kSuccess &&
	                  (ci.csConnectFlags & (Ndrv::kConnectionInactive | Ndrv::kHasDDCConnection)) ==
	                  Ndrv::kConnectionInactive && !tr.status(Ndrv::cscGetDDCBlock, &gone, ret),
	                  "ndrv: disconnected: connection flags 0x%x", ci.csConnectFlags);
	tr.setConnected(true);
	failures += check(tr.status(Ndrv::cscGetConnection, &ci, ret) && (ci.csConnectFlags & ddc) == ddc &&
	                  !(ci.csConnectFlags & Ndrv::kConnectionInactive), "ndrv: reconnected: flags 0x%x",
	                  ci.csConnectFlags);
	// The Lenovo base block announces a CTA extension the fixture (like the
	// VM build's fake EDID) does not carry: the count is trimmed to what is
	// cached, with a fixed checksum, and the rest is served unchanged.
	Ndrv::VDDDCBlockRec ddcRec {};
	ddcRec.ddcBlockNumber = 1;
	failures += check(tr.status(Ndrv::cscGetDDCBlock, &ddcRec, ret) && ret == Ndrv::kSuccess &&
	                  lenovo[126] == 1 && memcmp(ddcRec.ddcBlockData, lenovo, 126) == 0 &&
	                  ddcRec.ddcBlockData[126] == 0 && Edid::blockChecksumOk(ddcRec.ddcBlockData),
	                  "ndrv: EDID block 1 (extension count %u)", ddcRec.ddcBlockData[126]);
	ddcRec.ddcBlockNumber = 2;
	failures += check(tr.status(Ndrv::cscGetDDCBlock, &ddcRec, ret) && ret == Ndrv::kBadArgument,
	                  "ndrv: EDID block 2 of a 128-byte EDID not refused");

	// An EDID that matches what was read is served byte for byte.
	uint8_t plain[128];
	memcpy(plain, lenovo, sizeof(plain));
	plain[126] = 0;
	fixChecksum(plain);
	Ndrv::Translator tr2;
	tr2.init(table, n, bootId, plain, sizeof(plain), fb.backend());
	ddcRec.ddcBlockNumber = 1;
	failures += check(tr2.status(Ndrv::cscGetDDCBlock, &ddcRec, ret) && ret == Ndrv::kSuccess &&
	                  memcmp(ddcRec.ddcBlockData, plain, 128) == 0,
	                  "ndrv: complete EDID not served unchanged");

	// The boot ID refers to the console even when the firmware stretches it onto QHD.
	Edid::DetailedTiming wire {241500, 2560, 160, 48, 32, 1440, 41, 3, 5, true, false, false}, hd {};
	Edid::vicTiming(16, hd);
	Modes::Mode stretched[] = {
		{1, wire, wire.refreshMilliHz(), true, Modes::SourceDtd},
		{2, hd, hd.refreshMilliHz(), false, Modes::SourceVic}
	};
	failures += check(Modes::stretchedConsole(stretched, 2, 1920, 1080, wire) == 1 &&
	                  Modes::stretchedConsole(stretched, 1, 1920, 1080, wire) == -1 &&
	                  Modes::stretchedConsole(stretched, 2, 2560, 1440, wire) == -1,
	                  "ndrv: 1080p boot surface and QHD wire mode have distinct IDs");
	stretched[1].refreshMilliHz = 120000;
	failures += check(Modes::stretchedConsole(stretched, 2, 1920, 1080, wire) == -1,
	                  "ndrv: a 120 Hz mode cannot describe the 60 Hz console");

	// A DP monitor with its DisplayID timing past the CTA extension.
	uint8_t extended[512] {};
	memcpy(extended, plain, 128);
	extended[126] = 3;
	extended[128] = 0x02;
	extended[256] = extended[384] = 0x70;
	extended[385] = 0x20;
	for (size_t offset = 0; offset < sizeof(extended); offset += 128)
		fixChecksum(extended + offset);
	tr2.init(table, n, bootId, extended, sizeof(extended), fb.backend());
	for (unsigned block = 1; block <= 4; ++block) {
		ddcRec.ddcBlockNumber = block;
		failures += check(tr2.status(Ndrv::cscGetDDCBlock, &ddcRec, ret) && ret == Ndrv::kSuccess &&
		                  !memcmp(ddcRec.ddcBlockData, extended + (block - 1) * 128, 128),
		                  "ndrv: full DP EDID block %u", block);
	}
	extended[258] ^= 1;
	tr2.init(table, n, bootId, extended, sizeof(extended), fb.backend());
	ddcRec.ddcBlockNumber = 1;
	failures += check(tr2.status(Ndrv::cscGetDDCBlock, &ddcRec, ret) && ret == Ndrv::kSuccess &&
	                  ddcRec.ddcBlockData[126] == 1 && Edid::blockChecksumOk(ddcRec.ddcBlockData),
	                  "ndrv: truncated DP EDID reports the valid prefix");
	ddcRec.ddcBlockNumber = 3;
	failures += check(tr2.status(Ndrv::cscGetDDCBlock, &ddcRec, ret) && ret == Ndrv::kBadArgument,
	                  "ndrv: invalid extension excluded");

	// Mode switch: a refused switch keeps the current mode.
	fb.switchRet = Ndrv::kUnsupported;
	sw = Ndrv::VDSwitchInfoRec {};
	sw.csData = otherId;
	sw.csMode = Ndrv::kDepthMode1;
	failures += check(tr.control(Ndrv::cscSwitchMode, &sw, ret) && ret == Ndrv::kUnsupported &&
	                  tr.currentModeId() == Ndrv::kBootModeId && fb.switches == 1,
	                  "ndrv: refused switch");
	fb.switchRet = Ndrv::kSuccess;
	failures += check(tr.control(Ndrv::cscSwitchMode, &sw, ret) && ret == Ndrv::kSuccess &&
	                  tr.currentModeId() == otherId && sw.csBaseAddr == (1 | fb.base) &&
	                  fb.switches == 2, "ndrv: switch to mode %d", otherId);
	Ndrv::VDSwitchInfoRec cur {};
	failures += check(tr.status(Ndrv::cscGetCurMode, &cur, ret) && cur.csData == otherId,
	                  "ndrv: current mode after switch 0x%x", cur.csData);
	failures += check(tr.control(Ndrv::cscSwitchMode, &sw, ret) && ret == Ndrv::kSuccess &&
	                  fb.switches == 2, "ndrv: switch to the current mode reprogrammed");
	sw.csData = 99;
	failures += check(tr.control(Ndrv::cscSwitchMode, &sw, ret) && ret == Ndrv::kBadArgument,
	                  "ndrv: switch to an unknown mode not refused");

	// DPMS: capabilities, off, state, on.
	Ndrv::VDSyncInfoRec sy { 0xff, 0 };
	failures += check(tr.status(Ndrv::cscGetSync, &sy, ret) && ret == Ndrv::kSuccess &&
	                  sy.csMode == Ndrv::kDPMSSyncMask, "ndrv: sync capabilities 0x%x", sy.csMode);
	sy = { Ndrv::kDPMSSyncOff, Ndrv::kDPMSSyncMask };
	failures += check(tr.control(Ndrv::cscSetSync, &sy, ret) && ret == Ndrv::kSuccess &&
	                  fb.powerCalls == 1 && !fb.powerOn, "ndrv: DPMS off");
	sy = { 0, 0 };
	failures += check(tr.status(Ndrv::cscGetSync, &sy, ret) && sy.csMode == Ndrv::kDPMSSyncOff,
	                  "ndrv: sync state 0x%x after off", sy.csMode);
	sy = { Ndrv::kDPMSSyncOff, Ndrv::kDPMSSyncMask };
	tr.control(Ndrv::cscSetSync, &sy, ret);
	failures += check(fb.powerCalls == 1, "ndrv: repeated DPMS off reached the backend");
	sy = { Ndrv::kDPMSSyncOn, Ndrv::kDPMSSyncMask };
	failures += check(tr.control(Ndrv::cscSetSync, &sy, ret) && fb.powerCalls == 2 && fb.powerOn,
	                  "ndrv: DPMS on");

	// Everything else stays with IOBootNDRV.
	failures += check(!tr.status(8 /* cscGetGamma */, &sy, ret) &&
	                  !tr.control(3 /* cscSetEntries */, &sy, ret) &&
	                  !tr.status(Ndrv::cscGetCurMode, nullptr, ret),
	                  "ndrv: answered a request it does not own");

	// Without a mode table only the connection, EDID and sync requests are
	// answered.
	Ndrv::Translator none;
	none.init(table, 0, bootId, lenovo, sizeof(lenovo), fb.backend());
	failures += check(!none.status(Ndrv::cscGetNextResolution, &res, ret) &&
	                  !none.status(Ndrv::cscGetCurMode, &cur, ret) &&
	                  !none.control(Ndrv::cscSwitchMode, &sw, ret) &&
	                  none.status(Ndrv::cscGetDDCBlock, &ddcRec, ret),
	                  "ndrv: empty mode table not passed through");

	// A head with no IOBootNDRV behind it: the fallback replies and where its
	// surface goes.
	failures += check(Ndrv::bootReply(false, Ndrv::cscSetEntries) == Ndrv::kSuccess &&
	                  Ndrv::bootReply(false, Ndrv::cscSetGamma) == Ndrv::kSuccess &&
	                  Ndrv::bootReply(true, Ndrv::cscSetGamma) == Ndrv::kUnsupported &&
	                  Ndrv::bootReply(false, Ndrv::cscSetSync) == Ndrv::kUnsupported,
	                  "ndrv: boot fallback replies");
	const uint64_t kBar = 0x840000000ull, kMiB = 1ull << 20;
	const uint64_t k4k = 3840ull * 2160 * 4, k1080 = 1920ull * 1080 * 4, k720 = 1280ull * 720 * 4;
	Ndrv::Surface spare {};
	// A 4K console ends inside MiB 31; one clear MiB after it puts the surface at MiB 33.
	failures += check(Ndrv::spareSurface(kBar, k4k, kBar, 256 * kMiB, 1920, 1080, spare) &&
	                  spare.physBase == kBar + 33 * kMiB && spare.rowBytes == 7680 &&
	                  spare.width == 1920 && spare.height == 1080,
	                  "ndrv: spare surface behind a 4K console at 0x%llx",
	                  static_cast<unsigned long long>(spare.physBase));
	// A 16 MiB range (the VM): 1080p console, surface at MiB 9; 1080p does not fit, 720p does.
	// With the compute bring-up the range ends at the compute pool's floor (128 MiB): a 4K surface still fits
	// behind a 4K console, and nothing may reach past the floor.
	failures += check(Ndrv::spareSurface(kBar, k4k, kBar, 128 * kMiB, 3840, 2160, spare) &&
	                  spare.physBase + k4k + 128 <= kBar + 128 * kMiB &&
	                  !Ndrv::spareSurface(kBar, 96 * kMiB, kBar, 128 * kMiB, 3840, 2160, spare),
	                  "ndrv: a second display's surface below the compute pool: ends at +0x%llx",
	                  (unsigned long long)(spare.physBase + k4k + 128 - kBar));
	failures += check(!Ndrv::spareSurface(kBar, k1080, kBar, 16 * kMiB, 1920, 1080, spare) &&
	                  Ndrv::spareSurface(kBar, k1080, kBar, 16 * kMiB, 1280, 720, spare) &&
	                  spare.physBase == kBar + 9 * kMiB,
	                  "ndrv: spare surface in a 16 MiB range");
	// Alienware, 1080p GOP and a separate 3840-pitch primary plane: the third offline head
	// starts at +110 MiB. A 1080p placeholder fits, but a future 4K mapping would cross compute.
	{
		const uint64_t limit = 128 * kMiB, primary = 148116 * 1024ull - 104 * kMiB;
		const uint64_t floor = primary + 2 * 34 * kMiB;
		failures += check(Ndrv::displayReservation(primary, 104 * kMiB, limit) == limit &&
		                  Ndrv::displayReservation(primary, 104 * kMiB, 256 * kMiB) == primary + 104 * kMiB &&
		                  !Ndrv::displayReservation(limit + 1, 104 * kMiB, limit),
		                  "ndrv: a large primary plane preserves the compute base and rejects an oversized plane");
		const bool fits = Ndrv::spareSurface(kBar, floor, kBar, limit, 1920, 1080, spare);
		const uint64_t start = spare.physBase - kBar;
		failures += check(fits && start == 110 * kMiB &&
		                  Ndrv::headMappingLength(start, limit, k1080, k4k) == limit - start &&
		                  !Ndrv::headMappingLength(start, limit, k4k, k4k) &&
		                  !Ndrv::headMappingLength(limit + 1, limit, k1080, k4k) &&
		                  !Ndrv::spareSurface(kBar, floor, kBar, limit, 3840, 2160, spare),
		                  "ndrv: offline head and its hot-plug modes stay below the 128 MiB compute window");
	}
	// The last byte counts (the surface plus the 128 bytes getApertureRange adds).
	failures += check(Ndrv::spareSurface(kBar, k1080, kBar, 9 * kMiB + k720 + 128, 1280, 720, spare) &&
	                  !Ndrv::spareSurface(kBar, k1080, kBar, 9 * kMiB + k720 + 127, 1280, 720, spare),
	                  "ndrv: spare surface exact fit");
	// A console outside the range, or larger than it, gives no surface.
	failures += check(!Ndrv::spareSurface(kBar - kMiB, k1080, kBar, 256 * kMiB, 1280, 720, spare) &&
	                  !Ndrv::spareSurface(kBar + 250 * kMiB, k1080, kBar, 256 * kMiB, 1280, 720, spare) &&
	                  !Ndrv::spareSurface(kBar, k1080, kBar, 256 * kMiB, 0, 720, spare),
	                  "ndrv: spare surface refuses a console outside the range");

	// Programmable timings (rdna4-vrr=1): the slots IONDRVFramebuffer installs EDID timings in, matched to the table.
	{
		Ndrv::Translator pt;
		FakeBackend pb;
		pt.adaptiveSync = true;
		pt.init(table, n, bootId, lenovo, sizeof(lenovo), pb.backend());
		Ndrv::VDResolutionInfoRec pr {};
		pr.csPreviousDisplayModeID = Ndrv::kDisplayModeIDFindFirstProgrammable;
		int32_t first = 0;
		size_t slots = 0;
		while (pt.status(Ndrv::cscGetNextResolution, &pr, ret) &&
		       ret == Ndrv::kSuccess && pr.csDisplayModeID > 0 && slots < 20) {
			first = first ? first : pr.csDisplayModeID;
			slots++;
			pr.csPreviousDisplayModeID = pr.csDisplayModeID;
		}
		failures += check(slots == 8 && pr.csDisplayModeID == Ndrv::kDisplayModeIDNoMore, "ndrv: %zu programmable slots", slots);
		Ndrv::VDDetailedTimingRec look {};
		look.csDisplayModeID = first;
		failures += check(pt.status(Ndrv::cscGetDetailedTiming, &look, ret) && ret == Ndrv::kSuccess &&
		                  look.csDisplayModeState == Ndrv::kDMSModeFree, "ndrv: a new slot is not free");
		// The other mode's timing under an arbitrary ID, with a variable-refresh extension, as CoreDisplay installs it.
		Ndrv::VDDetailedTimingRec set {};
		set.csDisplayModeID = otherId;
		failures += check(tr.status(Ndrv::cscGetDetailedTiming, &set, ret) && ret == Ndrv::kSuccess, "ndrv: other's timing");
		const uint32_t kAlias = 0x80001003;
		set.csTimingSize = sizeof(set);
		set.csDisplayModeID = first;
		set.csDisplayModeAlias = kAlias;
		set.csDisplayModeState = Ndrv::kDMSModeReady;
		set.csReserved2 = 1000;
		failures += check(pt.control(Ndrv::cscSetDetailedTiming, &set, ret) && ret == Ndrv::kSuccess, "ndrv: a table timing refused");
		look = {};
		look.csDisplayModeID = static_cast<int32_t>(kAlias);
		failures += check(pt.status(Ndrv::cscGetDetailedTiming, &look, ret) && ret == Ndrv::kSuccess &&
		                  look.csReserved2 == 1000 && look.csHorizontalActive == other->t.hActive &&
		                  look.csDisplayModeState == Ndrv::kDMSModeReady, "ndrv: the installed timing reads back wrong");
		Ndrv::VDSwitchInfoRec psw {};
		psw.csData = static_cast<int32_t>(kAlias);
		psw.csMode = Ndrv::kDepthMode1;
		failures += check(pt.control(Ndrv::cscSwitchMode, &psw, ret) && ret == Ndrv::kSuccess && pb.switches == 1 &&
		                  pt.currentModeId() == static_cast<int32_t>(kAlias) && pb.refreshCalls == 1 && pb.refreshExt == 1000,
		                  "ndrv: switch to the installed timing (variable refresh %d calls, %u lines)", pb.refreshCalls, pb.refreshExt);
		psw.csData = pt.idFor(*other);
		failures += check(pt.control(Ndrv::cscSwitchMode, &psw, ret) && ret == Ndrv::kSuccess && pb.switches == 1 &&
		                  pb.refreshCalls == 2 && pb.refreshExt == 0, "ndrv: the same mode by its table ID switched again or stayed variable");
		failures += check(pt.control(Ndrv::cscSwitchMode, &psw, ret) && ret == Ndrv::kSuccess && pb.refreshCalls == 2,
		                  "ndrv: a fixed mode asked for fixed refresh again");
		Ndrv::VDDetailedTimingRec odd = set;
		odd.csVerticalBlanking += 7;
		odd.csDisplayModeID = first + 1;
		failures += check(pt.control(Ndrv::cscSetDetailedTiming, &odd, ret) && ret == Ndrv::kBadArgument,
		                  "ndrv: a timing outside the table taken");
		Ndrv::VDDetailedTimingRec freeIt {};
		freeIt.csDisplayModeID = first;
		freeIt.csDisplayModeState = Ndrv::kDMSModeFree;
		psw.csData = static_cast<int32_t>(kAlias);
		failures += check(pt.control(Ndrv::cscSetDetailedTiming, &freeIt, ret) && ret == Ndrv::kSuccess &&
		                  pt.control(Ndrv::cscSwitchMode, &psw, ret) && ret == Ndrv::kBadArgument,
		                  "ndrv: a freed slot still switches");
		failures += check(!tr.control(Ndrv::cscSetDetailedTiming, &set, ret), "ndrv: slots without rdna4-vrr");
	}

	// Variable refresh as Linux programs it (src/drr_linux.inc), pipe 1 between 1125 and 3374 lines.
	{
		ModeSet::Step st[8];
		const size_t on = Drr::build(1, Drr::Phase::On, 1125, 3374, st, 8);
		failures += check(on == 4 && st[0].dword == 0x1bb1 && st[0].value == 3373 && st[0].op == ModeSet::Op::Write &&
		                  st[1].dword == 0x1bb0 && st[1].value == 1124 && st[2].dword == 0x1bb3 && st[2].op == ModeSet::Op::Update &&
		                  st[2].value == 0x00020003, "drr: pipe 1 on (%zu steps)", on);
		failures += check(Drr::build(1, Drr::Phase::Off, 0, 0, st, 8) == 3 && st[0].value == 0, "drr: pipe 1 off");
		failures += check(Drr::build(1, Drr::Phase::Trigger, 0, 0, st, 8) == 1 && st[0].dword == 0x1bbc && st[0].value == 1,
		                  "drr: pipe 1 trigger");
		failures += check(!Drr::trigger(1, st[0]), "drr: a fixed pipe triggered");
		Drr::setActive(1, true);
		failures += check(Drr::trigger(1, st[0]) && st[0].dword == 0x1bbc && !Drr::trigger(0, st[0]), "drr: the variable pipe's trigger");
		Drr::setActive(1, false);
		failures += check(!Drr::build(4, Drr::Phase::On, 1125, 3374, st, 8) && !Drr::build(1, Drr::Phase::On, 1125, 3374, st, 2) &&
		                  !Drr::build(1, Drr::Phase::On, 0, 3374, st, 8), "drr: a bad pipe, room or range built");
	}

	printf("\nndrv: %zu modes (boot = 100 = %ux%u, other e.g. %d = %ux%u), EDID/DPMS %s\n", n,
	       table[bootIdx].t.hActive, table[bootIdx].t.vActive, otherId, other->t.hActive,
	       other->t.vActive, failures ? "MISMATCH" : "ok");
	return failures;
}

// --- AMD firmware containers + PSP protocol ------------------------------------

static bool readFile(const char *path, std::vector<uint8_t> &out) {
	FILE *f = fopen(path, "rb");
	if (!f)
		return false;
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	out.resize(static_cast<size_t>(len));
	bool ok = fread(out.data(), 1, out.size(), f) == out.size();
	fclose(f);
	return ok;
}

// A PSP as the driver sees it: MP0 scratch registers plus the VRAM window.
// Bootloader commands re-raise "ready"; the sOS command brings the sOS up;
// ring creation latches the ring; each write-pointer update consumes frames,
// answers LOAD_TOC / LOAD_IP_FW and writes the fence.
struct FakePsp {
	uint32_t regs[0x100] {};
	std::vector<uint8_t> vram;
	uint64_t mcBase { 0 };
	std::vector<uint32_t> blCmds, blFirstDword, blBufferMc;
	uint64_t ringMc { 0 };
	uint32_t ringSize { 0 }, rptr { 0 };
	std::vector<uint32_t> gpcom;
	uint32_t fwType { 0 }, fwSize { 0 };
	const uint8_t *expect { nullptr };
	uint32_t expectSize { 0 };
	bool payloadOk { false };
	bool bootloaderStuck { false };
	uint32_t forceStatus { 0 };   // response status the sOS writes
	uint32_t taArgs[6] {};        // the last LOAD_TA / LOAD_ASD / INVOKE_CMD arguments
	int flushes { 0 };

	uint8_t *at(uint64_t mc) { return vram.data() + (mc - mcBase); }
	uint32_t get(uint64_t mc) { uint32_t v; memcpy(&v, at(mc), 4); return v; }
	void set(uint64_t mc, uint32_t v) { memcpy(at(mc), &v, 4); }

	static uint32_t rd(void *c, uint32_t r) { return static_cast<FakePsp *>(c)->regs[r & 0xff]; }
	static void delay(void *, uint32_t) {}
	static void flush(void *c) { static_cast<FakePsp *>(c)->flushes++; }
	static void wr(void *c, uint32_t r, uint32_t v) {
		auto *p = static_cast<FakePsp *>(c);
		p->regs[r & 0xff] = v;
		if (r == Psp::Reg::kC2p35) {
			uint64_t buf = static_cast<uint64_t>(p->regs[Psp::Reg::kC2p36]) << 20;
			p->blCmds.push_back(v);
			p->blBufferMc.push_back(p->regs[Psp::Reg::kC2p36]);
			p->blFirstDword.push_back(p->get(buf));
			if (v == Psp::BlSosDrv) {
				p->regs[Psp::Reg::kC2p81] = 0x003a1214;
				p->regs[Psp::Reg::kC2p64] = 0x80000000;
			}
			p->regs[Psp::Reg::kC2p35] = p->bootloaderStuck ? 0 : 0x80000000;
		} else if (r == Psp::Reg::kC2p64 && v == (2u << 16)) {
			p->ringMc = p->regs[Psp::Reg::kC2p69] |
			            (static_cast<uint64_t>(p->regs[Psp::Reg::kC2p70]) << 32);
			p->ringSize = p->regs[Psp::Reg::kC2p71];
			p->rptr = 0;
			p->regs[Psp::Reg::kC2p64] = 0x80000000;
			p->regs[Psp::Reg::kC2p67] = 0;
		} else if (r == Psp::Reg::kC2p67) {
			const uint32_t ringDw = p->ringSize / 4;
			while (p->rptr != v) {
				uint64_t frame = p->ringMc + p->rptr * 4ull;
				uint64_t cmd = p->get(frame) | (static_cast<uint64_t>(p->get(frame + 4)) << 32);
				uint64_t fence = p->get(frame + 12) | (static_cast<uint64_t>(p->get(frame + 16)) << 32);
				uint32_t fenceValue = p->get(frame + 20);
				uint32_t id = p->get(cmd + Psp::Layout::kCmdId);
				p->gpcom.push_back(id);
				if (id == Psp::CmdLoadToc)
					p->set(cmd + Psp::Layout::kRespTmrSize, 0x1400000);
				if (id == Psp::CmdLoadTa || id == Psp::CmdLoadAsd || id == Psp::CmdInvokeCmd) {
					for (int k = 0; k < 6; k++)
						p->taArgs[k] = p->get(cmd + 28 + 4 * k);
					if (id != Psp::CmdInvokeCmd) {
						uint64_t app = p->taArgs[0] | (static_cast<uint64_t>(p->taArgs[1]) << 32);
						p->payloadOk = p->expect && p->taArgs[2] == p->expectSize &&
						               !memcmp(p->at(app), p->expect, p->expectSize);
						p->set(cmd + Psp::Layout::kRespSession, 0x40 + id);
					}
				}
				if (id == Psp::CmdLoadIpFw) {
					uint64_t fw = p->get(cmd + 28) | (static_cast<uint64_t>(p->get(cmd + 32)) << 32);
					p->fwSize = p->get(cmd + 36);
					p->fwType = p->get(cmd + 40);
					p->payloadOk = p->expect && p->fwSize == p->expectSize &&
					               !memcmp(p->at(fw), p->expect, p->expectSize);
				}
				p->set(cmd + Psp::Layout::kRespStatus, p->forceStatus);
				p->set(fence, fenceValue);
				p->rptr = (p->rptr + Psp::Layout::kFrameSize / 4) % ringDw;
			}
		}
	}
};

// src/hdcpta.hpp against amdgpu's own layouts (modules/hdcp/hdcp_psp.h, MIT).
namespace LinuxHdcp {
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
struct psp_context;
struct amdgpu_firmware_info;
struct psp_gfx_cmd_resp;
#include "../lib/linux/drivers/gpu/drm/amd/display/modules/hdcp/hdcp_psp.h"
#define DTM_AT(f, v) static_assert(offsetof(ta_dtm_shared_memory, f) == (v), #f)
#define HDCP_AT(f, v) static_assert(offsetof(ta_hdcp_shared_memory, f) == (v), #f)
DTM_AT(cmd_id, HdcpTa::kDtmCmd);
DTM_AT(dtm_status, HdcpTa::kDtmStatus);
DTM_AT(dtm_in_message.topology_update_v3.display_handle, HdcpTa::kDtmIn + 4 * HdcpTa::DisplayHandle);
DTM_AT(dtm_in_message.topology_update_v3.controller, HdcpTa::kDtmIn + 4 * HdcpTa::Controller);
DTM_AT(dtm_in_message.topology_update_v3.ddc_line, HdcpTa::kDtmIn + 4 * HdcpTa::DdcLine);
DTM_AT(dtm_in_message.topology_update_v3.link_enc, HdcpTa::kDtmIn + 4 * HdcpTa::LinkEnc);
DTM_AT(dtm_in_message.topology_update_v3.stream_enc, HdcpTa::kDtmIn + 4 * HdcpTa::StreamEnc);
DTM_AT(dtm_in_message.topology_update_v3.dp_mst_vcid, HdcpTa::kDtmIn + 4 * HdcpTa::MstVcid);
DTM_AT(dtm_in_message.topology_update_v3.is_assr, HdcpTa::kDtmIn + 4 * HdcpTa::IsAssr);
DTM_AT(dtm_in_message.topology_update_v3.encoder_type, HdcpTa::kDtmIn + 4 * HdcpTa::EncoderType);
DTM_AT(dtm_in_message.topology_update_v3.dio_output_id, HdcpTa::kDtmIn + 4 * HdcpTa::DioOutputId);
static_assert(sizeof(ta_dtm_topology_update_input_v3) == 4 * HdcpTa::DtmV3Count, "DTM v3 size");
HDCP_AT(cmd_id, HdcpTa::kCmd);
HDCP_AT(hdcp_status, HdcpTa::kStatus);
HDCP_AT(in_msg, HdcpTa::kIn);
HDCP_AT(out_msg, HdcpTa::kOut);
HDCP_AT(in_msg.hdcp1_first_part_authentication.bksv_primary, HdcpTa::kH1InBksv);
HDCP_AT(in_msg.hdcp1_first_part_authentication.bcaps, HdcpTa::kH1InBcaps);
HDCP_AT(in_msg.hdcp1_first_part_authentication.r0_prime_primary, HdcpTa::kH1InR0p);
HDCP_AT(out_msg.hdcp1_create_session.session_handle, HdcpTa::kH1OutSession);
HDCP_AT(out_msg.hdcp1_create_session.an_primary, HdcpTa::kH1OutAn);
HDCP_AT(out_msg.hdcp1_create_session.aksv_primary, HdcpTa::kH1OutAksv);
HDCP_AT(out_msg.hdcp1_create_session.ainfo_primary, HdcpTa::kH1OutAinfo);
HDCP_AT(out_msg.hdcp1_first_part_authentication.authentication_status, HdcpTa::kH1OutAuth);
HDCP_AT(out_msg.hdcp1_get_encryption_status.protection_level, HdcpTa::kH1OutLevel);
HDCP_AT(in_msg.hdcp2_create_session_v2.negotiate_content_type, HdcpTa::kH2InNegotiate);
HDCP_AT(out_msg.hdcp2_create_session_v2.session_handle, HdcpTa::kH2OutSession);
HDCP_AT(in_msg.hdcp2_prepare_process_authentication_message_v2.process.msg1_desc, HdcpTa::kH2InDesc);
HDCP_AT(in_msg.hdcp2_prepare_process_authentication_message_v2.process.msg3_desc.msg_size, HdcpTa::kH2InDesc + 20);
HDCP_AT(in_msg.hdcp2_prepare_process_authentication_message_v2.process.receiver_message, HdcpTa::kH2InRx);
HDCP_AT(in_msg.hdcp2_prepare_process_authentication_message_v2.prepare.msg1_id, HdcpTa::kH2InPrep1);
HDCP_AT(in_msg.hdcp2_prepare_process_authentication_message_v2.prepare.msg2_id, HdcpTa::kH2InPrep2);
HDCP_AT(out_msg.hdcp2_prepare_process_authentication_message_v2.process.is_km_stored, HdcpTa::kH2OutKmStored);
HDCP_AT(out_msg.hdcp2_prepare_process_authentication_message_v2.process.is_repeater, HdcpTa::kH2OutRepeater);
HDCP_AT(out_msg.hdcp2_prepare_process_authentication_message_v2.process.msg1_status, HdcpTa::kH2OutMsg1);
HDCP_AT(out_msg.hdcp2_prepare_process_authentication_message_v2.process.msg2_status, HdcpTa::kH2OutMsg2);
HDCP_AT(out_msg.hdcp2_prepare_process_authentication_message_v2.prepare.transmitter_message, HdcpTa::kH2OutTx);
HDCP_AT(out_msg.hdcp2_get_encryption_status.protection_level, HdcpTa::kH2OutLevel);
static_assert(TA_HDCP_COMMAND__HDCP2_DESTROY_SESSION == HdcpTa::kH2Destroy &&
              TA_HDCP_COMMAND__HDCP2_SET_ENCRYPTION == HdcpTa::kH2SetEncryption &&
              TA_HDCP_COMMAND__HDCP2_GET_ENCRYPTION_STATUS == HdcpTa::kH2Status &&
              TA_HDCP_COMMAND__HDCP2_CREATE_SESSION_V2 == HdcpTa::kH2Create &&
              TA_HDCP_COMMAND__HDCP2_PREPARE_PROCESS_AUTHENTICATION_MSG_V2 == HdcpTa::kH2Message &&
              TA_HDCP2_CONTENT_TYPE_NEGOTIATION_TYPE__MAX_SUPPORTED == HdcpTa::kH2NegotiateMax, "HDCP 2 commands");
static_assert(TA_HDCP_HDCP2_MSG_ID__NULL_MESSAGE == HdcpTa::H2Null && TA_HDCP_HDCP2_MSG_ID__AKE_INIT == HdcpTa::H2AkeInit &&
              TA_HDCP_HDCP2_MSG_ID__AKE_SEND_CERT == HdcpTa::H2AkeSendCert &&
              TA_HDCP_HDCP2_MSG_ID__AKE_NO_STORED_KM == HdcpTa::H2AkeNoStoredKm &&
              TA_HDCP_HDCP2_MSG_ID__AKE_STORED_KM == HdcpTa::H2AkeStoredKm &&
              TA_HDCP_HDCP2_MSG_ID__AKE_SEND_H_PRIME == HdcpTa::H2AkeSendHPrime &&
              TA_HDCP_HDCP2_MSG_ID__AKE_SEND_PAIRING_INFO == HdcpTa::H2AkeSendPairingInfo &&
              TA_HDCP_HDCP2_MSG_ID__LC_INIT == HdcpTa::H2LcInit && TA_HDCP_HDCP2_MSG_ID__LC_SEND_L_PRIME == HdcpTa::H2LcSendLPrime &&
              TA_HDCP_HDCP2_MSG_ID__SKE_SEND_EKS == HdcpTa::H2SkeSendEks &&
              TA_HDCP_HDCP2_MSG_ID__SIGNAL_CONTENT_STREAM_TYPE_DP == HdcpTa::H2ContentStreamTypeDp &&
              TA_HDCP_HDCP2_MSG_ID_MAX_SIZE__AKE_SEND_CERT == HdcpTa::kH2CertSize &&
              TA_HDCP_HDCP2_MSG_ID_MAX_SIZE__AKE_SEND_H_PRIME == HdcpTa::kH2HPrimeSize &&
              TA_HDCP_HDCP2_MSG_ID_MAX_SIZE__AKE_SEND_PAIRING_INFO == HdcpTa::kH2PairingSize &&
              TA_HDCP_HDCP2_MSG_ID_MAX_SIZE__LC_SEND_L_PRIME == HdcpTa::kH2LPrimeSize &&
              TA_HDCP__HDCP2_RX_BUF_MAX_SIZE == HdcpTa::kH2InPrep1 - HdcpTa::kH2InRx, "HDCP 2 messages");
static_assert(sizeof(ta_hdcp_shared_memory) <= Psp::kTaShmSize, "HDCP shared memory fits");
static_assert(TA_DTM_COMMAND__TOPOLOGY_UPDATE_V3 == HdcpTa::kDtmTopologyV3 && TA_DTM_STATUS__GENERIC_FAILURE == HdcpTa::kDtmGenericFail &&
              TA_DTM_HDCP_VERSION_MAX_SUPPORTED__2_3 == HdcpTa::kMaxVersion23 && TA_DTM_ENCODER_TYPE__DIG == HdcpTa::kEncoderDig &&
              TA_DTM_DIO_OUTPUT_TYPE__DIRECT == HdcpTa::kDioDirect, "DTM values");
static_assert(TA_HDCP_COMMAND__HDCP1_CREATE_SESSION == HdcpTa::kH1Create && TA_HDCP_COMMAND__HDCP1_DESTROY_SESSION == HdcpTa::kH1Destroy &&
              TA_HDCP_COMMAND__HDCP1_FIRST_PART_AUTHENTICATION == HdcpTa::kH1FirstPart &&
              TA_HDCP_COMMAND__HDCP1_ENABLE_ENCRYPTION == HdcpTa::kH1Enable &&
              TA_HDCP_COMMAND__HDCP1_GET_ENCRYPTION_STATUS == HdcpTa::kH1Status && TA_HDCP_COMMAND__HDCP_GET_SRM == HdcpTa::kGetSrm &&
              TA_HDCP_AUTHENTICATION_STATUS__HDCP1_AUTHENTICATED == HdcpTa::kH1Authenticated &&
              TA_HDCP_AUTHENTICATION_STATUS__HDCP1_FIRST_PART_COMPLETE == HdcpTa::kH1FirstPartComplete &&
              TA_HDCP_AUTHENTICATION_STATUS__HDCP1_KSV_REVOKED == HdcpTa::kH1Revoked, "HDCP values");
#undef DTM_AT
#undef HDCP_AT
} // namespace LinuxHdcp

static int testPsp() {
	int failures = 0;
	std::vector<uint8_t> sosFile, smuFile;
	if (!readFile("lib/linux-firmware/amdgpu/psp_14_0_3_sos.bin", sosFile) ||
	    !readFile("lib/linux-firmware/amdgpu/smu_14_0_3.bin", smuFile)) {
		printf("\npsp: lib/linux-firmware/amdgpu/ blobs absent, skipped\n");
		return 0;
	}

	AmdFw::PspPackage pkg;
	failures += check(AmdFw::parsePsp(sosFile.data(), sosFile.size(), pkg), "psp: sOS package rejected");
	failures += check(pkg.count == 11 && pkg.part[AmdFw::PspKdb].valid() &&
	                  pkg.part[AmdFw::PspToc].size == 2304 && pkg.part[AmdFw::PspSos].size == 125472 &&
	                  pkg.version[AmdFw::PspSos] == 0x003a1214,
	                  "psp: sOS package contents (count %u)", pkg.count);
	failures += check(!AmdFw::parsePsp(sosFile.data(), 200, pkg), "psp: truncated package accepted");
	AmdFw::parsePsp(sosFile.data(), sosFile.size(), pkg);
	AmdFw::Blob smu;
	failures += check(AmdFw::payload(smuFile.data(), smuFile.size(), smu) && smu.size == 327168,
	                  "psp: SMU payload (%u bytes)", smu.size);

	// The whole stage-2 sequence against the fake.
	FakePsp fake;
	fake.mcBase = 0x8008000000ull;
	fake.vram.assign(8u << 20, 0xcc);
	fake.regs[Psp::Reg::kC2p35] = 0x80000000;       // bootloader ready, sOS down
	Psp::Bus bus { &fake, FakePsp::rd, FakePsp::wr, FakePsp::delay, FakePsp::flush };
	Psp::Window win { fake.vram.data(), fake.mcBase, static_cast<uint32_t>(fake.vram.size()) };
	Psp::Driver psp;
	failures += check(psp.init(bus, win), "psp: init refused");
	failures += check(!psp.sosAlive(), "psp: fake sOS alive before load");

	uint32_t loaded = 0;
	Psp::Result r = psp.loadSos(pkg, loaded);
	failures += check(r.ok && loaded == 9 && psp.sosAlive(), "psp: loadSos %s (0x%x), %u loaded",
	                  r.what, r.value, loaded);
	static const uint32_t order[] = { Psp::BlKdb, Psp::BlSplTable, Psp::BlSysDrv, Psp::BlSocDrv,
	                                  Psp::BlIntfDrv, Psp::BlHadDrv, Psp::BlRasDrv,
	                                  Psp::BlIpKeyMgr, Psp::BlSosDrv };
	static const uint32_t parts[] = { AmdFw::PspKdb, AmdFw::PspSpl, AmdFw::PspSysDrv,
	                                  AmdFw::PspSocDrv, AmdFw::PspIntfDrv, AmdFw::PspDbgDrv,
	                                  AmdFw::PspRasDrv, AmdFw::PspIpKeyMgrDrv, AmdFw::PspSos };
	bool seqOk = fake.blCmds.size() == 9;
	for (size_t i = 0; seqOk && i < 9; i++) {
		uint32_t first;
		memcpy(&first, pkg.part[parts[i]].data, 4);
		seqOk = fake.blCmds[i] == order[i] && fake.blFirstDword[i] == first &&
		        fake.blBufferMc[i] == static_cast<uint32_t>(fake.mcBase >> 20);
	}
	failures += check(seqOk, "psp: bootloader command sequence / buffer contents");
	failures += check(psp.loadSos(pkg, loaded).ok && loaded == 0 && fake.blCmds.size() == 9,
	                  "psp: second loadSos should be a no-op");

	r = psp.createRing();
	failures += check(r.ok && fake.ringMc == fake.mcBase + Psp::kRingOffset &&
	                  fake.ringSize == Psp::kRingSize, "psp: createRing %s (0x%x)", r.what, r.value);

	uint32_t tmr = 0;
	r = psp.loadToc(pkg.part[AmdFw::PspToc], tmr);
	failures += check(r.ok && tmr == 0x1400000, "psp: LOAD_TOC %s, tmr 0x%x", r.what, tmr);

	fake.expect = smu.data;
	fake.expectSize = smu.size;
	Psp::Response resp;
	r = psp.loadIpFw(smu, Psp::FwSmu, resp);
	failures += check(r.ok && fake.fwType == Psp::FwSmu && fake.payloadOk,
	                  "psp: LOAD_IP_FW(SMU) %s type %u size %u payload %s", r.what, fake.fwType,
	                  fake.fwSize, fake.payloadOk ? "ok" : "MISMATCH");

	// The trusted applications (psp_14_0_3_ta.bin): ASD, HDCP, DTM, RAS; LOAD_TA with a shared buffer, INVOKE_CMD.
	std::vector<uint8_t> taFile;
	if (readFile("lib/linux-firmware/amdgpu/psp_14_0_3_ta.bin", taFile)) {
		AmdFw::TaPackage ta;
		failures += check(AmdFw::parseTa(taFile.data(), taFile.size(), ta) && ta.count == 4 &&
		                  ta.part[AmdFw::TaAsd].size == 243488 && ta.part[AmdFw::TaHdcp].size == 25220 &&
		                  ta.part[AmdFw::TaDtm].size == 5704 && ta.part[AmdFw::TaRas].size == 12608 &&
		                  ta.version[AmdFw::TaHdcp] == 0x17000053 && !ta.part[AmdFw::TaRap].valid(),
		                  "psp: TA package contents (count %u)", ta.count);
		failures += check(!AmdFw::parseTa(taFile.data(), 200, ta), "psp: truncated TA package accepted");
		AmdFw::parseTa(taFile.data(), taFile.size(), ta);
		uint32_t session = 0;
		fake.expect = ta.part[AmdFw::TaHdcp].data;
		fake.expectSize = ta.part[AmdFw::TaHdcp].size;
		r = psp.loadTa(ta.part[AmdFw::TaHdcp], Psp::CmdLoadTa, Psp::kTaShmOffset, Psp::kTaShmSize, session);
		const uint64_t shm = fake.mcBase + Psp::kTaShmOffset;
		failures += check(r.ok && session == 0x41 && fake.payloadOk && fake.taArgs[3] == static_cast<uint32_t>(shm) &&
		                  fake.taArgs[4] == static_cast<uint32_t>(shm >> 32) && fake.taArgs[5] == Psp::kTaShmSize,
		                  "psp: LOAD_TA(HDCP) %s session 0x%x payload %s", r.what, session,
		                  fake.payloadOk ? "ok" : "MISMATCH");
		fake.expect = ta.part[AmdFw::TaAsd].data;
		fake.expectSize = ta.part[AmdFw::TaAsd].size;
		r = psp.loadTa(ta.part[AmdFw::TaAsd], Psp::CmdLoadAsd, 0, 0, session);
		failures += check(r.ok && session == 0x44 && fake.payloadOk && !fake.taArgs[3] && !fake.taArgs[5],
		                  "psp: LOAD_ASD %s session 0x%x", r.what, session);
		r = psp.invokeTa(0x41, 19);
		failures += check(r.ok && fake.taArgs[0] == 0x41 && fake.taArgs[1] == 19, "psp: INVOKE_CMD %s", r.what);
		fake.forceStatus = 0xa;
		failures += check(!psp.loadTa(ta.part[AmdFw::TaDtm], Psp::CmdLoadTa, Psp::kTaShmOffset + Psp::kTaShmSize,
		                              Psp::kTaShmSize, session).ok && !session,
		                  "psp: LOAD_TA with a nonzero PSP status should fail");
		fake.forceStatus = 0;
	}

	// Run the ring past its 64 frames: wrap-around keeps fences in step.
	bool wrapOk = true;
	const size_t before = fake.gpcom.size();
	for (int i = 0; i < 70 && wrapOk; i++)
		wrapOk = psp.submit(Psp::CmdFbFwReservAddr, nullptr, 0, resp).ok;
	failures += check(wrapOk && fake.gpcom.size() == before + 70 && psp.fenceValue() == before + 70,
	                  "psp: ring wrap (%zu commands, fence %u)", fake.gpcom.size(), psp.fenceValue());
	failures += check(fake.flushes >= 12, "psp: HDP flushes %d", fake.flushes);

	// psp_cmd_submit_buf: a nonzero response status is a warning, not a failure.
	fake.forceStatus = 0xa;
	r = psp.submit(Psp::CmdFbFwReservAddr, nullptr, 0, resp);
	failures += check(r.ok && r.value == 0xa, "psp: nonzero status should warn, not fail (%s)",
	                  r.what);
	fake.forceStatus = 0;

	// A bootloader that never comes back stops at the first component.
	FakePsp stuck;
	stuck.mcBase = fake.mcBase;
	stuck.vram.assign(8u << 20, 0);
	stuck.regs[Psp::Reg::kC2p35] = 0x80000000;
	stuck.bootloaderStuck = true;
	Psp::Bus bus2 { &stuck, FakePsp::rd, FakePsp::wr, FakePsp::delay, FakePsp::flush };
	Psp::Window win2 { stuck.vram.data(), stuck.mcBase, static_cast<uint32_t>(stuck.vram.size()) };
	Psp::Driver psp2;
	psp2.init(bus2, win2);
	r = psp2.loadSos(pkg, loaded);
	failures += check(!r.ok && loaded == 0 && !strcmp(r.what, "KDB"),
	                  "psp: stuck bootloader should stop at KDB (got %s)", r.what);

	printf("\npsp: sOS package %u parts (sOS 0x%08x), SMU %u bytes; bootloader, ring, LOAD_TOC, "
	       "LOAD_IP_FW and wrap %s\n", pkg.count, pkg.version[AmdFw::PspSos], smu.size,
	       failures ? "FAILED" : "ok");
	return failures;
}

// The GC 12 firmware set the PSP loads for the RLC autoload (stage 3).
static int testGfxImages() {
	int failures = 0;
	static const char *const names[] = {
		"lib/linux-firmware/amdgpu/sdma_7_0_1.bin", "lib/linux-firmware/amdgpu/gc_12_0_1_pfp.bin",
		"lib/linux-firmware/amdgpu/gc_12_0_1_me.bin", "lib/linux-firmware/amdgpu/gc_12_0_1_mec.bin",
		"lib/linux-firmware/amdgpu/gc_12_0_1_uni_mes.bin", "lib/linux-firmware/amdgpu/gc_12_0_1_imu.bin",
		"lib/linux-firmware/amdgpu/gc_12_0_1_rlc.bin",
	};
	std::vector<uint8_t> files[7];
	for (int i = 0; i < 7; i++)
		if (!readFile(names[i], files[i])) {
			printf("\ngfx images: %s absent, skipped\n", names[i]);
			return 0;
		}
	auto blob = [&](int i) { return AmdFw::Blob { files[i].data(), static_cast<uint32_t>(files[i].size()) }; };
	AmdFw::GfxBlobs b { blob(0), blob(1), blob(2), blob(3), blob(4), blob(5), blob(6) };

	AmdFw::GfxImage img[AmdFw::kMaxGfxImages];
	const char *why = nullptr;
	uint32_t n = AmdFw::buildGfxImages(b, img, AmdFw::kMaxGfxImages, &why);
	failures += check(n == 19, "gfx images: %u built (%s)", n, why ? why : "-");

	// amdgpu's load order and types; RLC_G last (it triggers the autoload).
	// Both MES pipes load uni_mes.bin (pipe 1 as the MES KIQ types 81/82).
	static const struct { const char *name; uint32_t type; } expect[] = {
		{ "SDMA_RS64", 71 }, { "RS64_PFP", 87 }, { "RS64_ME", 88 }, { "RS64_MEC", 89 },
		{ "RS64_PFP_P0_STACK", 90 }, { "RS64_ME_P0_STACK", 92 }, { "RS64_MEC_P0_STACK", 94 },
		{ "RS64_MEC_P1_STACK", 95 }, { "CP_MES", 33 }, { "CP_MES_DATA", 34 },
		{ "CP_MES1", 81 }, { "CP_MES1_DATA", 82 }, { "IMU_I", 68 }, { "IMU_D", 69 },
	};
	for (uint32_t i = 0; i < 14 && i < n; i++)
		failures += check(!strcmp(img[i].name, expect[i].name) && img[i].pspType == expect[i].type,
		                  "gfx images: [%u] %s/%u, expected %s/%u", i, img[i].name,
		                  img[i].pspType, expect[i].name, expect[i].type);
	failures += check(n && !strcmp(img[n - 1].name, "RLC_G") && img[n - 1].pspType == 8 &&
	                  img[n - 1].payload.size == 25088, "gfx images: RLC_G must come last");
	failures += check(n >= 3 && !strcmp(img[n - 3].name, "RLC_IRAM") &&
	                  !strcmp(img[n - 2].name, "RLC_DRAM"), "gfx images: RLC IRAM/DRAM before RLC_G");

	// Every payload lies inside its blob, is dword-sized and fits the PSP
	// staging area; IMU I+D cover the IMU ucode.
	bool inside = true;
	for (uint32_t i = 0; i < n; i++) {
		bool ok = false;
		for (auto &f : files)
			ok |= img[i].payload.data >= f.data() &&
			      img[i].payload.data + img[i].payload.size <= f.data() + f.size();
		inside &= ok && img[i].payload.size % 4 == 0 &&
		          img[i].payload.size <= 62u * 1024 * 1024;
	}
	failures += check(inside, "gfx images: payload outside its blob or misaligned");
	failures += check(img[12].payload.size + img[13].payload.size == 132096,
	                  "gfx images: IMU I+D = %u bytes", img[12].payload.size + img[13].payload.size);
	failures += check(img[10].payload.data == img[8].payload.data &&
	                  img[11].payload.data == img[9].payload.data,
	                  "gfx images: MES1 must reuse the uni_mes ucode/data payloads");

	// Truncated blobs are refused, not over-read.
	AmdFw::GfxBlobs cut = b;
	cut.rlc.size = 150;
	failures += check(AmdFw::buildGfxImages(cut, img, AmdFw::kMaxGfxImages, &why) == 0,
	                  "gfx images: truncated RLC accepted");

	n = AmdFw::buildGfxImages(b, img, AmdFw::kMaxGfxImages, &why);
	printf("\ngfx images: %u to load before AUTOLOAD_RLC:", n);
	for (uint32_t i = 0; i < n; i++)
		printf("%s %s(%u)", i % 4 ? "" : "\n ", img[i].name, img[i].payload.size);
	printf("\n");
	return failures;
}

// The Navi 44 firmware set (RX 9060 XT: PSP 14.0.2, SMU 14.0.2, SDMA 7.0.0, GC 12.0.0) through the same parsers as
// the Navi 48 set above: the containers are the same, the contents another chip's. The structure is checked (the
// 19 images of the RLC autoload, their order and types); the sizes and versions of the Navi 44 blobs are not pinned,
// since nothing has run on that chip.
static int testNavi44Firmware() {
	int failures = 0;
	failures += check(FwSet::forGc(12, 0, 0) == FwSet::Family::Navi44 && FwSet::forGc(12, 0, 1) == FwSet::Family::Navi48 &&
	                  FwSet::forGc(12, 1, 0) == FwSet::Family::None, "navi44: firmware set from the GC version");
	failures += check(Sku::computeUnits(Sku::kNavi44, 0xC0) == 32 &&
	                  !strcmp(Sku::modelName(Sku::kNavi44, 0xC0), "AMD Radeon RX 9060 XT") &&
	                  !strcmp(Sku::modelName(Sku::kNavi48, Sku::kRevRx9070Xt), "AMD Radeon RX 9070 XT"),
	                  "navi44: model name and compute units");

	// A kernel built for gfx1200 is taken as one built for gfx1201 is (the same instruction set); another chip's is not.
	{
		std::vector<uint8_t> elf(kVaddCodeObject, kVaddCodeObject + sizeof(kVaddCodeObject));
		CodeObj::Kernel k;
		const char *why = nullptr;
		failures += check(elf[48] == 0x4e, "navi44: the vadd code object is not a gfx1201 one (0x%02x)", elf[48]);
		elf[48] = 0x48;   // EF_AMDGPU_MACH_AMDGCN_GFX1200, as llvm-mc -mcpu=gfx1200 writes it
		failures += check(CodeObj::findKernel(elf.data(), elf.size(), "vadd", k, &why), "navi44: a gfx1200 code object refused (%s)",
		                  why ? why : "-");
		elf[48] = 0x4a;   // gfx1151
		failures += check(!CodeObj::findKernel(elf.data(), elf.size(), "vadd", k, &why), "navi44: a gfx1151 code object accepted");
	}

	static const char *const names[] = {
		"lib/linux-firmware/amdgpu/sdma_7_0_0.bin", "lib/linux-firmware/amdgpu/gc_12_0_0_pfp.bin",
		"lib/linux-firmware/amdgpu/gc_12_0_0_me.bin", "lib/linux-firmware/amdgpu/gc_12_0_0_mec.bin",
		"lib/linux-firmware/amdgpu/gc_12_0_0_uni_mes.bin", "lib/linux-firmware/amdgpu/gc_12_0_0_imu.bin",
		"lib/linux-firmware/amdgpu/gc_12_0_0_rlc.bin",
	};
	std::vector<uint8_t> sosFile, smuFile, files[7];
	bool present = readFile("lib/linux-firmware/amdgpu/psp_14_0_2_sos.bin", sosFile) &&
	               readFile("lib/linux-firmware/amdgpu/smu_14_0_2.bin", smuFile);
	for (int i = 0; i < 7 && present; i++)
		present = readFile(names[i], files[i]);
	if (!present) {
		printf("\nnavi44: lib/linux-firmware/amdgpu/ blobs of the Navi 44 set absent, the firmware checks skipped\n");
		return failures;
	}

	// What stage 2 hands the PSP's bootloader and secure OS. Navi 44's package has no RAS driver and no RL
	// (9 parts where Navi 48's has 11): Psp::Driver::loadSos skips what a package does not have, as psp_hw_start does.
	AmdFw::PspPackage pkg;
	failures += check(AmdFw::parsePsp(sosFile.data(), sosFile.size(), pkg), "navi44: sOS package rejected");
	static const AmdFw::PspPart need[] = { AmdFw::PspKdb, AmdFw::PspSysDrv, AmdFw::PspSos, AmdFw::PspToc };
	for (AmdFw::PspPart part : need)
		failures += check(pkg.part[part].valid(), "navi44: sOS package without %s", AmdFw::pspPartName(part));
	for (uint32_t part = 1; part < AmdFw::PspPartCount; part++)
		failures += check(!pkg.part[part].valid() || (pkg.part[part].data >= sosFile.data() &&
		                  pkg.part[part].data + pkg.part[part].size <= sosFile.data() + sosFile.size()),
		                  "navi44: sOS package part %s outside the file", AmdFw::pspPartName(part));
	failures += check(!AmdFw::parsePsp(sosFile.data(), 200, pkg), "navi44: truncated sOS package accepted");
	AmdFw::parsePsp(sosFile.data(), sosFile.size(), pkg);
	AmdFw::Blob smu;
	AmdFw::Common smuHdr {};
	failures += check(AmdFw::payload(smuFile.data(), smuFile.size(), smu) && smu.size && smu.size % 4 == 0 &&
	                  AmdFw::parseCommon(smuFile.data(), smuFile.size(), smuHdr), "navi44: SMU payload (%u bytes)", smu.size);

	// The same 19 images in amdgpu's load order as for GC 12.0.1.
	auto blob = [&](int i) { return AmdFw::Blob { files[i].data(), static_cast<uint32_t>(files[i].size()) }; };
	AmdFw::GfxBlobs b { blob(0), blob(1), blob(2), blob(3), blob(4), blob(5), blob(6) };
	AmdFw::GfxImage img[AmdFw::kMaxGfxImages];
	const char *why = nullptr;
	const uint32_t n = AmdFw::buildGfxImages(b, img, AmdFw::kMaxGfxImages, &why);
	failures += check(n == 19, "navi44: gfx images: %u built (%s)", n, why ? why : "-");
	static const struct { const char *name; uint32_t type; } expect[] = {
		{ "SDMA_RS64", 71 }, { "RS64_PFP", 87 }, { "RS64_ME", 88 }, { "RS64_MEC", 89 },
		{ "RS64_PFP_P0_STACK", 90 }, { "RS64_ME_P0_STACK", 92 }, { "RS64_MEC_P0_STACK", 94 },
		{ "RS64_MEC_P1_STACK", 95 }, { "CP_MES", 33 }, { "CP_MES_DATA", 34 },
		{ "CP_MES1", 81 }, { "CP_MES1_DATA", 82 }, { "IMU_I", 68 }, { "IMU_D", 69 },
	};
	for (uint32_t i = 0; i < 14 && i < n; i++)
		failures += check(!strcmp(img[i].name, expect[i].name) && img[i].pspType == expect[i].type,
		                  "navi44: gfx images: [%u] %s/%u, expected %s/%u", i, img[i].name,
		                  img[i].pspType, expect[i].name, expect[i].type);
	failures += check(n && !strcmp(img[n - 1].name, "RLC_G") && img[n - 1].pspType == 8, "navi44: gfx images: RLC_G must come last");
	bool inside = true;
	for (uint32_t i = 0; i < n; i++) {
		bool ok = false;
		for (auto &f : files)
			ok |= img[i].payload.data >= f.data() &&
			      img[i].payload.data + img[i].payload.size <= f.data() + f.size();
		inside &= ok && img[i].payload.size && img[i].payload.size % 4 == 0;
	}
	failures += check(inside, "navi44: gfx images: payload outside its blob, empty or misaligned");

	// The RS64 microengines' start addresses (cpConfigRs64, mecStart) are read at offsets 52 and 56 of these blobs.
	failures += check(files[1].size() >= 60 && files[2].size() >= 60 && files[3].size() >= 60,
	                  "navi44: PFP/ME/MEC blobs too short for their start addresses");

	printf("\nnavi44: sOS package %u parts (sOS 0x%08x), SMU %u bytes (ucode 0x%08x), %u gfx images: %s\n", pkg.count,
	       pkg.version[AmdFw::PspSos], smu.size, smuHdr.ucodeVersion, n, failures ? "FAILED" : "ok");
	return failures;
}

// SDMA 7 packets, as sdma_v7_0.c emits them (ring test, fence, fill, copy).
static int testSdmaPackets() {
	int failures = 0;
	uint32_t p[8];
	const uint64_t a = 0x8009002000ull, b = 0x8010000000ull;

	failures += check(Sdma::writeDword(p, a, 0xDEADBEEF) == 5 && p[0] == 0x00000002 &&
	                  p[1] == 0x09002000 && p[2] == 0x80 && p[3] == 0 && p[4] == 0xDEADBEEF,
	                  "sdma: WRITE_LINEAR %08x %08x %08x %08x %08x", p[0], p[1], p[2], p[3], p[4]);
	failures += check(Sdma::fence(p, a + 0x41, 7) == 4 && p[0] == 0x00030005 &&
	                  p[1] == 0x09002040 && p[2] == 0x80 && p[3] == 7,
	                  "sdma: FENCE %08x %08x %08x %08x", p[0], p[1], p[2], p[3]);
	failures += check(Sdma::constFill(p, b, 0x5A5AC0DE, 1u << 20) == 5 && p[0] == 0x8000000b &&
	                  p[1] == 0x10000000 && p[2] == 0x80 && p[3] == 0x5A5AC0DE && p[4] == 0xfffff,
	                  "sdma: CONST_FILL %08x .. %08x", p[0], p[4]);
	failures += check(Sdma::copyLinear(p, a, b, 4096) == 8 && p[0] == 0x00080001 && p[1] == 4095 &&
	                  p[3] == 0x09002000 && p[5] == 0x10000000 && p[7] == 0,
	                  "sdma: COPY_LINEAR %08x %08x", p[0], p[1]);
	failures += check(Sdma::trap(p) == Sdma::kTrapDwords && p[0] == 0x00000006 && p[1] == 0,
	                  "sdma: TRAP %08x %08x", p[0], p[1]);
	// rdna4-presentasync: a present's copy waits for the frame's gfx fence (POLL_REGMEM 8, FUNC >= at bit 28, MEM_POLL bit 31)
	failures += check(Sdma::pollMemAtLeast(p, a + 0x43, 9) == Sdma::kPollDwords && p[0] == 0xd0000008 && p[1] == 0x09002040 &&
	                  p[2] == 0x80 && p[3] == 9 && p[4] == 0xffffffff && p[5] == 0x0fff0004,
	                  "sdma: POLL_REGMEM %08x %08x %08x %08x %08x %08x", p[0], p[1], p[2], p[3], p[4], p[5]);
	// A command buffer run in another address space (SDMA_OP_INDIRECT 4, the VMID at bit 16, the buffer 32-byte
	// aligned), and the padding that makes the packet end on an 8-dword boundary of the ring.
	bool padded = true;
	for (uint32_t dw = 0; dw < 64; dw++)
		padded &= Sdma::indirectPad(dw * 4) < 8 && (dw + Sdma::indirectPad(dw * 4) + Sdma::kIndirectDwords) % 8 == 0;
	failures += check(Sdma::indirect(p, 0xffff80000000101full, 8, 8) == 6 && p[0] == 0x00080004 && p[1] == 0x00001000 &&
	                  p[2] == 0xffff8000 && p[3] == 8 && p[4] == 0 && p[5] == 0 && padded,
	                  "sdma: INDIRECT %08x %08x %08x %08x, ends on an 8-dword boundary from any write pointer", p[0], p[1],
	                  p[2], p[3]);

	// Ring: 256-byte ring; packets wrap in memory, the wptr never does
	// (SDMA 7's 64-bit pointers: a wptr back at the start stalls the card).
	uint32_t mem[64];
	Sdma::Ring r;
	failures += check(r.init(mem, 0x8008800000ull, sizeof(mem)) && r.sizeLog2Dwords() == 6,
	                  "sdma: ring init");
	bool ok = true;
	for (int i = 0; i < 20 && ok; i++)
		ok = r.emit(p, Sdma::writeDword(p, a, static_cast<uint32_t>(i)));
	failures += check(ok && r.wptr() == 20 * 5 * 4 && mem[((19 * 5 + 4) * 4 % 256) / 4] == 19,
	                  "sdma: ring wrap (wptr %llu)", static_cast<unsigned long long>(r.wptr()));
	failures += check(!r.init(mem, 0x8008800010ull, sizeof(mem)), "sdma: unaligned ring accepted");
	// P7: a ring that RESUMES at the engine's own 64-bit pointers (a wake without power loss): the wptr continues monotonically from there and the packets
	// land at the pointer modulo the ring size.
	{
		uint32_t rm[64];
		Sdma::Ring rr;
		const uint64_t start = 0x17604;            // the emulator's 11s run: 95748 bytes
		ok = rr.init(rm, 0x8008800000ull, sizeof(rm), start) && rr.wptr() == start && rm[0] == 0;
		ok = ok && rr.emit(p, Sdma::writeDword(p, a, 0x77)) && rr.wptr() == start + 5 * 4;
		failures += check(ok && rm[(start & 255) / 4] == p[0] && rr.wptr() > start,
		                  "sdma: ring resumed at the engine's pointers (wptr 0x%llx)", static_cast<unsigned long long>(rr.wptr()));
		failures += check(rr.init(rm, 0x8008800000ull, sizeof(rm), 0x17607) && rr.wptr() == 0x17604, "sdma: a resume pointer is dword aligned");
	}

	printf("\nsdma: WRITE_LINEAR/FENCE/CONST_FILL/COPY_LINEAR/INDIRECT encodings and ring wrap %s\n",
	       failures ? "FAILED" : "ok");
	return failures;
}

// IH 7.0 vector fields and producer/consumer arithmetic.
static int testIhRing() {
	int failures = 0;
	uint32_t dw[Ih::kEntryDwords] = {
		0x8004030a, 0x11223344, 0x00005678, 0x00ab1234,
		0xfeed0001, 0xfeed0002, 0xfeed0003, 0xfeed0004,
	};
	Ih::Entry e {};
	Ih::decode(dw, e);
	failures += check(e.clientId == 0x0a && e.srcId == 3 && e.ringId == 4 && e.vmid == 0 &&
	                  e.vmidSrc && e.timestamp == 0x567811223344ull && e.pasid == 0x1234 &&
	                  e.vmidSrcNode == 0xab && e.srcData[0] == 0xfeed0001 &&
	                  e.srcData[3] == 0xfeed0004,
	                  "ih: decode fields client=%u src=%u ring=%u timestamp=0x%llx",
	                  e.clientId, e.srcId, e.ringId,
	                  static_cast<unsigned long long>(e.timestamp));
	constexpr uint32_t size = 256u << 10;
	failures += check(Ih::advance(size - 16, 32, size) == 16 && Ih::hasEntries(size - 32, 0, size) &&
	                  Ih::overflowRecovery(size - 32, size) == 0,
	                  "ih: ring wrap/overflow arithmetic");
        failures += check(!Ih::missEligible(false, true, false, true) &&
                          !Ih::missEligible(true, true, false, false) &&
                          !Ih::missEligible(true, true, true, true) &&
                          Ih::missEligible(true, true, false, true),
                          "ih: miss qualification requires sleep, completion, and a 5 ms recheck");
		failures += check(Ih::isMec1Ring(4) && Ih::isMec1Ring(5) &&
		                  Ih::isMec1Ring(0x74) && !Ih::isMec1Ring(0) &&
		                  !Ih::isMec1Ring(0x10),
		                  "ih: EOP accepts every MEC1 pipe/queue ring");
	printf("\nih: v7 decode, ring wrap/overflow arithmetic, and wait-miss qualification %s\n",
	       failures ? "FAILED" : "ok");
	return failures;
}

// SmuMetrics_t as smu14_driver_if_v14_0.h:1649-1727 declares it, with the
// enum counts of that header (PPCLK_COUNT :467, SVI_PLANE_COUNT :563,
// TEMP_COUNT :549, THROTTLER_COUNT :216). The compiler computes the offsets,
// so this test checks the constants against the layout, not against themselves.
namespace {
struct SmuMetricsMirror {
	uint32_t CurrClock[11];
	uint16_t AverageGfxclkFrequencyTarget, AverageGfxclkFrequencyPreDs,
	         AverageGfxclkFrequencyPostDs, AverageFclkFrequencyPreDs,
	         AverageFclkFrequencyPostDs, AverageMemclkFrequencyPreDs,
	         AverageMemclkFrequencyPostDs, AverageVclk0Frequency, AverageDclk0Frequency,
	         AverageVclk1Frequency, AverageDclk1Frequency, AveragePCIeBusy, dGPU_W_MAX, padding;
	uint16_t MovingAverageGfxclkFrequencyTarget, MovingAverageGfxclkFrequencyPreDs,
	         MovingAverageGfxclkFrequencyPostDs, MovingAverageFclkFrequencyPreDs,
	         MovingAverageFclkFrequencyPostDs, MovingAverageMemclkFrequencyPreDs,
	         MovingAverageMemclkFrequencyPostDs, MovingAverageVclk0Frequency,
	         MovingAverageDclk0Frequency, MovingAverageGfxActivity, MovingAverageUclkActivity,
	         MovingAverageVcn0ActivityPercentage, MovingAveragePCIeBusy,
	         MovingAverageUclkActivity_MAX, MovingAverageSocketPower, MovingAveragePadding;
	uint32_t MetricsCounter;
	uint16_t AvgVoltage[4];
	uint16_t AvgCurrent[4];
	uint16_t AverageGfxActivity, AverageUclkActivity, AverageVcn0ActivityPercentage,
	         Vcn1ActivityPercentage;
	uint32_t EnergyAccumulator;
	uint16_t AverageSocketPower, AverageTotalBoardPower;
	uint16_t AvgTemperature[12];
	uint16_t AvgTemperatureFanIntake;
	uint8_t  PcieRate, PcieWidth, AvgFanPwm, Padding[1];
	uint16_t AvgFanRpm;
	uint8_t  ThrottlingPercentage[21];
	uint8_t  VmaxThrottlingPercentage, padding1[2];
};
}

static int testSmuMetricsPmOffsets() {
	int failures = 0;
	failures += check(offsetof(SmuMetricsMirror, CurrClock) == RDNA4_SMU_METRICS_CURR_CLOCK &&
	                  offsetof(SmuMetricsMirror, AverageGfxclkFrequencyPreDs) == RDNA4_SMU_METRICS_AVG_GFXCLK_PRE_DS &&
	                  offsetof(SmuMetricsMirror, AverageGfxclkFrequencyPostDs) == RDNA4_SMU_METRICS_AVG_GFXCLK_POST_DS &&
	                  offsetof(SmuMetricsMirror, AverageMemclkFrequencyPostDs) == RDNA4_SMU_METRICS_AVG_MEMCLK_POST_DS &&
	                  offsetof(SmuMetricsMirror, MovingAverageGfxActivity) == RDNA4_SMU_METRICS_MOVING_AVG_GFX_ACT &&
	                  offsetof(SmuMetricsMirror, MetricsCounter) == RDNA4_SMU_METRICS_COUNTER &&
	                  offsetof(SmuMetricsMirror, AvgVoltage) == RDNA4_SMU_METRICS_AVG_VOLTAGE &&
	                  offsetof(SmuMetricsMirror, AvgCurrent) == RDNA4_SMU_METRICS_AVG_CURRENT &&
	                  offsetof(SmuMetricsMirror, AverageGfxActivity) == RDNA4_SMU_METRICS_AVG_GFX_ACTIVITY &&
	                  offsetof(SmuMetricsMirror, AverageUclkActivity) == RDNA4_SMU_METRICS_AVG_UCLK_ACTIVITY &&
	                  offsetof(SmuMetricsMirror, AverageSocketPower) == RDNA4_SMU_METRICS_AVG_SOCKET_POWER &&
	                  offsetof(SmuMetricsMirror, AvgTemperature) == RDNA4_SMU_METRICS_AVG_TEMPERATURE &&
	                  offsetof(SmuMetricsMirror, AvgFanRpm) == RDNA4_SMU_METRICS_AVG_FAN_RPM &&
	                  offsetof(SmuMetricsMirror, ThrottlingPercentage) == RDNA4_SMU_METRICS_THROTTLING_PCT &&
	                  sizeof(((SmuMetricsMirror *)0)->ThrottlingPercentage) == RDNA4_SMU_METRICS_THROTTLER_COUNT,
	                  "smu: pm metrics offsets vs the SmuMetrics_t layout (counter at %u, activity at %u)",
	                  RDNA4_SMU_METRICS_COUNTER, RDNA4_SMU_METRICS_AVG_GFX_ACTIVITY);
	printf("\nsmu: SmuMetrics_t power-management offsets %s\n", failures ? "FAILED" : "ok");
	return failures;
}

static int testSmuMetricsOffsets();
static int testSmuMetricsOffsets() {
	int failures = 0;
	failures += check(RDNA4_SMU_METRICS_AVG_GFXCLK_POST_DS == 48u &&
	                  RDNA4_SMU_METRICS_AVG_MEMCLK_POST_DS == 56u &&
	                  RDNA4_SMU_METRICS_AVG_SOCKET_POWER == 136u &&
	                  RDNA4_SMU_METRICS_AVG_TEMPERATURE == 140u &&
	                  RDNA4_SMU_METRICS_AVG_FAN_RPM == 170u,
	                  "smu: SmuMetrics_t offsets (fan at byte %u)",
	                  RDNA4_SMU_METRICS_AVG_FAN_RPM);
	printf("\nsmu: SmuMetrics_t telemetry offsets %s\n", failures ? "FAILED" : "ok");
	failures += testSmuMetricsPmOffsets();
	return failures;
}

// PM4 packets as gfx_v12_0 emits them (compute ring test, fence).
static int testPm4Packets() {
	int failures = 0;
	uint32_t p[8];
	const uint64_t a = 0x800c003080ull;

	// PACKET3(SET_UCONFIG_REG, 1), SCRATCH_REG0 at 0xc040 -> 0x40.
	failures += check(Pm4::setUconfigReg(p, 0xc040, 0xDEADBEEF) == 3 && p[0] == 0xc0017900 &&
	                  p[1] == 0x40 && p[2] == 0xDEADBEEF,
	                  "pm4: SET_UCONFIG_REG %08x %08x", p[0], p[1]);
	// PACKET3(WRITE_DATA, 3), DST_SEL(5) | WR_CONFIRM.
	failures += check(Pm4::writeData(p, a, 7) == 5 && p[0] == 0xc0033700 && p[1] == 0x00100500 &&
	                  p[2] == 0x0c003080 && p[3] == 0x80 && p[4] == 7,
	                  "pm4: WRITE_DATA %08x %08x", p[0], p[1]);
	// PACKET3(RELEASE_MEM, 6): GCR_SEQ | GCR_GL2_WB | CACHE_POLICY(3) |
	// EVENT_TYPE(0x14) | EVENT_INDEX(5); DATA_SEL(1).
	failures += check(Pm4::releaseMem(p, a, 9) == 8 && p[0] == 0xc0064900 &&
	                  p[1] == 0x06600514 && p[2] == 0x20000000 && p[5] == 9 && p[7] == 0,
	                  "pm4: RELEASE_MEM %08x %08x %08x", p[0], p[1], p[2]);
	failures += check(Pm4::releaseMem(p, a, 10, true) == 8 &&
	                  p[2] == (Pm4::kReleaseData32 | Pm4::kReleaseIntSel2),
	                  "pm4: RELEASE_MEM interrupt select %08x", p[2]);

	// PACKET3(SET_SH_REG, 2): COMPUTE_PGM_LO/HI (GC seg0 0x1260 + 0x1bac).
	const uint32_t pgm[2] = { 0x80080e00, 0 };
	failures += check(Pm4::setShReg(p, 0x1260 + 0x1bac, pgm, 2) == 4 && p[0] == 0xc0027600 &&
	                  p[1] == 0x20c && p[2] == 0x80080e00, "pm4: SET_SH_REG %08x %08x", p[0], p[1]);
	failures += check(Pm4::dispatchDirect(p, 4, 1, 1, Pm4::kDispatchShaderEn | Pm4::kDispatchWave32) == 5 &&
	                  p[0] == 0xc0031500 && p[1] == 4 && p[4] == 0x8001,
	                  "pm4: DISPATCH_DIRECT %08x %08x", p[0], p[4]);
	// gfx_v12_0_emit_mem_sync's GCR_CNTL = 0xc3b1.
	failures += check(Pm4::acquireMem(p, Pm4::kGcrMemSync) == 8 && p[0] == 0xc0065800 &&
	                  p[2] == 0xffffffff && p[3] == 0xffffff && p[6] == 0xa && p[7] == 0xc3b1,
	                  "pm4: ACQUIRE_MEM %08x gcr %08x", p[0], p[7]);
	failures += check(Pm4::indirectBufferCompute(p, a, 37, 8) == 4 && p[0] == 0xc0023f00 &&
	                  p[1] == 0x0c003080 && p[2] == 0x80 && p[3] == 0x08800025,
	                  "pm4: compute INDIRECT_BUFFER VALID/VMID %08x", p[3]);
	failures += check(!(p[3] & ((1u << 20) | (1u << 21) | (1u << 31))),
	                  "pm4: compute INDIRECT_BUFFER is unprivileged and unchained");

	uint32_t mem[256];
	Pm4::Queue q;
	failures += check(q.init(mem, 0x800c002000ull, sizeof(mem)) && q.queueSizeField() == 7 &&
	                  mem[0] == 0xffff1000u, "pm4: queue init (QUEUE_SIZE %u, fill %08x)",
	                  q.queueSizeField(), mem[0]);
	bool ok = true;
	for (int i = 0; i < 60 && ok; i++)
		ok = q.emit(p, Pm4::releaseMem(p, a, static_cast<uint32_t>(i)));
	failures += check(ok && q.wptr() == 480 && mem[(480 - 8) % 256] == 0xc0064900,
	                  "pm4: queue wrap (wptr %llu)", static_cast<unsigned long long>(q.wptr()));

	printf("\npm4: SET_UCONFIG_REG/WRITE_DATA/RELEASE_MEM encodings and queue wrap %s\n",
	       failures ? "FAILED" : "ok");
	return failures;
}

// The code-object loader against clang's own gfx1201 output (src/shaders/vadd.cl).
static int testCodeObject() {
	int failures = 0;
	CodeObj::Kernel k;
	const char *why = nullptr;
	bool ok = CodeObj::findKernel(kVaddCodeObject, sizeof(kVaddCodeObject), "vadd", k, &why);
	failures += check(ok, "codeobj: vadd not found (%s)", why ? why : "-");
	const uint64_t entryVa = k.entryVa;
	if (ok) {
		// llvm-readelf: .text at file offset 0x600, 0x280 bytes; the descriptor
		// says 24 bytes of kernargs, RSRC1 0x600f0040, RSRC2 0x84 (2 user SGPRs,
		// TGID_X_EN), kernarg pointer and wave32 enabled.
		uint32_t first = static_cast<uint32_t>(kVaddCodeObject[k.codeOffset]) |
		                 (kVaddCodeObject[k.codeOffset + 1] << 8) |
		                 (kVaddCodeObject[k.codeOffset + 2] << 16) |
		                 (static_cast<uint32_t>(kVaddCodeObject[k.codeOffset + 3]) << 24);
		failures += check(k.codeOffset == 0x600 && k.codeSize == 0x280 && first == 0xf4004100,
		                  "codeobj: code at 0x%x (%u bytes), first dword 0x%08x", k.codeOffset,
		                  k.codeSize, first);
		failures += check(k.kernargSize == 24 && k.rsrc1 == 0x600f0040 && k.rsrc2 == 0x84 &&
		                  k.rsrc3 == 0 && k.userSgprCount() == 2 && k.wave32() &&
		                  k.wantsKernargPtr() && !k.wantsDispatchPtr() && !k.groupSegmentSize &&
		                  !k.privateSegmentSize,
		                  "codeobj: descriptor kernarg %u rsrc1 0x%08x rsrc2 0x%08x props",
		                  k.kernargSize, k.rsrc1, k.rsrc2);
	}
	failures += check(!CodeObj::findKernel(kVaddCodeObject, sizeof(kVaddCodeObject), "vsub", k, &why),
	                  "codeobj: a missing kernel was found");
	failures += check(!CodeObj::findKernel(kVaddCodeObject, 200, "vadd", k, &why),
	                  "codeobj: a truncated file was accepted");

	// The whole image (llvm-readelf -l): PT_LOADs at 0 (0x5c4 bytes),
	// 0x1600 (.text, from file 0x600, 0x280) and 0x2880 (0x70 in the file,
	// 0x780 in memory): 0x3000 bytes, code at +0x1600.
	CodeObj::Image img;
	ok = CodeObj::parseImage(kVaddCodeObject, sizeof(kVaddCodeObject), img, &why);
	failures += check(ok && img.count == 3 && img.size == 0x3000 && entryVa == 0x1600,
	                  "codeobj: image %s: %u segments, 0x%llx bytes, entry 0x%llx",
	                  ok ? "ok" : why, img.count, (unsigned long long)img.size,
	                  (unsigned long long)entryVa);
	if (ok && img.count == 3) {
		const auto &s = img.seg[1];
		failures += check(s.fileOffset == 0x600 && s.fileSize == 0x280 && s.vaddr == 0x1600 &&
		                  img.seg[2].fileSize == 0x70 && img.seg[2].memSize == 0x780,
		                  "codeobj: segment layout");
	}
	failures += check(!CodeObj::parseImage(kVaddCodeObject, 200, img, &why),
	                  "codeobj: image of a truncated file accepted");

	// bench.cl: eight kernels in one file, each with its own descriptor and
	// LDS (llvm-readelf --notes: group_segment_fixed_size).
	struct { const char *name; uint32_t lds, kernarg; } bench[] = {
		{ "lds_reverse", 256, 24 }, { "spin", 0, 8 }, { "copy", 0, 16 }, { "sgemm", 8320, 28 },
		{ "wmma16", 0, 24 }, { "hgemm", 20480, 28 }, { "bf16gemm", 20480, 28 },
		{ "mandelbrot", 0, 40 }, { "mandelbrot_zoom", 0, 40 },
	};
	const int nBench = sizeof(bench) / sizeof(bench[0]);
	uint64_t entries[nBench] = {};
	for (int i = 0; i < nBench; i++) {
		ok = CodeObj::findKernel(kBenchCodeObject, sizeof(kBenchCodeObject), bench[i].name, k, &why);
		entries[i] = k.entryVa;
		failures += check(ok && k.groupSegmentSize == bench[i].lds && k.kernargSize == bench[i].kernarg &&
		                  !k.privateSegmentSize && k.wave32() && !(k.entryVa & 0xff),
		                  "codeobj: bench %s: %s, LDS %u kernarg %u entry 0x%llx", bench[i].name,
		                  ok ? "found" : why, k.groupSegmentSize, k.kernargSize,
		                  (unsigned long long)k.entryVa);
	}
	ok = CodeObj::parseImage(kBenchCodeObject, sizeof(kBenchCodeObject), img, &why);
	bool distinct = true;
	for (int i = 0; i < nBench; i++) {
		distinct = distinct && entries[i] < img.size;
		for (int j = i + 1; j < nBench; j++)
			distinct = distinct && entries[i] != entries[j];
	}
	failures += check(ok && distinct,
	                  "codeobj: bench image %s, 0x%llx bytes", ok ? "ok" : why,
	                  (unsigned long long)img.size);

	// RSRC2.LDS_SIZE as Mesa encodes it for gfx12 compute: 1 KiB-aligned,
	// in 512-byte units.
	failures += check(GfxReg::ldsSizeField(0) == 0 && GfxReg::ldsSizeField(256) == (2u << 15) &&
	                  GfxReg::ldsSizeField(8320) == (18u << 15) &&
	                  GfxReg::ldsSizeField(65536) == (128u << 15),
	                  "lds: RSRC2.LDS_SIZE encoding");
	printf("\ncodeobj: clang's vadd and bench code objects: kernels, descriptors, LDS and image "
	       "located %s\n", failures ? "FAILED" : "ok");
	return failures;
}

static int testHostRefusals() {
	HostRefusals a {}, b {};
	uint64_t repeats;
	int failures = check(a.clientBytes.record(0, repeats) && !repeats, "host refusals: first is immediate");
	for (unsigned i = 1; i < 240; ++i)
		failures += check(!a.clientBytes.record(i * 1000000000ull / 240, repeats), "host refusals: suppressed retry %u", i);
	failures += check(a.totalBytes.record(999999999, repeats) && !repeats, "host refusals: independent total quota");
	failures += check(b.clientBytes.record(999999999, repeats) && !repeats, "host refusals: independent client");
	failures += check(a.clientBytes.record(1000000000, repeats) && repeats == 240, "host refusals: all repeats at the boundary");
	failures += check(!a.clientBytes.record(1000000000, repeats), "host refusals: no second line at the boundary");
	failures += check(!a.totalBytes.record(1000000000, repeats), "host refusals: total quota retains its own deadline");
	failures += check(a.clientBytes.record(4000000000ull, repeats) && repeats == 2, "host refusals: pending count survives idle time");
	failures += check(a.totalBytes.record(4000000000ull, repeats) && repeats == 2, "host refusals: counts stay separate");
	failures += check(b.clientBytes.record(4000000000ull, repeats) && repeats == 1, "host refusals: one repeat after idle");
	a = HostRefusals {};
	failures += check(a.clientBytes.record(4000000000ull, repeats) && !repeats, "host refusals: fresh client in a reused slot");
	return failures;
}

static int testGpuHeap() {
	int failures = 0;
	GpuHeap::Heap h;
	static uint8_t map[64];
	constexpr uint64_t G = 4096, base = 32ull << 20;
	h.init(base, 64 * G + 100, G, map, sizeof(map));   // the partial granule is dropped
	failures += check(h.size() == 64 * G && h.freeBytes() == 64 * G, "heap: size %llu",
	                  (unsigned long long)h.size());

	uint64_t a = 0, b = 0, c = 0, d = 0;
	bool ok = h.alloc(1, a) && h.alloc(3 * G, b) && h.alloc(G + 1, c);
	failures += check(ok && a == base && b == base + G && c == base + 4 * G &&
	                  h.lengthOf(b) == 3 * G && h.lengthOf(c) == 2 * G &&
	                  h.freeBytes() == 58 * G, "heap: first-fit offsets");
	failures += check(!h.alloc(0, d) && !h.alloc(65 * G, d), "heap: empty/oversized allocation");
	failures += check(!h.free(b + G) && !h.free(base + 100) && !h.free(base + 64 * G),
	                  "heap: free of a non-allocation accepted");
	// A hole between a and c: a larger request goes past c, a fitting one
	// fills the hole (first-fit with firstFree prefix tracking).
	failures += check(h.free(b) && !h.free(b), "heap: free / double free");
	ok = h.alloc(4 * G, d) && d == base + 6 * G && h.alloc(2 * G, b) && b == base + G;
	failures += check(ok, "heap: hole reuse (d 0x%llx b 0x%llx)", (unsigned long long)d,
	                  (unsigned long long)b);
	// Adjacent allocations stay separate: freeing one leaves its neighbours.
	failures += check(h.free(b) && h.lengthOf(c) == 2 * G && h.lengthOf(a) == G,
	                  "heap: neighbours after a free");
	h.free(a);
	h.free(c);
	h.free(d);
	failures += check(h.freeBytes() == h.size() && h.alloc(64 * G, a) && a == base,
	                  "heap: everything back in one piece");
	h.free(a);
	// take: exactly the range asked for, only when all of it is free.
	ok = h.take(base + 8 * G, 2 * G + 1) && h.lengthOf(base + 8 * G) == 3 * G && h.freeBytes() == 61 * G &&
	     !h.take(base + 10 * G, G) && !h.take(base + 7 * G, 2 * G) && !h.take(base + 63 * G, 2 * G) &&
	     !h.take(base + 100, G) && !h.take(base, 0) && h.alloc(8 * G, b) && b == base && h.alloc(G, c) && c == base + 11 * G;
	failures += check(ok, "heap: take (b 0x%llx c 0x%llx)", (unsigned long long)b, (unsigned long long)c);
	h.free(b);
	h.free(c);
	failures += check(h.free(base + 8 * G) && h.freeBytes() == h.size(), "heap: a taken range is freed like an allocation");
	// nextUsed: allocated ranges in order, adjacent allocations as one, the last granule included.
	{
		uint64_t cur = 0, off = 0, n = 0, p = 0, q = 0, r = 0, s = 0;
		bool walk = !h.nextUsed(cur, off, n);   // empty heap
		walk = walk && h.alloc(2 * G, p) && h.alloc(G, q) && h.alloc(G, r) && h.free(q) && h.take(base + 63 * G, G);
		s = base + 63 * G;
		cur = 0;
		walk = walk && h.nextUsed(cur, off, n) && off == p && n == 2 * G && h.nextUsed(cur, off, n) && off == r && n == G &&
		       h.nextUsed(cur, off, n) && off == s && n == G && !h.nextUsed(cur, off, n);
		failures += check(walk, "heap: nextUsed walks the allocated ranges (off 0x%llx n 0x%llx)", (unsigned long long)off,
		                  (unsigned long long)n);
		h.free(p);
		h.free(r);
		h.free(s);
	}

	// First-fit prefix tracking (firstFree), take(), early hole reuse, and fragmentation recovery.
	{
		GpuHeap::Heap rh;
		static uint8_t rmap[16];
		rh.init(base, 16 * G, G, rmap, sizeof(rmap));
		uint64_t r0 = 0, r1 = 0, r2 = 0, r3 = 0, r4 = 0, r5 = 0;
		bool rok = rh.alloc(2 * G, r0) && rh.alloc(3 * G, r1) && rh.alloc(5 * G, r2) &&
		           rh.free(r1) && rh.alloc(4 * G, r3) && r3 == base + 10 * G &&
		           rh.alloc(3 * G, r4) && r4 == base + 2 * G;
		failures += check(rok, "heap: first-fit reuses early hole (r3 0x%llx r4 0x%llx)",
		                  (unsigned long long)r3, (unsigned long long)r4);
		rh.free(r0);
		rh.free(r2);
		rh.free(r3);
		rh.free(r4);

		// Failed large alloc preserves firstFree at earliest free hole, and subsequent fitting alloc fills it.
		rh.init(base, 16 * G, G, rmap, sizeof(rmap));
		rok = rh.alloc(2 * G, r0) && rh.take(base + 2 * G, 12 * G) &&
		      rh.free(r0) && !rh.alloc(3 * G, r5) &&
		      rh.alloc(2 * G, r1) && r1 == base &&
		      rh.alloc(2 * G, r0) && r0 == base + 14 * G;
		failures += check(rok, "heap: failed large alloc keeps earliest free prefix intact");

		// Fragmentation recovery: alternate frees leave 1-granule holes, then freeing bridges merges full span.
		rh.init(base, 16 * G, G, rmap, sizeof(rmap));
		uint64_t frag[16] {};
		rok = true;
		for (int i = 0; i < 16; i++)
			rok &= rh.alloc(G, frag[i]);
		for (int i = 0; i < 16; i += 2)
			rok &= rh.free(frag[i]);
		rok &= !rh.alloc(2 * G, r5);
		for (int i = 1; i < 16; i += 2)
			rok &= rh.free(frag[i]);
		rok &= rh.alloc(16 * G, r5) && r5 == base && rh.free(r5);
		failures += check(rok, "heap: fragmentation recovery coalesces full heap");
	}

	// The device heap's shape: gigabytes in 64 KiB granules, the map cut
	// short by its capacity, and allocations far from the base.
	GpuHeap::Heap big;
	static uint8_t bigMap[131072];
	constexpr uint64_t BG = 64 << 10, vbase = 256ull << 20;
	big.init(vbase, 8ull << 30, BG, bigMap, sizeof(bigMap));
	failures += check(big.size() == 8ull << 30 && big.granule() == BG, "heap: big size %llu",
	                  (unsigned long long)big.size());
	uint64_t x = 0, y = 0, z = 0;
	ok = big.alloc(768ull << 20, x) && big.alloc(1, y) && big.alloc(5ull << 30, z);
	failures += check(ok && x == vbase && y == vbase + (768ull << 20) &&
	                  z == y + BG && big.lengthOf(z) == 5ull << 30 && !big.alloc(3ull << 30, x),
	                  "heap: big allocations (x 0x%llx y 0x%llx z 0x%llx)",
	                  (unsigned long long)x, (unsigned long long)y, (unsigned long long)z);
	GpuHeap::Heap none;
	none.init(0, 1 << 20, 4096, nullptr, 0);
	failures += check(!none.size() && !none.alloc(1, x), "heap: a heap without a map is empty");
	// The struct the user client copies in is the one user space sends.
	failures += check(sizeof(RDNA4Dispatch) == 2088 && RDNA4_MAX_KERNARG == 2048,
	                  "abi: RDNA4Dispatch is %zu bytes", sizeof(RDNA4Dispatch));
	printf("\nheap: first-fit VRAM heap allocates, frees and refuses %s\n",
	       failures ? "FAILED" : "correctly");
	return failures;
}

// W43: the `linux diff:` formatter is bounded. Worst-case 'why' strings and every capacity from 1 up must leave the canary bytes
// after the buffer untouched, keep the string NUL-terminated inside the capacity, and never report a length past it.
// The options of one test boot (trial.hpp): what arms one and how its words are read.
static int testTrial() {
	int failures = 0;
	uint32_t v = 0;
	failures += check(Trial::armed("armed rdna4-heads=3") && Trial::armed("  armed") && !Trial::armed("used rdna4-heads=3") &&
	                  !Trial::armed("armedx") && !Trial::armed("") && !Trial::armed(nullptr),
	                  "trial: armed only by a first word \"armed\"");
	failures += check(Trial::find("armed rdna4-heads=3 rdna4-x=0x1F", "rdna4-heads", v) && v == 3 &&
	                  Trial::find("armed rdna4-heads=3 rdna4-x=0x1F", "rdna4-x", v) && v == 0x1f,
	                  "trial: decimal and hex values");
	failures += check(!Trial::find("armed rdna4-heads2=3", "rdna4-heads", v) && !Trial::find("armed rdna4-heads", "rdna4-heads", v) &&
	                  !Trial::find("armed rdna4-heads=", "rdna4-heads", v) && !Trial::find("armed rdna4-heads=3x", "rdna4-heads", v) &&
	                  !Trial::find("armed rdna4-heads=99999999999", "rdna4-heads", v) && !Trial::find("armed", "", v),
	                  "trial: a longer key, no value, junk and overflow are not a value");
	failures += check(Trial::find("armed a=1 rdna4-heads=4", "rdna4-heads", v) && v == 4 && !Trial::find(nullptr, "a", v),
	                  "trial: a key after other words");
	printf("trial: test-boot options %s\n", failures ? "MISMATCH" : "ok");
	return failures;
}

static int testLinuxRefFormat() {
	int failures = 0;
	static char longWhy[4096];
	memset(longWhy, 'w', sizeof(longWhy) - 1);
	longWhy[sizeof(longWhy) - 1] = '\0';
	const LinuxRefTable::Ref worst = { "A_VERY_LONG_REGISTER_NAME_FOR_THE_TEST", { 1, 0xffff }, 0xffffffffu, 0xffffffffu, longWhy };
	const LinuxRefTable::Ref noWhy = { "R", { 0, 1 }, 1, 0xffffffffu, "" };
	const LinuxRefTable::Ref nullWhy = { "R", { 0, 1 }, 1, 0xffffffffu, nullptr };
	bool ok = true;
	size_t maxReal = 0;
	for (size_t cap = 1; cap <= 600 && ok; cap++) {
		char buf[700];
		memset(buf, 0xA5, sizeof(buf));
		for (int which = 0; which < 3 && ok; which++) {
			const LinuxRefTable::Ref &r = which == 0 ? worst : which == 1 ? noWhy : nullWhy;
			memset(buf, 0xA5, sizeof(buf));
			const size_t len = LinuxRefTable::format(buf, cap, r, 0x12345678u);
			bool canary = true;
			for (size_t i = cap; i < sizeof(buf); i++)
				canary = canary && static_cast<unsigned char>(buf[i]) == 0xA5;
			ok = canary && len < cap && buf[len] == '\0' && strlen(buf) == len;
			if (!ok)
				printf("  linuxref: cap %zu entry %d: len %zu canary %d\n", cap, which, len, (int)canary);
		}
	}
	failures += check(ok, "linuxref: every capacity 1..600 stays inside its buffer with a %zu-char why", strlen(longWhy));
	char zero[4] = { 'x', 'x', 'x', 'x' };
	failures += check(LinuxRefTable::format(zero, 0, worst, 1) == 0 && zero[0] == 'x', "linuxref: capacity 0 writes nothing");
	failures += check(LinuxRefTable::format(nullptr, 8, worst, 1) == 0, "linuxref: a null buffer is refused");
	// The real table: every entry fits the line the kext uses without truncation.
	bool fits = true;
	for (size_t i = 0; i < LinuxRefTable::kCount; i++) {
		char line[LinuxRefTable::kLineMax];
		const size_t len = LinuxRefTable::format(line, sizeof(line), LinuxRefTable::kRefs[i], 0xffffffffu);
		maxReal = len > maxReal ? len : maxReal;
		const size_t full = strlen(LinuxRefTable::kRefs[i].name) + strlen(LinuxRefTable::kRefs[i].why) + 64;
		fits = fits && len < sizeof(line) - 1 && full < sizeof(line) * 2;
		fits = fits && (len == 0 || line[len] == '\0');
	}
	failures += check(fits && maxReal + 1 < LinuxRefTable::kLineMax, "linuxref: the real table's longest line is %zu of %zu bytes (not truncated)",
	                  maxReal, LinuxRefTable::kLineMax);
	printf("\nlinuxref: the linux-diff formatter is bounded %s\n", failures ? "FAILED" : "ok");
	return failures;
}

static int testFlipArithmetic() {
	int failures = 0;
	failures += check(Flip::surfaceBytes(1920, 1080) == 1920ull * 1080 * 4,
	                  "flip: 1920x1080 surface size");
	failures += check(Flip::surfaceBytes(3840, 2160) == 3840ull * 2160 * 4,
	                  "flip: 3840x2160 surface size");
	failures += check(Flip::surfaceBytes(0, 1080) == 0 && Flip::surfaceBytes(1920, 0) == 0,
	                  "flip: zero-sized surface accepted");
	const uint64_t address = 0x123456789abcde00ull;
	failures += check(Flip::addressLo(address) == 0x9abcde00u &&
	                  Flip::addressHi(address) == 0x12345678u,
	                  "flip: address split");
	printf("\nflip: surface arithmetic and address split %s\n",
	       failures ? "FAILED" : "ok");
	return failures;
}

// A synthetic v1 discovery binary (binary_header + IPDS + one die + a GC
// table) for IpDiscovery::gcInfo. init() needs a >= 512 byte buffer whose
// checksum, IPDS and die header are right, so build those, then vary the GC
// table: its offset, table_id, version and where it ends.
static void buildDiscovery(uint8_t *b, uint16_t gcOff, uint32_t tableId, uint16_t gcMajor,
                           uint32_t se, uint32_t rbPerSe) {
	memset(b, 0, 512);
	auto p16 = [&](size_t o, uint16_t v) { b[o] = v & 0xff; b[o + 1] = v >> 8; };
	auto p32 = [&](size_t o, uint32_t v) { p16(o, v & 0xffff); p16(o + 2, v >> 16); };
	p32(0, 0x28211407);                        // binary_header: signature
	p16(4, 1); p16(6, 3);                      // version 1.3 (this card's ROM)
	p16(10, 512);                              // binary_size
	p16(12, 0x40); p16(16, 0x60);              // table_list[0] IP_DISCOVERY: offset, size
	p16(20, gcOff);                            // table_list[1] GC: offset
	p32(0x40, 0x53445049);                     // "IPDS"
	p16(0x40 + 12, 1);                         // num_dies
	p16(0x40 + 16, 0xb0);                      // die_info[0].die_offset
	p16(0xb0 + 2, 1);                          // die_header.num_ips
	if (gcOff) {
		p32(gcOff, tableId);                   // gpu_info_header
		p16(gcOff + 4, gcMajor); p16(gcOff + 6, 0);
		if (gcOff + 12 < 512) p32(gcOff + 12, se);
		if (gcOff + 24 < 512) p32(gcOff + 24, rbPerSe);
	}
	uint16_t sum = 0;
	for (size_t i = 10; i < 512; i++)
		sum = static_cast<uint16_t>(sum + b[i]);
	p16(8, sum);
}

static int testGcInfo() {
	int failures = 0;
	uint8_t buf[512];
	IpDiscovery d;
	uint32_t se = 99, rb = 99, ver = 0;

	buildDiscovery(buf, 0xc0, 0x4347, 1, 4, 4);
	failures += check(d.init(buf, sizeof(buf)), "gc_info: the synthetic binary initialises");
	failures += check(d.gcInfo(se, rb, &ver) && se == 4 && rb == 4 && ver == (1u << 16),
	                  "gc_info: good v1.0 table gives 4 SEs, 4 RBs per SE, version 1.0");
	buildDiscovery(buf, 0xc0, 0x4347, 2, 4, 4);
	d.init(buf, sizeof(buf));
	failures += check(d.gcInfo(se, rb, &ver) && ver == (2u << 16), "gc_info: v2 table accepted");

	se = rb = 99;
	buildDiscovery(buf, 0, 0x4347, 1, 4, 4);
	d.init(buf, sizeof(buf));
	failures += check(!d.gcInfo(se, rb) && se == 99 && rb == 99, "gc_info: zero table offset refused");
	buildDiscovery(buf, 0xc0, 0x4347, 3, 4, 4);
	d.init(buf, sizeof(buf));
	failures += check(!d.gcInfo(se, rb) && se == 99, "gc_info: version 3 refused (amdgpu: Unhandled GC info table)");
	buildDiscovery(buf, 0xc0, 0x4348, 1, 4, 4);
	d.init(buf, sizeof(buf));
	failures += check(!d.gcInfo(se, rb) && se == 99, "gc_info: wrong table_id refused (GC_TABLE_ID 0x4347)");
	buildDiscovery(buf, 512 - 16, 0x4347, 1, 4, 4);   // gc_num_rb_per_se falls past the buffer
	d.init(buf, sizeof(buf));
	failures += check(!d.gcInfo(se, rb) && se == 99, "gc_info: table truncated by the buffer refused");
	IpDiscovery none;
	failures += check(!none.gcInfo(se, rb), "gc_info: no discovery refused");

	printf("\ngc_info: %s\n", failures ? "FAILED" : "ok");
	return failures;
}

struct VmTestTable {
	uint64_t base;
	uint64_t entries[4096];
};

static bool readVmTestEntry(void *ctx, uint64_t address, uint64_t &entry) {
	VmTestTable *t = static_cast<VmTestTable *>(ctx);
	if (address < t->base || address >= t->base + sizeof(t->entries) || (address & 7))
		return false;
	entry = t->entries[(address - t->base) / 8];
	return true;
}

static int testGpuVm() {
	int failures = 0;
	const uint64_t physical = 0x0000123400000000ull;
	const uint64_t pte = GpuVm::encodePte(physical,
		GpuVm::kValid | GpuVm::kReadable | GpuVm::kWritable | GpuVm::kIsPte,
		true);
	failures += check((pte & GpuVm::kPhysicalMask) == physical && (pte & GpuVm::kValid) &&
	                  ((pte >> 7) & 0x1f) == GpuVm::kFragment64K,
	                  "gfx12 PTE encodes physical address, valid/write and 64 KiB fragment");
	const uint64_t pde2 = GpuVm::encodePde(0x0000000000400000ull, GpuVm::kValid | GpuVm::kSnooped, 2);
	const uint64_t pde1 = GpuVm::encodePde(0x0000000000410000ull, GpuVm::kValid | GpuVm::kSnooped, 1);
	const uint64_t pde0 = GpuVm::encodePde(0x0000000000420000ull, GpuVm::kValid | GpuVm::kSnooped, 0);
	failures += check(pde2 == (0x0000000000400000ull | GpuVm::kValid) &&
	                  pde1 == (0x0000000000410000ull | GpuVm::kValid) &&
	                  pde0 == (0x0000000000420000ull | GpuVm::kValid),
	                  "gfx12 regular PDEs encode GPU physical address and VALID only");
	const uint64_t bus = 0x00000012345000ull;
	const uint64_t systemPte = GpuVm::encodePte(
		bus, GpuVm::kSystem | GpuVm::kSnooped | GpuVm::kValid |
		GpuVm::kReadable | GpuVm::kWritable, false);
	failures += check(systemPte == ((bus & GpuVm::kPhysicalMask) |
		                              GpuVm::kSystem | GpuVm::kSnooped |
		                              GpuVm::kValid | GpuVm::kReadable | GpuVm::kWritable) &&
	                  !(systemPte & GpuVm::kFragMask) && !(systemPte & GpuVm::kMtypeMask),
	                  "gfx12 system PTE encodes bus address, SYSTEM/SNOOPED and cached MTYPE_NC");
	uint64_t converted = 0;
	failures += check(GpuVm::mcToPhysical(0x0000008012345000ull, 0x0000008000000000ull,
	                                      0x12, converted) &&
	                  converted == 0x0000000024345000ull,
	                  "gfx12 MC VRAM address converts to FB_OFFSET GPU physical address");
	failures += check(!GpuVm::mcToPhysical(0x0000007ffff00000ull, 0x0000008000000000ull,
	                                       0x12, converted),
	                  "gfx12 MC conversion rejects an address below the VRAM aperture");

	VmTestTable table { 0x0000000000400000ull, {} };
	/* One compact table image, laid out at 4 KiB boundaries. */
	const uint64_t root = table.base;
	const uint64_t pdb1 = root + 0x1000, pdb0 = root + 0x2000, ptb = root + 0x3000;
	auto put = [&table](uint64_t address, uint64_t value) {
		table.entries[(address - table.base) / 8] = value;
	};
	const uint64_t va = GpuVm::kVaStart + 0x12345000ull;
	put(root + GpuVm::index(va, 0) * 8, GpuVm::encodePde(pdb1, GpuVm::kValid | GpuVm::kSnooped, 2));
	put(pdb1 + GpuVm::index(va, 1) * 8, GpuVm::encodePde(pdb0, GpuVm::kValid | GpuVm::kSnooped, 1));
	put(pdb0 + GpuVm::index(va, 2) * 8, GpuVm::encodePde(ptb, GpuVm::kValid | GpuVm::kSnooped, 0));
	put(ptb + GpuVm::index(va, 3) * 8,
	    GpuVm::encodePte(physical, GpuVm::kValid | GpuVm::kReadable | GpuVm::kWritable | GpuVm::kIsPte,
	                      true));
	uint64_t got = 0, flags = 0;
	failures += check(GpuVm::walk(root, va + 0x345, readVmTestEntry, &table, got, flags) &&
	                  got == physical + 0x345 && (flags & GpuVm::kWritable),
	                  "gfx12 page-table walk returns the mapped physical address");
	failures += check(!GpuVm::walk(root, 0x2000, readVmTestEntry, &table, got, flags),
	                  "gfx12 page-table walk rejects an unmapped VA");
	/* Negative control: the round 2-4 leaf (no bit 63) is a directory entry to GFX12 and faults. */
	put(ptb + GpuVm::index(va, 3) * 8,
	    GpuVm::encodePte(physical, GpuVm::kValid | GpuVm::kSnooped | GpuVm::kReadable | GpuVm::kWritable,
	                      true));
	failures += check(!GpuVm::walk(root, va + 0x345, readVmTestEntry, &table, got, flags),
	                  "gfx12 page-table walk faults on a leaf PTE without IS_PTE (bit 63)");
	return failures;
}

// --- W13: the VMID pool (src/vmid.cpp) -----------------------------------------

namespace {
struct FakeFences {
	uint32_t now[Vmid::kMaxDomains] {};
};
bool fakeReached(void *context, uint32_t domain, uint32_t seq) {
	// Wrap-aware "now >= seq", as the kext's fenceReached does.
	return static_cast<int32_t>(static_cast<FakeFences *>(context)->now[domain] - seq) >= 0;
}
} // namespace

static int testVmidPool() {
	using namespace Vmid;
	int f = 0;
	FakeFences fences;
	Pool pool;
	Grant g;

	// Reuse: the same owner and page directory keep their VMID; no rebind, no flush.
	pool.init(fakeReached, &fences);
	f += check(pool.grab(1, 0x1000, 0, g) == Result::Ok && g.rebind && g.flush && !g.stolen &&
	           g.vmid >= kFirst && g.vmid <= kLast, "vmid: first grab binds a fresh VMID");
	const uint32_t v1 = g.vmid;
	f += check(!pool.flushComplete(2, v1, g.flushSeq), "vmid: another owner cannot acknowledge this VMID's flush");
	f += check(pool.grab(1, 0x1000, 0, g) == Result::Ok && g.vmid == v1 && !g.rebind && g.flush,
	           "vmid: a bind keeps its flush pending until hardware acknowledgement");
	f += check(pool.flushComplete(1, v1, g.flushSeq), "vmid: successful hardware invalidation acknowledges the bind flush");
	f += check(pool.grab(1, 0x1000, 0, g) == Result::Ok && g.vmid == v1 && !g.rebind && !g.flush,
	           "vmid: same owner and PD reuse the acknowledged VMID without another flush");

	// A flush is owed only when the client removed PTEs (its tlbSeq moved) since the last acknowledged flush.
	f += check(pool.grab(1, 0x1000, 3, g) == Result::Ok && g.vmid == v1 && !g.rebind && g.flush,
	           "vmid: tlbSeq advanced -> flush, still no rebind");
	const uint64_t flush3 = g.flushSeq;
	f += check(pool.grab(1, 0x1000, 3, g) == Result::Ok && g.flush,
	           "vmid: failed/unacknowledged flush remains pending on retry");
	f += check(pool.grab(1, 0x1000, 4, g) == Result::Ok && g.flush,
	           "vmid: a newer PTE-removal sequence extends an outstanding flush");
	f += check(!pool.flushComplete(1, v1, flush3),
	           "vmid: an acknowledgement for an older sequence cannot clear a newer pending flush");
	f += check(pool.flushComplete(1, v1, g.flushSeq), "vmid: the flush is cleared only after acknowledgement");
	f += check(pool.grab(1, 0x1000, 4, g) == Result::Ok && !g.flush, "vmid: acknowledged latest flush is not repeated");
	// Negative control: a pool that ignored tlbSeq or acknowledged before hardware completion would fail these checks.

	// A flush does not need an idle VMID (an invalidation only drops cached translations).
	pool.noteSubmit(v1, 0, 10);
	f += check(pool.grab(1, 0x1000, 5, g) == Result::Ok && g.vmid == v1 && g.flush && !g.rebind,
	           "vmid: a busy VMID may be flushed");
	fences.now[0] = 10;

	// A changed page directory is not compatible: the client gets a rebind and the idle old slot is released.
	f += check(pool.grab(1, 0x2000, 0, g) == Result::Ok && g.rebind && g.flush, "vmid: new PD -> rebind");
	uint32_t owned = 0;
	for (uint32_t v = kFirst; v <= kLast; v++)
		owned += pool.ownerOf(v) == 1;
	f += check(owned == 1, "vmid: the stale slot of the same owner is released (owns %u)", owned);

	// Fifteen owners get fifteen distinct VMIDs.
	pool.init(fakeReached, &fences);
	fences = FakeFences {};
	bool seen[kSlots] {};
	bool distinct = true;
	for (uintptr_t o = 1; o <= 15; o++) {
		if (pool.grab(o, o * 0x1000, 0, g) != Result::Ok || seen[g.vmid] || g.stolen)
			distinct = false;
		seen[g.vmid] = true;
	}
	f += check(distinct && !seen[0], "vmid: 15 owners, 15 distinct VMIDs, VMID 0 never granted");

	// Steal: all idle, the 16th takes the LEAST recently used. Owner 1 is older than 2..15; touch 1
	// again and owner 2 becomes the victim.
	pool.grab(1, 0x1000, 0, g);
	const uint32_t v2 = [&] { for (uint32_t v = kFirst; v <= kLast; v++) if (pool.ownerOf(v) == 2) return v; return 0u; }();
	f += check(pool.grab(16, 0x16000, 0, g) == Result::Ok && g.rebind && g.stolen && g.vmid == v2,
	           "vmid: steal takes the least recently used idle VMID (got %u want %u)", g.vmid, v2);
	f += check(pool.ownerOf(v2) == 16, "vmid: the thief owns the stolen VMID");
	f += check(g.prevOwner == 2, "vmid: a steal reports the previous owner (a fault latched for it is attributed to it, not to the thief)");
	f += check(pool.grab(2, 0x2000, 0, g) == Result::Ok && g.rebind && g.vmid != v2,
	           "vmid: the victim comes back through a rebind on another VMID");

	// Never steal a busy VMID; exhaustion returns the fence to wait on.
	pool.init(fakeReached, &fences);
	fences = FakeFences {};
	for (uintptr_t o = 1; o <= 15; o++) {
		pool.grab(o, o * 0x1000, 0, g);
		pool.noteSubmit(g.vmid, 0, static_cast<uint32_t>(o));      // owner o: fence seq o on domain 0
	}
	f += check(pool.grab(16, 0x16000, 0, g) == Result::Busy && g.waitDomain == 0 && g.waitSeq == 1,
	           "vmid: all busy -> Busy on the oldest job's fence (seq %u)", g.waitSeq);
	bool untouched = true;
	for (uintptr_t o = 1; o <= 15; o++) {
		bool has = false;
		for (uint32_t v = kFirst; v <= kLast; v++)
			has |= pool.ownerOf(v) == o;
		untouched &= has;
	}
	f += check(untouched, "vmid: a Busy grab takes nothing from anyone");

	// Fairness: while that fence is pending a different newcomer waits too, but an owner that still
	// has its VMID is served (the deliberate deviation from amdgpu).
	f += check(pool.grab(17, 0x17000, 0, g) == Result::Busy && g.waitSeq == 1, "vmid: a second newcomer waits for the same fence");
	f += check(pool.grab(5, 5 * 0x1000, 0, g) == Result::Ok && !g.rebind, "vmid: a bound owner is not starved by the wait");

	// Fence 5 reached: owners 1..5 are idle; the thief takes the LRU among them (owner 1) and only them.
	fences.now[0] = 5;
	f += check(pool.grab(16, 0x16000, 0, g) == Result::Ok && g.stolen, "vmid: fence reached -> the waiter gets a VMID");
	f += check(pool.ownerOf(g.vmid) == 16, "vmid: the waiter owns it");
	bool busyKept = true;
	for (uintptr_t o = 6; o <= 15; o++) {
		bool has = false;
		for (uint32_t v = kFirst; v <= kLast; v++)
			has |= pool.ownerOf(v) == o;
		busyKept &= has;
	}
	f += check(busyKept, "vmid: owners with jobs in flight (seq 6..15) keep their VMIDs");
	f += check(pool.ownerOf(g.vmid) == 16 && pool.grab(1, 0x1000, 0, g) == Result::Ok, "vmid: the victim is idle owner 1 (it rebinds)");

	// Fairness across domains: the waiter is on domain 0; a VMID that frees up on domain 1 meanwhile
	// must NOT go to a newcomer who arrived later (amdgpu's vmid_wait).
	pool.init(fakeReached, &fences);
	fences = FakeFences {};
	for (uintptr_t o = 1; o <= 14; o++) {
		pool.grab(o, o * 0x1000, 0, g);
		pool.noteSubmit(g.vmid, 0, static_cast<uint32_t>(o));
	}
	pool.grab(15, 15 * 0x1000, 0, g);
	const uint32_t v15 = g.vmid;
	pool.noteSubmit(v15, 1, 1);
	f += check(pool.grab(16, 0x16000, 0, g) == Result::Busy && g.waitDomain == 0, "vmid: waiter parks on domain 0");
	fences.now[1] = 1;                       // owner 15's job finished: a VMID is idle now
	f += check(pool.grab(17, 0x17000, 0, g) == Result::Busy && g.waitDomain == 0,
	           "vmid: an idle VMID is not handed to a newcomer while an earlier waiter is pending");
	fences.now[0] = 1;                       // the waiter's fence
	f += check(pool.grab(16, 0x16000, 0, g) == Result::Ok, "vmid: the waiter is served once its fence is reached");

	// Several fence domains and sequence wrap.
	pool.init(fakeReached, &fences);
	fences = FakeFences {};
	pool.grab(1, 0x1000, 0, g);
	const uint32_t vm = g.vmid;
	pool.noteSubmit(vm, 0, 0xfffffffeu);
	pool.noteSubmit(vm, 1, 7);
	fences.now[0] = 1;                       // wrapped past 0xfffffffe
	f += check(!pool.idle(vm), "vmid: busy while domain 1 has not reached its seq");
	fences.now[1] = 7;
	f += check(pool.idle(vm), "vmid: idle once every domain reached its seq, wrap included");

	// The gfx ring is a fence domain too (W12k client IBs, S8 mode 2): a VMID with a gfx IB in flight is never rebound to another
	// client until the ring's fence reaches that IB's seq (wrap-aware), whatever the compute domains say.
	uint32_t released = 0;
	pool.init(fakeReached, &fences);
	fences = FakeFences {};
	for (uintptr_t o = 1; o <= 15; o++)
		pool.grab(o, o * 0x1000, 0, g);
	pool.grab(15, 15 * 0x1000, 0, g);
	const uint32_t vgfx = g.vmid;
	fences.now[kDomainGfx] = 0xfffffff0u;                        // the gfx ring is 14 short of the IB's seq, which is close to the wrap
	pool.noteSubmit(vgfx, kDomainGfx, 0xfffffffeu);              // owner 15's gfx IB: seq 0xfffffffe on the gfx domain
	f += check(!pool.idle(vgfx), "vmid gfx: busy while the gfx fence has not reached the IB's seq");
	f += check(pool.grab(16, 0x16000, 0, g) == Result::Ok && g.stolen && g.vmid != vgfx && pool.ownerOf(vgfx) == 15,
	           "vmid gfx: a newcomer takes an idle VMID, never the one with a gfx IB in flight");
	const uint32_t vnew = g.vmid;
	// Everything else busy on compute domain 0, only the gfx one on domain 2: nothing is available and the pool names the right fence.
	for (uint32_t v = kFirst; v <= kLast; v++)
		if (v != vgfx)
			pool.noteSubmit(v, 0, 50 + v);
	f += check(pool.grab(17, 0x17000, 0, g) == Result::Busy, "vmid gfx: every VMID busy (14 on compute, 1 on gfx) -> Busy");
	fences.now[0] = 100;                                         // all compute work done; the gfx IB is still in flight
	// The newcomer's wait is pinned to the oldest job in the pool (amdgpu's vmid_wait): that is the gfx IB, so it is still Busy, on the
	// GFX fence, although fourteen VMIDs are idle by now.
	f += check(pool.grab(17, 0x17000, 0, g) == Result::Busy && g.waitDomain == kDomainGfx && g.waitSeq == 0xfffffffeu && pool.ownerOf(vgfx) == 15,
	           "vmid gfx: compute fences passing does not free a VMID that is busy on the gfx domain; the wait names the gfx fence");
	f += check(!pool.forget(15, false, released) && pool.ownerOf(vgfx) == 15,
	           "vmid gfx: the owner's close is refused while its gfx IB is in flight (the kext drains first)");
	fences.now[kDomainGfx] = 0xfffffffdu;                        // one short of the seq
	f += check(!pool.idle(vgfx) && pool.grab(17, 0x17000, 0, g) == Result::Busy, "vmid gfx: one short of the seq is still busy");
	fences.now[kDomainGfx] = 1;                                  // wrapped past 0xfffffffe
	f += check(pool.idle(vgfx), "vmid gfx: idle once the gfx fence wrapped past the seq");
	f += check(pool.forget(15, false, released) && released == vgfx, "vmid gfx: the close is accepted once the IB is done");
	f += check(pool.grab(17, 0x17000, 0, g) == Result::Ok && g.rebind, "vmid gfx: the waiter is served once the gfx fence is reached");
	(void)vnew;
	// The gfx and a compute domain on the same VMID: both must pass.
	pool.init(fakeReached, &fences);
	fences = FakeFences {};
	pool.grab(1, 0x1000, 0, g);
	const uint32_t vb = g.vmid;
	pool.noteSubmit(vb, 0, 5);
	pool.noteSubmit(vb, kDomainGfx, 9);
	fences.now[0] = 5;
	f += check(!pool.idle(vb), "vmid gfx: compute done, gfx still pending -> busy");
	fences.now[kDomainGfx] = 9;
	f += check(pool.idle(vb), "vmid gfx: both domains done -> idle");

	// "Grab, then read the VMID": a client's remembered VMID goes stale when the pool moves it; the VMID a job must run in is the
	// one the grab returned (the kext's rtSubmitIb read the remembered one before the grab: tools/check-vmid-order.sh keeps that out).
	pool.init(fakeReached, &fences);
	fences = FakeFences {};
	pool.grab(1, 0x1000, 0, g);
	const uint32_t remembered = g.vmid;                          // what the client's c.vmid holds
	for (uintptr_t o = 2; o <= 15; o++)
		pool.grab(o, o * 0x1000, 0, g);
	pool.grab(16, 0x16000, 0, g);                                // steals the LRU idle VMID: owner 1's
	f += check(pool.ownerOf(remembered) == 16, "vmid order: the least recently used owner lost its VMID to the newcomer");
	f += check(pool.grab(1, 0x1000, 0, g) == Result::Ok && g.vmid != remembered && g.rebind,
	           "vmid order: owner 1's next grab returns another VMID than the one it remembers (use the grab's result, not c.vmid)");

	// Exhaustion by pinning (static VMIDs, step S7).
	pool.init(fakeReached, &fences);
	fences = FakeFences {};
	bool pinsOk = true;
	for (uintptr_t o = 1; o <= 15; o++)
		pinsOk &= pool.pin(o, o * 0x1000, 0, g) == Result::Ok && pool.pinned(g.vmid);
	f += check(pinsOk, "vmid: 15 pins succeed");
	f += check(pool.pin(16, 0x16000, 0, g) == Result::Exhausted, "vmid: the 16th pin is Exhausted");
	f += check(pool.grab(16, 0x16000, 0, g) == Result::Exhausted, "vmid: nothing can be stolen from pinned VMIDs");
	f += check(pool.grab(3, 3 * 0x1000, 0, g) == Result::Ok && !g.rebind, "vmid: a pinned owner still reuses its VMID");
	released = 0;
	f += check(pool.forget(3, false, released) && released != 0 && pool.ownerOf(released) == 0,
	           "vmid: forget releases a pinned VMID and reports it");
	f += check(pool.grab(16, 0x16000, 0, g) == Result::Ok && g.vmid == released, "vmid: the released VMID is granted again");

	// forget: refused while work is in flight, forced after a recovery.
	pool.init(fakeReached, &fences);
	fences = FakeFences {};
	pool.grab(1, 0x1000, 0, g);
	pool.noteSubmit(g.vmid, 0, 5);
	f += check(!pool.forget(1, false, released) && pool.ownerOf(g.vmid) == 1, "vmid: forget is refused with a job in flight");
	f += check(pool.forget(1, true, released) && released == g.vmid && pool.ownerOf(g.vmid) == 0 && pool.idle(g.vmid),
	           "vmid: a forced forget releases it and clears the pending work");

	// A VMID whose hardware state cannot be trusted is quarantined until a GPU reset.
	pool.init(fakeReached, &fences);
	pool.grab(1, 0x1000, 0, g);
	const uint32_t quarantined = g.vmid;
	f += check(pool.quarantine(1, quarantined) && pool.ownerOf(quarantined) == 0 && pool.pinned(quarantined),
	           "vmid: quarantine drops ownership and pins an uncertain hardware VMID");
	bool avoided = true;
	for (uintptr_t o = 2; o <= 15; o++)
		avoided &= pool.grab(o, o * 0x1000, 0, g) == Result::Ok && g.vmid != quarantined;
	f += check(avoided, "vmid: no client can receive a quarantined VMID");
	pool.unbindAll();
	f += check(!pool.pinned(quarantined) && pool.grab(16, 0x16000, 0, g) == Result::Ok,
	           "vmid: GPU reset unbindAll releases quarantined VMIDs");

	// Reserved VMIDs are never granted.
	pool.init(fakeReached, &fences, 1u << 8);
	fences = FakeFences {};
	bool reservedHit = false;
	for (uintptr_t o = 1; o <= 14; o++)
		reservedHit |= pool.grab(o, o * 0x1000, 0, g) != Result::Ok || g.vmid == 8;
	f += check(!reservedHit, "vmid: 14 grants with VMID 8 reserved never return it");
	f += check(pool.grab(15, 0x15000, 0, g) == Result::Ok && g.stolen && g.vmid != 8,
	           "vmid: the 15th owner steals an idle VMID; the reserved one stays out");

	// unbindAll (wake / GPU reset): nothing is bound any more, pins included.
	pool.unbindAll();
	bool none = true;
	for (uint32_t v = kFirst; v <= kLast; v++)
		none &= pool.ownerOf(v) == 0 && !pool.pinned(v);
	f += check(none && pool.grab(1, 0x1000, 0, g) == Result::Ok && g.rebind, "vmid: after unbindAll the next grab rebinds");

	f += check(pool.grab(0, 0x1000, 0, g) == Result::Exhausted, "vmid: owner 0 is invalid");
	return f;
}

// --- W13 S6: demand-allocated page tables (src/ptpages.cpp) ---------------------------------

namespace {
struct FakeChunks {
	uint64_t next { 0x1000000 };
	uint32_t live { 0 }, allocs { 0 }, frees { 0 };
	uint32_t failAfter { 0xffffffffu };     // refuse the allocation after this many
	uint64_t freed[256];
};
bool fakeAllocChunk(void *ctx, uint64_t &off) {
	auto *f = static_cast<FakeChunks *>(ctx);
	if (f->allocs >= f->failAfter)
		return false;
	off = f->next;
	f->next += 0x10000;
	f->allocs++;
	f->live++;
	return true;
}
void fakeFreeChunk(void *ctx, uint64_t off) {
	auto *f = static_cast<FakeChunks *>(ctx);
	if (f->frees < 256)
		f->freed[f->frees] = off;
	f->frees++;
	f->live--;
}
} // namespace

static int testPtPages() {
	int f = 0;
	FakeChunks chunks;
	PtPages::Backend be { fakeAllocChunk, fakeFreeChunk, &chunks };
	static PtPages::Table t;
	t.init(PtPages::kMaxPages);
	uint64_t off = 0;

	// A client's first pages (root, PDB1, PDB0, one PT) live in ONE 64 KiB chunk, 4 KiB apart.
	bool ok = true;
	uint64_t first = 0;
	for (uint32_t i = 0; i < 4; i++) {
		ok &= t.page(i, be, off);
		if (i == 0)
			first = off;
		ok &= off == first + 0x1000ull * i;
	}
	f += check(ok && t.pages() == 4 && t.chunksHeld() == 1 && chunks.allocs == 1, "ptpages: four pages share one chunk, packed 4 KiB apart");
	f += check(t.page(2, be, off) && off == first + 0x2000 && t.pages() == 4, "ptpages: asking again returns the same page and allocates nothing");
	f += check(t.offsetOf(3) == first + 0x3000 && t.offsetOf(9) == 0 && !t.has(9), "ptpages: offsetOf / has for backed and unbacked pages");

	// Sparse: a far PT page costs one page, not the distance.
	ok = t.page(900, be, off) && off == first + 0x4000 && t.pages() == 5 && t.chunksHeld() == 1;
	f += check(ok, "ptpages: a far-away logical page takes the next free slot of the chunk (no 4 MiB image)");

	// The 17th page opens a second chunk.
	for (uint32_t i = 10; i < 21; i++)
		t.page(i, be, off);
	f += check(t.pages() == 16 && t.chunksHeld() == 1, "ptpages: 16 pages fill the first chunk exactly");
	f += check(t.page(21, be, off) && t.chunksHeld() == 2 && chunks.allocs == 2, "ptpages: the 17th page opens a second chunk");

	// Dropping: a slot is reused; an emptied chunk goes back to the allocator.
	t.drop(21, be);
	f += check(t.chunksHeld() == 1 && chunks.frees == 1, "ptpages: dropping the only page of a chunk frees that chunk");
	t.drop(3, be);
	f += check(t.page(700, be, off) && off == first + 0x3000, "ptpages: a dropped slot is reused first");

	// Quota and allocator failure leave no half-made page.
	PtPages::Table q;
	FakeChunks c2;
	PtPages::Backend b2 { fakeAllocChunk, fakeFreeChunk, &c2 };
	q.init(3);
	bool three = q.page(0, b2, off) && q.page(1, b2, off) && q.page(2, b2, off);
	f += check(three && !q.page(3, b2, off) && q.pages() == 3 && !q.has(3), "ptpages: the quota refuses the 4th page and leaves no trace");
	PtPages::Table r;
	FakeChunks c3;
	c3.failAfter = 1;
	PtPages::Backend b3 { fakeAllocChunk, fakeFreeChunk, &c3 };
	r.init(PtPages::kMaxPages);
	bool filled = true;
	for (uint32_t i = 0; i < 16; i++)
		filled &= r.page(i, b3, off);
	f += check(filled && !r.page(16, b3, off) && r.pages() == 16 && !r.has(16) && r.chunksHeld() == 1,
	           "ptpages: an allocator that refuses the second chunk fails the page cleanly");

	// Release gives every chunk back exactly once.
	t.release(be);
	f += check(t.pages() == 0 && t.chunksHeld() == 0 && chunks.live == 0, "ptpages: release returns every chunk (none left live)");
	bool unique = true;
	for (uint32_t i = 0; i < chunks.frees && i < 256; i++)
		for (uint32_t j = i + 1; j < chunks.frees && j < 256; j++)
			unique &= chunks.freed[i] != chunks.freed[j];
	f += check(unique, "ptpages: no chunk was freed twice");

	// Worst case: a client holding its whole quota, kMaxPages pages = kMaxPages / 16 chunks.
	PtPages::Table w;
	FakeChunks c4;
	PtPages::Backend b4 { fakeAllocChunk, fakeFreeChunk, &c4 };
	w.init(PtPages::kMaxPages);
	bool all = true;
	for (uint32_t i = 0; i < PtPages::kMaxPages; i++)
		all &= w.page(i, b4, off);
	f += check(all && w.pages() == PtPages::kMaxPages && w.chunksHeld() == PtPages::kMaxPages / PtPages::kChunkPages,
	           "ptpages: a client holding its whole quota takes kMaxPages / 16 chunks");
	w.release(b4);
	f += check(c4.live == 0, "ptpages: and gives them all back");

	// Pool-slot layout: the old layout (26 MiB, 64 KiB stride) runs into the gfx region at 30 MiB with slot 64.
	uint32_t area = 0;
	const uint32_t base = 26u << 20, gfx = 30u << 20;
	f += check(PtPages::areaFor(base, 0x10000, 0, gfx, area) && area == base, "layout: slot 0 at the base");
	f += check(PtPages::areaFor(base, 0x10000, 63, gfx, area) && area + 0x10000 == gfx, "layout: slot 63 ends exactly at the gfx region");
	f += check(!PtPages::areaFor(base, 0x10000, 64, gfx, area), "layout: slot 64 (which the old code would have placed on the gfx ring) is refused");
	f += check(PtPages::areaFor(27u << 20, 0x3000, 255, gfx, area) && !PtPages::areaFor(27u << 20, 0x3000, 256, gfx, area),
	           "layout: the compact 12 KiB client area fits 256 clients below the gfx region, 257 is refused");
	f += check(PtPages::areaFor(0, 10, 1, 20, area) && !PtPages::areaFor(0, 10, 1, 19, area), "layout: an area that overruns the limit by one byte is refused");
	f += check(!PtPages::areaFor(base, 0, 0, gfx, area) && !PtPages::areaFor(0xfffff000u, 0x10000, 1, 0xffffffffu, area),
	           "layout: a zero stride and a 32-bit overflow are refused");
	return f;
}

// --- hub-task-340: differential test of the page-table writing ---------------------------------------------------------------
// The pre-S8 code (test/ref/legacy-vmtable-ref.inc, verbatim from commit 0cfa416) against src/gpuvmtable.cpp, which the kext now runs for vmMap, vmMapHost
// and vmUnmap, on the contiguous 4 MiB image of modes 0 and 1: return values, the PT pages handed to vmTableSync, and the whole image byte for byte
// (PDEs, PTE flags: IS_PTE bit 63, EXECUTABLE, SNOOPED/SYSTEM, FRAG, the W22 set/clear masks). A third image is built with the sparse accessor of
// rdna4-vmshared=2 and compared logically (every PTE equal, PDE validity equal).

#include "ref/legacy-vmtable-ref.inc"

namespace {

constexpr uint64_t kTableBytes = 4u << 20;
constexpr uint64_t kRootPhys = 0x10000000ull;
constexpr uint64_t kFbMcBase = 0x8000000000ull;

struct PolicySet { bool isPteOff, execOff; uint64_t pteSet, pteClear; const char *name; };
const PolicySet kPolicies[] = {
	{ false, false, 0, 0, "default" },
	{ false, true, 0, 0, "rdna4-vm-exec=0" },
	{ true, false, 0, 0, "rdna4-vm-ispte=0" },
	{ false, false, 1ull << 54, GpuVm::kExecutable, "set MTYPE bit, clear EXECUTABLE" },
	{ true, true, GpuVm::kSnooped, 0, "ispte=0, exec=0, SNOOPED set" },
};

// The new code behind an accessor, with the kernel wrappers' (runtime.cpp vmMap/vmMapHost/vmUnmap) argument checks and sync order mirrored.
struct NewImage {
	std::vector<uint64_t> words;              // contiguous image (legacy accessor)
	uint64_t rootPhys { kRootPhys };
	GpuVmTable::Policy pol {};
	uint64_t fbMcBase { kFbMcBase };
	uint32_t fbOffset { 0 };
	std::vector<std::pair<uint32_t, uint32_t>> syncs;
	bool failSync { false };
	bool sync(uint32_t offset, uint32_t bytes) { syncs.push_back({ offset, bytes }); return !failSync; }
};

uint64_t *newEntry(void *ctx, uint64_t off) {
	auto *n = static_cast<NewImage *>(ctx);
	return off < kTableBytes ? GpuVmTable::legacyEntry(n->words.data(), off) : nullptr;
}

bool newPhys(void *ctx, uint64_t off, uint64_t &phys) {
	phys = GpuVmTable::legacyPhys(static_cast<NewImage *>(ctx)->rootPhys, off);
	return true;
}

bool newVmMap(NewImage &n, uint64_t va, uint64_t mc, uint64_t bytes, bool executable) {
	if (!bytes || (va & (GpuVm::kPageBytes - 1)) || (mc & (GpuVm::kPageBytes - 1)))
		return false;
	uint64_t physical = 0;
	if (!GpuVm::mcToPhysical(mc, n.fbMcBase, n.fbOffset, physical))
		return false;
	const uint64_t end = va + ((bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1));
	if (end < va || end > GpuVm::kVaEnd)
		return false;
	const GpuVmTable::Access access { newEntry, newPhys, &n };
	GpuVmTable::Span span;
	if (!GpuVmTable::mapVram(access, n.pol, kTableBytes, va, end, physical, executable, span))
		return false;
	if (span.firstPt == ~0ull || !n.sync(0, 0x3000))
		return false;
	for (uint64_t pt = span.firstPt; pt <= span.lastPt; pt += 0x1000)
		if (!n.sync(static_cast<uint32_t>(pt), 0x1000))
			return false;
	return true;
}

bool newVmMapHost(NewImage &n, uint64_t va, const uint64_t *pageBuses, uint64_t bytes, bool executable) {
	if (!pageBuses || !bytes || (va & (GpuVm::kPageBytes - 1)))
		return false;
	const uint64_t mapped = (bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1);
	const uint64_t end = va + mapped;
	if (mapped < bytes || end < va || end > GpuVm::kVaEnd)
		return false;
	const GpuVmTable::Access access { newEntry, newPhys, &n };
	GpuVmTable::Span span;
	if (!GpuVmTable::mapHost(access, n.pol, kTableBytes, va, end, pageBuses, executable, span))
		return false;
	if (span.firstPt == ~0ull || !n.sync(0, 0x3000))
		return false;
	for (uint64_t pt = span.firstPt; pt <= span.lastPt; pt += 0x1000)
		if (!n.sync(static_cast<uint32_t>(pt), 0x1000))
			return false;
	return true;
}

void newVmUnmap(NewImage &n, uint64_t va, uint64_t bytes) {
	if (!bytes || va & (GpuVm::kPageBytes - 1))
		return;
	const uint64_t end = va + ((bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1));
	const GpuVmTable::Access access { newEntry, newPhys, &n };
	GpuVmTable::Span span;
	GpuVmTable::unmap(access, kTableBytes, va, end, span);
	for (uint64_t pt = span.firstPt; pt != ~0ull && pt <= span.lastPt; pt += 0x1000)
		n.sync(static_cast<uint32_t>(pt), 0x1000);
}

// rtOpen's initial image: root -> PDB1 -> PDB0.
void initLegacy(std::vector<uint64_t> &w, uint64_t rootPhys) {
	std::fill(w.begin(), w.end(), 0);
	w[0] = GpuVm::encodePde(rootPhys + 0x1000, GpuVm::kValid, 2);
	w[0x1000 / 8 + GpuVm::index(GpuVm::kVaStart, 1)] = GpuVm::encodePde(rootPhys + 0x2000, GpuVm::kValid, 1);
}

struct Pair {
	LegacyRef ref;
	NewImage nw;
	std::vector<uint64_t> refWords;
	int failures { 0 };
	const char *policy { "" };
	uint32_t ops { 0 }, okMaps { 0 }, failedMaps { 0 }, okHost { 0 }, failedHost { 0 }, unmaps { 0 };

	void setup(const PolicySet &p, uint32_t fbOffset) {
		refWords.assign(kTableBytes / 8, 0);
		ref.shadow = refWords.data();
		ref.rootPhys = kRootPhys;
		ref.tableBytes = kTableBytes;
		ref.pol = { p.isPteOff, p.execOff, p.pteSet, p.pteClear };
		ref.fbMcBase = kFbMcBase;
		ref.fbOffset = fbOffset;
		nw.pol = GpuVmTable::Policy { p.isPteOff, p.execOff, p.pteSet, p.pteClear };
		nw.fbMcBase = kFbMcBase;
		nw.fbOffset = fbOffset;
		nw.words.assign(kTableBytes / 8, 0);
		policy = p.name;
		reopen();
	}
	void reopen() {
		initLegacy(refWords, kRootPhys);
		nw.words = refWords;
		ref.syncs.clear();
		nw.syncs.clear();
	}
	void setFailSync(bool f) { ref.failSync = nw.failSync = f; }

	// After one operation: same result, same syncs, same bytes.
	void compare(const char *what, bool rr, bool rn) {
		ops++;
		auto fail = [&](const char *why) {
			if (failures < 5)
				fprintf(stderr, "FAIL: vmtable diff [%s] op %u %s: %s\n", policy, ops, what, why);
			failures++;
		};
		if (rr != rn)
			fail("return value differs from the pre-S8 code");
		if (ref.syncs != nw.syncs)
			fail("the PT pages handed to vmTableSync differ");
		if (memcmp(refWords.data(), nw.words.data(), kTableBytes) != 0) {
			uint64_t i = 0;
			while (refWords[i] == nw.words[i])
				i++;
			char buf[160];
			snprintf(buf, sizeof(buf), "image differs at byte 0x%llx: old 0x%016llx new 0x%016llx", (unsigned long long)(i * 8),
			         (unsigned long long)refWords[i], (unsigned long long)nw.words[i]);
			fail(buf);
		}
		ref.syncs.clear();
		nw.syncs.clear();
	}

	// The pre-S8 code mapped up to 2 GiB above kVaStart, the second GiB into PT pages no directory reaches; the new code refuses
	// anything past the first GiB, and so is expected to.
	static bool beyondDense(uint64_t va, uint64_t bytes) {
		const uint64_t end = va + ((bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1));

		return end >= va && end > GpuVm::kVaStart + (1ull << 30);
	}
	void map(uint64_t va, uint64_t mc, uint64_t bytes, bool exec) {
		const bool a = !beyondDense(va, bytes) && legacyVmMap(ref, va, mc, bytes, exec), b = newVmMap(nw, va, mc, bytes, exec);
		(a ? okMaps : failedMaps)++;
		compare("map", a, b);
	}
	void mapHost(uint64_t va, const std::vector<uint64_t> &buses, uint64_t bytes, bool exec) {
		const uint64_t mapped = (bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1);
		bool aligned = mapped >= bytes && buses.size() >= mapped / GpuVm::kPageBytes;
		for (uint64_t i = 0; aligned && i < mapped / GpuVm::kPageBytes; i++)
			aligned = !(buses[i] & (GpuVm::kPageBytes - 1)) &&
			          buses[i] <= GpuVm::kPhysicalMask;
		/* The pre-S8 implementation could partially write before discovering a
		 * misaligned later page. The new contract rejects that range atomically. */
		const bool a = aligned && !beyondDense(va, bytes) && legacyVmMapHost(ref, va, buses.data(), bytes, exec),
		           b = newVmMapHost(nw, va, buses.data(), bytes, exec);
		(a ? okHost : failedHost)++;
		compare("mapHost", a, b);
	}
	// The new code stops unmapping at the end of the dense image, as map() refuses past it; the pre-S8 code clears and syncs
	// table pages beyond (0x203000 and up), so it is given only the part of the range below the end.
	void unmap(uint64_t va, uint64_t bytes) {
		const uint64_t limit = GpuVm::kVaStart + GpuVmTable::denseVa(kTableBytes);

		if (va < limit)
			legacyVmUnmap(ref, va, bytes < limit - va ? bytes : limit - va);
		newVmUnmap(nw, va, bytes);
		unmaps++;
		compare("unmap", true, true);
	}
};

struct Rng {
	uint64_t s;
	uint64_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
	uint64_t below(uint64_t n) { return next() % n; }
};

} // namespace

static int testVmTableDifferential() {
	int failures = 0;
	uint32_t totOps = 0, totOk = 0, totBad = 0, totHostOk = 0, totHostBad = 0, totUnmap = 0;
	const uint64_t V = GpuVm::kVaStart;
	const uint64_t MC = kFbMcBase;
	for (const PolicySet &pol : kPolicies) {
		for (uint32_t fbOffset : { 0u, 0x10u }) {
			static Pair pair;
			pair = Pair {};
			pair.setup(pol, fbOffset);
			Pair &P = pair;
			{
				const GpuVmTable::Access access { newEntry, newPhys, &P.nw };
				GpuVmTable::Span span;
				const uint64_t highPhysical = GpuVm::kPhysicalMask + GpuVm::kPageBytes;
				failures += check(!GpuVmTable::mapVram(access, P.nw.pol, kTableBytes,
				                                GpuVm::kVaStart + 0x10000, GpuVm::kVaStart + 0x11000,
				                                highPhysical, false, span) && span.firstPt == ~0ull,
				           "dense: an aligned VRAM address above the hardware physical mask is rejected before writing PTEs");
				failures += check(!GpuVmTable::mapVram(access, P.nw.pol, kTableBytes,
				                                GpuVm::kVaStart + 0x12000, GpuVm::kVaStart + 0x14000,
				                                GpuVm::kPhysicalMask, false, span) && span.firstPt == ~0ull,
				           "dense: a VRAM range that crosses the hardware physical limit is rejected before writing its first PTE");
			}

			// 1. The boot self-test / rtOpen layout: ring (executable), EOP, rptr, wptr, fence, kernarg, then user buffers.
			P.map(V + 0x0000, MC + 0x1a000000, 0x1000, true);
			for (uint32_t i = 1; i < 6; i++)
				P.map(V + 0x1000ull * i, MC + 0x1a000000 + 0x1000ull * i, 0x1000, false);
			// a program image (12 KiB, executable), a 256 KiB device buffer on a 64 KiB boundary (FRAG=4), one that is not aligned to it
			P.map(V + 0x10000, MC + 0x20000000, 0x3000, true);
			P.map(V + 0x40000, MC + 0x30000000, 0x40000, false);
			P.map(V + 0x80000 + 0x1000, MC + 0x31000000 + 0x1000, 0x40000, false);
			// 2. host buffers: 64 KiB of 16 bus pages mapped, unmapped, then mapped again elsewhere (rdna4-run's host vadd and freed-VA sequence)
			std::vector<uint64_t> buses(16);
			for (uint32_t i = 0; i < 16; i++)
				buses[i] = 0x104048000ull + 0x3000ull * i;
			P.mapHost(V + 0xb0000, buses, 0x10000, false);
			// A bad final bus page must reject the whole map without leaving the first 15 PTEs behind.
			std::vector<uint64_t> badBuses = buses;
			badBuses.back() |= 0x40;
			P.mapHost(V + 0xc0000, badBuses, 0x10000, false);
			badBuses = buses;
			badBuses.back() = GpuVm::kPhysicalMask + GpuVm::kPageBytes;
			P.mapHost(V + 0xe0000, badBuses, 0x10000, false);
			P.unmap(V + 0xb0000, 0x10000);                       // the freed buffer; the next dispatch through it must fault
			P.mapHost(V + 0xd0000, buses, 0x10000, true);
			P.unmap(V + 0x10000, 0x3000);                        // the program is unloaded
			P.map(V + 0x10000, MC + 0x21000000, 0x3000, true);   // and its VA reused
			// 3. across a 2 MiB boundary (two PT pages) and a large device buffer
			P.map(V + 0x1ff000, MC + 0x40000000, 0x3000, false);
			P.map(V + 0x400000, MC + 0x50000000, 0x600000, false);
			// 3b. the legacy layout's first-writer-wins quirk: PT pages 88 and 88 + 512 (1.2 GiB up) share PDB0[88]; the one 1.2 GiB up is now refused
			P.map(V + 600ull * 0x200000, MC + 0x60000000, 0x1000, false);
			P.map(V + 88ull * 0x200000, MC + 0x61000000, 0x1000, false);
			// 4. client close and reopen on the same tables
			P.reopen();
			P.map(V + 0x0000, MC + 0x1a000000, 0x1000, true);
			P.map(V + 0x7000, MC + 0x1a007000, 0x2000, false);
			P.unmap(V + 0x7000, 0x2000);
			// 5. argument failures, and a vmTableSync failure
			P.map(V + 0x1001, MC, 0x1000, false);                // unaligned va
			P.map(V, MC + 0x1001, 0x1000, false);                // unaligned mc
			P.map(V, MC - 0x1000, 0x1000, false);                // mc below the FB base
			P.map(V, MC, 0, false);                              // zero bytes
			P.map(V - 0x1000, MC, 0x2000, false);                // starts below kVaStart
			P.map(V + 2046ull * 0x100000 + 0x10000, MC, 0x400000, false);   // runs past the end of the 4 MiB image
			P.map(~0ull - 0xfff, MC, 0x2000, false);             // overflow
			P.setFailSync(true);
			P.map(V + 0x300000, MC + 0x1000000, 0x2000, false);
			P.setFailSync(false);

			// 6. fuzz: random histories, seeded
			Rng r { 0x9e3779b97f4a7c15ull ^ (static_cast<uint64_t>(fbOffset) << 7) ^ static_cast<uint64_t>(&pol - kPolicies) };   // the same histories every run
			P.reopen();
			for (uint32_t op = 0; op < 160; op++) {
				const uint64_t kind = r.below(100);
				uint64_t va = V + r.below(0x40000000 / 0x1000) * 0x1000;       // anywhere in the first GiB
				if (r.below(25) == 0)
					va = V + r.below(0x1000) * 0x1000 + 0x1ff000;            // straddle the first 2 MiB boundary
				if (r.below(40) == 0)
					va += 0x123;                                              // unaligned
				if (r.below(60) == 0)
					va = V - 0x1000 * (1 + r.below(4));                        // below the start
				uint64_t pages = 1 + r.below(16);
				if (r.below(4) == 0)
					pages = 16 + r.below(600);
				if (r.below(25) == 0)
					pages = 1024 + r.below(512);
				const uint64_t bytes = pages * 0x1000 - (r.below(8) == 0 ? r.below(0x1000) : 0);
				if (kind < 40) {
					uint64_t mc = MC + (r.below(0x100000) << 12);
					if (r.below(30) == 0)
						mc = MC - 0x1000 * (1 + r.below(8));                  // below the FB base
					if (r.below(50) == 0)
						mc += 0x100;                                          // unaligned
					P.map(va, mc, bytes, r.below(2) != 0);
				} else if (kind < 60) {
					std::vector<uint64_t> bus(pages + 1);
					for (uint64_t i = 0; i < bus.size(); i++)
						bus[i] = (r.below(1ull << 28) << 12);
					if (r.below(40) == 0)
						bus[r.below(pages)] |= 0x40;                          // a misaligned bus address
					P.mapHost(va, bus, bytes, r.below(2) != 0);
				} else if (kind < 92) {
					P.unmap(va, bytes);
				} else if (kind < 97) {
					P.reopen();
				} else {
					P.setFailSync(!P.ref.failSync);
				}
			}
			failures += P.failures;
			totOps += P.ops; totOk += P.okMaps; totBad += P.failedMaps; totHostOk += P.okHost; totHostBad += P.failedHost; totUnmap += P.unmaps;
		}
	}
	printf("vmtable differential: %u operations (%u maps ok, %u refused, %u host maps ok, %u refused, %u unmaps), "
	       "pre-S8 code vs src/gpuvmtable.cpp (contiguous image of modes 0/1): identical\n", totOps, totOk, totBad, totHostOk, totHostBad, totUnmap);
	return failures + check(totOk > 200 && totBad > 50 && totHostOk > 100 && totHostBad > 10 && totUnmap > 100,
	                        "vmtable differential: the histories cover successful and refused maps, host maps and unmaps");
}

// ---- the multi-level layout of rdna4-vmshared=2 (hub-task-346): VA beyond 1 GiB ----
namespace {
// A fake device for PtPages::Sparse: chunks from a counter, shadow pages from the host, and a "VRAM" that only ever holds what sync() copied, so a walk over
// it proves the dirty tracking too (a page that was changed but not marked never reaches it).
struct TreeEnv {
	PtPages::Sparse sp;
	uint64_t nextChunk { 0x2000000 };
	uint32_t chunksLive { 0 }, shadowLive { 0 }, shadowLimit { 0xffffffffu };
	uint32_t physCalls { 0 }, failPhysCall { 0 };
	uint32_t syncCalls { 0 }, failSyncCall { 0 };
	std::map<uint64_t, std::vector<uint64_t>> vram;           // heap offset -> synced page
	std::vector<uint64_t> dirtyLog;
	uint64_t rootPhys { 0 };
	bool dropDirty { false };                                   // mutation switch: the tree forgets to mark pages
	PtPages::Host host;
	static constexpr uint64_t kBase = 0x4000000000ull;

	static bool allocChunk(void *c, uint64_t &off) { auto *e = static_cast<TreeEnv *>(c); off = e->nextChunk; e->nextChunk += 0x10000; e->chunksLive++; return true; }
	static void freeChunk(void *c, uint64_t) { static_cast<TreeEnv *>(c)->chunksLive--; }
	static uint64_t *allocShadow(void *c) {
		auto *e = static_cast<TreeEnv *>(c);
		if (e->shadowLive >= e->shadowLimit)
			return nullptr;
		e->shadowLive++;
		return static_cast<uint64_t *>(calloc(512, 8));
	}
	static void freeShadow(void *c, uint64_t *p) { static_cast<TreeEnv *>(c)->shadowLive--; free(p); }
	static bool physOf(void *c, uint64_t heapOffset, uint64_t &phys) {
		auto *e = static_cast<TreeEnv *>(c);
		e->physCalls++;
		if (e->failPhysCall && e->physCalls == e->failPhysCall)
			return false;
		phys = kBase + heapOffset;
		return true;
	}
	static bool treePage(void *c, uint32_t level, uint64_t key, bool create, uint64_t *&entries, uint64_t &phys, uint32_t &id) {
		auto *e = static_cast<TreeEnv *>(c);
		PtPages::Page p;
		if (!e->sp.get(e->host, level, key, create, p))
			return false;
		entries = p.entries; phys = p.phys; id = p.id;
		return true;
	}
	static void treeDirty(void *c, uint32_t id) {
		auto *e = static_cast<TreeEnv *>(c);
		e->dirtyLog.push_back(id);
		if (!e->dropDirty)
			e->sp.markDirty(id);
	}
	GpuVmTable::Tree tree() { return GpuVmTable::Tree { treePage, treeDirty, this }; }

	void open(uint32_t quota) {
		host = PtPages::Host { PtPages::Backend { allocChunk, freeChunk, this }, allocShadow, freeShadow, physOf, this };
		sp.init(quota);
		PtPages::Page root;
		sp.get(host, 0, 0, true, root);
		rootPhys = root.phys;
		sync();
	}
	bool sync() {
		uint32_t id; uint64_t *shadow, off;
		while (sp.nextDirty(id, shadow, off)) {
			syncCalls++;
			if (failSyncCall && syncCalls == failSyncCall)
				return false; // model a failed DMA: do not copy or clean this page
			vram[off] = std::vector<uint64_t>(shadow, shadow + 512);
			sp.clean(id);
		}
		return true;
	}
	bool syncBatched(uint32_t batchMax) {
		std::vector<uint32_t> batchIds;
		std::vector<std::pair<uint64_t, std::vector<uint64_t>>> staged;
		uint32_t id = 0; uint64_t *shadow = nullptr, off = 0;
		while (sp.nextDirty(id, shadow, off)) {
			batchIds.clear();
			staged.clear();
			do {
				batchIds.push_back(id);
				staged.push_back({ off, std::vector<uint64_t>(shadow, shadow + 512) });
				sp.clean(id);
			} while (batchIds.size() < batchMax && sp.nextDirty(id, shadow, off));
			syncCalls++;
			if (failSyncCall && syncCalls == failSyncCall) {
				for (uint32_t bid : batchIds)
					sp.markDirty(bid);
				return false;
			}
			for (const auto &item : staged)
				vram[item.first] = item.second;
		}
		return true;
	}
	static bool readEntry(void *c, uint64_t address, uint64_t &entry) {
		auto *e = static_cast<TreeEnv *>(c);
		auto it = e->vram.find((address & ~0xfffull) - kBase);
		if (it == e->vram.end())
			return false;                                       // the walker reads a VRAM page that never got written: a fault
		entry = it->second[(address & 0xfff) / 8];
		return true;
	}
	// The GPU's view: walk the SYNCED pages from the root.
	bool translate(uint64_t va, uint64_t &physical) {
		uint64_t flags = 0;
		return GpuVm::walk(rootPhys, va, readEntry, this, physical, flags);
	}
	void close() {
		sp.releaseAll(host, true);
		vram.clear();
		dirtyLog.clear();
	}
};

bool treeMap(TreeEnv &e, uint64_t va, uint64_t mc, uint64_t bytes) {
	const GpuVmTable::Policy pol {};
	uint64_t physical = 0;
	GpuVm::mcToPhysical(mc, kFbMcBase, 0, physical);
	const uint64_t end = va + ((bytes + 0xfff) & ~0xfffull);
	const bool ok = GpuVmTable::treeMapVram(e.tree(), pol, va, end, physical, false);
	e.sync();
	return ok;
}

// Every page of [va, va + bytes) translates to physical + offset (and nothing else does outside).
bool treeResolves(TreeEnv &e, uint64_t va, uint64_t mc, uint64_t bytes) {
	uint64_t physical0 = 0;
	GpuVm::mcToPhysical(mc, kFbMcBase, 0, physical0);
	for (uint64_t off = 0; off < bytes; off += 0x1000) {
		uint64_t phys = 0;
		if (!e.translate(va + off, phys) || phys != physical0 + off)
			return false;
	}
	return true;
}
} // namespace

// The dense image of kDenseTableBytes: 4 GiB from kVaStart, the first GiB laid out as before (the differential test's 4 MiB image is that
// GiB alone), maps across the 1 GiB lines and in the last GiB translate, and nothing past 4 GiB is taken.
static int testDense4GiB() {
	int f = 0;
	const uint64_t V = GpuVm::kVaStart, G = 1ull << 30, MC = kFbMcBase + 0x1000000;
	static std::vector<uint64_t> words;
	words.assign(GpuVmTable::kDenseTableBytes / 8, 0);
	GpuVmTable::denseRoot(words.data(), kRootPhys);
	auto entry = [](void *, uint64_t off) -> uint64_t * { return off < GpuVmTable::kDenseTableBytes ? &words[off / 8] : nullptr; };
	auto phys = [](void *, uint64_t off, uint64_t &out) { out = kRootPhys + off; return true; };
	auto read = [](void *, uint64_t address, uint64_t &out) {
		const uint64_t off = address - kRootPhys;
		if (off >= GpuVmTable::kDenseTableBytes)
			return false;
		out = words[off / 8];
		return true;
	};
	const GpuVmTable::Access access { entry, phys, nullptr };
	auto map = [&](uint64_t va, uint64_t mc, uint64_t bytes) {
		GpuVmTable::Span span;
		return GpuVmTable::mapVram(access, GpuVmTable::Policy {}, GpuVmTable::kDenseTableBytes, va, va + bytes, mc - kFbMcBase, false, span);
	};
	auto resolves = [&](uint64_t va, uint64_t mc, uint64_t bytes) {
		for (uint64_t at = 0; at < bytes; at += 0x1000) {
			uint64_t pa = 0, flags = 0;
			if (!GpuVm::walk(kRootPhys, va + at, read, nullptr, pa, flags) || pa != mc - kFbMcBase + at)
				return false;
		}
		return true;
	};

	f += check(GpuVmTable::densePt(V + G - 0x1000) == 0x3000 + 511 * 0x1000 && GpuVmTable::densePde(V) == 0x2000,
	           "dense: the first GiB keeps the old layout (PDB0 at 0x2000, PT pages from 0x3000)");
	f += check(map(V + 0x1000, MC, 0x3000) && resolves(V + 0x1000, MC, 0x3000), "dense: a map in the first GiB translates");
	f += check(map(V + G - 0x10000, MC + 0x100000, 0x20000) && resolves(V + G - 0x10000, MC + 0x100000, 0x20000),
	           "dense: a map across the 1 GiB line translates on both sides");
	f += check(map(V + 3 * G + 0x200000, MC + 0x400000, 0x10000) && resolves(V + 3 * G + 0x200000, MC + 0x400000, 0x10000),
	           "dense: a map in the last GiB translates");
	f += check(resolves(V + 0x1000, MC, 0x3000) && resolves(V + G - 0x10000, MC + 0x100000, 0x20000), "dense: the earlier maps are undisturbed");
	f += check(!map(V + 4 * G - 0x1000, MC, 0x2000), "dense: a map past 4 GiB is refused");
	// Dense host mappings must reject a bad late bus page before writing even the first PTE.
	const uint64_t hostVa = V + 2 * G + 0x400000;
	uint64_t hostBuses[3] = { 0x104048000ull, 0x10404b000ull, 0x10404e000ull | 0x40ull };
	GpuVmTable::Span hostSpan;
	const bool badHostRejected = !GpuVmTable::mapHost(access, GpuVmTable::Policy {},
		GpuVmTable::kDenseTableBytes, hostVa, hostVa + 0x3000, hostBuses, false, hostSpan);
	f += check(badHostRejected &&
	           words[GpuVmTable::densePde(hostVa) / 8] == 0 &&
	           words[GpuVmTable::densePte(hostVa) / 8] == 0 &&
	           words[GpuVmTable::densePte(hostVa + 0x2000) / 8] == 0,
	           "dense: a misaligned late host bus page is rejected before writing any PTE");

	// A valid host map spanning two PT pages must translate on both sides of the 2 MiB boundary.
	const uint64_t crossingHostVa = V + 2 * G + 0x1ff000;
	const uint64_t crossingBuses[2] = { 0x104060000ull, 0x104061000ull };
	GpuVmTable::Span crossingHostSpan;
	const bool crossingHostMapped = GpuVmTable::mapHost(access, GpuVmTable::Policy {},
		GpuVmTable::kDenseTableBytes, crossingHostVa, crossingHostVa + 0x2000,
		crossingBuses, false, crossingHostSpan);
	uint64_t hostPhysical0 = 0, hostPhysical1 = 0, hostFlags = 0;
	const bool crossingHostResolves =
		GpuVm::walk(kRootPhys, crossingHostVa, read, nullptr, hostPhysical0, hostFlags) &&
		GpuVm::walk(kRootPhys, crossingHostVa + 0x1000, read, nullptr, hostPhysical1, hostFlags);
	f += check(crossingHostMapped && crossingHostResolves &&
	           hostPhysical0 == crossingBuses[0] && hostPhysical1 == crossingBuses[1],
	           "dense: a valid host mapping across a 2 MiB PT boundary translates both pages");
	f += check(GpuVmTable::denseVa(4u << 20) == G, "dense: a 4 MiB image still covers only the first GiB");
	return f;
}

static int testSparseTree() {
	int f = 0;
	const uint64_t V = GpuVm::kVaStart, G = 1ull << 30;

	// Creating a page must use the physical address already obtained during allocation.
	// A redundant second physOf call could fail after the page had been inserted.
	{
		static TreeEnv lookup;
		lookup = TreeEnv {};
		lookup.open(8);
		lookup.physCalls = 0;
		lookup.failPhysCall = 2;
		PtPages::Page page;
		const bool created = lookup.sp.get(lookup.host, 1, 0, true, page);
		f += check(created && lookup.physCalls == 1 && lookup.sp.pages() == 2 &&
		           page.phys == TreeEnv::kBase + 0x2001000,
		           "tree: creating a sparse page performs one physical-address lookup and cannot fail on a redundant second lookup");
		lookup.sp.releaseAll(lookup.host, true);
	}
	// A full client: every page is found again under its own id, and the dirty scan, which steps over eight clean pages at a time,
	// returns what was marked and nothing else, at both ends of a byte of the bitmap and at the last page.
	{
		static TreeEnv full;
		full = TreeEnv {};
		full.open(PtPages::kMaxPages);      // the root, id 0
		PtPages::Page page;
		bool found = true;
		for (uint32_t i = 1; found && i < PtPages::kMaxPages; i++)
			found = full.sp.get(full.host, 3, i, true, page) && page.id == i;
		for (uint32_t i = 1; found && i < PtPages::kMaxPages; i++)
			found = full.sp.get(full.host, 3, i, false, page) && page.id == i;
		f += check(found && !full.sp.get(full.host, 3, PtPages::kMaxPages, false, page),
		           "tree: a client with every page backed finds each under its own id and none it never made");
		full.sync();
		const uint32_t marked[] = { 0, 7, 8, 9, 23, 4096, PtPages::kMaxPages - 8, PtPages::kMaxPages - 1 };
		for (uint32_t id : marked)
			full.sp.markDirty(id);
		uint32_t id, seen = 0;
		uint64_t *shadow, off;
		bool same = true;
		while (same && full.sp.nextDirty(id, shadow, off)) {
			same = seen < 8 && id == marked[seen++];
			full.sp.clean(id);
		}
		f += check(same && seen == 8, "tree: the dirty scan returns the marked pages in order, across clean bytes of the bitmap");
		full.close();
	}
	const uint64_t MC = kFbMcBase + 0x1000000;
	static TreeEnv e;
	e = TreeEnv {};
	e.open(PtPages::kMaxPages);
	f += check(e.sp.pages() == 1 && e.sp.chunksHeld() == 1 && e.shadowLive == 1 &&
	           e.rootPhys == TreeEnv::kBase + 0x2000000ull,
	           "tree: a fresh client has one root page with its allocated physical address");
	uint64_t phys = 0;
	f += check(!e.translate(V, phys), "tree: before any mapping every VA faults");

	// Client close with many small allocations sharing PT pages. Compare the
	// GPU-visible image of incremental publication with batched publication.
	{
		static TreeEnv serial, batch;
		serial.open(PtPages::kMaxPages);
		batch.open(PtPages::kMaxPages);
		constexpr unsigned count = 562;
		const uint64_t stride = 0x10000, keep = V + count * stride;
		bool mapped = true;
		for (TreeEnv *env : { &serial, &batch }) {
			for (unsigned i = 0; i <= count; ++i)
				mapped &= treeMap(*env, V + i * stride, MC + i * stride, 0x1000);
			env->syncCalls = 0;
		}
		bool copied = true;
		for (unsigned i = 0; i < count; ++i) {
			const uint64_t va = V + i * stride;
			GpuVmTable::treeUnmap(serial.tree(), va, va + 0x1000);
			copied &= serial.sync();
			GpuVmTable::treeUnmap(batch.tree(), va, va + 0x1000);
		}
		f += check(mapped && copied && batch.translate(V, phys),
		           "close batch: old GPU image remains visible until the final publication");
		batch.failSyncCall = 2;
		f += check(!batch.sync() && batch.vram != serial.vram, "close batch: partial DMA failure is detected");
		batch.failSyncCall = 0;
		bool equal = batch.sync() && batch.vram == serial.vram && batch.translate(keep, phys);
		for (unsigned i = 0; i < count; ++i)
			equal &= !batch.translate(V + i * stride, phys);
		f += check(equal, "close batch: retry publishes every unmap and preserves a neighbouring mapping");
		f += check(serial.syncCalls == count && batch.syncCalls == 19,
		           "close batch: 562 incremental page copies versus 18 batched copies plus one failed attempt");
		serial.close();
		batch.close();
	}

	// A failed page-table transfer must remain dirty and be retried.
	{
		static TreeEnv retry;
		retry = TreeEnv {};
		retry.open(8);
		PtPages::Page extra;
		const bool extraCreated = retry.sp.get(retry.host, 1, 0, true, extra);
		retry.sp.markDirty(0);
		retry.syncCalls = 0;
		retry.failSyncCall = 2;
		f += check(extraCreated && !retry.sync(), "tree: a later page-table sync failure is reported after earlier progress");
		uint32_t dirtyId = ~0u; uint64_t *dirtyShadow = nullptr, dirtyOffset = 0;
		const bool retained = retry.sp.nextDirty(dirtyId, dirtyShadow, dirtyOffset);
		f += check(retained && dirtyId == extra.id && dirtyShadow == extra.entries && dirtyOffset != 0,
		           "tree: earlier pages stay clean while the failed page remains dirty for retry");
		retry.failSyncCall = 0;
		retry.syncCalls = 0;
		const bool retried = retry.sync();
		const bool cleared = !retry.sp.nextDirty(dirtyId, dirtyShadow, dirtyOffset);
		f += check(retried && cleared, "tree: a successful retry copies and clears the dirty page");
		retry.sp.releaseAll(retry.host, true);
	}

	// A complete shadow map can still be only partly visible when SDMA fails.
	// Roll the whole fresh VA range back, then sync the cleared PT pages.
	{
		static TreeEnv failedMap;
		failedMap = TreeEnv {};
		failedMap.open(8);
		const uint64_t mapVa = V + 0x1ff000;
		uint64_t physical = 0;
		const bool converted = GpuVm::mcToPhysical(MC + 0x800000, kFbMcBase, 0, physical);
		const bool mapped = converted && GpuVmTable::treeMapVram(
			failedMap.tree(), GpuVmTable::Policy {}, mapVa, mapVa + 0x2000, physical, false);
		failedMap.syncCalls = 0;
		failedMap.failSyncCall = 5;  // root, PDB1, PDB0 and first PT succeed; second PT transfer fails.
		const bool partialFailure = mapped && !failedMap.sync();
		uint64_t firstPhysical = 0, secondPhysical = 0;
		const bool partialVisible = failedMap.translate(mapVa, firstPhysical) &&
		                            firstPhysical == physical &&
		                            !failedMap.translate(mapVa + 0x1000, secondPhysical);

		GpuVmTable::treeUnmap(failedMap.tree(), mapVa, mapVa + 0x2000);
		failedMap.failSyncCall = 0;
		failedMap.syncCalls = 0;
		const bool rollbackSynced = failedMap.sync();
		const bool fullyCleared = !failedMap.translate(mapVa, firstPhysical) &&
		                          !failedMap.translate(mapVa + 0x1000, secondPhysical);
		f += check(partialFailure && partialVisible && rollbackSynced && fullyCleared,
		           "tree: a partial SDMA map failure is rolled back across the whole fresh VA range");
		failedMap.close();
	}

	// A map inside the first GiB: root + PDB1 + PDB0 + one PT.
	f += check(treeMap(e, V + 0x1000, MC, 0x3000) && treeResolves(e, V + 0x1000, MC, 0x3000) && e.sp.pages() == 4,
	           "tree: a first mapping backs root, PDB1, PDB0 and one PT page (4 pages)");
	f += check(!e.translate(V, phys) && !e.translate(V + 0x4000, phys), "tree: the neighbouring unmapped pages still fault");
	// A second map into the SAME, already synced PT page: only the dirty mark gets it to VRAM (a new page is dirty from birth, an old one is not).
	f += check(treeMap(e, V + 0x8000, MC + 0x50000, 0x2000) && treeResolves(e, V + 0x8000, MC + 0x50000, 0x2000) && e.sp.pages() == 4,
	           "tree: a later map into an existing PT page reaches VRAM and backs no new page");

	// THE FIX: a map that crosses 1 GiB. It needs a second PDB0 page (PDB1 entry 5 of the same PDB1 page).
	const uint64_t cross = V + G - 0x10000, crossMc = MC + 0x100000;
	bool ok = treeMap(e, cross, crossMc, 0x20000);
	f += check(ok && treeResolves(e, cross, crossMc, 0x20000), "tree: a 128 KiB map across the 1 GiB line succeeds and every page translates");
	f += check(e.sp.pages() == 4 + 1 /*PT of the far side*/ + 1 /*PT of the near side*/ + 1 /*second PDB0*/, "tree: the crossing cost exactly two PT pages and one more PDB0");
	// The walk above already proves the far side is reachable; check the structure too: PDB1 entries 4 and 5 name two different PDB0 pages.
	{
		uint64_t *p1 = nullptr, *p0a = nullptr, *p0b = nullptr, ph1 = 0, ph2 = 0, ph3 = 0;
		uint32_t i1 = 0, i2 = 0, i3 = 0;
		const bool got = TreeEnv::treePage(&e, 1, V >> 39, false, p1, ph1, i1) && TreeEnv::treePage(&e, 2, V >> 30, false, p0a, ph2, i2) &&
		                 TreeEnv::treePage(&e, 2, (V + G) >> 30, false, p0b, ph3, i3);
		f += check(got && i2 != i3 && GpuVm::entryPhysical(p1[GpuVm::index(V, 1)]) == ph2 && GpuVm::entryPhysical(p1[GpuVm::index(V + G, 1)]) == ph3,
		           "tree: PDB1 entries 4 and 5 name two different PDB0 pages");
	}

	// NEGATIVE CONTROL: the contiguous layout of modes 0/1 cannot reach the far side of the same map, so it refuses it (it used to take it,
	// and the GPU stalled on the far side); without this the test above would pass for a walker that never reads PDB1.
	{
		NewImage n;
		n.words.assign(kTableBytes / 8, 0);
		initLegacy(n.words, kRootPhys);
		const bool mapped = newVmMap(n, cross, crossMc, 0x20000, false);
		auto legacyRead = [](void *c, uint64_t address, uint64_t &entry) {
			auto *img = static_cast<NewImage *>(c);
			const uint64_t off = address - kRootPhys;
			if (off >= kTableBytes)
				return false;
			entry = img->words[off / 8];
			return true;
		};
		uint64_t pa = 0, fl = 0;
		const bool nearOk = GpuVm::walk(kRootPhys, cross, legacyRead, &n, pa, fl);
		const bool farOk = GpuVm::walk(kRootPhys, cross + 0x10000, legacyRead, &n, pa, fl);
		f += check(!mapped && !nearOk && !farOk, "negative control: the contiguous layout refuses a map across 1 GiB, whose far side it cannot translate (PDB1 entry 5 is empty)");
	}

	// Far apart: another PDB1 page (512 GiB up), and the top of the 48-bit space.
	const uint64_t far = V + (600ull << 30);
	f += check(treeMap(e, far, MC + 0x200000, 0x1000) && treeResolves(e, far, MC + 0x200000, 0x1000), "tree: a map 600 GiB up (root entry 1, its own PDB1 page) translates");
	const uint64_t top = GpuVm::kVaEnd - 0x2000;
	f += check(treeMap(e, top, MC + 0x300000, 0x2000) && treeResolves(e, top, MC + 0x300000, 0x2000), "tree: the last two pages of the 48-bit space translate");
	const uint32_t pagesBeforeBadVa = e.sp.pages();
	f += check(!GpuVmTable::treeMapVram(e.tree(), GpuVmTable::Policy {}, top, GpuVm::kVaEnd + 0x1000, 0x4000, false) &&
	           e.sp.pages() == pagesBeforeBadVa,
	           "tree: a range ending above kVaEnd is rejected before allocating tables");
	f += check(!GpuVmTable::treeMapVram(e.tree(), GpuVmTable::Policy {}, V - 0x1000, V + 0x1000, 0x1000, false) &&
	           e.sp.pages() == pagesBeforeBadVa,
	           "tree: a map starting below kVaStart is rejected before allocating tables");
	const uint32_t pagesBeforeHighPhysical = e.sp.pages();
	const uint64_t highPhysical = GpuVm::kPhysicalMask + GpuVm::kPageBytes;
	f += check(!GpuVmTable::treeMapVram(e.tree(), GpuVmTable::Policy {}, V + 0x500000, V + 0x501000, highPhysical, false) &&
	           e.sp.pages() == pagesBeforeHighPhysical,
	           "tree: an aligned VRAM address above the hardware physical mask is rejected before allocating tables");
	f += check(!GpuVmTable::treeMapVram(e.tree(), GpuVmTable::Policy {}, V + 0x502000, V + 0x504000, GpuVm::kPhysicalMask, false) &&
	           e.sp.pages() == pagesBeforeHighPhysical,
	           "tree: a VRAM range crossing the physical limit is rejected before allocating tables");
	f += check(treeResolves(e, cross, crossMc, 0x20000) && treeResolves(e, V + 0x1000, MC, 0x3000), "tree: the earlier mappings are undisturbed by the later ones");

	// Unmap: PTEs go (through the dirty path), pages stay, nothing is created for a range that was never mapped.
	const uint32_t before = e.sp.pages();
	GpuVmTable::treeUnmap(e.tree(), cross, cross + 0x20000);
	e.sync();
	f += check(!e.translate(cross, phys) && !e.translate(cross + 0x10000, phys) && treeResolves(e, V + 0x1000, MC, 0x3000),
	           "tree: unmap clears exactly its PTEs, on both sides of the line");
	GpuVmTable::treeUnmap(e.tree(), V + 40 * G, V + 40 * G + 0x100000);
	f += check(e.sp.pages() == before, "tree: unmapping a range that was never backed backs nothing");
	// Host mapping through the same tree.
	{
		std::vector<uint64_t> buses(8);
		for (uint32_t i = 0; i < 8; i++)
			buses[i] = 0x104048000ull + 0x3000ull * i;
		const uint64_t hv = V + 3 * G + 0x7000;
		const bool hm = GpuVmTable::treeMapHost(e.tree(), GpuVmTable::Policy {}, hv, hv + 0x8000, buses.data(), false);
		e.sync();
		bool all = hm;
		for (uint32_t i = 0; i < 8; i++)
			all &= e.translate(hv + 0x1000ull * i, phys) && phys == buses[i];
		f += check(all, "tree: a host mapping in the fourth GiB translates to its bus addresses");
		// and a second one into the same, already synced PT page
		const uint64_t hv2 = hv + 0x10000;
		const bool hm2 = GpuVmTable::treeMapHost(e.tree(), GpuVmTable::Policy {}, hv2, hv2 + 0x2000, buses.data(), false);
		e.sync();
		f += check(hm2 && e.translate(hv2, phys) && phys == buses[0] && e.translate(hv2 + 0x1000, phys) && phys == buses[1],
		           "tree: a later host mapping into an existing PT page reaches VRAM");
		buses[3] |= 0x40;
		const uint32_t pagesBeforeBadMap = e.sp.pages();
		const uint64_t badVa = hv + 0x20000;
		f += check(!GpuVmTable::treeMapHost(e.tree(), GpuVmTable::Policy {}, badVa, badVa + 0x8000, buses.data(), false) &&
		           e.sp.pages() == pagesBeforeBadMap && !e.translate(badVa, phys) && !e.translate(badVa + 0x2000, phys),
		           "tree: a misaligned later bus page is refused before allocating tables or writing any PTE");
		buses[3] = GpuVm::kPhysicalMask + GpuVm::kPageBytes;
		f += check(!GpuVmTable::treeMapHost(e.tree(), GpuVmTable::Policy {}, badVa, badVa + 0x8000, buses.data(), false) &&
		           e.sp.pages() == pagesBeforeBadMap && !e.translate(badVa, phys),
		           "tree: an aligned host bus address above the hardware physical mask is rejected before allocation");
	}

	// Quota: the VA limit is the page quota. Nothing half-made, earlier mappings survive.
	{
		static TreeEnv q;
		q = TreeEnv {};
		q.open(8);
		// root + PDB1 + PDB0 + 5 PT pages = 8
		bool fine = true;
		for (uint32_t i = 0; i < 5; i++)
			fine &= treeMap(q, V + i * 0x200000ull, MC + i * 0x10000, 0x1000);
		f += check(fine && q.sp.pages() == 8, "quota: root, PDB1, PDB0 and five PT pages fill a quota of 8");
		f += check(!treeMap(q, V + 5 * 0x200000ull, MC, 0x1000) && q.sp.pages() == 8, "quota: the sixth PT page is refused and leaves no page behind");
		f += check(!treeMap(q, V + G, MC, 0x1000) && q.sp.pages() == 8, "quota: a map into a new GiB (needs PDB0 + PT) is refused too");
		bool still = true;
		for (uint32_t i = 0; i < 5; i++)
			still &= treeResolves(q, V + i * 0x200000ull, MC + i * 0x10000, 0x1000);
		f += check(still, "quota: what was mapped before the refusal still translates");
		q.close();
		f += check(q.chunksLive == 0 && q.shadowLive == 0, "quota: close returns every chunk and shadow page");
			// A multi-page map can succeed in one new PT page, then run out of quota
		// on the next. Its already-written prefix must be cleared before failure returns.
		q = TreeEnv {};
		q.open(8);
		bool four = true;
		for (uint32_t i = 0; i < 4; i++)
			four &= treeMap(q, V + i * 0x200000ull, MC + i * 0x10000, 0x1000);
		const uint64_t partial = V + 6 * 0x200000ull + 0x1ff000;
		const bool partialRejected = !treeMap(q, partial, MC + 0x900000, 0x3000);
		uint64_t partialPhys = 0;
		bool earlierStill = true;
		for (uint32_t i = 0; i < 4; i++)
			earlierStill &= treeResolves(q, V + i * 0x200000ull, MC + i * 0x10000, 0x1000);
		f += check(four && partialRejected && q.sp.pages() == 8 &&
		           !q.translate(partial, partialPhys) && !q.translate(partial + 0x1000, partialPhys) && earlierStill,
		           "quota: a map that runs out of pages mid-range rolls back its mapped prefix and preserves earlier mappings");
		q.close();

		// The same mid-range failure path for host bus pages: the first new PT
		// page is available, the second is not, so no prefix may remain mapped.
		q = TreeEnv {};
		q.open(8);
		four = true;
		for (uint32_t i = 0; i < 4; i++)
			four &= treeMap(q, V + i * 0x200000ull, MC + i * 0x10000, 0x1000);
		std::vector<uint64_t> partialBuses {
			0x104050000ull, 0x104051000ull, 0x104052000ull
		};
		const bool hostPartialRejected = !GpuVmTable::treeMapHost(
			q.tree(), GpuVmTable::Policy {}, partial, partial + 0x3000, partialBuses.data(), false);
		q.sync();
		f += check(four && hostPartialRejected && q.sp.pages() == 8 &&
		           !q.translate(partial, partialPhys) && !q.translate(partial + 0x1000, partialPhys) &&
		           treeResolves(q, V + 3 * 0x200000ull, MC + 3 * 0x10000, 0x1000),
		           "quota: a host map that runs out of pages mid-range rolls back its mapped prefix");
		q.close();

		// host memory exhaustion behaves like the quota
		q = TreeEnv {};
		q.shadowLimit = 3;
		q.open(PtPages::kMaxPages);
		f += check(!treeMap(q, V, MC, 0x1000) && q.sp.pages() <= 3, "quota: running out of host shadow pages fails the map cleanly");
		q.close();
		f += check(q.chunksLive == 0 && q.shadowLive == 0, "quota: and close still returns everything");
	}

	// A wide client: many GiB at once, including straddles of each 1 GiB line; everything resolves.
	{
		static TreeEnv w;
		w = TreeEnv {};
		w.open(PtPages::kMaxPages);
		bool all = true;
		for (uint32_t g = 0; g < 40; g++)
			all &= treeMap(w, V + (g + 1ull) * G - 0x2000, MC + 0x400000 + g * 0x10000ull, 0x4000);
		for (uint32_t g = 0; g < 40; g++)
			all &= treeResolves(w, V + (g + 1ull) * G - 0x2000, MC + 0x400000 + g * 0x10000ull, 0x4000);
		f += check(all && w.sp.pages() > 40 * 2, "tree: 40 straddles of consecutive 1 GiB lines (a 40 GiB client) all translate");
		w.close();
		f += check(w.chunksLive == 0 && w.shadowLive == 0, "tree: close returns everything");
	}

	// The directory: collisions, duplicates, misses.
	{
		static PtPages::Directory d;
		d.init();
		bool ok2 = true;
		for (uint16_t i = 0; i < 2048; i++)
			ok2 &= d.insert(0x1000000000ull + i * 512ull, i);
		for (uint16_t i = 0; i < 2048; i++)
			ok2 &= d.find(0x1000000000ull + i * 512ull) == i;
		f += check(ok2 && d.find(12345) == -1 && !d.insert(0x1000000000ull, 7), "directory: 2048 keys found, a miss is -1, a duplicate is refused");
	}

	// Mutation switch (the checker of the checks): a tree that forgets to mark pages dirty must be caught by the walk over the synced VRAM.
	{
		static TreeEnv m;
		m = TreeEnv {};
		m.open(PtPages::kMaxPages);
		m.dropDirty = true;
		const bool mapped = treeMap(m, V, MC, 0x2000);
		f += check(mapped && !treeResolves(m, V, MC, 0x2000), "mutation check: if the walker forgot Tree::dirty the GPU's view would fault (the test sees it)");
		m.close();
	}
	// Batched dirty sync (matching runtime.cpp's sparseSync batching of up to 64 pages):
	// >64 dirty pages across multiple batches, mid-batch failure re-marking, and full retry.
	{
		static TreeEnv b;
		b = TreeEnv {};
		b.open(PtPages::kMaxPages);
		const GpuVmTable::Policy pol {};
		uint64_t physical = 0;
		GpuVm::mcToPhysical(MC, kFbMcBase, 0, physical);
		bool mapped = true;
		for (uint32_t i = 0; i < 130; i++) {
			const uint64_t va = V + i * 0x200000ull;
			mapped &= GpuVmTable::treeMapVram(b.tree(), pol, va, va + 0x1000, physical + i * 0x1000ull, false);
		}
		// 130 PT pages + root + PDB1 + PDB0 = 133 dirty pages -> 3 batches (64, 64, 5).
		b.syncCalls = 0;
		b.failSyncCall = 2; // fail batch 2 (pages 64..127)
		const bool fail2 = !b.syncBatched(64);
		uint32_t remainingDirty = 0, did = 0;
		uint64_t *dshadow = nullptr, doff = 0;
		std::vector<uint32_t> reMark;
		while (b.sp.nextDirty(did, dshadow, doff)) {
			reMark.push_back(did);
			b.sp.clean(did);
			remainingDirty++;
		}
		for (uint32_t rid : reMark)
			b.sp.markDirty(rid);
		b.failSyncCall = 0;
		b.syncCalls = 0;
		const bool retryOk = b.syncBatched(64);
		const bool noneLeft = !b.sp.nextDirty(did, dshadow, doff);
		bool allTranslate = true;
		for (uint32_t i = 0; i < 130; i++) {
			uint64_t p = 0;
			allTranslate &= b.translate(V + i * 0x200000ull, p) && p == physical + i * 0x1000ull;
		}
		f += check(mapped && fail2 && remainingDirty == 69 && retryOk && b.syncCalls == 2 && noneLeft && allTranslate,
		           "tree: batched dirty sync (64-page batches, mid-batch failure re-marks 69 dirty pages, 2-batch retry publishes all 130 VAs)");
		b.close();
	}

	e.close();
	f += check(e.chunksLive == 0 && e.shadowLive == 0, "tree: close returns every chunk and shadow page");
	printf("sparse tree: multi-level layout ok (VA beyond 1 GiB, quota, dirty sync, negative control)\n");
	return f;
}

// The checks that need the card's ROM dump: the AtomBIOS tables and the IP discovery binary in it.
static int testRom(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		perror(path);
		return 2;
	}
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	std::vector<uint8_t> rom(static_cast<size_t>(len));
	if (fread(rom.data(), 1, rom.size(), f) != rom.size()) {
		fprintf(stderr, "short read\n");
		fclose(f);
		return 2;
	}
	fclose(f);

	AtomBios bios;
	if (!bios.init(rom.data(), rom.size())) {
		fprintf(stderr, "FAIL: no valid AtomBIOS image found in %s\n", path);
		return 1;
	}

	char name[64];
	bios.configName(name, sizeof(name));
	printf("VBIOS image     : offset 0x%zx, length %zu bytes, checksum OK\n",
	       bios.imageOffset(), bios.imageLength());
	printf("config name     : %s\n", name);
	printf("subsystem       : %04x:%04x\n", bios.subsystemVendorId(), bios.subsystemId());

	printf("\ndata tables:\n");
	for (uint32_t i = 0; i < AtomBios::MaxDataTable; i++) {
		AtomBios::TableHeader th;
		size_t off = bios.dataTable(static_cast<AtomBios::DataTable>(i), &th);
		if (off)
			printf("  [%2u] %-22s @0x%05zx size=%-5u rev %u.%u\n",
			       i, tableNames[i], off, th.size, th.formatRev, th.contentRev);
	}

	int failures = 0;

	AtomBios::FirmwareInfo3 fw;
	if (bios.getFirmwareInfo(fw)) {
		printf("\nfirmwareinfo v%u.%u:\n", fw.header.formatRev, fw.header.contentRev);
		printf("  firmware revision : 0x%08x\n", fw.firmwareRevision);
		printf("  bootup sclk       : %u kHz\n", fw.bootupSclk10KHz * 10);
		printf("  bootup mclk       : %u kHz\n", fw.bootupMclk10KHz * 10);
		printf("  capability flags  : 0x%08x\n", fw.firmwareCapability);
	} else {
		fprintf(stderr, "FAIL: firmwareinfo not parsed\n");
		failures++;
	}

	AtomBios::DisplayPath paths[AtomBios::MaxDisplayPaths];
	size_t n = bios.getDisplayPaths(paths, AtomBios::MaxDisplayPaths);
	if (n) {
		printf("\ndisplay paths (%zu):\n", n);
		for (size_t i = 0; i < n; i++) {
			auto type = AtomBios::connectorType(paths[i].connectorObjId);
			printf("  %zu: %-11s objid=0x%04x encoder=0x%04x devtag=0x%04x\n",
			       i, AtomBios::connectorName(type), paths[i].connectorObjId,
			       paths[i].encoderObjId, paths[i].deviceTag);

			AtomBios::PathRecords rec;
			if (bios.getPathRecords(paths[i], rec)) {
				printf("     i2c: id=0x%02x hw=%d ddc-line=%u   hpd: pin=%u state=%u\n",
				       rec.i2cId, rec.i2cHwCapable, rec.ddcLine, rec.hpdPin, rec.hpdPlugState);
				AtomBios::GpioPin ddc, hpd;
				if (rec.hasI2c && bios.findGpioPin(static_cast<uint8_t>(0x90 | rec.ddcLine), ddc))
					printf("     ddc gpio: reg_index=0x%05x (byte 0x%06x) shift=%u\n",
					       ddc.regIndex, ddc.regIndex * 4, ddc.shift);
				if (rec.hasHpd && bios.findGpioPin(rec.hpdPin, hpd))
					printf("     hpd gpio: reg_index=0x%05x (byte 0x%06x) shift=%u\n",
					       hpd.regIndex, hpd.regIndex * 4, hpd.shift);
			} else {
				fprintf(stderr, "FAIL: path %zu has no I2C/HPD records\n", i);
				failures++;
			}
		}
	} else {
		fprintf(stderr, "FAIL: no display paths parsed\n");
		failures++;
	}

	AtomBios::GpioPin pins[AtomBios::MaxGpioPins];
	size_t np = bios.getGpioPins(pins, AtomBios::MaxGpioPins);
	if (np) {
		printf("\ngpio pin lut (%zu pins):\n", np);
		for (size_t i = 0; i < np; i++)
			printf("  gpio_id=0x%02x reg_index=0x%05x shift=%-2u mask_shift=%u\n",
			       pins[i].gpioId, pins[i].regIndex, pins[i].shift, pins[i].maskShift);
	} else {
		fprintf(stderr, "FAIL: gpio pin lut not parsed\n");
		failures++;
	}

	IpDiscovery disc;
	if (disc.init(rom.data(), rom.size())) {
		printf("\nip discovery binary at 0x%zx, %u IPs on die 0:\n",
		       disc.binaryOffset(), disc.ipCount());
		static const struct { uint16_t id; const char *name; } wanted[] = {
			{ IpDiscovery::HwGc, "GC (gfx)" }, { IpDiscovery::HwDmu, "DMU (DCN)" },
			{ IpDiscovery::HwNbif, "NBIF" },   { IpDiscovery::HwMp0, "MP0 (PSP)" },
			{ IpDiscovery::HwMmhub, "MMHUB" }, { IpDiscovery::HwSdma0, "SDMA0" },
		};
		for (auto &w : wanted) {
			IpDiscovery::IpEntry ip;
			if (disc.findIp(w.id, 0, ip)) {
				printf("  %-9s v%u.%u.%u  bases:", w.name, ip.major, ip.minor, ip.revision);
				for (uint8_t b = 0; b < ip.numBases; b++)
					printf(" 0x%08x", ip.bases[b]);
				printf("\n");
			} else {
				fprintf(stderr, "FAIL: IP hw_id %u missing from discovery\n", w.id);
				failures++;
			}
		}

		// The register this maps is the kext's first MMIO smoke-test read:
		// RCC_DEV0_EPF0_RCC_CONFIG_MEMSIZE (NBIF seg 2, dword 0x00c3) —
		// VRAM size in MiB, expected 16384 on this card.
		uint32_t memsize;
		if (disc.regByteOffset(IpDiscovery::HwNbif, 0, 2, 0x00c3, memsize)) {
			printf("  RCC_CONFIG_MEMSIZE MMIO byte offset: 0x%x\n", memsize);
			if (memsize != 0x378c) {
				fprintf(stderr, "FAIL: unexpected RCC_CONFIG_MEMSIZE offset\n");
				failures++;
			}
		} else {
			fprintf(stderr, "FAIL: cannot derive RCC_CONFIG_MEMSIZE offset\n");
			failures++;
		}

		IpDiscovery::IpEntry gc;
		if (disc.findIp(IpDiscovery::HwGc, 0, gc) && gc.major != 12) {
			fprintf(stderr, "FAIL: GC major %u, expected 12 (RDNA4)\n", gc.major);
			failures++;
		}
	} else {
		fprintf(stderr, "FAIL: no IP discovery binary found\n");
		failures++;
	}

	// Command-function inventory. Finding (2026-07-12, this ROM): the display
	// bytecode routines (setpixelclock, transmitter control, encoder control)
	// are ABSENT — on DCN 3.1+ they were replaced by DMUB firmware mailbox
	// commands (DMUB_CMD__VBIOS_*), so mode setting cannot go through an
	// AtomBIOS interpreter on this card. Only asic_init survives.
	static const struct { uint8_t idx; const char *name; bool required; } cmds[] = {
		{ AtomBios::CmdAsicInit,               "asic_init",               true  },
		{ AtomBios::CmdDigEncoderControl,      "digxencodercontrol",      false },
		{ AtomBios::CmdSetPixelClock,          "setpixelclock",           false },
		{ AtomBios::CmdEnableDispPowerGating,  "enabledisppowergating",   false },
		{ AtomBios::CmdBlankCrtc,              "blankcrtc",               false },
		{ AtomBios::CmdEnableCrtc,             "enablecrtc",              false },
		{ AtomBios::CmdSelectCrtcSource,       "selectcrtc_source",       false },
		{ AtomBios::CmdSetDceClock,            "setdceclock",             false },
		{ AtomBios::CmdSetCrtcUsingDtdTiming,  "setcrtc_usingdtdtiming",  false },
		{ AtomBios::CmdDig1TransmitterControl, "dig1transmittercontrol",  false },
		{ AtomBios::CmdProcessAuxChannel,      "processauxchanneltransaction", false },
	};
	uint32_t refKHz = 0;
	if (!bios.getDceRefClock(refKHz) || refKHz != 100000) {
		fprintf(stderr, "FAIL: dce_info's reference clock %u kHz, expected 100000 (Linux: 100 MHz expected)\n", refKHz);
		failures++;
	} else {
		printf("dce_info: display reference clock %u kHz\n", refKHz);
	}

	printf("\ncommand functions (bytecode):\n");
	for (auto &c : cmds) {
		AtomBios::CmdTableInfo info;
		if (bios.getCommandTable(c.idx, info)) {
			printf("  [%2u] %-28s @0x%05zx size=%-5u rev %u.%u\n", c.idx, c.name,
			       info.offset - bios.imageOffset(), info.size,
			       info.formatRev, info.contentRev);
		} else {
			printf("  [%2u] %-28s absent\n", c.idx, c.name);
			if (c.required) {
				fprintf(stderr, "FAIL: required command function %s missing\n", c.name);
				failures++;
			}
		}
	}

	return failures;
}

// A passive DP++ adapter's ID block: the TMDS clock it carries, as amdgpu reads it.
static int testDpDual() {
	int failures = 0;

	// A Sapphire RX 9070's DP connector through a DP-to-HDMI cable (i2cdump under Linux, 2026-11-03).
	uint8_t id[DpDual::kIdBytes] = {
		0x44, 0x50, 0x2d, 0x48, 0x44, 0x4d, 0x49, 0x20, 0x41, 0x44, 0x41, 0x50, 0x54, 0x4f, 0x52, 0x04,
		0xa0, 0x00, 0x1b, 0xc5, 0x43, 0x53, 0x35, 0x32, 0x31, 0x36, 0x00, 0x00, 0x00, 0x78, 0x0f, 0x00,
	};
	DpDual::Adaptor a = DpDual::parse(id, sizeof(id));
	failures += check(a.type2 && a.maxTmdsKHz == 300000 && !strcmp(a.deviceId, "CS5216"),
	                  "dp++: type 2 CS5216 at 300 MHz: type2 %d, %u kHz, \"%s\"", a.type2, a.maxTmdsKHz,
	                  a.deviceId);

	a = DpDual::parse(nullptr, 0);
	failures += check(!a.type2 && a.maxTmdsKHz == 165000, "dp++: no ID block: %u kHz, expected 165000",
	                  a.maxTmdsKHz);

	uint8_t type1[DpDual::kIdBytes];
	memcpy(type1, id, sizeof(type1));
	type1[DpDual::kRegId] = 0x00;
	a = DpDual::parse(type1, sizeof(type1));
	failures += check(!a.type2 && a.maxTmdsKHz == 165000, "dp++: type 1 adapter: %u kHz, expected 165000",
	                  a.maxTmdsKHz);

	uint8_t bad[DpDual::kIdBytes];
	memcpy(bad, id, sizeof(bad));
	bad[0] = 'X';
	a = DpDual::parse(bad, sizeof(bad));
	failures += check(!a.type2 && a.maxTmdsKHz == 165000, "dp++: wrong signature: %u kHz, expected 165000",
	                  a.maxTmdsKHz);

	memcpy(bad, id, sizeof(bad));
	bad[DpDual::kRegMaxTmds] = 0xff;   // 637.5 MHz, beyond what amdgpu accepts
	a = DpDual::parse(bad, sizeof(bad));
	failures += check(!a.type2 && a.maxTmdsKHz == 165000, "dp++: clock out of range: %u kHz, expected 165000",
	                  a.maxTmdsKHz);

	a = DpDual::parse(id, DpDual::kIdBytes - 1);
	failures += check(!a.type2 && a.maxTmdsKHz == 165000, "dp++: short read: %u kHz, expected 165000",
	                  a.maxTmdsKHz);

	if (!failures)
		printf("dp++: adapter ID blocks ok\n");

	return failures;
}

// The cold display start-up (src/dcninit.cpp, Linux's dcn401_init_hw from pipegen): the table becomes steps of the
// display segments only, and run against registers that hold what was written (all 0 before, the waits met) it
// leaves what Linux leaves: the IP request window closed again, every HUBP blanked, the watermark sets B
// copied from A.
static int testDcnInit() {
	int failures = 0;
	static ModeSet::Step steps[256];
	size_t n = 0;
	static ModeSet::Step off[16];
	size_t noff = 0;
	for (uint32_t o = 0; o < DcnInit::kOtgs; o++)   // OTGn_OTG_CONTROL.OTG_MASTER_EN = 0
		if (!DcnInit::steps(off, 16, noff, DcnInit::Table::OtgOff, o) || noff != DcnInit::count(DcnInit::Table::OtgOff) ||
		    off[2].dword != 0x1b43 + 0x80 * o || off[2].mask != 1 || off[2].value != 0) {
			printf("FAIL dcninit: the OTG%u stop does not become steps that clear OTG%u's master enable\n", o, o);
			return 1;
		}
	if (DcnInit::steps(off, 16, noff, DcnInit::Table::OtgOff, DcnInit::kOtgs)) {
		printf("FAIL dcninit: a fifth OTG's stop became steps\n");
		return 1;
	}
	if (!DcnInit::steps(steps, 256, n) || n != DcnInit::count() || n < 100) {
		printf("FAIL dcninit: the table does not become steps (%zu of %zu)\n", n, DcnInit::count());
		return 1;
	}
	static uint32_t reg[4][0x4000];
	memset(reg, 0, sizeof(reg));
	reg[2][0x04fe] = 0x1234;   // DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A: what set B is to get
	size_t waits = 0, copies = 0;
	for (size_t i = 0; i < n; i++) {
		const ModeSet::Step &s = steps[i];
		if (s.seg < 1 || s.seg > 3 || s.dword >= 0x4000) {
			printf("FAIL dcninit: step %zu (%s) outside the display segments\n", i, s.what);
			failures++;
			continue;
		}
		uint32_t &r = reg[s.seg][s.dword];
		switch (s.op) {
		case ModeSet::Op::Write: r = s.value; break;
		case ModeSet::Op::Update: r = (r & ~s.mask) | s.value; break;
		case ModeSet::Op::Copy: r = reg[s.seg][s.arg]; copies++; break;
		case ModeSet::Op::WaitValue: r = (r & ~s.mask) | s.value; waits++; break;
		case ModeSet::Op::Delay: break;
		default: printf("FAIL dcninit: step %zu has an op the table does not make\n", i); failures++;
		}
	}
	const bool closed = (reg[2][0x00a0] & 1) == 0;                         // DC_IP_REQUEST_CNTL.IP_REQUEST_EN
	bool blanked = true;
	for (uint32_t p = 0; p < 4; p++)
		blanked &= (reg[2][0x05f4 + p * 0xdc] & 1) != 0;                    // HUBPn_DCHUBP_CNTL.HUBP_BLANK_EN
	const bool copied = reg[2][0x0511] == 0x1234;                         // ..._DATA_URGENCY_WATERMARK_B
	if (!closed || !blanked || !copied || !waits || copies != 25) {
		printf("FAIL dcninit: window %s, HUBPs %s, watermark B %s (0x%x), %zu waits, %zu copies\n",
		       closed ? "closed" : "OPEN", blanked ? "blanked" : "NOT all blanked", copied ? "copied" : "NOT copied",
		       reg[2][0x0511], waits, copies);
		failures++;
	}
	// The global timer from stopped, for this card's 100 MHz reference: divided by 2 (50 MHz), its INIT bits kept.
	ModeSet::Step timer[2];
	size_t nt = 0;
	uint32_t cntl = 0xabcd0000;
	const bool built = DcnInit::timerSteps(100000, timer, 2, nt);
	for (size_t i = 0; built && i < nt; i++)
		cntl = (cntl & ~timer[i].mask) | timer[i].value;
	if (!built || cntl != (0xabcd0000 | DcnInit::kTimerEnable | 2) || DcnInit::timerRefDiv(48000) != 1 ||
	    DcnInit::timerRefDiv(150000) != 0) {
		printf("FAIL dcninit: the global timer's steps leave 0x%08x (want 0x%08x), divider 1 for 48 MHz %u, none for "
		       "150 MHz %u\n", cntl, 0xabcd0000 | DcnInit::kTimerEnable | 2, DcnInit::timerRefDiv(48000),
		       DcnInit::timerRefDiv(150000));
		failures++;
	}
	if (!failures)
		printf("dcninit: %zu steps of Linux's dcn401_init_hw (%zu waits, %zu copies) leave what it leaves; the global "
		       "timer started at 50 MHz\n", n, waits, copies);
	return failures;
}

// Synthetic AtomBIOS image verifying DisplayObjectInfo record types 4 (connector max speed)
// and 20 (encoder caps) and the PathRecords::uhbr*() helpers without needing a ROM dump.
static int testAtomBiosPathRecords() {
	int failures = 0;
	uint8_t rom[512] {};
	auto put16 = [&](size_t off, uint16_t v) {
		rom[off] = static_cast<uint8_t>(v & 0xff);
		rom[off + 1] = static_cast<uint8_t>(v >> 8);
	};
	auto put32 = [&](size_t off, uint32_t v) {
		rom[off + 0] = static_cast<uint8_t>(v & 0xff);
		rom[off + 1] = static_cast<uint8_t>((v >> 8) & 0xff);
		rom[off + 2] = static_cast<uint8_t>((v >> 16) & 0xff);
		rom[off + 3] = static_cast<uint8_t>((v >> 24) & 0xff);
	};

	rom[0] = 0x55;
	rom[1] = 0xaa;
	rom[2] = 1; // 512 bytes
	put16(0x48, 0x0080);

	// atom_rom_header_v2_2 at 0x80
	put16(0x80, 40);
	rom[0x82] = 2;
	rom[0x83] = 3;
	rom[0x84] = 'A'; rom[0x85] = 'T'; rom[0x86] = 'O'; rom[0x87] = 'M';
	put16(0xa0, 0x00c0); // master data table

	// atom_master_data_table_v2_1 at 0xc0 (35 entries)
	put16(0xc0, 4 + 35 * 2);
	rom[0xc2] = 2;
	rom[0xc3] = 1;
	put16(0xc0 + 4 + 2 * AtomBios::DisplayObjectInfo, 0x0120);

	// display_object_info_table_v1_5 at 0x120: 3 paths + records
	const size_t doi = 0x120;
	rom[doi + 2] = 1; // formatRev
	rom[doi + 3] = 5; // contentRev
	rom[doi + 6] = 3; // number_of_path

	// Path 0 (0x128): I2C + HPD + speed 20000 Mbps + encCaps 0xe8
	put16(doi + 8 + 0 * 16 + 0, 0x3113);
	put16(doi + 8 + 0 * 16 + 2, 0x0038);
	put16(doi + 8 + 0 * 16 + 4, 0x2121);
	put16(doi + 8 + 0 * 16 + 12, 0x0008);
	// Path 1 (0x138): I2C + speed 13500 Mbps (6-byte record) + encCaps 0x20 (UHBR10 only)
	put16(doi + 8 + 1 * 16 + 0, 0x3213);
	put16(doi + 8 + 1 * 16 + 2, 0x0050);
	put16(doi + 8 + 1 * 16 + 4, 0x2221);
	put16(doi + 8 + 1 * 16 + 12, 0x0080);
	// Path 2 (0x148): truncated speed (size=4) & encCaps (size=4) records -> ignored
	put16(doi + 8 + 2 * 16 + 0, 0x3313);
	put16(doi + 8 + 2 * 16 + 2, 0x0062);
	put16(doi + 8 + 2 * 16 + 4, 0x2321);
	put16(doi + 8 + 2 * 16 + 12, 0x0200);

	// Path 0 records at 0x158 (doi + 0x38)
	size_t p = doi + 0x38;
	rom[p++] = 1; rom[p++] = 4; rom[p++] = 0x90; rom[p++] = 0x00;
	rom[p++] = 2; rom[p++] = 4; rom[p++] = 1;    rom[p++] = 1;
	rom[p++] = 4; rom[p++] = 8; put32(p, 20000u); p += 4; put16(p, 0); p += 2;
	rom[p++] = 20; rom[p++] = 6; put32(p, 0xe8u); p += 4;
	rom[p++] = 0xff; rom[p++] = 2;

	// Path 1 records at 0x170 (doi + 0x50)
	rom[p++] = 1; rom[p++] = 4; rom[p++] = 0x91; rom[p++] = 0x00;
	rom[p++] = 4; rom[p++] = 6; put32(p, 13500u); p += 4;
	rom[p++] = 20; rom[p++] = 6; put32(p, 0x20u); p += 4;
	rom[p++] = 0xff; rom[p++] = 2;

	// Path 2 records at 0x182 (doi + 0x62)
	rom[p++] = 4;  rom[p++] = 4; rom[p++] = 0x20; rom[p++] = 0x4e;
	rom[p++] = 20; rom[p++] = 4; rom[p++] = 0xe8; rom[p++] = 0x00;
	rom[p++] = 0xff; rom[p++] = 2;

	put16(doi, static_cast<uint16_t>(p - doi));

	uint8_t sum = 0;
	for (size_t i = 0; i < 511; i++)
		sum = static_cast<uint8_t>(sum + rom[i]);
	rom[511] = static_cast<uint8_t>(-sum);

	AtomBios bios;
	failures += check(bios.init(rom, sizeof(rom)), "atombios: synthetic ROM init failed");

	AtomBios::DisplayPath paths[AtomBios::MaxDisplayPaths];
	const size_t n = bios.getDisplayPaths(paths, AtomBios::MaxDisplayPaths);
	failures += check(n == 3, "atombios: expected 3 synthetic paths, got %zu", n);
	if (n == 3) {
		AtomBios::PathRecords r0 {}, r1 {}, r2 {};
		failures += check(bios.getPathRecords(paths[0], r0) && r0.hasMaxSpeed && r0.maxSpeedMbps == 20000 &&
		                  r0.hasEncoderCaps && r0.encoderCaps == 0xe8 && r0.uhbr10() && r0.uhbr13_5() && r0.uhbr20(),
		                  "atombios: path 0 speed/encCaps");
		failures += check(bios.getPathRecords(paths[1], r1) && r1.hasMaxSpeed && r1.maxSpeedMbps == 13500 &&
		                  r1.hasEncoderCaps && r1.encoderCaps == 0x20 && r1.uhbr10() && r1.uhbr13_5() && !r1.uhbr20(),
		                  "atombios: path 1 13500Mbps + UHBR10 encCaps");
		failures += check(!bios.getPathRecords(paths[2], r2) && !r2.hasMaxSpeed && !r2.hasEncoderCaps &&
		                  !r2.uhbr10() && !r2.uhbr13_5() && !r2.uhbr20(),
		                  "atombios: path 2 truncated records must be ignored");
	}
	printf("atombios: synthetic path records (speed & enc-caps) %s\n", failures ? "FAIL" : "ok");
	return failures;
}

static int testDp21LinkTrainingAndHpo() {
	int failures = 0;

	// 1. DPCD 0x2216 (128B132B_TRAINING_AUX_RD_INTERVAL) decoding
	failures += check(DpTrain::uhbrAuxRdIntervalUs(0x00) == 2000 &&
	                  DpTrain::uhbrAuxRdIntervalUs(0x07) == 16000 &&
	                  DpTrain::uhbrAuxRdIntervalUs(0x80) == 1000 &&
	                  DpTrain::uhbrAuxRdIntervalUs(0x87) == 8000,
	                  "dp21: uhbrAuxRdIntervalUs decoding");

	// 2. Simulated 128b/132b sink matching tools/gen/pipegen dp21_4k144_ffe0 / ffe3 golden traces
	struct Sim128b {
		uint8_t wantFfe { 0 };
		uint8_t eqRoundsBeforeLock { 1 };
		bool    forceLtFailed { false };
		uint8_t eqRounds { 0 };
		uint8_t curPattern { 0 };
		uint8_t ffeSent { 0xff };
		uint32_t phyOnCount { 0 }, phyOffCount { 0 }, ffeCount { 0 };
		char    log[4096] {};
		size_t  logLen { 0 };

		void append(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
			va_list ap;
			va_start(ap, fmt);
			if (logLen < sizeof(log) - 1)
				logLen += static_cast<size_t>(vsnprintf(log + logLen, sizeof(log) - logLen, fmt, ap));
			va_end(ap);
		}
		static bool read(void *ctx, uint32_t addr, uint8_t *data, size_t len) {
			auto *s = static_cast<Sim128b *>(ctx);
			memset(data, 0, len);
			if (addr == 0x205 && len == 1) {
				data[0] = 0x00;
			} else if (addr == 0x2216 && len == 1) {
				data[0] = 0x00; // 2000 us
			} else if (addr == 0x202 && len == 6) {
				const uint8_t req = static_cast<uint8_t>((s->wantFfe & 0xfu) | ((s->wantFfe & 0xfu) << 4));
				data[4] = req;
				data[5] = req;
				if (s->forceLtFailed && s->curPattern == 0x02) {
					data[2] = 0x10; // LT_FAILED_128b_132b
				} else if (s->curPattern == 0x02) {
					s->eqRounds++;
					if (s->eqRounds >= s->eqRoundsBeforeLock && s->ffeSent == s->wantFfe) {
						data[0] = 0x33;
						data[1] = 0x33;
						data[2] = 0x04; // EQ_INTERLANE_ALIGN_DONE_128b_132b
					} else {
						data[0] = 0x11;
						data[1] = 0x11;
						data[2] = 0x00;
					}
				} else if (s->curPattern == 0x03) {
					data[0] = 0x77;
					data[1] = 0x77;
					data[2] = 0x0d; // INTERLANE_ALIGN | EQ_ALIGN | CDS_ALIGN
				}
			} else if (addr == 0x200 && len == 6) {
				data[2] = 0x77;
				data[3] = 0x77;
				data[4] = 0x0d;
			}
			s->append("R:%x:%zu;", addr, len);
			return true;
		}
		static bool write(void *ctx, uint32_t addr, const uint8_t *data, size_t len) {
			auto *s = static_cast<Sim128b *>(ctx);
			if (addr == 0x102 && len >= 1)
				s->curPattern = data[0];
			s->append("W:%x:", addr);
			for (size_t i = 0; i < len; i++)
				s->append("%02x", data[i]);
			s->append(";");
			return true;
		}
		static bool phyOn(void *ctx, const DpTrain::Link &l) {
			auto *s = static_cast<Sim128b *>(ctx);
			s->phyOnCount++;
			s->append("PHYON:%u:%02x;", l.lanes, l.rate);
			return true;
		}
		static bool phyOff(void *ctx) {
			auto *s = static_cast<Sim128b *>(ctx);
			s->phyOffCount++;
			s->append("PHYOFF;");
			return true;
		}
		static bool pattern(void *ctx, DpTrain::Pattern p) {
			auto *s = static_cast<Sim128b *>(ctx);
			s->append("PAT:%u;", static_cast<unsigned>(p));
			return true;
		}
		static bool drive(void *, uint8_t, uint8_t, uint8_t) { return false; } // never used for 128b/132b
		static void delayUs(void *ctx, uint32_t us) {
			auto *s = static_cast<Sim128b *>(ctx);
			s->append("D:%u;", us);
		}
		static bool ffe(void *ctx, uint8_t preset) {
			auto *s = static_cast<Sim128b *>(ctx);
			s->ffeCount++;
			s->ffeSent = preset;
			s->append("FFE:%u;", preset);
			return true;
		}
	};

	DpTrain::Sink sink {};
	sink.rev = 0x14;
	sink.maxRate = DpTrain::kHbr3;
	sink.maxLanes = 4;
	DpTrain::parseUhbrCaps(0x03, 0x05, 0x00, sink); // 128b/132b + UHBR10 & UHBR13.5
	const DpTrain::Link uhbr135 { 4, DpTrain::kUhbr13_5, false };

	// Golden trace parity: FFE 0 (dp21_4k144_ffe0.txt) and FFE 3 (dp21_4k144_ffe3.txt)
	for (uint8_t preset : { uint8_t(0), uint8_t(3) }) {
		Sim128b sim {};
		sim.wantFfe = preset;
		DpTrain::Io io { &sim, Sim128b::read, Sim128b::write, Sim128b::phyOn, Sim128b::phyOff,
		                 Sim128b::pattern, Sim128b::drive, Sim128b::delayUs, nullptr, Sim128b::ffe };
		DpTrain::Report rep {};
		const DpTrain::Result r = DpTrain::bringUp(io, sink, uhbr135, &rep);
		char expected[512];
		snprintf(expected, sizeof(expected),
		         "PHYON:4:04;W:600:01;W:102:00;R:205:1;W:108:02;W:107:10;W:101:04;W:100:04;"
		         "PAT:1;W:102:01;R:2216:1;R:202:6;FFE:%u;PAT:2;W:102:02%02x%02x%02x%02x;"
		         "D:2000;R:202:6;R:2216:1;W:102:03;D:2500;R:202:6;"
		         "W:102:00;R:205:1;PAT:0;D:5000;R:200:6;",
		         preset, preset, preset, preset, preset);
		failures += check(r == DpTrain::Result::Ok && rep.attempts == 1 && rep.ffePreset == preset &&
		                  strcmp(sim.log, expected) == 0,
		                  "dp21: 128b/132b LT FFE=%u matches Linux golden sequence (got: %s)", preset, sim.log);
	}

	// Multi-round EQ adjustment (round 1 not locked -> writes 4-byte 0x103..0x106 + FFE -> round 2 locks)
	{
		Sim128b sim {};
		sim.wantFfe = 2;
		sim.eqRoundsBeforeLock = 2;
		DpTrain::Io io { &sim, Sim128b::read, Sim128b::write, Sim128b::phyOn, Sim128b::phyOff,
		                 Sim128b::pattern, Sim128b::drive, Sim128b::delayUs, nullptr, Sim128b::ffe };
		DpTrain::Report rep {};
		const DpTrain::Result r = DpTrain::bringUp(io, sink, uhbr135, &rep);
		failures += check(r == DpTrain::Result::Ok && rep.attempts == 1 && rep.ffePreset == 2 &&
		                  sim.ffeCount == 2 && strstr(sim.log, "W:103:02020202;") != nullptr,
		                  "dp21: 128b/132b multi-round EQ FFE update");
	}

	// LT_FAILED triggers 4 attempts with D3 + phyOff between attempts
	{
		Sim128b sim {};
		sim.forceLtFailed = true;
		DpTrain::Io io { &sim, Sim128b::read, Sim128b::write, Sim128b::phyOn, Sim128b::phyOff,
		                 Sim128b::pattern, Sim128b::drive, Sim128b::delayUs, nullptr, Sim128b::ffe };
		DpTrain::Report rep {};
		const DpTrain::Result r = DpTrain::bringUp(io, sink, uhbr135, &rep);
		failures += check(r == DpTrain::Result::LtFailed && rep.attempts == 4 &&
		                  sim.phyOnCount == 4 && sim.phyOffCount == 3 &&
		                  strstr(sim.log, "W:600:02;PHYOFF;") != nullptr,
		                  "dp21: 128b/132b LT_FAILED retry + D3/phyOff");
	}

	// BadLink when sink lacks UHBR20 or 128b/132b coding
	{
		Sim128b sim {};
		DpTrain::Io io { &sim, Sim128b::read, Sim128b::write, Sim128b::phyOn, Sim128b::phyOff,
		                 Sim128b::pattern, Sim128b::drive, Sim128b::delayUs, nullptr, Sim128b::ffe };
		const DpTrain::Link uhbr20 { 4, DpTrain::kUhbr20, false };
		failures += check(DpTrain::bringUp(io, sink, uhbr20) == DpTrain::Result::BadLink,
		                  "dp21: reject unsupported UHBR20");
		DpTrain::Sink noUhbr = sink;
		noUhbr.coding128b132b = false;
		failures += check(DpTrain::bringUp(io, noUhbr, uhbr135) == DpTrain::Result::BadLink,
		                  "dp21: reject UHBR when coding128b132b=false");
	}

	// 3. HPO register step builders and DMUB transmitter commands (match dp21_4k144_ffe0/ffe3 golden traces)
	{
		ModeSet::Step steps[DpPhy::kMaxSteps] {};
		size_t n = DpPhy::hpoPatternSteps(0, DpTrain::Tps1, steps);
		failures += check(n == 1 && steps[0].seg == 2 && steps[0].dword == 0x36b4 &&
		                  steps[0].mask == 0x30u && steps[0].value == 0x00u,
		                  "dp21: hpoPatternSteps inst0 TPS1");
		n = DpPhy::hpoPatternSteps(1, DpTrain::Tps2, steps);
		failures += check(n == 1 && steps[0].dword == 0x3788 && steps[0].value == 0x10u,
		                  "dp21: hpoPatternSteps inst1 TPS2 (stride 0xd4)");
		n = DpPhy::hpoPatternSteps(0, DpTrain::Video, steps);
		failures += check(n == 1 && steps[0].dword == 0x36b4 && steps[0].value == 0x20u,
		                  "dp21: hpoPatternSteps inst0 Video");

		n = DpPhy::hpoOffSteps(0, steps);
		failures += check(n == 2 && steps[0].dword == 0x36b4 && steps[0].mask == 1u && steps[0].value == 0 &&
		                  steps[1].dword == 0x369f && steps[1].mask == 1u && steps[1].value == 0,
		                  "dp21: hpoOffSteps inst0");

		n = DpPhy::hpoSatSteps(0, 0, 0x32, steps);
		failures += check(n == 6 && steps[0].dword == 0x36bf && steps[0].mask == 0x7f07u && steps[0].value == 0x3200u &&
		                  steps[3].dword == 0x36c2 && steps[3].value == 0 &&
		                  steps[4].dword == 0x36b8 && steps[4].mask == 3u && steps[4].value == 1u &&
		                  steps[5].op == ModeSet::Op::WaitClear && steps[5].dword == 0x36b5 && steps[5].mask == 0x30000u,
		                  "dp21: hpoSatSteps 50 slots matches Linux");

		// 4K@144 10 bpc: 64 * (1332750 * 30) / 52061400 = 49.15120... -> X=49 (0x31), Y=ceil(frac * 2^25)
		uint32_t x = 0, y = 0;
		DpPhy::computeHpoVcRate(64ULL * 1332750ULL * 30ULL, DpTrain::bandwidthKbps(uhbr135), x, y);
		failures += check(x == 49 && y >= 0x4d6900u && y <= 0x4d6a00u,
		                  "dp21: computeHpoVcRate 4K@144 10bpc (x=%u y=0x%07x)", x, y);
		n = DpPhy::hpoVcRateSteps(0, 0, x, y, steps);
		failures += check(n == 2 && steps[0].op == ModeSet::Op::Write && steps[0].dword == 0x36b9 &&
		                  (steps[0].value >> 25) == 49u &&
		                  steps[1].op == ModeSet::Op::WaitClear && steps[1].dword == 0x36b5 && steps[1].mask == 0x1000u,
		                  "dp21: hpoVcRateSteps matches Linux");

		Dmub::Cmd cmd {};
		DpPhy::buildHpoEnable(cmd, 0, 1, 0, uhbr135);
		failures += check((cmd[1] & 0xffu) == 0 && ((cmd[1] >> 8) & 0xffu) == Dmub::TransmitterActionEnable &&
		                  ((cmd[1] >> 16) & 0xffu) == Dmub::EncoderModeDpMst && ((cmd[1] >> 24) & 0xffu) == 4 &&
		                  cmd[2] == 135000u && (cmd[3] & 0xffu) == 1 && ((cmd[3] >> 24) & 0xffu) == 0,
		                  "dp21: buildHpoEnable DMUB payload");

		DpPhy::buildHpoFfe(cmd, 0, 1, uhbr135, 3);
		failures += check((cmd[1] & 0xffu) == 0 && ((cmd[1] >> 8) & 0xffu) == DpPhy::kActionSetDrive &&
		                  ((cmd[1] >> 16) & 0xffu) == 3 && ((cmd[1] >> 24) & 0xffu) == 4 &&
		                  cmd[2] == 135000u && (cmd[3] & 0xffu) == 1 &&
		                  ((cmd[3] >> 24) & 0xffu) == DpPhy::kHpoInstanceNone,
		                  "dp21: buildHpoFfe DMUB payload");

		DpPhy::buildHpoDisable(cmd, 0, 1);
		failures += check((cmd[1] & 0xffu) == 0 && ((cmd[1] >> 8) & 0xffu) == Dmub::TransmitterActionDisable &&
		                  (cmd[3] & 0xffu) == 1 && ((cmd[3] >> 24) & 0xffu) == DpPhy::kHpoInstanceNone,
		                  "dp21: buildHpoDisable DMUB payload");
	}

	printf("dp21: 128b/132b LT and HPO PHY/DMUB checks %s\n", failures ? "FAIL" : "ok");
	return failures;
}

static int testDp21HpoStreamAndPayload() {
	int failures = 0;

	// 1. 4K@144 10 bpc uncompressed over UHBR13.5 x 4 (matches dp21_4k144_ffe0.txt)
	const Edid::DetailedTiming t4k144 { 1332750, 3840, 160, 48, 32, 2160, 154, 3, 5, true, false, false };
	const DpTrain::Link uhbr135 { 4, DpTrain::kUhbr13_5, false };
	Hpo::Payload pay {};
	failures += check(Hpo::computePayload(t4k144, 30 * 16, uhbr135, pay) &&
	                  pay.slots == 0x32 && pay.rateX == 49 &&
	                  pay.rateY >= 0x4d6900u && pay.rateY <= 0x4d6a00u &&
	                  pay.hblankMinSymWidth == 0x25,
	                  "dp21-hpo: 4K@144 10bpc payload (slots=0x%02x x=%u y=0x%07x hblank=0x%x)",
	                  pay.slots, pay.rateX, pay.rateY, pay.hblankMinSymWidth);

	// 4K@240 16 bpp DSC over UHBR13.5 x 4 fits under 63 slots; 4K@240 uncompressed 30 bpp exceeds 63 slots
	const Edid::DetailedTiming t4k240 { 2418370, 3840, 414, 176, 88, 2160, 210, 127, 8, true, false, false };
	Hpo::Payload pay240 {};
	failures += check(Hpo::computePayload(t4k240, 16 * 16, uhbr135, pay240, 8) &&
	                  pay240.slots == 49 && pay240.rateX == 48 && pay240.hblankMinSymWidth == 0x35u,
	                  "dp21-hpo: 4K@240 16bpp 8-slice DSC payload matches Linux (slots=%u x=%u y=0x%x hblank=0x%x)",
	                  pay240.slots, pay240.rateX, pay240.rateY, pay240.hblankMinSymWidth);
	failures += check(!Hpo::computePayload(t4k240, 30 * 16, uhbr135, pay240),
	                  "dp21-hpo: 4K@240 uncompressed 30bpp exceeds 63 slots");

	// 2. HPO stream attributes (MSA0..8 exact bit-for-bit parity with dp21_4k144_ffe0.txt lines 80-89)
	ModeSet::Step steps[Hpo::kMaxSteps] {};
	const Hpo::StreamAttr attr { t4k144, 10, false, false };
	size_t n = Hpo::streamAttributeSteps(0, attr, steps);
	const uint32_t wantMsa[9] = {
		0x00000000u, 0x00000000u, 0x4f000000u, 0x700f000fu, 0x260070a0u,
		0xb0080009u, 0x4070970au, 0x00008000u, 0x00000520u,
	};
	bool msaOk = (n == 12 && steps[2].dword == 0x3661 && steps[2].mask == 0x331u && steps[2].value == 0x200u);
	for (size_t i = 0; msaOk && i < 9; i++)
		msaOk = (steps[3 + i].dword == 0x3662u + i && steps[3 + i].value == wantMsa[i]);
	failures += check(msaOk, "dp21-hpo: 4K@144 MSA0..8 matches dp21_4k144_ffe0.txt bit-for-bit");

	// 3. DCCG stream clocks, OPTC mux, enableStream, unblank, blankAndDisable, DSC PPS
	n = Hpo::dccgStreamClkSteps(0, 0, 0, true, steps);
	failures += check(n == 4 && steps[1].seg == 1 && steps[1].dword == 0x004a && steps[1].value == 0x8u &&
	                  steps[2].seg == 2 && steps[2].dword == 0x005a &&
	                  steps[3].seg == 1 && steps[3].dword == 0x0065 && steps[3].value == 0x8u,
	                  "dp21-hpo: dccgStreamClkSteps enable se0/otg0/phy0");

	n = Hpo::optcOutMuxSteps(0, true, steps);
	failures += check(n == 1 && steps[0].seg == 2 && steps[0].dword == 0x1b43 &&
	                  steps[0].mask == 0x300000u && steps[0].value == 0x200000u,
	                  "dp21-hpo: optcOutMuxSteps HPO");

	n = Hpo::enableStreamSteps(0, 0, steps);
	failures += check(n == 7 && steps[0].dword == 0x3623 && steps[5].dword == 0x365d &&
	                  steps[6].seg == 3 && steps[6].dword == 0x0e56 && steps[6].value == 0,
	                  "dp21-hpo: enableStreamSteps se0 -> link0");

	n = Hpo::unblankSteps(0, 0, pay.hblankMinSymWidth, steps);
	failures += check(n == 14 && steps[0].dword == 0x366b && steps[0].value == 0x25u &&
	                  steps[1].dword == 0x3624 && steps[13].dword == 0x3626 && steps[13].value == 1u,
	                  "dp21-hpo: unblankSteps se0/otg0");

	n = Hpo::blankAndDisableSteps(0, steps);
	failures += check(n == 14 && steps[0].dword == 0x3685 && steps[1].op == ModeSet::Op::WaitClear &&
	                  steps[12].dword == 0x365d && steps[13].dword == 0x3623,
	                  "dp21-hpo: blankAndDisableSteps se0");

	uint32_t dummyPps[4][9] {};
	dummyPps[0][0] = 0x007f1000u;
	n = Hpo::dscPpsSteps(0, dummyPps, true, steps);
	failures += check(n == 57 && steps[0].dword == 0x3677 && steps[0].value == 0x60u &&
	                  steps[3].dword == 0x3651 && steps[3].value == 99u &&
	                  steps[54].dword == 0x3684 && steps[54].value == 0x00030000u &&
	                  steps[56].dword == 0x367b && steps[56].value == 1u,
	                  "dp21-hpo: dscPpsSteps VPG5 slots 11..14 + GSP11 + VBID");

	// 4. DPCD SST payload allocation sequence matches dp21_4k144_ffe0.txt
	struct PaySim {
		char log[256] {};
		size_t len { 0 };
		bool satCalled { false };
		void add(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
			va_list ap;
			va_start(ap, fmt);
			if (len < sizeof(log) - 1)
				len += static_cast<size_t>(vsnprintf(log + len, sizeof(log) - len, fmt, ap));
			va_end(ap);
		}
		static bool read(void *ctx, uint32_t addr, uint8_t *data, size_t n) {
			auto *s = static_cast<PaySim *>(ctx);
			if (addr == 0x2c0 && n == 1)
				data[0] = 0x03;
			else if (addr == 0x202 && n == 3) {
				data[0] = 0x77; data[1] = 0x77; data[2] = 0x0d;
			}
			s->add("R:%x:%zu;", addr, n);
			return true;
		}
		static bool write(void *ctx, uint32_t addr, const uint8_t *data, size_t n) {
			auto *s = static_cast<PaySim *>(ctx);
			s->add("W:%x:%02x;", addr, data[0]);
			return true;
		}
		static void delayUs(void *, uint32_t) {}
		static bool sat(void *ctx) {
			auto *s = static_cast<PaySim *>(ctx);
			s->satCalled = true;
			s->add("SAT;");
			return true;
		}
	} psim {};
	DpTrain::Io pio { &psim, PaySim::read, PaySim::write, nullptr, nullptr, nullptr, nullptr, PaySim::delayUs, nullptr, nullptr };
	const bool allocOk = Hpo::allocatePayload(pio, 4, 0x32, PaySim::sat, &psim);
	failures += check(allocOk && psim.satCalled &&
	                  strcmp(psim.log, "W:2c0:01;W:1c0:01;W:1c1:00;W:1c2:32;R:2c0:1;SAT;R:202:3;R:2c0:1;") == 0,
	                  "dp21-hpo: DPCD payload allocation matches Linux (got: %s)", psim.log);

	// 5. Pipe2::build() on Linux dp21 tables: useDsc(6) 4K@144 uncompressed & useDsc(7) 4K@240 ODM 2:1 DSC
	{
		Pipe2::Plan plan {};
		const char *why = "";
		Pipe2::useDsc(6);
		Pipe2::Target t {};
		t.part = Pipe2::Part::Light;
		t.depth = Pipe2::Depth::Plane;
		t.surface = 0xc60000000ULL;
		t.alone = true;
		t.linkRate = DpTrain::kUhbr13_5;
		t.now = t4k144;
		t.uhbr = Pipe2::Target::UhbrStream { true, 10, pay };
		const bool ok144 = Pipe2::build(t, plan, &why);
		// Parity check: dynamic build on the table's own timing must match raw table step-for-step!
		Pipe2::Plan raw144 {};
		Pipe2::Target traw = t;
		traw.now = {};
		traw.uhbr = {};
		const bool raw144Ok = Pipe2::build(traw, raw144, &why);
		size_t diffs144 = 0;
		for (size_t i = 0; ok144 && raw144Ok && i < plan.count && i < raw144.count; i++) {
			const auto &a = plan.steps[i];
			const auto &b = raw144.steps[i];
			if (a.op != b.op || a.seg != b.seg || a.dword != b.dword || a.mask != b.mask || a.value != b.value) {
				if (diffs144 < 10)
					printf("  dp21-144 diff step %zu (%s): %u:0x%04x got 0x%08x want 0x%08x\n",
					       i, b.what ? b.what : "?", b.seg, b.dword, a.value, b.value);
				diffs144++;
			}
		}
		failures += check(ok144 && raw144Ok && plan.count == raw144.count && diffs144 == 0,
		                  "dp21-pipe2: useDsc(6) dynamic 4K@144 parity with raw Linux table (%zu diffs)", diffs144);
		bool hasTrain = false, hasAux1c2 = false, hasSat = false, hasVcRate = false, hasHblank = false;
		for (size_t i = 0; ok144 && i < plan.count; i++) {
			const auto &s = plan.steps[i];
			if (s.op == ModeSet::Op::Train) hasTrain = true;
			if (s.op == ModeSet::Op::Aux && plan.aux[s.arg].address == 0x1c2 && plan.aux[s.arg].data[0] == 0x32) hasAux1c2 = true;
			if (s.seg == 2 && s.dword == 0x36bf && s.value == 0x3200u) hasSat = true;
			if (s.seg == 2 && s.dword == 0x36b9 && (s.value >> 25) == 49u) hasVcRate = true;
			if (s.seg == 2 && s.dword == 0x366b && s.value == 0x25u) hasHblank = true;
		}
		failures += check(ok144 && hasTrain && hasAux1c2 && hasSat && hasVcRate && hasHblank,
		                  "dp21-pipe2: useDsc(6) 4K@144 uncompressed builds cleanly (%s, %zu steps)", why, plan.count);

		// Dynamic timing on useDsc(6): 4K@120 (1066560 kHz) patches 0x1c2 slots, SAT, VC rate, and MSA
		const Edid::DetailedTiming t4k120 { 1066560, 3840, 160, 48, 32, 2160, 62, 3, 5, true, false, false };
		Hpo::Payload pay120 {};
		const bool p120Ok = Hpo::computePayload(t4k120, 30 * 16, uhbr135, pay120);
		t.now = t4k120;
		t.uhbr = Pipe2::Target::UhbrStream { true, 10, pay120 };
		const bool ok120 = p120Ok && Pipe2::build(t, plan, &why);
		bool slots120Ok = false;
		for (size_t i = 0; ok120 && i < plan.count; i++)
			if (plan.steps[i].op == ModeSet::Op::Aux && plan.aux[plan.steps[i].arg].address == 0x1c2 &&
			    plan.aux[plan.steps[i].arg].data[0] == pay120.slots)
				slots120Ok = true;
		failures += check(ok120 && slots120Ok && pay120.slots == 40,
		                  "dp21-pipe2: useDsc(6) dynamic 4K@120 uncompressed patches 0x1c2=%u slots", pay120.slots);

		// Sleep on useDsc(6) emits HPO DMUB disable (hpoInstance=0xf4)
		t.part = Pipe2::Part::Sleep;
		const bool okSleep = Pipe2::build(t, plan, &why);
		failures += check(okSleep && plan.ncmds == 1 && ((plan.cmds[0][1] >> 8) & 0xffu) == Dmub::TransmitterActionDisable &&
		                  ((plan.cmds[0][3] >> 24) & 0xffu) == DpPhy::kHpoInstanceNone,
		                  "dp21-pipe2: useDsc(6) sleep emits HPO DMUB disable");

		// useDsc(7) 4K@240 ODM 2:1 16 bpp DSC over UHBR13.5
		Pipe2::useDsc(7);
		t.part = Pipe2::Part::Light;
		t.now = t4k240;
		Dsc::Config cfg240 {};
		Dsc::Pps pps240 {};
		DpTrain::DscCaps tclCaps {};
		// Synthetic DPCD 0x60..0x6f matching pipegen's sink (dpcd[5]=0x00: 9-bit linebuf, dpcd[6]=0x01: block_pred=1)
		static constexpr uint8_t kPipegenDsc[16] = {
			0x01, 0x21, 0x03, 0x7f, 0x3b, 0x00, 0x01, 0x00, 0x00, 0x1f, 0x0e, 0x11, 0x08, 0x00, 0x00, 0x04
		};
		const Dsc::Timing dt240 { t4k240.hActive, t4k240.vActive, t4k240.hTotal(), t4k240.vTotal(), t4k240.pixelClockKHz, 10 };
		const bool dsc240Ok = DpTrain::parseDscCaps(kPipegenDsc, tclCaps) &&
		                      Dsc::choose(tclCaps, dt240, DpTrain::bandwidthKbps(uhbr135), Dsc::Source { 1300000 / 3, 1300000 }, cfg240) &&
		                      Dsc::pps(cfg240, dt240, pps240) &&
		                      Hpo::computePayload(t4k240, cfg240.bpp16, uhbr135, pay240, static_cast<uint8_t>(cfg240.slicesH));
		t.dsc = Pipe2::Target::DscStream { true, true, 10, cfg240, pps240 };
		t.uhbr = Pipe2::Target::UhbrStream { true, 10, pay240 };
		const bool ok240 = dsc240Ok && Pipe2::build(t, plan, &why);
		Pipe2::Plan raw240 {};
		Pipe2::Target traw240 = t;
		traw240.now = {};
		traw240.dsc = {};
		traw240.uhbr = {};
		const bool raw240Ok = Pipe2::build(traw240, raw240, &why);
		size_t diffs240 = 0;
		for (size_t i = 0; ok240 && raw240Ok && i < plan.count && i < raw240.count; i++) {
			const auto &a = plan.steps[i];
			const auto &b = raw240.steps[i];
			if (a.op != b.op || a.seg != b.seg || a.dword != b.dword || a.mask != b.mask || a.value != b.value) {
				// Allow 0x36b9 VC rate Y fractional rounding within 0x2000 (0.0002 slots/MTP vs dc_fixpt).
				if (a.seg == 2 && a.dword == 0x36b9 && (a.value >> 25) == (b.value >> 25) &&
				    (a.value > b.value ? a.value - b.value : b.value - a.value) < 0x2000u)
					continue;
				if (diffs240 < 20)
					printf("  dp21-240 diff step %zu (%s): %u:0x%04x got 0x%08x want 0x%08x\n",
					       i, b.what ? b.what : "?", b.seg, b.dword, a.value, b.value);
				diffs240++;
			}
		}
		failures += check(ok240 && raw240Ok && plan.count == raw240.count && diffs240 == 0 && cfg240.bpp16 == 16 * 16,
		                  "dp21-pipe2: useDsc(7) dynamic 4K@240 ODM 2:1 16bpp DSC parity with raw Linux table (%zu diffs, %zu steps)",
		                  diffs240, plan.count);
	}

	printf("dp21: HPO stream encoder, DCCG, VPG PPS and payload checks %s\n", failures ? "FAIL" : "ok");
	return failures;
}

int main(int argc, char **argv) {
	if (argc > 2) {
		fprintf(stderr, "usage: %s [vbios.rom]\n", argv[0]);
		return 2;
	}
	int failures = 0;
	// The dump is not in the repository (it is the card vendor's): without one, the checks that parse it are left
	// out, and that is said, so that a run without it is not taken for a whole one.
	if (argc == 2)
		failures += testRom(argv[1]);
	else
		printf("NO ROM DUMP GIVEN: the AtomBIOS and IP discovery checks are SKIPPED (firmware/README.md)\n");

	failures += testEdidParser();
	failures += testModes();
	failures += testPipeDiscovery();
	failures += testDmubPayloads();
	failures += testNdrv();
	failures += testScaledModes();
	failures += testModeSet();
	failures += testLargerDpSurface();
	failures += testDpRetime();
	failures += testPipe2();
	failures += testDpTrain();
	failures += testDcnInit();
	failures += testDpDual();
	failures += testN48N();
	failures += testPsp();
	failures += testGfxImages();
	failures += testNavi44Firmware();
	failures += testSdmaPackets();
	failures += testIhRing();
	failures += testSmuMetricsOffsets();
	failures += testPm4Packets();
	failures += testCodeObject();
	failures += testHostRefusals();
	failures += testAudio();
	failures += testGpuHeap();
	failures += testFlipArithmetic();
	failures += testGcInfo();
	failures += testGpuVm();
	failures += testVmidPool();
	failures += testPtPages();
	failures += testVmTableDifferential();
	failures += testSparseTree();
	failures += testDense4GiB();
	failures += testLinuxRefFormat();
	failures += testTrial();
	failures += testAtomBiosPathRecords();
	failures += testDp21LinkTrainingAndHpo();
	failures += testDp21HpoStreamAndPayload();

	if (failures) {
		fprintf(stderr, "\n%d check(s) failed\n", failures);
		return 1;
	}
	printf(argc == 2 ? "\nall checks passed\n" : "\nall checks passed, the ROM checks left out (no ROM dump given)\n");
	return 0;
}
