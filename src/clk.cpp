/*
 * clk.cpp
 * AMDRadeonRDNA4
 *
 * The display clocks, through the power-management firmware's display
 * mailbox (DALSMC), the way amdgpu's DCN 4.01 clock manager talks to it
 * (dcn401_clk_mgr_smu_msg.c), or its main mailbox if the display one is
 * silent. Read-only so far: what the firmware lets
 * DISPCLK, DPPCLK, DPREFCLK and DCFCLK run at, and where DISPCLK is now.
 * A 4K pipe needs more DISPCLK than the firmware set for its boot mode.
 */

#include "device.hpp"
#include "klog.hpp"
#include "trial.hpp"

#include <IOKit/IOLib.h>

#define KLOG(fmt, ...) \
	rdna4Log("AMDRadeonRDNA4: clk: " fmt "\n", ##__VA_ARGS__)

/*
 * A mailbox of the power-management firmware: its C2PMSG registers (MP1,
 * base index 1) and the ids of the messages the probe sends through it.
 */
struct SmuMailbox {
	const char *name;
	uint32_t msg, arg, resp;
	uint32_t getVersion, getDpmFreq, getDcModeMax, setHardMin;
	uint32_t hardMinStatus;   /* 0: the mailbox has no such message */
};

namespace
{

/* Firmware responses (dalsmc.h, smu_v14_0_2_ppsmc.h). */
constexpr uint32_t kSmuResultOk = 0x1;

/* amdgpu waits up to 2 s for an answer (200000 polls of 10 us). */
constexpr int kSmuWaitMs = 2000;

/* And up to 1 s for a hard minimum to be met. */
constexpr int kHardMinWaitMs = 1000;

/*
 * The display mailbox amdgpu's DCN 4.01 clock manager uses: mmDAL_MSG_REG,
 * mmDAL_ARG_REG and mmDAL_RESP_REG (0x1628A, 0x16273 and 0x16274 with
 * MP1's base 1 at 0x16200), and DALSMC message ids.
 */
constexpr SmuMailbox kDalMailbox = {
	"display", 0x008a, 0x0073, 0x0074, 0x2, 0xb, 0xc, 0x9, 0x15,
};

/*
 * The main mailbox amdgpu's power management uses: C2PMSG_66, 82 and 90,
 * and PPSMC message ids.
 */
constexpr SmuMailbox kMainMailbox = {
	"main", 0x0082, 0x0092, 0x009a, 0x2, 0x1f, 0x27, 0x1b, 0,
};

/*
 * DALSMC messages of DCN 4.01's memory clock control (dcn401/dalsmc.h): the
 * active and idle UCLK/FCLK minimums (FCLK in 31:16, UCLK in 15:0), and
 * whether UCLK may switch at all. Display mailbox only.
 */
constexpr uint32_t kDalActiveUclkFclk = 0x18;
constexpr uint32_t kDalIdleUclkFclk = 0x19;
constexpr uint32_t kDalSetUclkPstateAllow = 0x1a;

/* GetDpmFreqByIndex with level 0xFF: the number of levels, bit 31 fine-grained. */
constexpr uint8_t kDpmLevelCount = 0xff;
constexpr uint32_t kDpmFineGrained = 1u << 31;
constexpr uint32_t kMaxDpmLevels = 16;

/* PPCLK_e, dcn401_smu14_driver_if.h */
constexpr uint32_t kPpclkUclk = 2;
constexpr uint32_t kPpclkFclk = 3;
constexpr uint32_t kPpclkDispclk = 6;
constexpr uint32_t kPpclkDppclk = 7;
constexpr uint32_t kPpclkDprefclk = 8;
constexpr uint32_t kPpclkDcfclk = 9;

struct Clock {
	uint32_t id;
	const char *name;
};

constexpr Clock kClocks[] = {
	{ kPpclkUclk, "UCLK" },
	{ kPpclkFclk, "FCLK" },
	{ kPpclkDispclk, "DISPCLK" },
	{ kPpclkDppclk, "DPPCLK" },
	{ kPpclkDprefclk, "DPREFCLK" },
	{ kPpclkDcfclk, "DCFCLK" },
};

/*
 * The hard minimums the display asks the firmware for once it runs. DISPCLK,
 * DPPCLK and DCFCLK: above what Linux's DML asks for one 3840x2160@60 pipe
 * (621, 598 and 228 MHz); they are required for 4K. UCLK: held at its top
 * level only while an extra display runs a 4K-class mode beside the boot one,
 * or the boot display a mode above 4K60's clock (memoryClockFollowDisplays):
 * the firmware idles memory at 97 MHz, and two 4K planes underflowed there
 * (card, 2026-11-04); the display does not take part in memory clock switches. A 4K boot display with a 1080p one beside it ran
 * clean with memory free (58-2500 MHz, idle 47 -> 21 W, watched through load
 * changes and display sleep, 2026-11-25). FCLK is the firmware's. Each has an
 * option to set it instead (0 for DISPCLK: leave the clocks alone, and no 4K;
 * rdna4-uclk=<MHz>: that minimum always).
 */
constexpr uint32_t kTopLevel = ~0u;

struct HardMin {
	uint32_t id;
	const char *name;
	const char *option;
	uint32_t mhz;        /* 0: not asked for, kTopLevel: the top DPM level */
	bool required;
};

constexpr HardMin kRaised[] = {   /* DISPCLK first: dispclkTargetKHz */
	{ kPpclkDispclk, "DISPCLK", "rdna4-dispclk", 650, true },
	{ kPpclkDppclk, "DPPCLK", "rdna4-dispclk", 650, true },
	{ kPpclkDcfclk, "DCFCLK", "rdna4-dcfclk", 600, true },
	{ kPpclkUclk, "UCLK", "rdna4-uclk", 0, false },   /* (memoryClockFollowDisplays) */
	{ kPpclkFclk, "FCLK", "rdna4-fclk", 0, false },
};

/* DENTIST_DISPCLK_CNTL (base index 1): the divider DISPCLK runs on. */
constexpr uint32_t kDentistDispclkCntl = 0x0064;
constexpr uint32_t kDentistWdividerMask = 0x7f;

/*
 * The divider behind a DENTIST divider id, in quarters (amdgpu's
 * dentist_get_divider_from_did).
 */
uint32_t dentistDivider(uint32_t did)
{
	if (did < 0x08)
		did = 0x08;

	if (did > 0x7f)
		did = 0x7f;

	if (did < 0x40)
		return 8 + (did - 0x08);

	if (did < 0x60)
		return 64 + 2 * (did - 0x40);

	if (did < 0x7e)
		return 128 + 4 * (did - 0x60);

	return 248 + 264 * (did - 0x7e);
}

} /* namespace */

bool RDNA4Device::smuRegs(const SmuMailbox &mb, uint32_t &msg, uint32_t &arg,
			  uint32_t &resp) const
{
	if (!ipDiscovery.isValid() || !rmmio)
		return false;

	if (!ipDiscovery.regByteOffset(IpDiscovery::HwMp1, 0, 1, mb.msg, msg) ||
	    !ipDiscovery.regByteOffset(IpDiscovery::HwMp1, 0, 1, mb.arg, arg) ||
	    !ipDiscovery.regByteOffset(IpDiscovery::HwMp1, 0, 1, mb.resp, resp))
		return false;

	return msg + 4 <= rmmioSize && arg + 4 <= rmmioSize &&
	       resp + 4 <= rmmioSize;
}

/* The response register once it is not 0, or 0 after kSmuWaitMs. */
uint32_t RDNA4Device::smuWait(uint32_t resp) const
{
	uint32_t r = 0;

	for (int i = 0; i < kSmuWaitMs && !r; i++) {
		r = rmmio[resp / 4];
		if (!r)
			IOSleep(1);
	}

	return r;
}

bool RDNA4Device::smuSend(const SmuMailbox &mb, uint32_t id, uint32_t param,
			  uint32_t *out)
{
	uint32_t msg, arg, resp, r;

	if (!smuRegs(mb, msg, arg, resp))
		return false;

	/* Like amdgpu: wait for the last answer, then send regardless. */
	if (!smuWait(resp))
		KLOG("%s mailbox: no answer pending before message 0x%x",
		     mb.name, id);

	rmmio[resp / 4] = 0;
	rmmio[arg / 4] = param;
	rmmio[msg / 4] = id;

	r = smuWait(resp);
	if (r != kSmuResultOk) {
		KLOG("%s mailbox: message 0x%x (0x%08x): response 0x%x",
		     mb.name, id, param, r);
		return false;
	}

	if (out)
		*out = rmmio[arg / 4];

	return true;
}

/* Whether the firmware answers on this mailbox: its version if it does. */
bool RDNA4Device::smuProbe(const SmuMailbox &mb)
{
	uint32_t msg, arg, resp, version = 0;

	if (!smuRegs(mb, msg, arg, resp)) {
		KLOG("%s mailbox not in the discovery table", mb.name);
		return false;
	}

	KLOG("%s mailbox msg@0x%x arg@0x%x resp@0x%x, resp 0x%x before",
	     mb.name, msg, arg, resp, rmmio[resp / 4]);

	if (!smuSend(mb, mb.getVersion, 0, &version))
		return false;

	KLOG("%s mailbox: SMU firmware %u.%u.%u", mb.name, version >> 16 & 0xff,
	     version >> 8 & 0xff, version & 0xff);
	smuFirmware = version & 0xffffff;

	return true;
}

/* The number of DPM levels of a clock; a fine-grained one has two ends. */
uint32_t RDNA4Device::dpmLevelCount(const SmuMailbox &mb, uint32_t clk)
{
	uint32_t count;

	if (!smuSend(mb, mb.getDpmFreq, clk << 16 | kDpmLevelCount, &count))
		return 0;

	if (count & kDpmFineGrained)
		return 2;

	count &= 0xff;

	return count > kMaxDpmLevels ? kMaxDpmLevels : count;
}

/* A clock's highest DPM level in MHz, 0 if the firmware does not say. */
uint32_t RDNA4Device::topDpmLevel(uint32_t clk)
{
	const uint32_t count = dpmLevelCount(*smu, clk);
	uint32_t freq = 0;

	if (!count || !smuSend(*smu, smu->getDpmFreq, clk << 16 | (count - 1), &freq))
		return 0;

	return freq & 0xffff;
}

void RDNA4Device::logDpmLevels(const SmuMailbox &mb, uint32_t clk,
			       const char *name)
{
	const uint32_t count = dpmLevelCount(mb, clk);
	uint32_t freq, max = 0;
	char line[160];
	size_t len = 0;
	int n;

	line[0] = 0;

	for (uint32_t i = 0; i < count && len < sizeof(line) - 8; i++) {
		if (!smuSend(mb, mb.getDpmFreq, clk << 16 | i, &freq))
			break;

		n = snprintf(line + len, sizeof(line) - len, " %u",
			     freq & 0xffff);
		if (n < 0)
			break;

		len += static_cast<size_t>(n);
	}

	smuSend(mb, mb.getDcModeMax, clk << 16, &max);

	KLOG("%s: %u level(s) MHz:%s; DC-mode max %u MHz", name, count, line,
	     max & 0xffff);
}

void RDNA4Device::logDispclkDivider()
{
	const uint32_t cntl = regReadDmu(1, kDentistDispclkCntl);
	const uint32_t did = cntl & kDentistWdividerMask;
	const uint32_t div = dentistDivider(did);

	/* amdgpu's default VCO when its PLL register reads 0: 4.5 GHz. */
	KLOG("DENTIST_DISPCLK_CNTL 0x%08x: divider id 0x%02x = %u/4, %u MHz at "
	     "a 4500 MHz VCO", cntl, did, div, 4 * 4500 / div);
}

/* The mailbox the firmware answers on, or nullptr. */
const SmuMailbox *RDNA4Device::smuFind()
{
	if (smuProbe(kDalMailbox))
		return &kDalMailbox;

	if (smuProbe(kMainMailbox))
		return &kMainMailbox;

	KLOG("power-management firmware silent: is it loaded (rdna4-compute)?");

	return nullptr;
}

/* Whether the firmware reports the clock's hard minimum met. */
bool RDNA4Device::smuHardMinMet(uint32_t clk)
{
	uint32_t status = 0;

	for (int i = 0; i < kHardMinWaitMs; i++) {
		if (!smuSend(*smu, smu->hardMinStatus, 0, &status))
			return false;

		if (status & 1u << clk)
			return true;

		IOSleep(1);
	}

	return false;
}

/*
 * Keep a clock at or above `mhz`, as amdgpu's DCN 4.01 clock manager does:
 * whether the firmware took it (and, where it says, met it).
 */
bool RDNA4Device::smuSetHardMin(uint32_t clk, const char *name, uint32_t mhz)
{
	if (!smuSend(*smu, smu->setHardMin, clk << 16 | (mhz & 0xffff),
		     nullptr)) {
		KLOG("%s: hard minimum %u MHz refused", name, mhz);
		return false;
	}

	if (!smu->hardMinStatus) {
		KLOG("%s: hard minimum %u MHz accepted", name, mhz);
		return true;
	}

	if (!smuHardMinMet(clk)) {
		KLOG("%s: hard minimum %u MHz not met after 1 s", name, mhz);
		return false;
	}

	KLOG("%s: hard minimum %u MHz met", name, mhz);

	return true;
}

/* The DISPCLK the kext holds once the firmware runs (rdna4-dispclk, else
 * kRaised's), in kHz; 0 with rdna4-dispclk=0, which leaves the clocks alone. */
uint32_t RDNA4Device::dispclkTargetKHz()
{
	uint32_t mhz = kRaised[0].mhz;

	(void)Trial::option(kRaised[0].option, mhz);

	return mhz * 1000;
}

/*
 * DISPCLK and DPPCLK for a mode of this pixel clock: what DML asks for one pipe comes to about 4 % above it (1384.6 MHz
 * at 1332.75, 3840x2160@144 over DSC); rounded up to 100 MHz, never under dispclkTargetKHz. Raised when a mode needs
 * more than is held, never lowered: the lit pipes' DPP clocks are fractions of DPPCLK (their DTOs), so a higher one
 * only runs them faster. False if the firmware did not meet it or it is above kDispclkCeilingKHz.
 * ponytail: held until reboot after a fast mode; lowering needs every lit pipe's DTO set again, as Linux does.
 */
uint32_t RDNA4Device::dispclkForKHz(uint32_t pixelKHz)
{
	const uint32_t target = dispclkTargetKHz();
	const uint32_t need = (pixelKHz + pixelKHz / 25 + 99999) / 100000 * 100000;

	return target && need > target ? need : target;
}

bool RDNA4Device::raiseDispclkFor(uint32_t pixelKHz)
{
	const uint32_t target = dispclkTargetKHz(), need = dispclkForKHz(pixelKHz);

	// (rdna4-dispclk=0: the firmware's clocks, as before; a mode the target covers: what raiseDisplayClocks holds)
	if (!target || need <= target || need <= dispclkHeldKHz)
		return true;
	if (need > kDispclkCeilingKHz)
		return false;
	if (!smu || !smuSetHardMin(kPpclkDispclk, "DISPCLK (for the mode)", need / 1000) ||
	    !smuSetHardMin(kPpclkDppclk, "DPPCLK (for the mode)", need / 1000))
		return false;

	dispclkHeldKHz = need;
	logDispclkDivider();
	return true;
}

/* Whether every clock a 3840x2160 pipe needs is held high enough. */
bool RDNA4Device::raiseDisplayClocks()
{
	uint32_t dispclk = 0;
	bool met = true;

	if (Trial::option("rdna4-dispclk", dispclk) && !dispclk)
		return false;

	for (const HardMin &c : kRaised) {
		uint32_t mhz = c.mhz;

		(void)Trial::option(c.option, mhz);
		if (mhz == kTopLevel)
			mhz = topDpmLevel(c.id);

		if (mhz && !smuSetHardMin(c.id, c.name, mhz) && c.required)
			met = false;
	}

	logDispclkDivider();
	if (met)   // (also after a wake: the firmware's minimums are the target's again, a fast mode raises them anew)
		dispclkHeldKHz = dispclkTargetKHz();

	return met;
}

void RDNA4Device::logDisplayClocks()
{
	uint32_t on = 0;

	if (!Trial::option("rdna4-clocks", on) || !on)
		return;

	logDispclkDivider();

	for (const Clock &c : kClocks)
		logDpmLevels(*smu, c.id, c.name);
}

/*
 * The display mailbox is the one amdgpu's display code uses; the main one
 * is its power management's. Its other user here is the compute bring-up,
 * on whose thread this runs, so the two never send at once.
 */
void RDNA4Device::smuStarted()
{
	smu = smuFind();
	if (!smu)
		return;

	logDisplayClocks();
	uhdClocks = raiseDisplayClocks();
	uclkKnown = false;   // a firmware started again (after a power loss) has forgotten the hard minimum
	memoryClockFollowDisplays();
}

/*
 * UCLK's hard minimum: the top DPM level while an extra display is lit (asleep
 * or not) in a 4K-class mode (its 3840x2160 table, or 500 MHz of pixel clock
 * and more) or the boot display runs above 600 MHz, or a lit display's mode
 * has a vertical blank too short for the switch (blankTooShort), the lowest otherwise, so
 * the firmware scales memory. Not with rdna4-uclk set: raiseDisplayClocks asked for that.
 * ponytail: lit only (not on/off), and no lock against a pipe lit while
 * smuStarted reads the flags; the next lighting or take-down asks again.
 */
constexpr uint32_t kBootUclkFreeKHz = 600000;   // the boot pipe's fastest pixel clock with memory free

/*
 * A mode whose vertical blank is too short for a memory clock switch: the
 * display's planes run dry while the firmware changes UCLK and the screen
 * shows a band of the wrong pixels, a different line each time. As Linux's
 * DML decides p-state support in the blank (DCN 4's DRAM clock change
 * blackout of about 400 us), with a margin. An LG ULTRAGEAR's 3440x1440 at
 * 99.990 Hz (543.5 MHz, a 50-line blank of 336 us) showed grey bands every
 * minute or so with memory free and none held; its 60 Hz mode (581 us) and
 * 4K60's (about 740 us) ran clean free (2026-12-04).
 */
constexpr uint32_t kUclkSwitchBlankUs = 450;

static bool blankTooShort(const Edid::DetailedTiming &t)
{
	if (!t.pixelClockKHz || !t.vBlank)
		return false;
	const uint64_t blankUs = static_cast<uint64_t>(t.vBlank) * t.hTotal() * 1000 / t.pixelClockKHz;
	return blankUs < kUclkSwitchBlankUs;
}

void RDNA4Device::memoryClockFollowDisplays()
{
	uint32_t asked = 0;

	if (!smu || Trial::option("rdna4-uclk", asked))
		return;

	bool hold = false;

	for (const ExtraPipe &p : extra)
		hold = hold || (p.lit && (p.uhd || p.target.now.pixelClockKHz >= 500000 || blankTooShort(p.target.now)));
	// The boot display alone above 4K60's 533 MHz: at 4K144 (DSC, 1333 MHz) the plane underflowed with memory free
	// and ran clean held, as Linux holds it (card, 2026-11-26).
	// ponytail: a pixel clock line, not DML's p-state check; refine with that if modes between 600 and 1333 MHz underflow.
	hold = hold || (liveTimingValid && (liveTiming.pixelClockKHz > kBootUclkFreeKHz || blankTooShort(liveTiming)));

	if (uclkHeld == hold && uclkKnown)
		return;

	uint32_t lowest = 0;   // (DPM level 0's frequency)

	if (!hold && !smuSend(*smu, smu->getDpmFreq, kPpclkUclk << 16, &lowest))
		return;

	if (idleDpm()) {
		if (memoryMinimums(hold))
			uclkHeld = hold, uclkKnown = true;
		return;
	}

	const uint32_t mhz = hold ? topDpmLevel(kPpclkUclk) : lowest & 0xffff;

	if (mhz && smuSetHardMin(kPpclkUclk, hold ? "UCLK (held for the displays)" : "UCLK (free)", mhz))
		uclkHeld = hold, uclkKnown = true;
}

/*
 * Whether the firmware has idle DPM for memory, as amdgpu's DCN 4.01 clock
 * manager decides it (dcn401_is_ppclk_idle_dpm_enabled): GC 12.0.0 from SMU
 * firmware 104.24.0, GC 12.0.1 from 102.19.0, through the display mailbox.
 * Such firmware takes UCLK's and FCLK's minimums as active and idle pairs,
 * and amdgpu sends it no SetHardMinByFreq for UCLK. rdna4-memidle=0: the
 * SetHardMinByFreq hold instead (as before 2026-12-04).
 */
bool RDNA4Device::idleDpm()
{
	IpDiscovery::IpEntry gc;
	uint32_t on = 1;

	if ((Trial::option("rdna4-memidle", on) && !on) || smu != &kDalMailbox ||
	    !ipDiscovery.findIp(IpDiscovery::HwGc, 0, gc) || gc.major != 12 ||
	    gc.minor != 0)
		return false;

	if (gc.revision == 0)
		return smuFirmware >= 0x681800;

	return gc.revision == 1 && smuFirmware >= 0x661300;
}

/*
 * Memory held or let go the way amdgpu's dcn401_update_clocks does it on
 * idle-DPM firmware. Held (a mode whose blank is too short for a UCLK switch):
 * UCLK and FCLK at their top levels, active and idle, then UCLK switching
 * disallowed (SetUclkPstateAllow 0). Let go: switching allowed again first,
 * then both minimums at level 0.
 *
 * Before this the kext held UCLK alone with SetHardMinByFreq, which amdgpu
 * never sends this firmware for UCLK, and never told it the display cannot
 * take a switch. On an R9700 at 3440x1440@100 (a 336 us blank), with UCLK
 * held that way, a metrics transfer on the main mailbox was still unanswered
 * after 12 to 30 minutes on every boot (none with memory free): what is left
 * pending there blocks every later message, and stopping the VM in that state
 * froze the host three times (2026-12-04). Held this way, the next boot's
 * transfers were all answered within 2.5 s.
 */
bool RDNA4Device::memoryMinimums(bool hold)
{
	uint32_t uclk = 0, fclk = 0;

	if (hold) {
		uclk = topDpmLevel(kPpclkUclk);
		fclk = topDpmLevel(kPpclkFclk);
	} else if (smuSend(*smu, smu->getDpmFreq, kPpclkUclk << 16, &uclk) &&
		   smuSend(*smu, smu->getDpmFreq, kPpclkFclk << 16, &fclk)) {
		uclk &= 0xffff;
		fclk &= 0xffff;
	}

	if (!uclk || !fclk) {
		KLOG("memory: no UCLK or FCLK level from the firmware (%u, %u MHz)", uclk, fclk);
		return false;
	}

	const uint32_t both = fclk << 16 | uclk;

	if (!hold && !smuSend(*smu, kDalSetUclkPstateAllow, 1, nullptr)) {
		KLOG("memory: UCLK switching not allowed again");
		return false;
	}

	if (!smuSend(*smu, kDalActiveUclkFclk, both, nullptr) ||
	    !smuSend(*smu, kDalIdleUclkFclk, both, nullptr)) {
		KLOG("memory: minimums UCLK %u MHz, FCLK %u MHz refused", uclk, fclk);
		return false;
	}

	if (hold && !smuSend(*smu, kDalSetUclkPstateAllow, 0, nullptr)) {
		KLOG("memory: UCLK switching not disallowed");
		return false;
	}

	KLOG("memory %s: UCLK %u MHz, FCLK %u MHz at least, active and idle; UCLK switching %s",
	     hold ? "held for the displays" : "free", uclk, fclk, hold ? "disallowed" : "allowed");

	return true;
}
