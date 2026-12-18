//
//  compute.hpp
//  AMDRadeonRDNA4
//
//  RDNA4Compute: our own bring-up of the RX 9070 XT's compute engines, next
//  to (never instead of) the display path. Written from scratch against the
//  hardware; amdgpu's register headers and bring-up order are the reference.
//
//  The card arrives POSTed by the VBIOS/GOP (as surveyed on the RX 9070 XT,
//  2026-09-27): memory trained, the MM hub and DCN scanning out the desktop,
//  the PSP *bootloader* waiting with no secure OS loaded, no SMU firmware,
//  and GFX (IMU/RLC/CP), SDMA and the GC hub cold. Because the sOS is not
//  up, the normal driver path needs no GPU reset, so the display that
//  RDNA4Device drives stays lit:
//
//    stage 1  survey    read-only: state of every engine, both hubs, the PSP,
//                       and the VRAM layout the compute side can use.
//    stage 2  psp       sOS components through the bootloader, the GPCOM
//                       ring, LOAD_TOC, then the SMU firmware (LOAD_IP_FW);
//                       verified by the SMU answering its mailbox.
//    stage 3  gfx       the GC firmware set (SDMA, RS64 PFP/ME/MEC + stacks,
//                       MES, IMU, RLC) into the TMR via LOAD_IP_FW, then
//                       AUTOLOAD_RLC: the RLC boots GFX; verified by
//                       RLC_RLCS_BOOTLOAD_STATUS.BOOTLOAD_COMPLETE.
//    stage 4  sdma      GC hub apertures, one SDMA queue, a VRAM fill read
//                       back by the CPU: the first work the GPU does for us.
//    stage 5  compute   one MEC compute queue (HQD) programmed directly, a
//                       PM4 fence.
//    stage 6  dispatch  a hand-written gfx1201 kernel on the compute units.
//    stage 7  kernel    a clang-built kernel launched from its code object.
//
//  Selected with rdna4-compute=<stage>, a boot-arg or a test boot's option
//  (trial.hpp); absent = stage 3 (the firmware the display clocks need),
//  0 = off, and the plugin behaves exactly as without this file. Each stage runs the ones before it. Stage 1 runs inline;
//  stages 2+ run on their own kernel thread a few seconds later, so the
//  desktop never waits on (or for) them.
//
//  Once stage 6 or 7 finished, the runtime (runtime.cpp) is published for
//  user space as RDNA4ComputeService (userclient.cpp, include/rdna4compute.h).
//

#ifndef RDNA4Compute_hpp
#define RDNA4Compute_hpp

#include "smu_overdrive.h"
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>

#include <kern/thread.h>
#include <kern/thread_call.h>

#include "amdfw.hpp"
namespace N48N { struct Ib; }   // n48n.hpp
#include "codeobj.hpp"
#include "flip.hpp"
#include "gfxregs.hpp"
#include "gpuheap.hpp"
#include "gputimeline.hpp"
#include "hostrefusals.hpp"
#include "gpuvmtable.hpp"
#include "ih.hpp"
#include "gpuvm.hpp"
#include "ipdiscovery.hpp"
#include "pm4.hpp"
#include "gpuvmtable.hpp"
#include "ptpages.hpp"
#include "vmid.hpp"
#include "pipe.hpp"
#include "psp.hpp"
#include "hdcpta.hpp"
#include "rdna4compute.h"
#include "clientwork.hpp"
#include "sdma.hpp"

// rdna4-steptrace=<ms> (runtime.cpp): a log line and a pause of that many milliseconds after each step of opening and
// closing a runtime client and of the shutdown quiesce. For a machine that freezes in one of them: tools/rig/freeze-watch.sh,
// which copies the kernel log to disk twice a second, then holds the last step that ran.
void rdna4Step(const char *what);

struct IOExternalMethodArguments;

class IOBufferMemoryDescriptor;
class IODMACommand;
class RDNA4Compute;

namespace Flip {
bool run(RDNA4Compute &compute);
bool waitNextVblank(RDNA4Compute &compute, uint8_t otg, uint32_t timeoutMs,
                    uint64_t &frame);
}
class IOFilterInterruptEventSource;
class IOTimerEventSource;
class IOWorkLoop;
class OSObject;
class IOMemoryMap;
class OSDictionary;
class IONotifier;

// The plugin owns the boot-arg value; runtime/display paths use the level to
// keep high-rate diagnostics off the real card's normal trace setting.
extern uint32_t rdna4TraceLevel;

class RDNA4Compute {
public:
	~RDNA4Compute();
	// The copy engine on system memory named by bus address (M2 of docs/metal-phase-plan.md: the blits of the fake paravirtual GPU, pvgpu.cpp). Under the
	// runtime lock; false when DMA is not up, the system has an IOMMU (a bus address would then not be the physical one), or the engine did not answer.
	bool sysFill(uint64_t bus, uint32_t pattern, uint32_t bytes);
	bool sysCopy(uint64_t srcBus, uint64_t dstBus, uint32_t bytes);
	// Called by the IOKit filter/action callbacks; they only inspect the
	// writeback pointer and drain the already-programmed ring.
	bool ihHasWork() const;
	void ihAction();
	bool ihWaitVblank(uint32_t otg, uint32_t timeoutMs, uint64_t &count, uint64_t &timeNs);
	bool ihWaitFlip(uint32_t hubp, uint64_t sinceCount, uint32_t timeoutMs);
	// Bridge for Pipe::discover: DCN reads use the same discovered DMU path as
	// the display device, while the IH code owns the callback context.
	uint32_t ihDcnRead(uint8_t baseIdx, uint32_t dword) const;

	// What the compute side borrows from the display device: the GPU, the
	// service registry properties go on, the BAR5 mapping and the IP
	// discovery table, and the scanout the GOP set up (to keep clear of it).
	struct Env {
		IOPCIDevice        *pci;
		IOService          *owner;
		volatile uint32_t  *mmio;
		size_t              mmioSize;
		const IpDiscovery  *disc;
		uint64_t            scanoutPhys;     // CPU physical address (BAR0)
		uint64_t            scanoutLength;
		uint64_t            scanoutFrameNs;  // 0 when the display timing is unknown
		void (*vblankServiceReady)(IOService *framebuffer) { nullptr };
		// W32: read-only cursor register dump the display device offers (flip.cpp calls it after each flip).
		void (*cursorProbe)(void *ctx, const char *why) { nullptr };
		void *cursorProbeCtx { nullptr };
		// Once the power-management firmware runs its features (stage 3), on the bring-up thread before
		// it sends anything else: the display device may talk to the firmware (ctx: cursorProbeCtx).
		void (*smuReady)(void *ctx) { nullptr };
		// The VBIOS image the display device read (rdna4-dmubload: the display firmware gets a copy).
		const uint8_t *vbios { nullptr };
		size_t vbiosSize { 0 };
	};

	enum Stage : uint32_t {
		StageOff      = 0,
		StageSurvey   = 1,
		StagePsp      = 2,
		StageGfx      = 3,
		StageSdma     = 4,
		StageCompute  = 5,
		StageDispatch = 6,
		StageKernel   = 7,
	};

	// rdna4-compute=<stage>, clamped to StageKernel. StageGfx when absent.
	static uint32_t requestedStage();
	static bool bringupEnded();   // this boot's bring-up thread is done, or none will run: the runtime is up by now or will not come
	static bool requestedVm();
	static bool requestedPowerManagement();

	// Run the survey now and, for stage >= 2, start the bring-up thread.
	// Returns the last stage completed inline.
	uint32_t start(const Env &env, uint32_t stage);
	void powerWillSleep();
	void powerSleepRequest();   // P7: setPowerState(0) / the debug sleep selector call this first, without rtLock (src/pmidle.cpp)
	void powerDidWake();
	// A user client's call during a sleep or the wake's bring-up waits for the runtime (at most 30 s awake) instead of failing.
	void waitAwake();
	// Breadcrumb in NVRAM (Lilu vendor GUID, key rdna4-trail), written and
	// flushed before each step that could hang the GPU (also the display
	// side's, RDNA4Device::breadcrumb), so the step a hard
	// hang stopped at survives the reset. Logged by the next boot's survey.
	void trail(const char *step);
	// Run first by powerSleepRequest, while the card has its power, still takes gfx submissions and the runtime's lock is
	// free: a kernel client that holds the runtime's objects writes back what lives only in VRAM and gives them back (the
	// paravirtual GPU's host); it opens again once the wake has brought the runtime up (rtGeneration has moved on).
	void setSleepHook(void (*hook)(void *), void *ctx) { sleepHook = hook; sleepHookCtx = ctx; }
	void (*sleepHook)(void *) = nullptr;
	void *sleepHookCtx = nullptr;
	uint32_t rtGeneration = 0;   // counts the runtime's rebuilds after a sleep (resetRuntimeForResume)

	// Snapshot of the engines, as read by the survey.
	struct Survey {
		// GC
		uint8_t  gcMajor, gcMinor, gcRev;
		bool     gcReadable;
		uint32_t grbmStatus, grbmStatus2, cpStat, cpcStatus, cpfStatus;
		uint32_t cpMeCntl, mecCntl, mesCntl, pfpPc, mePc, mecPc;
		uint32_t rlcCntl, rlcStat, rlcGpmStat, rlcBootload;
		uint32_t imuCoreCtrl, imuGfxReset;
		// SDMA
		uint32_t sdmaMcuCntl[GfxReg::kSdmaInstances];
		uint32_t sdmaStatus[GfxReg::kSdmaInstances];
		uint32_t sdmaUcodeRev[GfxReg::kSdmaInstances];
		uint32_t sdmaRbCntl[GfxReg::kSdmaInstances];
		// Hubs
		uint32_t gcFbBase, gcFbTop, gcFbOffset, gcAgpBase, gcAgpBot, gcAgpTop, gcSysLow;
		uint32_t gcL2Cntl, gcCtx0Cntl, gcPtLo, gcPtHi;
		uint32_t mmFbBase, mmFbTop, mmFbOffset, mmAgpBase, mmAgpBot, mmAgpTop;
		uint32_t mmSysLow, mmSysHigh, mmL2Cntl, mmCtx0Cntl, mmPtLo, mmPtHi;
		// PSP
		uint32_t pspBoot, pspRing, pspSos;
		// HDP flush remap (NBIF)
		uint32_t hdpMemFlushRemap, hdpRegFlushRemap;
		// Memory
		uint32_t vramMiB;
		uint64_t bar0Phys, bar0Size, bar2Size;
		uint64_t scanoutOffset;              // in VRAM; ~0 = not in BAR0
		uint64_t fbMcBase, fbMcTop;          // from the MM hub
	};

	// The VRAM window the compute side may use: inside the CPU-visible
	// aperture (BAR0), clear of the scanout. Offsets are from VRAM start.
	// It never starts below kPoolFloor: the firmware's console lives at the
	// bottom of VRAM, and the plugin keeps a second display's surface there too.
	static constexpr uint64_t kPoolFloor = 128ull << 20;
	struct Pool {
		uint64_t offset;
		uint64_t size;
		uint64_t mcAddress;                  // as the GPU addresses it
		bool     valid;
	};

private:
	friend bool Flip::run(RDNA4Compute &compute);
	friend bool Flip::findPipe(RDNA4Compute &compute, Flip::Surface &out, bool log);
	friend bool Flip::waitNextVblank(RDNA4Compute &compute, uint8_t otg, uint32_t timeoutMs,
	                                uint64_t &frame);
	friend bool Flip::flipTo(RDNA4Compute &compute, const Flip::Surface &surface,
	                         uint64_t target, const char *name, uint64_t *latencyUs,
	                         bool async);
	friend uint8_t Flip::hubpShowing(RDNA4Compute &compute, uint64_t mc);
	friend bool Flip::request(RDNA4Compute &compute, uint8_t hubp, uint64_t mc);
	friend bool Flip::shown(RDNA4Compute &compute, uint8_t hubp, uint64_t &requested, uint64_t &inUse);
	friend bool Flip::setRotation(RDNA4Compute &compute, uint8_t hubp, uint32_t degrees);
	friend bool Flip::underflowed(RDNA4Compute &compute, uint8_t hubp);
	friend uint8_t Flip::otgOf(RDNA4Compute &compute, uint8_t hubp);
	friend bool Flip::scan(RDNA4Compute &compute, uint8_t otg, uint32_t &line, uint32_t &lines, uint32_t &blankStart);

	Env    env {};
	Survey sv {};
	Pool   pool {};
	uint32_t target { StageOff };
	IOLock *resultLock { nullptr };
	OSDictionary *resultDictionary { nullptr };

	uint32_t rd(uint16_t hwId, const GfxReg::Reg &r) const;
	void     wr(uint16_t hwId, const GfxReg::Reg &r, uint32_t value);
	void     publishResult(const char *feature, const char *value);
	uint32_t rdGc(const GfxReg::Reg &r) const { return rd(IpDiscovery::HwGc, r); }

	bool survey();
	void logSurvey() const;
	void publishSurvey() const;
	void choosePool();

	// Stages 2+ (bring-up thread).
        static void threadMain(void *arg, wait_result_t);
        static void resumeMain(void *arg, wait_result_t);
        static IOReturn systemPowerMessage(void *target, void *refCon, UInt32 messageType,
                                            IOService *provider, void *messageArgument,
                                            vm_size_t argSize);
        void registerShutdownInterest();
        void defensiveStart();
        void quiesceForShutdown(const char *why);
        void runStages();
	bool beginBringup();
	void endBringup();
	bool bringupStepAllowed(const char *step);
	void resetRuntimeForResume();
	void discardRuntimeLocked();   // every buffer, program, heap and VM context gone, the clients aborted (a wake without a save)
	// A system sleep with the clients kept (rdna4-vmshared=2): the memory of both heaps' allocations copied to host memory before
	// the card loses its power, the clients, buffers, programs and page tables left as they were, and the memory copied back at
	// the same VRAM addresses when the wake's runtime is published. The native Metal device's clients, WindowServer among them,
	// go on after the wake (before, each was aborted and WindowServer died, 2026-11-22). rdna4-sleepkeep=0: discarded as before.
	struct SleepRun { uint64_t mc, bytes, at; };   // a VRAM range and where its bytes are in the sleepCopy chunks
	// 64 MiB pieces: one 542 MiB buffer (desktop + vkcube) could not be had (card, 2026-11-23), 457 MiB could.
	static constexpr uint64_t kSleepChunk = 64ull << 20;
	static constexpr uint32_t kSleepChunks = 64;     // 4 GiB
	IOBufferMemoryDescriptor *sleepCopy[kSleepChunks] {};
	SleepRun *sleepRuns { nullptr };
	uint32_t  sleepRunCount { 0 };
	bool      sleepKept { false };     // saved: the wake keeps the clients, publishRuntime copies the memory back
	bool sleepSaveLocked();
	bool sleepRestoreLocked();
	void sleepDropSave();
	bool sleepCopyRun(const SleepRun &r, bool toGpu);

	// The pre-Metal features past the compute stages (W1-W5) name their
	// trail steps "<feature>: ..." (gfx, ih, vm, flip). If the previous
	// boot died in one of those, only that feature sits this boot out; the
	// stages and the other features run. featureAllowed("gfx") etc.
	char hungFeature[8] {};
	bool pmCapPending { false };       // the last boot died inside a "pm: cap ..." step
	bool featureAllowed(const char *name) const;
	// Log the previous boot's trail (into `text`); true if that boot died
	// in the middle of a step rather than ending the bring-up itself.
	bool logPreviousTrail(char *text, size_t size);

	// The compute pool, mapped uncached through BAR0; and write-combined for bulk writes (page tables): uncached, memcpy wrote
	// some 12 MB/s, a large surface's PTEs took a draw 14 ms. Writes there are fenced (sfence) before the HDP flush.
	IOMemoryMap *poolMap { nullptr }, *poolWcMap { nullptr };
	uint8_t     *poolCpu { nullptr }, *poolWc { nullptr };
	bool mapPool();
	void flushHdp();

	// Stage 2.
	Psp::Driver psp;
	bool stagePsp();
	// rdna4-dmubload=1, after stage 2: the display microcontroller started on the kext's own firmware
	// (dcn_4_0_1_dmcub.bin through the PSP, src/dmubload.cpp), its windows in the pool at kDmubOffset.
	void stageDmub();
	static uint32_t dmubRead(void *ctx, uint32_t reg);
	// rdna4-vcn=1, after stage 3: the video engine started and its unified queue ring-tested (src/vcn.cpp), its memory in the
	// pool at kVcnOffset: shared state (4 KiB), ring (4 KiB), the IB test's fence, IB and decoder message,
	// stack (128 KiB), context (512 KiB), the IB test's encoder session (128 KiB + 4 KiB).
	void stageVcn();
	void stageHdcp();
public:
	// HDCP's trusted applications, once stageHdcp loaded them: a command for DTM (dtm) or HDCP, its input already in
	// the shared buffer hdcpShm(dtm). False if they are not loaded or the PSP failed it; else the application's status.
	volatile uint8_t *hdcpShm(bool dtm);
	bool hdcpRun(bool dtm, uint32_t cmd, uint32_t &status);
private:
	uint32_t hdcpDtmSession { 0 }, hdcpSession { 0 };
	bool     hdcpUp { false };
	static constexpr uint32_t kDtmShm = Psp::kTaShmOffset, kHdcpShm = Psp::kTaShmOffset + Psp::kTaShmSize;
	bool vcnVmTest();       // an MM hub address space for VCN (context kVcnTestVmid) mapping the VCN block
	void logMmhubFault();
	bool mmHubInit();        // mmhub_v4_1_0_gart_enable for VMID0-physical use: the MM hub's contexts translate after it
	uint32_t mmHubFlush(uint32_t vmid);
	uint32_t mmHubContextSet(uint32_t vmid, uint64_t rootPhys);   // rootPhys 0 = off
	// The video queue for the Vulkan clients (N48N kQueueVcn), once stageVcn's tests passed: vcnSubmit puts a submission on it.
	bool     vcnReady { false };
	uint32_t vcnWp { 0 }, vcnFirmware { 0 }, vcnIpVersion { 0 };
	uint32_t vcnSubmit(uint32_t vmid, const N48N::Ib *ibs, uint32_t count, uint64_t fenceMc, uint32_t sequence);
	// The JPEG decoder beside VCN (src/jpeg.cpp), started at the end of stageVcn: its ring and IB test. jpegSubmit puts one checked
	// command buffer (N48N kQueueJpeg) on it, copied into the kext's memory and decoding in `vmid`'s address space.
	void stageJpeg();
	void jpegProbe();                  // rdna4-jpegprobe=1: which of the job's waits holds (docs/jpeg-plan.md)
	bool jpegStart();
	void jpegReset(const char *why);   // a job that did not finish: the block stopped and started again
	bool     jpegReady { false };
	uint32_t jpegWp { 0 }, jpegSerial { 0 }, jpegLogged { 0 }, jpegFenceLogged { 0 };
	uint64_t jpegSubmitNs { 0 };      // when the last job went on the ring
	bool     jpegDecoding { false };   // the last job is a client's, not yet seen fenced
	bool     jpegIdle();
	uint32_t jpegSubmit(uint32_t vmid, const uint32_t *words, uint32_t dwords, uint64_t fenceMc, uint32_t sequence);
	static void dmubWrite(void *ctx, uint32_t reg, uint32_t value);

	// Stage 3.
	bool stageGfx();
	// What amdgpu's smu_hw_init sends between AUTOLOAD_RLC and the autoload
	// wait: on a dGPU the PMFW's GFX power-up (feature GFX_IMU) is what
	// releases the IMU that performs the autoload. `allowed` is the feature
	// mask offered; returns the running mask (0 if unreadable).
	uint64_t smuEnableFeatures(uint64_t allowed, uint32_t domain);
	bool waitRlcAutoload(uint32_t ms, uint32_t &cpStat, uint32_t &boot);
	static constexpr uint32_t kSmuTableOffset = 6u << 20;            // driver table, 64 KiB
	static constexpr uint64_t kSmuMetricsCacheNs = 1000000000ull;    // 1 s (smu_v14_0_2_get_metrics_table)
	static constexpr uint64_t kSmuTelemetryBackoffNs = 30000000000ull; // 30 s backoff after failed periodic read
	bool readMetricsTable(RDNA4Sensors *basic, RDNA4SensorsEx *ex, uint32_t timeoutMs = 100,
	                      uint32_t busyMs = kSmuBusyMs, bool allowCached = false);
	bool readSensors(RDNA4Sensors &out, uint32_t timeoutMs = 100, uint32_t busyMs = kSmuBusyMs);
	bool readSensorsEx(RDNA4SensorsEx &out, uint32_t timeoutMs = 100, uint32_t busyMs = kSmuBusyMs);
	RDNA4Sensors   smuMetricsBasic {};
	RDNA4SensorsEx smuMetricsEx {};
	uint64_t       smuMetricsAt { 0 };
	bool           smuMetricsValid { false };
	uint64_t       smuTelemetryBackoffAt { 0 };
	bool           smuTelemetryDisabled { false };
	void logOverdrive();   // fan control: the board's OverDrive limits and the SMU's OverDrive table, logged; custom fan settings applied again
	// Fan control (docs/fan-control-plan.md): the SMU's OverDrive table as first read (odBoot) and as applied (odCur, with the OverDrive
	// features odMask: 0 = the vBIOS's settings), the board's basic limits and zero-RPM stop temperature limits; applied again at each SMU
	// start (a wake, a reset).
	uint8_t odBoot[RDNA4_SMU_OD_TABLE_BYTES] = {}, odCur[RDNA4_SMU_OD_TABLE_BYTES] = {}, odMin[RDNA4_SMU_ODL_BYTES] = {},
	        odMax[RDNA4_SMU_ODL_BYTES] = {};
	uint16_t odStopMin = 0, odStopMax = 0;
	uint32_t odMask = 0;
	bool odKnown = false;
public:   // (debug.rdna4_fan's handler)
	int fanCommand(const char *cmd);             // debug.rdna4_fan: reset | curve T:P,T:P,T:P,T:P,T:P | zero 0|1 | stop C | target C |
	                                             // minpwm P | acoustic TARGET LIMIT; 0 or an errno
	void fanDescribe(char *out, size_t size);    // what is applied, for reading debug.rdna4_fan
	void pmSurveyNow() { gfxPmSurvey("on request (debug.rdna4_pmsurvey)", false); }   // GC power state into the log
	bool gfxMinNow(uint32_t mhz);   // a GFXCLK soft minimum (debug.rdna4_gfxmin), 0 automatic
	void gfxOffDescribe(char *out, size_t size);   // debug.rdna4_gfxoff
	void fanLimits(char *out, size_t size);      // the board's limits, for reading debug.rdna4_fan_limits
	// SMU Workload Profile switching (SetWorkloadMask) and client-active GFXOFF hold (debug.rdna4_workload, debug.rdna4_gfxoff_ms)
	ClientWork clientWork;
	uint32_t gfxOffClientHoldMs { 2000 };
	uint32_t gfxOffGfxHoldMs { 250 };
	uint32_t smuWorkloadMode { 0 };    // 0 = auto (DEFAULT when idle, DEFAULT|COMPUTE after compute), 1..0x7f = explicit SetWorkloadMask
	uint32_t smuWorkloadApplied { 0 }; // reset to 0 in runStages / powerDidWake
	void noteClientWork(bool compute);
	bool smuWorkloadSet(uint32_t mask, const char *why);
	// debug.rdna4_gputimeline (compute.cpp, docs/gpu-parallel-plan.md): the timeline of the gfx submissions and of rtLock's long waits
	// and holds. timelineSet allocates the records the first time; timelineRead hands out the complete ones since the last read.
	int timelineSet(bool on);
	size_t timelineRead(GpuTimeline::Record *out, size_t max, uint64_t &dropped);
	// (runtime.cpp's Locked, with rtLock held) `paused`: how long the scope let the lock go in pauseUnlocked (a fence wait's sleeps)
	void timelineLock(int line, uint64_t asked, uint64_t got, uint64_t released, uint64_t paused);
	uint64_t rtLockPaused { 0 };   // (Locked, pauseUnlocked) the current rtLock scope's pauses, mach_absolute_time units
	void registerTimelineSysctl();
	// debug.rdna4_gfxq1 (gfxring.cpp): 1 map and test queue 1 (low priority, quantum on) and keep it, 2 the same and unmap after, 3 like 1 writing
	// MAPPED too, 4 like 1 at high priority, 5 high priority without the quantum, 6 low priority without it, 7 high with the shortest quantum;
	// 0 unmap. While it is up every
	// client but WindowServer and the kext submits its gfx IBs to it.
	int gfxQueue1Test(int mode);
	int gfxQ0DepthSet(int depth);   // debug.rdna4_gfxq0depth
	// debug.rdna4_mes (docs/mes-plan.md M1): 1 starts the MES pipes the PSP loaded at boot (and nothing else), 0 halts them again
	int mesStart(int mode);
	bool mesUp { false };           // MES started
	bool mesGfxOff { true };        // debug.rdna4_mesgfxoff=0: GFXOFF held off while MES runs
	uint32_t mesGfxOffLogs { 0 };   // MES state logs around GFXOFF so far (the first few only)
	void mesGfxOffLog(const char *when);
	void mesGfxOffSet(bool on);
	void hqdWptrToPoll();
	// (mes.cpp, rtLock held) M2: MES's KIQ queue and its SET_HW_RESOURCES; M3: the scheduler pipe's queue, mapped through the KIQ, with its
	// SET_HW_RESOURCES and a status query; halting MES (its queues down, RLC_CP_SCHEDULERS back)
	bool mesKiqStartLocked();
	bool mesSchedStartLocked();
	void mesMqdWrite(uint32_t pipe);
	bool mesHwResourcesLocked(uint32_t pipe);
	bool mesApiLocked(uint32_t pipe, void *frame, size_t bytes, size_t statusAt, const char *what);
	void mesHaltLocked(const char *why);
	void mesCntlHaltLocked();
	bool mesReloadLocked();
	bool mesRan { false };          // MES was started this boot (a later start loads its firmware again first)
	bool     mesKiqUp { false };
	bool     mesSchedUp { false };
	uint64_t mesWptr[2] {};         // per MES pipe, dwords, never wraps
	uint32_t mesVersion[2] {};      // per MES pipe: CP_MES_GP3_LO once its queue is up
	// M4 (debug.rdna4_mes=4): a gfx queue added through MES for a kext-owned test client (its own page table, process `owner`), on a
	// VMID the pool pins for MES (mesVmidMask) until MES is halted
	bool mesUserQueueTestLocked(const void *owner);
	uint32_t mesVmidMask { 0 };
	// M4b (debug.rdna4_mes=5/6): clients' gfx IBs on MES gfx queues of their own; 1 = every client but WindowServer and the kext, 2 = and
	// WindowServer too
	uint8_t     mesClients { 0 };
	uint32_t    mesUnmappedDoorbellBefore { 0 };
	bool        mesUnmappedDoorbellTaken { false };
	uint8_t     n48nMes { 0 };         // debug.rdna4_n48nmes: Vulkan sessions' gfx work on MES queues of their own (1; 2 with a register shadow)
	uint8_t     n48nDepth { 0 };       // debug.rdna4_n48ndepth: a Vulkan client's submissions on ring 0 at once (0: not kept)
	uint8_t     mesShadow { 0 };       // debug.rdna4_messhadow: the clients' MES gfx queues get a register shadow
	uint8_t     mesQuantum { 10 };     // debug.rdna4_mesquantum: CP_GFX_HQD_QUANTUM DURATION of clients' MES gfx queues (0: off)
	uint8_t     mesDepth { 0 };        // debug.rdna4_mesdepth (M4c, runtime.cpp mesHolding)
	int         mesDepthSet(uint8_t depth);
	bool        mesQueueResetMmioLocked(uint32_t db);
	void        mesBootArm();
	static void mesBootTick(thread_call_param_t self, thread_call_param_t);
	thread_call_t mesBootCall { nullptr };
	uint8_t     mesAppPriority { 1 };   // debug.rdna4_mesprio: MES priority level of the queues of clients other than WindowServer
	void mesTlbFlushLocked();
	static uint32_t vmContextCntl();
	uint32_t mesSchedulersBefore { 0 };   // RLC_CP_SCHEDULERS before MES's KIQ took it
	bool     mesSchedulersTaken { false };
	uint32_t gfxQ0DepthNow() const { return gfxQ0Depth; }
	bool gfxQueue1Up() const { return gfxQ1Up; }
	// rdna4-presentasync=1 (docs/gpu-parallel-plan.md): a present's copy on SDMA1, not in the gfx ring. It waits on the engine for `owner`'s gfx
	// fence `after` (the frame's draws done and written back), copies `bytes` from VRAM at `srcMc` to `dstMc`, and fences `seq`.
	IOReturn rtPresentCopy(const void *owner, uint32_t after, uint64_t srcMc, uint64_t dstMc, uint64_t bytes, uint32_t &seq);
	bool rtPresentCopyDone(uint32_t seq) const;
	bool presentCopyReady() const { return sdma1Up; }
	IOLock *runtimeLock() const { return rtLock; }
	bool timelineOn { false };
	static constexpr uint32_t kTimelineRecords = 32768;   // 2.25 MiB, about 20 s of a busy desktop
private:
	bool uploadOverdrive();                      // odCur with odMask to the SMU (TransferTableDram2Smu)
	bool readOverdrive();                        // (logOverdrive) the tables read and logged
	void registerFanSysctl();

	// Stage 4: the GC hub, then SDMA0 queue 0 and a VRAM fill. Pool layout
	// past the PSP's first 4 MiB (offsets within the pool).
	static constexpr uint32_t kPtOffset       = 4u << 20;             // VMID0 page table (unused range)
	static constexpr uint32_t kScratchOffset  = kPtOffset + 0x1000;   // system-aperture default page
	static constexpr uint32_t kSdmaRingOffset = 8u << 20;             // 4 KiB ring
	static constexpr uint32_t kSdmaRingSize   = 0x1000;
	static constexpr uint32_t kSdmaRptrOffset = kSdmaRingOffset + 0x1000;   // rptr writeback
	static constexpr uint32_t kSdmaWptrOffset = kSdmaRptrOffset + 0x40;     // wptr poll copy
	static constexpr uint32_t kSdmaTestOffset = kSdmaRingOffset + 0x2000;   // WRITE target
	// rdna4-presentasync=1: SDMA1 queue 0 for the presents' copies alone (docs/gpu-parallel-plan.md), its own ring, pointers and fence
	static constexpr uint32_t kSdma1RingOffset  = kSdmaRingOffset + 0x10000;   // 16 KiB ring
	static constexpr uint32_t kSdma1RingSize    = 0x4000;
	static constexpr uint32_t kSdma1RptrOffset  = kSdma1RingOffset + 0x4000;  // rptr writeback
	static constexpr uint32_t kSdma1WptrOffset  = kSdma1RptrOffset + 0x40;    // wptr poll copy
	static constexpr uint32_t kSdma1TestOffset  = kSdma1RptrOffset + 0x80;    // WRITE target
	static constexpr uint32_t kSdma1FenceOffset = kSdma1RptrOffset + 0xc0;    // FENCE target: the last present copy done
	// debug.rdna4_mes=2/3 (docs/mes-plan.md M2, M3): each MES pipe's queue in free pool space at 9 MiB (the KIQ, pipe 1, at kMesOffset, the
	// scheduler, pipe 0, 64 KiB on): its ring, MQD, EOP buffer and pointers, what SET_HW_RESOURCES points MES at; one completion fence for
	// the API frames (one frame at a time)
	static constexpr uint32_t kMesOffset       = 9u << 20;
	static constexpr uint32_t kMesApiFence     = kMesOffset + 0x6080;     // 64 bits: low 1 = done, else the high half says why
	static constexpr uint32_t kMesRingSize     = 0x4000;
	// within a pipe's area
	static constexpr uint32_t kMesRing         = 0;                        // 16 KiB
	static constexpr uint32_t kMesMqd          = 0x4000;                   // v12_compute_mqd
	static constexpr uint32_t kMesEop          = 0x5000;                   // MES_EOP_SIZE 2048
	static constexpr uint32_t kMesRptr         = 0x6000;
	static constexpr uint32_t kMesWptr         = 0x6040;
	static constexpr uint32_t kMesQueryFence   = 0x60c0;
	static constexpr uint32_t kMesSchCtx       = 0x7000;                   // 4 KiB
	static constexpr uint32_t kMesResource1    = 0x8000;                   // 8 KiB
	static constexpr uint32_t kMesPipeBytes    = 0xa000;
	static constexpr uint32_t mesArea(uint32_t pipe) { return kMesOffset + (pipe ? 0 : 0x10000); }
	// MES gfx queues (mes.cpp): eight slots past both pipes' areas, up to 10 MiB. Each: what the queue's process sees (ring, read and write
	// pointers, firmware work area, a fence page, register shadow: mapped into that client's VA with the timeline's stamps after them) and
	// what only MES and the CP see (MQD, process and gang context). Slot 0 is also M4a's test queue (debug.rdna4_mes=4).
	static constexpr uint32_t kMesUq           = kMesOffset + 0x20000;
	static constexpr uint32_t kMesUqSlots      = 8;
	static constexpr uint32_t kMesUqStride     = 0x1c000;
	static constexpr uint32_t kMesUqRingSize   = 0x4000;                   // 128 submissions of at most 29 dwords
	static constexpr uint32_t kMesUqRing       = 0;
	static constexpr uint32_t kMesUqRptr       = 0x4000;                   // write pointer at + 0x40
	static constexpr uint32_t kMesUqCsa        = 0x5000;                   // MQD_FWWORKAREA_SIZE 484
	static constexpr uint32_t kMesUqFence      = 0x6000;
	static constexpr uint32_t kMesUqShadow     = 0x7000;                   // MQD_SHADOW_BASE_SIZE 73728
	static constexpr uint32_t kMesUqMqd        = 0x19000;                  // v12_gfx_mqd; the VA's timeline stamps here instead (8 KiB)
	static constexpr uint32_t kMesUqProcCtx    = 0x1a000;
	static constexpr uint32_t kMesUqGangCtx    = 0x1b000;
	static constexpr uint32_t kMesUqVaBytes    = kMesUqMqd + 0x2000;
	static constexpr uint32_t mesUqArea(uint32_t slot) { return kMesUq + slot * kMesUqStride; }
	static_assert(kMesUq + kMesUqSlots * kMesUqStride <= (10u << 20), "the MES queue slots stay below the video engine's pool area");
	const void *mesSlotOwner[kMesUqSlots] {};   // M4b: whose queue each slot holds
	Pm4::Queue  mesRing[kMesUqSlots];
	static constexpr uint32_t kSdmaFenceOffset = kSdmaTestOffset + 0x40;    // FENCE target
	static constexpr uint32_t kFillOffset     = 16u << 20;            // CONST_FILL target
	static constexpr uint32_t kFillBytes      = 1u << 20;
	static constexpr uint32_t kVcnOffset      = 10u << 20;            // video engine (stageVcn), kVcnBytes
	static constexpr uint32_t kVcnRing        = 0x1000, kVcnFence = 0x2000, kVcnIb = 0x3000, kVcnDecMsg = 0x4000;
	static constexpr uint32_t kVcnStack       = 0x10000, kVcnContext = 0x30000, kVcnSession = 0xb0000, kVcnPt = 0xd1000, kVcnBytes = 0xd5000;
	// JPEG (stageJpeg): ring (4 KiB), the kext's fence, the copy of the command buffer on the ring (one job at a time, jpegIdle).
	static constexpr uint32_t kJpegOffset     = kVcnOffset + 0xd8000, kJpegRing = 0, kJpegFence = 0x1000, kJpegIb = 0x2000;
	static constexpr uint32_t kJpegIbMaxDw    = 256, kJpegBytes = kJpegIb + kJpegIbMaxDw * 4;
	static constexpr uint32_t kVcnTestVmid    = 1;   // the MM hub context vcnVmTest sets up (no MM hub context was in use)
	static constexpr uint32_t kDmubOffset     = 18u << 20;            // display firmware windows (DmubLoad::kBlockBytes)
	uint64_t poolMc(uint32_t off) const { return pool.mcAddress + off; }
	volatile uint32_t *poolDw(uint32_t off) const {
		return reinterpret_cast<volatile uint32_t *>(poolCpu + off);
	}
	bool gcHubInit();
	bool gcHubFlush();
	void cpConfigRs64();                // gfx_v12_0_config_gfx_rs64 (PSP loading)
	void logGcFault(const char *tag);   // GCVM_L2 protection fault status/address
	// GCVM_L2_PROTECTION_FAULT_ADDR_LO32/HI32 hold the logical page
	// (LOGICAL_PAGE_ADDR_LO32, HI4 in gc_12_0_0_sh_mask.h): the VA is page << 12.
	uint64_t gcFaultVa() const {
		return (rdGc(GfxReg::GcL2FaultAddrLo) |
		        (static_cast<uint64_t>(rdGc(GfxReg::GcL2FaultAddrHi) & 0xf) << 32)) << 12;
	}
	// gmc_v12_0_process_interrupt: WREG32_P(vm_l2_pro_fault_cntl, 1, ~1), i.e.
	// GCVM_L2_PROTECTION_FAULT_CNTL.CLEAR_PROTECTION_FAULT_STATUS_ADDR (bit 0)
	// clears the latched status and address.
	void gcFaultClear() {
		wr(IpDiscovery::HwGc, GfxReg::GcL2FaultCntl, rdGc(GfxReg::GcL2FaultCntl) | 1);
	}
	bool sdmaStartMcus();               // sdma_v7_0_enable: unhalt before queue setup
	bool sdmaQueueInit();
	uint64_t sdmaStartPtr { 0 };             // P7: the SDMA ring's 64-bit pointers after a wake without power loss (0 at boot and after a real power loss)
	void sdmaKick(uint64_t wptrBytes);
	Sdma::Ring sdma1Ring;               // rdna4-presentasync=1: SDMA1 queue 0, the presents' copies (rtPresentCopy)
	bool       sdma1Up { false };
	uint32_t   sdma1Seq { 0 };          // the last present copy queued
	void sdma1QueueInit(uint64_t startPtr);   // the queue, as sdmaQueueInit's for SDMA0 without its doorbell
	bool sdma1Start();                  // (stageSdma) the queue up and a test write landed
	void sdma1Kick(uint64_t wptrBytes);
	bool sdmaDoorbell { false };        // kick SDMA0 through its doorbell (amdgpu's way)
	Sdma::Ring sdmaRing;                // SDMA0 queue 0: stage 4, then the runtime's DMA
	uint32_t   sdmaFence { 0 };         // last FENCE value written by SDMA
	bool doorbellMapBar();
	bool stageSdma();

	// Stage 5: one MEC compute queue (ME1 pipe 0 queue 0) programmed
	// directly, fed through its doorbell, running PM4.
	static constexpr uint32_t kMqdOffset      = 12u << 20;            // 4 KiB MQD (kept zero)
	static constexpr uint32_t kEopOffset      = kMqdOffset + 0x1000;  // 2 KiB EOP buffer
	static constexpr uint32_t kPqOffset       = kMqdOffset + 0x2000;  // 4 KiB PM4 queue
	static constexpr uint32_t kPqSize         = 0x1000;
	static constexpr uint32_t kPqRptrOffset   = kMqdOffset + 0x3000;  // rptr report
	static constexpr uint32_t kPqWptrOffset   = kPqRptrOffset + 0x40; // wptr poll copy
	static constexpr uint32_t kPm4TestOffset  = kPqRptrOffset + 0x80; // WRITE_DATA target
	static constexpr uint32_t kPm4FenceOffset = kPqRptrOffset + 0xc0; // RELEASE_MEM target
	IOMemoryMap        *doorbellMap { nullptr };
	volatile uint64_t  *doorbells { nullptr };
	void grbmSelect(uint32_t me, uint32_t pipe, uint32_t queue, uint32_t vmid);
	bool mecStart();
	bool doorbellInit();
	bool hqdInit(bool asKiq);
	bool hqdInitFor(bool asKiq, uint32_t pipe, uint32_t queue, uint32_t vmid,
	                uint64_t mqd, uint64_t eop, uint64_t pq, uint64_t rptr,
	                uint64_t wpoll, uint32_t doorbell);
	void pm4Kick(uint64_t wptrDwords);
	void pm4Kick(Pm4::Queue &queue, uint32_t doorbell, uint64_t wptrDwords);
	bool stageCompute();

	// Stage 6: run a real kernel (src/shaders/probe.s) on the compute units.
	static constexpr uint32_t kShaderOffset   = 14u << 20;            // code, 256-byte aligned
	static constexpr uint32_t kDispatchBuffer = 20u << 20;            // results
	static constexpr uint32_t kDispatchGroups = 4, kGroupSize = 64;
	Pm4::Queue  pm4Queue;                   // set up by stage 5, fed again by stage 6
	uint32_t    pm4Fence { 0 };             // last RELEASE_MEM sequence number
	uint32_t    hqdMode { 1 };              // 1 = plain MMIO HQD, 2 = KIQ fallback
	uint32_t shAbs(const GfxReg::Reg &r) const;   // absolute dword address of a GC register
	// One DISPATCH_DIRECT on the stage-5 queue, fenced; false if the fence
	// never came within timeoutUs (the engine state is logged under `tag`).
	struct Launch {
		uint64_t        code;               // MC address, 256-byte aligned
		uint32_t        rsrc1, rsrc2, rsrc3;
		const uint32_t *user;               // COMPUTE_USER_DATA_0..
		uint32_t        userCount;
		uint32_t        groups[3];          // work-groups per dimension
		uint32_t        groupSize[3];       // work-items per group
		bool            wave32;
		uint32_t        timeoutUs;
		uint32_t        ldsBytes;           // per work-group (RSRC2.LDS_SIZE)
		uint64_t        scratchVa;          // the kernel's scratch (COMPUTE_DISPATCH_SCRATCH_BASE), 0 for none
		uint32_t        tmpring;            // COMPUTE_TMPRING_SIZE for it
		bool            useInterrupt;       // runtime only; the fence remains authoritative
		bool            preserveFence;      // another client IB may still be outstanding
		Pm4::Queue     *queue;
		uint32_t        vmid, pipe, queueId, fenceValue, doorbell;
		uint64_t        fenceAddress;
		volatile uint32_t *fenceCpu;
		volatile uint32_t *queueCpu;
		uint64_t        queueAddress;
		uint64_t        recoveryMqd, recoveryEop, recoveryRptr, recoveryWpoll;
		uint64_t        recoveryProofAddress;
		volatile uint32_t *recoveryProofCpu;
		// W13 S7-lite (rdna4-vmshared=1): the packets go into the client's IB page (ibCpu, at VA ibVa in the client's VM) and the
		// shared VMID-0 queue `queue` runs INDIRECT_BUFFER(ibVmid) + a ring-level RELEASE_MEM to fenceAddress (an MC address).
		volatile uint32_t *ibCpu;
		uint64_t        ibVa;
		uint32_t        ibVmid;
		uint64_t        queueFenceAddr;       // rdna4-vmshared=2: a second ring-level fence on the shared queue's own word (the pool's idleness test)
		uint32_t        queueFenceSeq;
		// A client's dispatch (rtDispatch): afterKick runs once the job is in the queue, still under rtLock; then rtLock is let go between
		// the fence polls, and waitValid (under rtLock again) says whether the client is still there. Null: rtLock held for the wait.
		void          (*afterKick)(RDNA4Compute *, void *);
		bool          (*waitValid)(RDNA4Compute *, void *);
		void           *waitCtx;
	};
	// VRAM a client freed while another client still maps it (rtMapClientVram: WindowServer reading an app's drawable): kept, its slot
	// owned by kOrphan, until the last such mapping is freed (reapOrphansLocked). rtLock held.
	static const char kOrphanOwner;
	bool vramMappedByOthersLocked(uint64_t mc, uint64_t bytes, const void *except) const;
	void reapOrphansLocked();
	bool launch(const Launch &l, const char *tag, uint64_t &ns);
	void logComputeQueueState(const char *tag, uint32_t pipe = 0, uint32_t queue = 0,
	                         uint32_t vmid = 0);
	bool queueWriteTest(const char *tag, const Launch *l = nullptr);
	bool recoverComputeQueue(const char *tag, const Launch *l = nullptr);
	// What launch() can give a code-object kernel: the kernarg pointer and
	// up to 64 KiB of LDS — no dispatch/queue pointers or scratch yet.
	static bool kernelFits(const CodeObj::Kernel &k, const char **why);
	bool stageDispatch();

	// Stage 7: a clang-built kernel (src/shaders/vadd.cl) from its code object.
	static constexpr uint32_t kCodeObjCode    = kShaderOffset + 0x10000;   // up to 64 KiB
	static constexpr uint32_t kCodeObjCodeMax = 0x10000 - 0x100;          // + prefetch pad
	static constexpr uint32_t kKernargOffset  = kShaderOffset + 0x20000;   // up to 4 KiB
	static constexpr uint32_t kKernargMax     = 0x1000;
	static constexpr uint32_t kSpinPolls      = 2000;     // a fence polled every 10 us for 20 ms before the waits sleep
	static constexpr uint32_t kVaddA          = 24u << 20;            // a, b, c: 64 KiB apart
	static constexpr uint32_t kVaddB          = kVaddA + 0x10000;
	static constexpr uint32_t kVaddC          = kVaddA + 0x20000;
	static constexpr uint32_t kVaddItems      = 4096;                 // 64 groups of 64
	bool stageKernel();

	// W3, the gfx ring (gfxring.cpp): after the compute stages when the
	// boot-arg rdna4-gfx is 2 (1 is an alias); the write pointer goes through the
	// ring's doorbell. Pool layout past the DMA scratch, below the heap.
	static constexpr uint32_t kGfxOffset      = 30u << 20;
	static constexpr uint32_t kGfxRingOffset  = kGfxOffset;              // 16 KiB ring
	static constexpr uint32_t kGfxRingSize    = 0x4000;
	static constexpr uint32_t kGfxRptrOffset  = kGfxOffset + 0x4000;     // rptr writeback
	static constexpr uint32_t kGfxWptrOffset  = kGfxRptrOffset + 0x40;   // wptr poll copy
	static constexpr uint32_t kGfxFenceOffset = kGfxRptrOffset + 0x80;   // RELEASE_MEM target
	static constexpr uint32_t kGfxTestOffset  = kGfxRptrOffset + 0xc0;   // WRITE_DATA targets
	static constexpr uint32_t kGfxCsbOffset   = kGfxOffset + 0x5000;     // clear-state buffer
	static constexpr uint32_t kGfxTimelineOffset = kGfxOffset + 0x8000;  // GpuTimeline::kSlots stamp pairs (8 KiB): free pool space between the CSB and the IBs
	// debug.rdna4_gfxq1: gfx queue 1 of pipe 0 (docs/gpu-parallel-plan.md), in the rest of that free space: its MQD, pointers, test words, ring
	static constexpr uint32_t kGfxQ1MqdOffset   = kGfxOffset + 0xA000;   // 4 KiB (v12_gfx_mqd: 512 dwords)
	static constexpr uint32_t kGfxQ1RptrOffset  = kGfxOffset + 0xB000;
	static constexpr uint32_t kGfxQ1WptrOffset  = kGfxQ1RptrOffset + 0x40;
	static constexpr uint32_t kGfxQ1TestOffset  = kGfxQ1RptrOffset + 0x80;
	static constexpr uint32_t kGfxQ1FenceOffset = kGfxQ1RptrOffset + 0xc0;
	static constexpr uint32_t kGfxQ1RingOffset  = kGfxOffset + 0xC000;   // 16 KiB, up to the IBs at + 0x10000
	static constexpr uint32_t kGfxQ1RingSize    = 0x4000;
	static constexpr uint32_t kGfxQ1PoolFenceOffset = kGfxQ1RptrOffset + 0x100;   // queue 1's ring-level fence: the VMID pool's domain 3
	static constexpr uint32_t kGfxCsbMax      = 0x1000;
	static constexpr uint32_t kGfxIbOffset    = kGfxOffset + 0x10000;    // indirect buffers
	// G3, the first draw (stageGfxDraw, after the runtime: its GE rings come
	// from the device heap): the NGG VS and the PS, 1 KiB apart (256-byte
	// aligned, prefetch-padded), the 256x256 RGBA8 target and the draw's
	// own fence.
	static constexpr uint32_t kGfxVsOffset    = kGfxOffset + 0x20000;
	static constexpr uint32_t kGfxPsOffset    = kGfxOffset + 0x20400;
	static constexpr uint32_t kGfxTargetOffset = kGfxOffset + 0x40000;   // 256 KiB
	// G4 (rdna4-gfxcol=1, docs/g4-colour.md): its own code slots (256-byte aligned, 0x400 each like the G3 ones) so that nothing G3 or
	// the ladder still needs is overwritten; it shares the target, the draw fence, the ring and the GE rings with G3.
	static constexpr uint32_t kGfxColVsOffset = kGfxOffset + 0x28000;
	static constexpr uint32_t kGfxColPsOffset = kGfxOffset + 0x28400;
	static constexpr uint32_t kGfxDrawFenceOffset = kGfxTestOffset + 0x20;
	static constexpr uint32_t kGfxMarkerOffset = kGfxTestOffset + 0x40;   // the PS-store diagnostic marker
	static constexpr uint32_t kGfxProbeOffset  = kGfxRptrOffset + 0x200;  // CP-view readback, state before the draw (32 dwords); +0x100 is the PS marker (W33: they overlapped)
	static constexpr uint32_t kGfxProbePost    = kGfxRptrOffset + 0x280;  // ... and after it
	// W37: pipeline statistics before/after the draw (SAMPLE_PIPELINESTAT: 14 x u64 = 0x70 bytes, 8-byte aligned), the
	// NGG/VS marker variant's three dwords, and a private zeroed page to map at VMID0 VA 0 (rootcause-draw.md #2).
	static constexpr uint32_t kGfxPstatPre     = kGfxRptrOffset + 0x300;
	static constexpr uint32_t kGfxPstatPost    = kGfxRptrOffset + 0x400;
	static constexpr uint32_t kGfxNggMarkOffset = kGfxRptrOffset + 0x500;
	static constexpr uint32_t kGfxVa0Offset    = kGfxOffset + 0x80000;    // 4 KiB, page aligned
	static constexpr uint32_t kGfxClipOffset   = kGfxRptrOffset + 0x600;  // W45: clip-state readback, 64 dwords
	static constexpr uint32_t kGfxVgprOffset   = kGfxRptrOffset + 0x800;  // W45: per-lane VGPR arrays of variant 512, 4 x 0x80 bytes
	uint64_t   gfxRings { 0 };               // device-heap offset of the GE rings (0 = none)
	bool stageGfxDraw();
	// W37 (rootcause-draw.md #1-#4).
	void gfxSrmEnable();                     // RLC_SRM_CNTL |= AUTO_INCR_ADDR | SRM_ENABLE after the CSB init, as amdgpu
	static bool requestedGfxSane();          // rdna4-gfxsane=0 leaves the explicit clip state block out
	void gfxEmitSaneClip();                  // W45: the clip/cull/viewport/scissor registers the stream leaves undefined, neutral, before the draw
	void gfxEmitClipProbe(uint32_t poolOff); // W45: COPY_DATA of the clip state after the draw
	void gfxClipReport(const char *label, uint32_t poolOff, volatile uint32_t *ib);
	uint64_t gfxPstatLast[8] {};             // the last pipeline-statistics deltas (PS, C_PRIM, C_INV, VS, GS_INV, GS_PRIM, IA_PRIM, IA_VERT)
	struct GfxDrawResult;
	void gfxVerdictAdd(const char *fmt, ...) __printflike(2, 3);   // W46: append to the registry property Compute,GFXVerdict
	void gfxVerdictDraw(const char *label, uint32_t variant, const GfxDrawResult &r);
	static bool requestedGfxPark();          // probe boots: park PFP/ME after the draws unless rdna4-gfxpark=0
	void gfxPark();
	char gfxVerdict[3072] {};
	uint32_t gfxVerdictLen { 0 };
	bool gfxVerdictFull { false };
	uint32_t gfxClipEq { 0 }, gfxClipCmp { 0 }, gfxClipSw { 0 };   // the last clip-state readback summary
	uint32_t gfxNggVid { 0 }, gfxNggPos { 0 }, gfxNggV0 { 0 };    // the last NGG VGPR variant verdict
	void gfxLinuxDiff(const char *tag);      // W42: the VM/queue/RLC/CP registers next to what Linux 7.2.2 reads on this card
	void gfxClearStatePre();                 // W39: clear-state registers before the first CSB replay (CP view + MMIO)
	void gfxEmitCsbReplay();                 // the clear-state extents as SET_CONTEXT_REG on the ring before the draw
	void gfxContextDump(const char *tag);    // MMIO read of the clear-state registers and their neighbours
	void gfxQueueEvidence(const char *tag);  // MQD / HQD / RS64 local-base registers the kext never programs
	void gfxMapVa0();                        // VMID0 VA 0 -> a private zeroed page (own opt-in rdna4-gfxva0=1), flushes the GC TLB
	void gfxDumpVa0(const char *tag);        // what the CP wrote at VA 0
	void gfxPstatReport(const char *label);  // deltas of the two SAMPLE_PIPELINESTAT buffers
	static bool requestedGfxVa0();           // rdna4-gfxva0=1: map VMID0 VA 0 (own opt-in since W41, not part of rdna4-gfxprobe)
	static bool requestedGfxSrm();           // rdna4-gfxsrm=0 turns SRM off (A/B control)
	static bool requestedGfxCsbReplay();     // rdna4-gfxcsb=0 turns the replay off (A/B control)
	struct GfxDrawResult {
		bool ok, ringDone;
		uint32_t drawFence, covered, other, firstNonZero, marker;
		uint32_t cInv, cPrim, ps;              // W45: pipeline statistics deltas of this draw (probe boots)
		uint32_t nggMarker, nggS2, nggS3;      // W37: the NGG marker variant (bit 32)
		uint32_t minX, maxX, minY, maxY, row64[2], row190[2];
		uint64_t ns;
		bool probeSeen;                         // rdna4-gfxprobe: the CP-side readback ran for this draw
		uint32_t probeEqual, probeCounted;      // 'probe mid': registers equal to the stream / registers compared
	};
	bool gfxDrawRun(const char *label, uint32_t variant, const uint64_t *va, GfxDrawResult &r);
	// G4: the colour triangle (vertex 0 red, 1 green, 2 blue through the attribute ring), after a passing G3 baseline, rdna4-gfxcol=1.
	struct GfxColResult {
		bool ok, ringDone;
		uint32_t drawFence, covered, badAlpha, notDominant, maxChannelErr256, maxSumErr;   // the check of userspace/rdna4-run/gfx12tricol.h
		uint32_t minX, maxX, minY, maxY, near0, near1, near2, centroid;
		uint32_t cInv, cPrim, ps;              // pipeline statistics deltas (probe boots)
		uint64_t ns;
	};
	static uint32_t requestedGfxCol();       // rdna4-gfxcol=1 (default off): draw G4 after a passing G3 baseline
	bool gfxColDrawRun(const char *label, const uint64_t *va, GfxColResult &r);
	void gfxVerdictCol(const GfxColResult &r);
	void gfxCountTarget(GfxDrawResult &r);
	void gfxEvidence(const char *tag, bool state);
	void gfxGoldenInit();
	static uint32_t requestedGfxDiag();
	static uint32_t requestedGfxProbe();     // rdna4-gfxprobe=1: read the CP's own view of the state (COPY_DATA)
	void gfxEmitProbe(uint32_t poolOff);
	void gfxProbeReport(const char *label, uint32_t poolOff, volatile uint32_t *ib, uint32_t *equal = nullptr,
	                    uint32_t *counted = nullptr);
	void gfxPacketProbe();                   // W33 S1: NOP / WRITE_DATA / RELEASE_MEM / ACQUIRE_MEM alone, a fault mark after each
	bool gfxSentinelCheck();   // false only when its submission did not finish                 // W33 S2: does a CP-side read observe a context write made just before it?
	void gfxFaultMark(const char *tag);      // GC hub fault status: log and clear, to pin the step that faults
	void gfxRs64Evidence(const char *tag);   // PFP/ME/MEC data-cache and instruction-cache base registers
	Pm4::Queue gfxRing;
	uint32_t   gfxFence { 0 };               // last RELEASE_MEM sequence number
	uint32_t   gfxMode { 0 };                // 0 off, 2 doorbell (the only mode)
	static uint32_t requestedGfx();
	// W19: rdna4-gfxpm, the GFX power-management experiment.
	static constexpr uint32_t kPmWorkload = 1, kPmSoftAuto = 2, kPmCapProbe = 4, kPmSampleOnly = 8,
	                               kPmSurvey = 16;      // W24: engine busy/CG survey at each bring-up stage
	static constexpr uint32_t kGfxCapMinMHz = 200, kGfxCapMaxMHz = 5000;
	static constexpr uint32_t kPmSoftMaxAuto = 0xffff;         // (PPCLK_GFXCLK << 16) | 0xffff
	static constexpr uint32_t kPmNoMin = 0xffffffffu;          // leave SoftMin alone
	static constexpr uint32_t kPmProbeMHz = 1000;
	static uint32_t requestedGfxPm();
	static bool requestedGfxCap(uint32_t &mhz);      // rdna4-gfxcap: false when absent
	void gfxPmSurvey(const char *tag, bool trailed = true);
	void gfxCapApply(uint32_t mhz);
	// W27: rdna4-gfxoff (GFXOFF allowed at the very end of bring-up, guarded on every
	// GC access) and rdna4-gfxcg (clock gating), see the comments in compute.cpp.
	// kGcHold: GFXOFF could not be lifted (the SMU did not answer). Every GC access is
	// dropped for the rest of the boot: rd() reads kBad, wr() and doorbells do nothing.
	static constexpr SInt32 kGcOn = 0, kGcAllowing = 1, kGcOff = 2, kGcHold = 3;
	struct GcAccess {
		const RDNA4Compute &c;
		bool ok { true };            // false: the access must be dropped
		bool counted { false };
		explicit GcAccess(const RDNA4Compute &comp, uint32_t what);   // what: (seg << 16) | dword, or 0xdb000000 | doorbell dword
		~GcAccess();
	};
	mutable volatile SInt32 gcState { 0 };      // kGcOn until the end-of-bring-up Allow
	mutable volatile SInt32 gcBusy { 0 };       // GC accessors inside an access
	mutable thread_t gcOwner { nullptr };       // the thread that is restoring GC state after a GFXOFF wake
	mutable volatile uint64_t gcLastUse { 0 };  // mach_absolute_time of the last GC access's end (the re-arm timer's idle measure)
	// Re-armed GFXOFF (rdna4-gfxoff=1, 2026-11-25): allowed again after 100 ms without a GC access, the gfx ring and every
	// compute queue rebuilt after each wake (gfxOffTick, gfxOffAllow, gfxOffAfterWake)
	thread_call_t gfxOffTimer { nullptr };
	bool gfxOffRearm { false };
	bool gfxOffFlagOn { false };                // the persistent flag is set (written once a boot)
	bool trailQuiet { false };                  // trail() writes nothing (the GFXOFF wake's ring rebuild)
	mutable volatile uint32_t gfxOffWakes { 0 };   // wakes this boot (routine log lines only for the first ones)
	uint32_t gfxOffAllows { 0 }, gfxOffRefusals { 0 };
	uint32_t gfxOffLate { 0 };   // AllowGfxOff messages the SMU did not answer in time; kGfxOffLateMax end the re-arming
	mutable uint32_t gfxOffBy[7] {};             // wakes by: compute job, gfx job, copy, Vulkan, doorbell, register access, other
	mutable uint32_t gfxOffLastReg { 0 };        // the last register access that woke GFX (seg << 16 | dword)
	const char *gfxOffLastWhy { "" };
	mutable uint64_t gfxOffSince { 0 }, gfxOffNs { 0 };   // when the last Allow went out; the time GFXOFF was allowed in all
	mutable uint64_t gfxOffLastWake { 0 }, gfxOffLastAllow { 0 };   // mach times of the last wake and Allow (wedge snapshots)
	mutable uint32_t gfxOffPendingRestores { 0 };                    // queues restored with jobs unread or unfinished
	static void gfxOffTick(thread_call_param_t self, thread_call_param_t);
	void gfxOffArm();
	bool gfxOffIdle(const char **why);
	bool gfxRingRestoreAfterWake();             // gfxring.cpp: goldens, CSB, SRM, ring 0, a ring test
	bool bootQueueLive { false };               // stage 5's plain HQD is up ...
	uint32_t bringupGen { 0 };                  // ... in THIS bring-up: bumped at every runStages start
	uint32_t bootQueueGen { 0 };
	static constexpr uint32_t kGcSnapMax = 16;
	uint32_t gcSnapVal[kGcSnapMax] {};          // GC registers we program by MMIO, read just before AllowGfxOff
	bool gcSnapValid { false };
	// Every active compute queue's HQD registers, and each VMID's SH_MEM state, read just before AllowGfxOff
	// and written back after the wake (gfxOffSnapshotQueues, gfxOffRestoreQueues): GFXOFF's power-down loses
	// MMIO-programmed queues (no MQD-based mapping, no MES here).
	static constexpr uint32_t kHqdSnapRegs = 21;
	struct HqdSnap { bool active; uint32_t v[kHqdSnapRegs]; };
	HqdSnap hqdSnap[2][4] {};
	uint32_t shMemSnap[16][2] {}, schedSnap { 0 };
	bool queueSnapValid { false };
	IOLock *gcLock { nullptr };
	IOLock *smuLock { nullptr };                // serializes the SMU mailbox
	uint32_t smuPendingMsg { 0 };               // a message the SMU had not answered when smuSend gave up on it (0: none)
	uint64_t smuPendingAt { 0 };                // when it was sent (mach_absolute_time)
	IOLock *smuTableLock { nullptr };           // the SMU driver table: one transfer and the reads of it at a time
	void gcWake(uint32_t what) const;
	void gfxOffAfterWake(uint32_t what);
	bool gcEnsureAwake(uint32_t what);          // wake GFX before a submitter emits into pm4Queue; false = still held
	void gfxOffSnapshot();
	uint32_t gfxOffRestoreRegs();
	void gfxOffSnapshotQueues();
	uint32_t gfxOffRestoreQueues();
	bool gfxOffAllowedNow(const char **why);
	// Persistent "GFXOFF may be allowed" flag in NVRAM (set before AllowGfxOff, cleared
	// after a successful DisallowGfxOff), read at the next start.
	static bool gfxOffFlagGet();
	static bool gfxOffFlagSet(bool set);         // true when the read-back agrees
	static bool runsUnderHypervisor();            // CPUID.1:ECX[31]: the emulated device runs in a VM
	static uint32_t gfxOffHook();                 // rdna4-gfxoff=2/3, honoured only under a hypervisor
	void gfxOffPreflight(bool attach);
	bool gfxOffAllow();
	void gfxOffProbe();
	static bool requestedGfxOff();
	static uint32_t gfxOffMode();               // rdna4-gfxoff value; 2 = test hook: only leave the NVRAM flag set
	static constexpr uint32_t kCgStepCoarse = 1, kCgStepMedium = 2, kCgStepFine = 4, kCgStepGuiIdle = 8;
	static bool requestedGfxCg(uint32_t &mask);       // default 15 (amdgpu's late init); rdna4-gfxcg=0 disables
	static bool gfxCgIsDefault();                      // no rdna4-gfxcg boot-arg
	bool rlcSafeMode(bool enter);
	void gfxCgRmw(const GfxReg::Reg &r, const char *name, uint32_t clear, uint32_t set);
	void gfxCgCoarse(bool enable);
	void gfxCgMedium(bool enable);
	void gfxCgFine(bool enable);
	void gfxCgGuiIdle(bool enable);
	void gfxCgApply(uint32_t mask);
	void gfxPmSample(const char *tag);
	bool gfxPmSoftLimits(uint32_t maxParam, uint32_t minParam, const char *what);
	void gfxPmExperiment(uint32_t mask);
	bool gfxPmRestoreAuto(const char *why);
	void gfxPmRecoverCap();
	bool gfxCsbInit();
	bool gfxRingResume();
	void gfxKick(uint64_t wptrDwords);
	bool gfxFenceWait(uint32_t seq, uint32_t timeoutUs);
	void gfxStatus(const char *tag);
	bool stageGfxRing();
	// IH v7 ring and MSI delivery. The ring is brought up only after the
	// runtime's DMA path has established bus mastering; stage bring-up keeps
	// its existing bounded polling waits.
	static constexpr uint32_t kIhRingBytes = 256u << 10;
	static constexpr uint32_t kIhWptrBytes = 4096;
	IOBufferMemoryDescriptor *ihRingMemory { nullptr };
	IOBufferMemoryDescriptor *ihWptrMemory { nullptr };
	IODMACommand *ihRingDma { nullptr };
	IODMACommand *ihWptrDma { nullptr };
	volatile uint32_t *ihRingCpu { nullptr };
	volatile uint32_t *ihWptrCpu { nullptr };
	uint64_t ihRingBus { 0 };
	uint64_t ihWptrBus { 0 };
	uint32_t ihRptr { 0 };
	uint32_t ihRingMask { kIhRingBytes - 1 };
	IOFilterInterruptEventSource *ihSource { nullptr };
	IOWorkLoop *ihWorkLoop { nullptr };
	OSObject *ihContext { nullptr };
	IOLock *ihLock { nullptr };             // independent of rtLock; kept until object destruction
	void *ihWaitEvent { nullptr };
	bool ihActive { false };
	bool ihDispatchPolling { false };
	bool ihSdmaPolling { false };
	uint32_t ihDispatchMisses { 0 };
	uint32_t ihSdmaMisses { 0 };
	uint32_t ihDispatchObserved { 0 };
	uint32_t ihSdmaObserved { 0 };
	uint32_t ihDispatchWakeups { 0 };
	uint32_t ihSdmaWakeups { 0 };
	uint32_t ihEopCount { 0 };
	uint32_t ihSdmaTrapCount { 0 };
	uint64_t ihLastInterruptLog { 0 };
	uint32_t ihInterruptLogCount { 0 };   // lines allowed so far (see ihInterruptLogAllowed)
	uint32_t ihFaultCount { 0 };
	uint32_t ihClientFaultCount { 0 };   // VM faults of address spaces other than 0
	uint32_t ihUnknownCount { 0 };
	uint8_t ihUnknownSeen[256][32] {};
	bool ihDcnRequested { false };
	bool ihVblRequested { false };
	bool ihDcnActive { false };
	uint8_t ihDcnOtg { Pipe::kNone };
	uint8_t ihDcnHubp { Pipe::kNone };
	uint64_t ihDcnExpectedFrameNs { 0 };
	uint32_t ihDcnVblankFrames { 0 };
	uint32_t ihDcnStorms { 0 };
	// OTG_FRAME_COUNT (DCN 4.1.0, base 2, 0x1b4d) distinguishes many
	// interrupts in one raster frame from entries drained late by ihAction.
	uint32_t ihDcnFrameCounter { 0 };
	uint32_t ihDcnFrameEvents { 0 };
	uint32_t ihDcnStormFrames { 0 };
	uint32_t ihDcnShortIntervals { 0 };
	bool ihDcnFrameCounterValid { false };
	uint64_t ihDcnLastIvTimestamp { 0 };
	uint64_t ihDcnExpectedIvTicks { 0 };
	uint32_t ihDcnIvShortIntervals { 0 };
	bool ihDcnIvTimestampValid { false };
	uint64_t ihVblankCount[Pipe::kMaxOtg] {};
	uint64_t ihVblankTime[Pipe::kMaxOtg] {};
	uint64_t ihPflipCount[Pipe::kMaxOtg] {};

	bool ihInit();
	void ihStop();
	void ihDcnStop(const char *why);
	void ihDcnStopLocked(const char *why);
	void ihDcnAckVblank();
	void ihDcnAckFlip();
	void ihDcnObserveVblank(uint64_t now, uint64_t ivTimestamp);
	void ihPublishResult();
	bool ihInterruptLogAllowed();
	void ihDecodeEntry(const uint32_t *dw);
	void ihUnknown(uint8_t client, uint8_t source, uint8_t ring);
	void ihRecordWait(bool dispatch, bool slept, bool completed,
	                  bool recheckElapsed, uint32_t eventsBefore);
	bool ihWaitFence(volatile uint32_t *fence, uint32_t value, uint32_t timeoutMs,
	                bool dispatch, const char *tag, uint64_t &ns);

public:
	// User-space runtime (runtime.cpp), reached through RDNA4ComputeClient.
	// `owner` is the client: its buffers and programs are only its own, and
	// rtRelease frees them all. Every call takes rtLock.
	IOReturn rtOpen(const void *owner);
	// The client `owner` opens next gets its page tables in the CPU-visible pool, written by the CPU through the BAR (amdgpu_vm_cpu style)
	// instead of copied into VRAM by an SDMA job for each mapping: the paravirtual host maps and unmaps surfaces all the time.
	void rtPreferCpuTables(const void *owner) { cpuTableOwner = owner; }
	const void *cpuTableOwner { nullptr };
	// `owner` frees only what none of its gfx IBs in flight use (it waits for those itself): rtFree does not wait for all of them first.
	// The paravirtual host drops mappings all the time, and each free drained the card.
	void rtFreesWhenIdle(const void *owner) { idleFreeOwner = owner; }
	const void *idleFreeOwner { nullptr };
	bool runtimeReady() const { return rtReady; }   // the bring-up reached a dispatching stage
	IOReturn rtInfo(const void *owner, uint64_t out[9]);
	// The client runs in a GPU address space of its own (rdna4-vm=1): what a client that is not root needs (userclient.cpp).
	bool rtClientIsolated(const void *owner);
	IOReturn rtSensors(const void *owner, RDNA4Sensors &out);
	IOReturn rtSensorsEx(const void *owner, RDNA4SensorsEx &out);
	// The accelerator's PerformanceStatistics (rdna4accel.cpp): the SMU's metrics and the buffers' heap; false while the runtime is not up.
	bool statisticsSample(RDNA4Sensors &s, RDNA4SensorsEx &ex, uint64_t &heapBytes, uint64_t &heapFree);
	uint64_t vramBytes() const { return static_cast<uint64_t>(sv.vramMiB) << 20; }   // the card's, from RCC_CONFIG_MEMSIZE
	// GRBM perf counters 0 and 1 counting GFX clocks (GRBM_PERF_SEL_COUNT) and busy clocks (GUI_ACTIVE): the counts since the call
	// before (stopped and sampled, read, started again from zero).
	bool rtGfxClocks(uint64_t &clocks, uint64_t &active)
	{
		static constexpr GfxReg::Reg kPerfmonCntl { 1, 0x3808 }, kSel0 { 1, 0x3840 }, kSel1 { 1, 0x3841 };
		static constexpr GfxReg::Reg kLo0 { 1, 0x3040 }, kHi0 { 1, 0x3041 }, kLo1 { 1, 0x3043 }, kHi1 { 1, 0x3044 };

		if (!rtReady)
			return false;

		if (!perfStarted) {
			// RLC_CGTT_MGCG_OVERRIDE.PERFMON_CLOCK_STATE: the counters' clock not gated (gfx_v12_0_update_perf_clk)
			wr(IpDiscovery::HwGc, GfxReg::RlcCgttMgcgOverride, rdGc(GfxReg::RlcCgttMgcgOverride) | 0x400);
			wr(IpDiscovery::HwGc, kPerfmonCntl, 0);   // PERFMON_STATE: disable and reset
			wr(IpDiscovery::HwGc, kSel0, 0);
			wr(IpDiscovery::HwGc, kSel1, 2);
			wr(IpDiscovery::HwGc, kPerfmonCntl, 1);   // start counting
			perfStarted = true;
		}

		wr(IpDiscovery::HwGc, kPerfmonCntl, 2 | 1u << 10);   // STOP_COUNTING, PERFMON_SAMPLE_ENABLE
		clocks = rdGc(kLo0) | static_cast<uint64_t>(rdGc(kHi0)) << 32;
		active = rdGc(kLo1) | static_cast<uint64_t>(rdGc(kHi1)) << 32;
		wr(IpDiscovery::HwGc, kPerfmonCntl, 0);
		wr(IpDiscovery::HwGc, kPerfmonCntl, 1);

		return true;
	}
	bool perfStarted { false };
	IOReturn rtSleepTest(const void *owner, uint32_t phase);
	IOReturn rtQuiesce(const void *owner);
	IOReturn rtAlloc(const void *owner, uint64_t bytes, uint64_t &handle, uint64_t &gpu, bool dcc = false);
	IOReturn allocLocked(const void *owner, uint64_t bytes, uint64_t &handle, uint64_t &gpu, bool dcc = false);
	IOReturn rtAllocHost(const void *owner, task_t task, uint64_t bytes, uint64_t flags,
	                     uint64_t &handle, uint64_t &gpu, uint64_t &user);
	// Pages that are not the runtime's (the paravirtual host's guest memory, pvgpu.cpp) at a fresh GPU VA of the client, by bus address; rtFree
	// unmaps them. The caller keeps the pages alive meanwhile.
	// A page-aligned range of the client's own memory into its GPU address space (an IOSurface's: the native Metal device's drawables).
	IOReturn rtImportHost(const void *owner, task_t task, uint64_t address, uint64_t bytes, uint64_t flags, uint64_t &handle, uint64_t &gpu);
	IOReturn rtMapPages(const void *owner, const uint64_t *pageBuses, uint64_t pages, uint64_t &handle, uint64_t &gpu);
	IOReturn rtFree(const void *owner, uint64_t handle);
	IOReturn rtMapVram(const void *owner, uint64_t barPhys, uint64_t bytes, uint64_t &handle, uint64_t &gpu);
	// `client`'s VRAM buffer `clientHandle` mapped into `owner`'s GPU address space too (the paravirtual host presenting the native Metal
	// device's frames): a handle of `owner`'s (freed with rtFree, the VRAM stays the client's), its VA and bytes.
	// The first physical page of owner's host import `handle` (rtImportHost), 0 if it is none: whose memory an IOSurface is (pvShareSource).
	uint64_t rtHostFirstPhys(const void *owner, uint64_t handle);
	IOReturn rtMapClientVram(const void *owner, const void *client, uint64_t clientHandle, uint64_t &handle, uint64_t &gpu, uint64_t &bytes,
	                         uint64_t *mc = nullptr);   // mc: its VRAM's MC address (rtPresentCopy)
	IOReturn mapMcLocked(const void *owner, uint64_t mc, uint64_t bytes, uint64_t &handle, uint64_t &gpu);
	// The paravirtual displays' frames flipped at vblank (pvgpu.cpp, presentOnCard): the HUBP showing a head's scanout at `barPhys` and
	// the scanout's MC address; a VRAM runtime buffer's MC address (0 for another); a flip requested; what the HUBP was asked to show
	// and what it reads now (Flip::shown).
	bool rtScanoutHubp(uint64_t barPhys, uint8_t &hubp, uint64_t &mc);
	uint64_t rtBufferMc(const void *owner, uint64_t handle);
	bool rtScanoutFlip(uint8_t hubp, uint64_t mc);
	// The scanout read turned by `degrees` (0 or 180, rdna4-rot180; Flip::setRotation).
	bool rtScanoutSetRotation(uint8_t hubp, uint32_t degrees);
	void rtScanoutSetOdmPeer(uint8_t hubp, int8_t peer);
	bool rtScanoutShown(uint8_t hubp, uint64_t &requested, uint64_t &inUse);
	bool rtScanoutUnderflowed(uint8_t hubp);
	uint8_t rtScanoutOtg(uint8_t hubp);
	bool rtScanoutScan(uint8_t otg, uint32_t &line, uint32_t &lines, uint32_t &blankStart);
	IOReturn rtCopy(const void *owner, uint64_t handle, uint64_t offset, task_t task,
	                mach_vm_address_t user, uint64_t length, bool toGpu);
	IOReturn rtLoad(const void *owner, task_t task, mach_vm_address_t elf, uint64_t length,
	                const char *name, uint64_t out[9]);
	IOReturn rtUnload(const void *owner, uint64_t program);
	IOReturn rtDispatch(const void *owner, const RDNA4Dispatch &d, uint64_t &micros);
	IOReturn rtSubmitIb(const void *owner, uint64_t ibVa, uint64_t dwords, uint64_t flags,
	                    uint64_t &fence);
	IOReturn rtWaitFence(const void *owner, uint32_t fence, uint32_t timeoutMs, uint64_t &ns);
	// W12k: a client's own gfx IB on the kernel's gfx ring (runtime.cpp, docs/w12k-gfx-submit.md)
	IOReturn rtSubmitGfxIb(const void *owner, uint64_t ibVa, uint64_t dwords, uint64_t flags, uint64_t &fence);
	IOReturn rtWaitGfxFence(const void *owner, uint32_t fence, uint32_t timeoutMs, uint64_t &ns);
	IOReturn rtSubmitSdmaCopy(const void *owner, const RDNA4SdmaCopyBatch &batch, uint64_t &fence);
	IOReturn rtWaitSdmaFence(const void *owner, uint32_t fence, uint32_t timeoutMs, uint64_t &ns);
	IOReturn rtTimelineSignal(const void *owner, uint32_t slot, uint64_t value);
	IOReturn rtTimelineWait(const void *owner, uint32_t slot, uint64_t value, uint32_t timeoutMs, uint64_t &ns);
	// A read-only device-memory descriptor of the client's fence page (clientMemoryForType RDNA4_MEM_SEQNO_RO_PAGE).
	IOReturn rtFenceMemory(const void *owner, IOOptionBits *options, IOMemoryDescriptor **memory);
	// Wait until a client on another gfx queue (MES or queue 1) finishes all IBs submitted so far before Ring 0 / SDMA1 / compute presents its VRAM surface.
	IOReturn rtSyncClientGfx(const void *clientOwner, uint32_t timeoutMs, uint64_t &ns);
	bool rtGfxFenceDone(const void *owner, uint32_t fence);   // without waiting: whether the card has written `fence` yet
	bool rtFenceDone(const void *owner, uint32_t fence);      // ... the same for a compute IB's fence (rtSubmitIb)
	IOReturn rtPresent(const void *owner, uint64_t handle, uint64_t offset,
	                   uint64_t &geometry, uint64_t &pitch);
	IOReturn rtPresentAsync(const void *owner, uint64_t handle, uint64_t offset,
	                        uint64_t &presentId);
	IOReturn rtWaitPresent(const void *owner, uint64_t presentId, uint32_t timeoutMs,
	                       uint64_t &frame);
	IOReturn rtRestore(const void *owner);
	void     rtRelease(const void *owner);

	// The Vulkan interface (src/n48nkext.cpp, docs/vulkan-port.md): up to kN48nSessions clients, each in an address
	// space of its own. `owner` is its user client.
	IOReturn n48nOpen(const void *owner, task_t task);
	void     n48nClose(const void *owner);
	IOReturn n48nCall(const void *owner, uint32_t selector, IOExternalMethodArguments *args);
	IOReturn n48nMemory(const void *owner, uint32_t handle, IOMemoryDescriptor **memory);

private:
	friend struct N48nBackend;
	struct N48nState;
	// ponytail: 3, as each pins an address space of the 8 the desktop's clients share (rdna4-vmshared=2); more if that proves roomy.
	static constexpr uint32_t kN48nSessions = 3;
	N48nState *n48n[kN48nSessions] {};
	uint32_t   n48nRingDwords { 0 };   // what all of them have on the graphics ring (N48nBackend::submit)
	N48nState *n48nOf(const void *owner) const;
	bool       n48nRingBusy() const;   // a Vulkan client's work on the graphics ring not finished yet
	bool       n48nPump();             // held Vulkan submissions onto ring 0 (debug.rdna4_n48ndepth); true if any are left
	bool       n48nPumpOne(N48nState &s);
	bool       n48nMesOn(N48nState &s);            // debug.rdna4_n48nmes: the session's gfx work onto an MES queue of its own
	uint32_t   n48nPasid(const N48nState &s) const;
	bool       n48nAnyOnMes() const;
	void n48nReleaseVmid(N48nState *s);
	void     n48nDiscard();        // the card lost its memory under the clients (sleep): forget them, write nothing
	void     n48nResume();         // the heaps kept across a sleep: each client's address space set up again
	void     n48nDrop(N48nState *s);
	struct N48nView;
	N48nView *n48nViews { nullptr };   // what processes map of the pool heap's buffers (n48nMemory), kept for the boot
	bool     n48nRetire(uint64_t offset);   // a freed buffer's memory waits for its mappings: true if it has a view
	void     n48nSweep();          // memory whose mappings are all gone back to the heap
	void     n48nKeep();           // a heap made anew: memory still mapped is taken out of it again
	IOReturn n48nCopyTest(N48nState &s, uint64_t source, uint64_t destination, uint64_t bytes);
	// The pool past kHeapOffset is the CPU-visible heap (code, and buffers
	// when there is no DMA). With DMA, buffers come from the device heap:
	// VRAM past the BAR, which the CPU never touches.
	static constexpr uint32_t kHeapOffset  = 32u << 20;
	// The legacy global caps (modes 0 and 1). Buffers as many as there are slots: the paravirtual host alone keeps hundreds (mappings,
	// shadows), and with 256 its allocations failed once those were made.
	// 4096: WindowServer on the native Metal device (a buffer per texture, IOSurface and pipeline beside the host's hundreds) ran out at 1024;
	// 16384: and at 4096 after a login that brought 11 apps back (2803 allocations and the windows' imports, 2026-11-20). Handles hold 16 bits.
	static constexpr uint32_t kMaxBuffers  = 16384;
	static constexpr uint32_t kMaxPrograms = 32;
	static constexpr uint32_t kBufferSlots  = 16384;       // rdna4-vmshared=2: array sizes; the cap is per client (accounting), not global
	static constexpr uint32_t kProgramSlots = 1024;
	// Per client in mode 2: a share, not the whole table. 128 buffers and 16 programs fitted the bench, not a desktop: WindowServer on the
	// native device keeps thousands of buffers (a texture, IOSurface or pipeline each) and loads a kernel pair per render pipeline, and
	// with our own accelerator every app with Metal is a client (eight static VMIDs were all taken before Metalterm asked, 2026-11-21).
	static constexpr uint32_t kClientBuffers  = 8192;
	static constexpr uint32_t kClientPrograms = 256;
	uint32_t bufferCap() const { return vmShared == 2 ? kBufferSlots : kMaxBuffers; }
	// The paravirtual host's compiler service (PVGPU builds) loads a vertex and a fragment kernel for every render pipeline WindowServer
	// makes: dozens. Its code takes heap space, which is checked on its own.
#ifdef AMDRadeonRDNA4_PVGPU
	uint32_t programCap() const { return kProgramSlots; }
#else
	uint32_t programCap() const { return vmShared == 2 ? kProgramSlots : kMaxPrograms; }
#endif
	bool clientOverQuota(const void *owner, bool program) const;   // rdna4-vmshared=2: per-client buffer/program counts
	static constexpr uint32_t kMaxClients = 8;              // the per-client-HQD path and rdna4-vmshared=1 (static VMIDs 8-15)
	// rdna4-vmshared=2 (VMIDs from the pool): the array size, bounded by memory not hardware. 256 is what the compact areas below fit under
	// the gfx region. With 64 a desktop had them all taken after a day, and every program started after that got no Metal device.
	static constexpr uint32_t kClientSlots = 256;
	uint32_t clientCap() const { return vmShared == 2 ? kClientSlots : kMaxClients; }
	static constexpr uint32_t kVmTableBytes = GpuVmTable::kDenseTableBytes;   // 4 GiB of VA (1 GiB with 4 MiB)
	static constexpr uint32_t kVmTableStage = 20u << 20;
	static constexpr uint32_t kVmTableCpu = 28u << 20;    // W22 variant T: CPU-written tables (0x4000)
	uint64_t vmPteSet { 0 }, vmPteClear { 0 };            // W22 diagnostics: extra/removed leaf PTE bits
	bool     vmExecOff { false };                         // rdna4-vm-exec=0: leaves not EXECUTABLE (negative control)
	bool     vmIsPteOff { false };                        // rdna4-vm-ispte=0: leave bit 63 off leaf PTEs (negative control)
	uint32_t vmTableCpu { 0 };                            // W22 variant T: pool offset of CPU-written tables
	static constexpr uint32_t kVmQueueBase = 26u << 20;
	static constexpr uint32_t kVmQueueStride = 0x10000;
	// rdna4-vmshared=2 keeps a client's kernarg, fence word and IB page in a compact 12 KiB pool area, not a 64 KiB slot; poolOff is set so
	// that poolOff + kVmFence / kVmKernarg / kVmIb land on them. The area must end below the gfx region (PtPages::areaFor).
	static constexpr uint32_t kVmDynBase = kVmQueueBase + (16u << 16);
	static constexpr uint32_t kVmDynStride = 0x3000;
	static_assert(kVmDynBase + kClientSlots * kVmDynStride <= kGfxOffset, "every client slot's pool area ends below the gfx region");
	static constexpr uint32_t kVmMqd = 0x0000;
	static constexpr uint32_t kVmEop = 0x1000;
	static constexpr uint32_t kVmPq = 0x2000;
	static constexpr uint32_t kVmRptr = 0x3000;
	static constexpr uint32_t kVmWptr = 0x4000;
	static constexpr uint32_t kVmFence = 0x5000;
	static constexpr uint32_t kVmKernarg = 0x6000;
	static constexpr uint32_t kVmIb = 0x7000;                 // shared mode: the client's IB page
	static constexpr uint64_t kHostMaxBuffer = 256ull << 20;
	// With 1 GiB a client WindowServer ran out on three 3840x2160 displays (its surfaces' shadows alone were 1066 MiB), and MPS
	// retried the failed allocation without end on WindowServer's main thread: the desktop froze (2026-11-29).
	static constexpr uint64_t kHostMaxClient = 4ull << 30;
	static constexpr uint64_t kHostMaxTotal = 8ull << 30;
	static constexpr uint32_t kMaxIbOutstanding = 16;
	static constexpr uint32_t kMaxGfxIbOutstanding = 128;  // a client's gfx IBs in flight: the paravirtual host submits draws without waiting,
	                                                       // the native device up to 64 (its draws' slots)
	struct RtBuffer  {
		const void *owner { nullptr };
		uint64_t    offset { 0 }, bytes { 0 }; // heap offset (pool or VRAM), size
		uint64_t    mc { 0 }, va { 0 };        // physical MC and client GPU VA
		uint16_t    gen { 0 };
		bool        device { false };          // from the device heap
		bool        host { false };
		bool        foreign { false };         // VRAM that is not the runtime's (rtMapVram): only the VA is given back
		bool        dcc { false };             // mapped with AMDGPU_PTE_DCC (gfx12 inline compression)
		bool        mapped { false };          // rtMapPages: pages the runtime did not allocate, not counted in the host quota
		IOMemoryDescriptor *hostMemory { nullptr };
		bool        hostImported { false };   // rtImportHost: the client's own range, prepared (wired) here
		IODMACommand *hostDma { nullptr };
		IOMemoryMap *hostMap { nullptr };
		uint64_t    hostUser { 0 };
	};
	struct RtProgram { const void *owner; uint64_t offset, va; CodeObj::Kernel k; uint16_t gen; uint64_t vaBytes; };
	// Sparse page tables (rdna4-vmshared=2; ptpages.hpp, gpuvmtable.hpp): root, PDB1, PDB0 and PT pages exist only where VA is mapped, so a client's VA
	// reaches as far as its page quota allows (the contiguous image of modes 0/1 stops at 1 GiB above kVaStart).
	struct SparseTables {
		PtPages::Sparse s;
	};
	struct RtClient {
		const void *owner { nullptr };
		uint32_t vmid { 0 }, pipe { 0 }, queue { 0 };
		uint64_t tableOffset { 0 }, rootMc { 0 }, rootPhys { 0 }, nextVa { GpuVm::kVaStart };
		bool tableCpu { false };   // its tables at tableOffset of the pool (rtPreferCpuTables), else of the device heap
		uint64_t kernargVa { 0 }, fenceVa { 0 };
		uint64_t queueVa { 0 }, mqdMc { 0 }, eopVa { 0 }, rptrVa { 0 }, wpollVa { 0 };
		volatile uint32_t *queueCpu { nullptr };
		uint64_t hostBytes { 0 };
		uint32_t importLogCount { 0 }, unmapLogCount { 0 };
		HostRefusals hostRefusals {};
		volatile uint32_t *kernargCpu { nullptr };
		volatile uint32_t *fenceCpu { nullptr };
		uint32_t fence { 0 }, doorbell { 0 };
		SparseTables *sp { nullptr };   // rdna4-vmshared=2: demand-allocated page tables (ptpages.hpp) instead of tableShadow
		uint64_t tlbSeq { 0 };            // bumped whenever a PTE is removed: the next job on a VMID owned by this client flushes (amdgpu's tlb_seq)
		uint64_t scratchVa { 0 }, scratchBytes { 0 };   // scratch for kernels with a private segment, made at the first (a buffer of the client's)
		uint32_t pasid { 0 };             // what the IH_VMID_LUT of this client's VMID holds, so a fault names the client (slot + 1)
		bool     shared { false };        // rdna4-vmshared: no HQD of its own; its jobs run on a shared VMID-0 queue
		uint8_t  sq { 0 };                // which shared queue (fixed at open: a client's jobs stay in order)
		uint32_t poolOff { 0 };           // this client's pool slot area (kVmQueueBase + slot * stride)
		uint64_t ibVa { 0 };              // shared mode: the kernel-written IB page, mapped executable in the client's VM
		uint32_t ibFences[kMaxIbOutstanding] {};
		uint32_t ibOutstanding { 0 };
		// W12k: this client's gfx fence: a dword of its own in the fence page (+0x40; the gfx ring writes it at the VMID0 MC
		// address gfxFenceMc, the client can read it at fenceVa + 0x40), the last value handed out, and the ones not yet retired.
		volatile uint32_t *gfxFenceCpu { nullptr };
		uint64_t gfxFenceMc { 0 };
		uint32_t gfxFence { 0 };
		uint64_t gfxTimeline { 0 };
		volatile uint64_t *timelineCpu { nullptr };
		uint64_t timelineValues[RDNA4_TIMELINE_SLOTS] {};
		volatile uint32_t *sdmaFenceCpu { nullptr };
		uint64_t sdmaFenceMc { 0 };
		uint32_t sdmaFence { 0 };
		uint32_t gfxFences[kMaxGfxIbOutstanding] {};
		uint32_t gfxOutstanding { 0 };
		uint8_t  gfxQueue { 0 };          // debug.rdna4_gfxq1: the gfx queue it submits to while queue 1 is up (1: not WindowServer or the kext)
		bool     gfxQueueChosen { false };
		bool     gfxOnQ1 { false };       // its outstanding gfx IBs are on queue 1 (all of them: a client stays on one queue)
		bool     gfxIsKernel { false };   // the kext's own submissions (kernel_task)
		int8_t   mesSlot { -1 };          // M4b: its MES gfx queue's slot (-1: none; its IBs go to ring 0 or queue 1)
		uint64_t mesVa { 0 };             // where that queue's pages are in its VA
		uint64_t mesWptrDw { 0 };
		uint64_t mesTlbSeq { 0 };         // its tlbSeq when MES's VMIDs were last flushed for it
		uint64_t *tableShadow { nullptr };
		Pm4::Queue pm4;
		bool active { false };
		bool aborted { false };
		bool dispatching { false };   // a dispatch of its waits with rtLock let go: its kernarg block, IB page and fence word are in use
		bool vaBitsReady { false };   // vaBits[this slot] set up (vaBitsOf)
		static constexpr uint32_t kIbMruSlots = 8;
		uint32_t ibSlots[kIbMruSlots] { kBufferSlots, kBufferSlots, kBufferSlots, kBufferSlots,
		                                kBufferSlots, kBufferSlots, kBufferSlots, kBufferSlots };
		uint32_t vaFirstFree { 0 };
		uint32_t bufferCount { 0 };
		uint32_t programCount { 0 };
		int32_t  pid { -1 };                // the process that opened it, for a hang's wave log
		char     proc[17] {};
	};
	uint64_t vaTake(RtClient &c, uint64_t bytes);
	void vaFull(const RtClient &c, const uint64_t *bits, uint64_t granules, uint64_t size);
	uint64_t *vaBitsOf(RtClient &c);
	void vaGive(RtClient &c, uint64_t va, uint64_t bytes);
	uint32_t scratchEngines() const;
	bool scratchFor(RtClient &c, const void *owner, const CodeObj::Kernel &k, Launch &l);
        IOLock        *rtLock { nullptr };
        IONotifier   *shutdownInterest { nullptr };
        bool           shutdownQuiesced { false };
	bool           bringupRunning { false };
	bool           rtReady { false };       // a dispatching stage finished
	bool           rtWedged { false };      // a dispatch timed out
	bool           powerSleeping { false };
	bool           resumed { false };
	bool           resumePending { false };
	bool           hangRecoveryEnabled { false }; // opt in with rdna4-hang=1
	uint32_t       rtStage { 0 };
	bool           vmEnabled { false };
	bool           vmidUsed[16] {};
	bool           queueUsed[4][8] {};
	RtClient       clients[kClientSlots] {};
	uint32_t       activeClientHighWater { 0 };
	static constexpr uint32_t kVaGranules = GpuVmTable::kDenseVaBytes >> 16;   // the dense tables' 4 GiB, 64 KiB each
	static constexpr uint32_t kSparseVaGranules = (16ull << 30) >> 16;         // a sparse client's VA: 16 GiB from kVaStart
	uint64_t      *vaBits[kClientSlots] {};   // kSparseVaGranules bits each (32 KiB), made on first use
	GpuHeap::Heap  heap;
	uint8_t        heapMap[(128u << 20) / 4096] {};   // pool heap: 4 KiB granules
	RtBuffer       buffers[kBufferSlots] {};
	uint32_t       bufferNextHint { 0 };
	uint32_t       orphanCount { 0 };
	uint64_t       hostBytesTotal { 0 };
	RtProgram      programs[kProgramSlots] {};
	bool           presentActive { false };
	const void    *presentOwner { nullptr };
	uint64_t       presentHandle { 0 };
	uint64_t       presentOffset { 0 };
	uint64_t       presentStarted { 0 };
	Flip::Surface  presentSurface {};
	static constexpr uint32_t kPresentSlots = 4;
	struct PresentSlot {
		const void *owner { nullptr };
		uint64_t handle { 0 }, offset { 0 }, id { 0 }, frame { 0 };
		IOReturn result { kIOReturnSuccess };
		uint8_t state { 0 };                 // 0 free, 1 pending, 2 completed
	};
	PresentSlot  presentSlots[kPresentSlots] {};
	uint32_t     presentPending { 0 };
	uint64_t     nextPresentId { 1 };
	uint32_t     presentNoVblankTicks { 0 };
	IOTimerEventSource *presentTimer { nullptr };
	IOWorkLoop        *presentWorkLoop { nullptr };
	OSObject          *presentContext { nullptr };
	static void presentTimerAction(OSObject *owner, IOTimerEventSource *timer);
	bool     initPresentationTimer();
	void     stopPresentationTimer();
	void     schedulePresentationTimer();
	void     schedulePresentationRetry();
	void     presentTimerTick();
	// P2 idle accounting (rdna4-gfxidle=1) and P7 sleep/wake hardening (docs/power-gfx.md): src/pmidle.cpp.
	// Idle accounting is software only: it counts synchronous client operations (IdleUse, under rtLock) and looks at fences that are still
	// outstanding; it sends no SMU message and touches no GC register. Its state is a log line per transition and the property Compute,GFXIdle.
	struct IdleUse {
		RDNA4Compute *c;
		IdleUse(RDNA4Compute *self, const char *what) : c(self) { c->idleBegin(what); }
		~IdleUse() { c->idleEnd(); }
	};
	static bool requestedGfxIdle();            // rdna4-gfxidle=1
	static bool requestedSleepAbort();         // default ON; rdna4-sleepabort=0 restores waits that hold rtLock until their timeout
	static bool requestedResumeTests();        // rdna4-resume-tests=1: the wake re-runs the G3/G4 draws, the gfx client self-test and the flip test
	void     idleStart();                      // bring-up finished: create the poll timer, start counting (idempotent)
	void     idleStop();                       // shutdown / sleep: cancel the timer
	void     idleBegin(const char *what);      // rtLock held
	void     idleEnd();                        // rtLock held
	void     idleTouchLocked(const char *what);
	void     idleEvaluateLocked();             // retire fences, then busy -> idle if nothing has used the GPU for 100 ms
	void     idleTick();                       // the timer's body: TryLock rtLock, evaluate, re-arm while busy
	void     idleReport(const char *why);      // registry property Compute,GFXIdle
	static void idleTimerAction(OSObject *owner, IOTimerEventSource *timer);
	bool     idleOn { false };
	bool     idleBusy { true };                // the accounting state: bring-up counts as busy
	uint32_t idleSync { 0 };                   // synchronous client operations in progress
	uint64_t idleLastUseAbs { 0 }, idleStateAbs { 0 }, idleBusyNs { 0 }, idleIdleNs { 0 };
	uint32_t idleTransitions { 0 };
	char     idleLastWhat[24] {};
	IOTimerEventSource *idleTimer { nullptr };
	IOWorkLoop         *idleWorkLoop { nullptr };
	OSObject           *idleContext { nullptr };
	// P7: set by the power callback BEFORE it takes rtLock; waits that hold rtLock poll it and return kIOReturnAborted.
	volatile uint32_t sleepRequested { 0 };
	bool     sleepAbortOn { true };
	bool     waitAborted { false };            // the last wait ended because of sleepRequested (rtLock held by the waiter)
	bool     waitFaulted { false };            // the last wait ended because the job faulted (vmJobFaulted)
	bool     sleepAbortWanted() const { return sleepAbortOn && __atomic_load_n(&sleepRequested, __ATOMIC_ACQUIRE) != 0; }
	void     powerSleepClear();                // the wake finished (or was cancelled)
	void     gfxSleepDrain();                  // powerWillSleep, rtLock held: wait <= 100 ms for client gfx IBs, then drop them (no wedge)
	PresentSlot *presentSlot(uint64_t id, const void *owner);
	void     completePresentLocked(PresentSlot &slot, IOReturn result, uint64_t frame);
	void     dropPendingPresentsLocked(IOReturn result);
	void     checkPresentationTimeoutLocked();
	IOReturn restorePresentationLocked(const char *why);
	void     clearPresentationLocked();
	IOService     *rtService { nullptr };
	uint64_t       dmubVram { 0 };            // DMUB memory (VRAM offset), from choosePool
	void publishRuntime(uint32_t stage);
	bool initRuntimeHeap();
	bool vmBootSelfTest();
	bool vmSharedBootTest();           // the same proof without a queue inside a client address space (vmshared.cpp)
	// Sparse page tables (rdna4-vmshared=2): a multi-level tree, pages backed on demand.
	static constexpr uint32_t kSparseShadowMax = 32768;       // wired 4 KiB shadow pages over all clients (128 MiB, made on use)
	uint32_t sparseShadowPages { 0 };
	static bool sparseAllocChunk(void *ctx, uint64_t &off);
	static void sparseFreeChunk(void *ctx, uint64_t off);
	PtPages::Backend sparseBackend() { return PtPages::Backend { sparseAllocChunk, sparseFreeChunk, this }; }
	static uint64_t *sparseAllocShadow(void *ctx);
	static void sparseFreeShadow(void *ctx, uint64_t *page);
	static bool sparsePhysOf(void *ctx, uint64_t heapOffset, uint64_t &physical);
	PtPages::Host sparseHost() { return PtPages::Host { sparseBackend(), sparseAllocShadow, sparseFreeShadow, sparsePhysOf, this }; }
	struct TreeCtx { RDNA4Compute *self; RtClient *c; };
	static bool treePageThunk(void *ctx, uint32_t level, uint64_t key, bool create, uint64_t *&entries, uint64_t &phys, uint32_t &id);
	static void treeDirtyThunk(void *ctx, uint32_t id);
	bool sparseSync(RtClient &c);      // every page whose shadow changed goes to its VRAM page
	void reportNotMapped(RtClient &c, uint64_t bytes, uint64_t va);   // a buffer that got no place in its VM, logged
	uint64_t *ptEntry(RtClient &c, uint64_t off);
	struct PtCtx { RDNA4Compute *self; RtClient *c; };
	static uint64_t *ptEntryThunk(void *ctx, uint64_t off);
	static bool ptPhysThunk(void *ctx, uint64_t off, uint64_t &phys);
	GpuVmTable::Policy vmPolicy() const { return GpuVmTable::Policy { vmIsPteOff, vmExecOff, vmPteSet, vmPteClear }; }
	bool ptPhys(RtClient &c, uint64_t off, uint64_t &phys);
	bool hasTables(const RtClient &c) const { return c.tableShadow || c.sp; }
	bool sparseOpen(RtClient &c, uint32_t quotaPages);
	void sparseTeardown(RtClient &c, bool clearVram);
	// W13 S7-lite (docs/w13-vmid.md): with rdna4-vmshared=1 clients own no HQD. Two kernel-owned MEC queues (VMID 0, PRIV_STATE|KMD_QUEUE,
	// one per MEC pipe) run every client job as INDIRECT_BUFFER(vmid = the client's) followed by a ring-level fence, as amdgpu's kernel
	// compute rings do. Clients keep a static VMID 8-15. Default off; the per-client-HQD path is unchanged when off.
	struct SharedQueue {
		bool up { false }, wedged { false };
		uint32_t pipe { 0 }, queue { 0 }, doorbell { 0 }, area { 0 };   // area: pool offset of MQD/EOP/PQ/rptr/wptr pages
		Pm4::Queue pm;
		// rdna4-vmshared=2: a per-queue fence (amdgpu's per-ring fence) every job also writes, and the ring space the jobs in flight occupy
		volatile uint32_t *fenceCpu { nullptr };
		uint64_t fenceMc { 0 };
		uint32_t seq { 0 };
		struct Job { uint32_t seq, dwords; };
		Job      jobs[64] {};
		uint32_t jobHead { 0 }, jobCount { 0 }, ringUsed { 0 };
	};
	static constexpr uint32_t kSharedQueues = 2;
	SharedQueue sharedQ[kSharedQueues] {};
	uint32_t vmShared { 0 };          // rdna4-vmshared: 0 off, 1 static VMIDs 8-15, 2 VMIDs from the pool per job
	bool sharedInit { false };
	Vmid::Pool vmPool;
	static uint32_t requestedVmShared();
	bool sharedFenceReached(uint32_t domain, uint32_t seq);
	int vmClientSlotByPasid(uint32_t pasid) const;     // rdna4-vmshared=2: which client a fault vector's PASID names (-1: none); a racy read, for logs only
	static bool poolFenceReached(void *context, uint32_t domain, uint32_t seq);
	bool sharedReserve(uint32_t k, uint32_t dwords);
	void sharedCommit(uint32_t k, uint32_t seq, uint32_t dwords);
	uint32_t vmAcquire(RtClient &c);                 // a VMID bound to the client's tables, rebound/flushed as needed; 0 = none available
	void vmReleaseVmids(RtClient &c);                // client closes: every VMID it owns goes back, contexts off
	IOReturn rtOpenPooled(const void *owner, uint32_t slot, RtClient *c);
	bool vmSharedEnsure();
	IOReturn rtOpenShared(const void *owner, uint32_t slot, RtClient *c);
	IOReturn rtOpenInner(const void *owner);
	bool sharedStart(uint32_t k);
	void sharedStopAll(const char *why);
	void sharedWedgeSnapshot(uint32_t k, const char *tag);
	bool sharedQueueFor(RtClient &c);   // the client moved off a wedged shared queue; false if neither runs
	bool recoverSharedQueue(uint32_t k, uint32_t guiltyVmid, const char *tag);
	// The VMID a client's next submission runs in. One place: the client's fixed VMID (modes 0 and 1), or, with rdna4-vmshared=2, a VMID the
	// pool binds to the client's tables for this job (vmAcquire: reused, or an idle one rebound over MMIO). 0 = none available (the caller
	// answers Busy). W12k's gfx submit takes the IB's VMID from here; the compute paths acquire explicitly (they reserve ring space first) and
	// read c.vmid afterwards.
	uint32_t vmidForSubmit(RtClient &c) { return c.shared && vmShared == 2 ? vmAcquire(c) : c.vmid; }
	static constexpr uint32_t kGfxDomain = Vmid::kDomainGfx;   // the VMID pool's fence domain for the gfx ring (0 and 1 are the shared compute queues)
	static bool requestedVmIdTest();
	static uint32_t vmIdTestMask();          // rdna4-vmid-test: 1 probes, 2 flow-point surveys, 4 client-op trace
	void vmIdSurvey(const char *tag, uint32_t settleMs = 0);
	void vmOpTrace(const char *op, uint32_t vmid, uint32_t pipe, uint32_t queue);
	void vmSurvey(const char *tag, uint32_t settleMs = 0) { if (vmSurveyOn) vmIdSurvey(tag, settleMs); }
	void vmIdTest(bool late);                 // late = the probes that repeat after clock gating (mask bit 8)
	// Compact one-line entries for the registry (properties Compute,VMSurvey and Compute,VMOps), " ## " separated, bounded, like the gfx verdict:
	// the dmesg window loses bring-up lines, the registry does not.
	void vmRegistryAdd(const char *prop, char *buf, size_t cap, uint32_t &len, bool &full, const char *entry);
	bool     vmSurveyOn { false };
	bool     vmOpTraceOn { false };
	uint32_t vmOpTraceLines { 0 };        // runtime clients (boot self-tests, diagnostic-log clients, the user client)
	uint32_t vmOpProbeLines { 0 };        // the S1 probes of vmIdTest: their own budget, so they cannot use up the clients' (hub-task-347)
	bool     vmOpInProbe { false };
	bool     vmSurveyClientDone { false };
	bool     vmSurveyDispatchDone { false };
	bool     vmIdShaderHung { false };        // an early S1 shader probe hung: the late ones are skipped
	char     vmSurveyBuf[3072] {};
	uint32_t vmSurveyLen { 0 };
	bool     vmSurveyFull { false };
	char     vmOpsBuf[3072] {};               // Compute,VMOps: runtime clients
	uint32_t vmOpsLen { 0 };
	bool     vmOpsFull { false };
	char     vmProbeOpsBuf[1536] {};          // Compute,VMProbeOps: the S1 probes' own operations
	uint32_t vmProbeOpsLen { 0 };
	bool     vmProbeOpsFull { false };
	void vmDumpHubWindows(const char *tag);   // W17 E1, read-only
	RtBuffer  *bufferFor(const void *owner, uint64_t handle);
	RtProgram *programFor(const void *owner, uint64_t handle);
	RtClient  *clientFor(const void *owner);
	const RtClient *clientFor(const void *owner) const;
	RtClient  *vmClientFor(const void *owner);
	IOReturn ownerStateLocked(const void *owner) const;
	uint32_t findFreeBufferSlot() const;
	RtBuffer *findClientIbBuffer(RtClient &c, const void *owner, uint64_t ibVa, uint64_t ibBytes);
	void markClientActive(uint32_t slot);
	void releaseClientSlot(RtClient &c);
	static void classifyClientGfx(RtClient &c, const char *name);
	bool vmTableSync(RtClient &client, uint32_t offset, uint32_t bytes);
	bool vmMap(RtClient &client, uint64_t va, uint64_t mc, uint64_t bytes, bool executable, bool dcc = false);
	bool vmSyncCpu(RtClient &client, uint64_t va, uint64_t end);
	bool vmMapHost(RtClient &client, uint64_t va, const uint64_t *pageBuses,
	               uint64_t bytes, bool executable, bool readOnly = false);   // readOnly: RDNA4_HOST_READ_ONLY, no WRITEABLE
	void vmUnmap(RtClient &client, uint64_t va, uint64_t bytes, bool deferSparseSync = false);
	bool vmContextInit(RtClient &client);
	bool vmInvalidate(uint32_t vmid, const char *tag);
	bool vmInvalidateOwned(RtClient &c, const char *tag);
	void logClientFault(RtClient &client, const char *tag);
	void scrubFaultPage();
	struct DetachedHost {
		IOMemoryDescriptor *memory { nullptr };
		IOMemoryMap *map { nullptr };
		IODMACommand *dma { nullptr };
		bool imported { false };
	};
	IOReturn hostChecks(const void *owner, uint64_t bytes, uint64_t flags, bool counted = true);   // counted: against the host quotas
	IOReturn mapHostUnlocked(const void *owner, IOMemoryDescriptor *memory, IOMemoryMap *map, uint64_t userAddress, bool imported, uint64_t bytes,
	                         uint64_t flags, uint64_t &handle, uint64_t &gpu, uint64_t &user);
	IOReturn freeBufferLocked(const void *owner, uint64_t handle, RtBuffer *b, RtClient *c, DetachedHost &detached, IOReturn restore);
	static DetachedHost detachHost(RtBuffer &buffer);
	static void releaseDetachedHost(DetachedHost &detached);
	void releaseHost(RtBuffer &buffer);
	void leakHost(RtBuffer &buffer);
	void retireIbFences(RtClient &client);
	IOReturn submitIbLocked(RtClient &client, uint64_t ibVa, uint64_t dwords, uint64_t &fence);
	// W12k (runtime.cpp): the client side of the gfx ring. The kernel's own gfx users (stageGfxRing/stageGfxDraw, gfxPark) run on the
	// bring-up thread with bringupRunning set and do NOT take rtLock; client submissions take rtLock and refuse while bringupRunning,
	// so the two never use the ring at the same time. Everything below runs under rtLock.
	static constexpr uint32_t kMaxGfxOutstanding = 128;    // submissions in the ring across all clients (15 dwords each, 22 with the pool's ring fence: 2816 of 4096)
	static constexpr uint32_t kGfxFenceSlot = 0x40;        // bytes into the client's fence page
	static constexpr uint32_t kSdmaFenceSlot = 0x80;       // bytes into the client's fence page: L1-B SDMA1 fence dword (own cache line)
	static constexpr uint32_t kTimelineBase = 0x200;       // bytes into the client's fence page: L1-C 64-bit timeline slots
	bool     gfxWedged { false };                          // a client gfx IB timed out: the gfx ring is given up until the next bring-up
	bool     gfxParked { false };                          // gfxPark halted PFP/ME (probe boots)
	uint32_t gfxClientPending { 0 };                       // client submissions not yet retired, all clients
	Pm4::Queue gfxRing1;                                   // debug.rdna4_gfxq1: gfx queue 1 of pipe 0, mapped by MMIO (gfxQueue1Map)
	bool     gfxQ1Up { false };                            // ... active: GFXOFF held off (its registers would not come back)
	uint32_t gfxQ1Seq { 0 };
	uint32_t gfxQ1Pending { 0 };                           // client submissions on queue 1 not yet retired (at most kGfxQ1MaxPending)
	uint32_t gfxQ1PoolSeq { 0 };
	static constexpr uint32_t kGfxQ1Domain = Vmid::kDomainGfx + 1;   // the VMID pool's fence domain for queue 1
	static constexpr uint32_t kGfxQ1MaxPending = 96;                 // 37 dwords each with the timeline's stamps: 3552 of its 4096
	bool     gfxQueue1Map(bool setMapped, bool high, bool quantum, bool shortQuantum);
	// debug.rdna4_gfxq0depth (with queue 1 up): ring 0 kept shallow, so it runs empty often and the CP takes queue 1's waiting IB each time
	// (run 4: it does not switch queues otherwise). Ring 0's IBs (WindowServer's, the kext's presents: in one order) wait in gfxHeld past
	// that many in the ring; gfxPump feeds them in at each submit, fence check and wait, and from a 100 us thread call while any wait.
	struct GfxHeld {
		const void *owner;
		uint64_t ibVa, asked, got;
		uint32_t slot, dwords, fence, pid;
		uint32_t afterSdma;
		char name[16];
		uint64_t value64;   // the L1-C 64-bit timeline value this held IB was given
	};
	GfxHeld  gfxHeld[kMaxGfxOutstanding] {};
	uint32_t gfxHeldHead { 0 }, gfxHeldCount { 0 };
	uint32_t gfxQ0Depth { 0 };                             // 0: off
	thread_call_t gfxPumpCall { nullptr };
	bool     gfxPumpArmed { false };
	bool     gfxHolding() const { return gfxQ1Up && gfxQ0Depth; }
	// M4c (debug.rdna4_mesdepth): WindowServer's own MES queue kept to that many IBs, the rest held in the same FIFO (which then holds
	// nothing else: ring 0's holding needs queue 1, which mode 6 does not use), so other clients' queues get the pipe between its IBs
	bool     mesHolding(const RtClient &c) const { return mesDepth && !gfxHolding() && c.mesSlot >= 0 && c.gfxQueue == 0 && !c.gfxIsKernel; }
	uint32_t gfxRing0Depth() const { return gfxClientPending - gfxQ1Pending - gfxHeldCount; }   // (after the clients' retire)
	IOReturn gfxEmitNow(RtClient &c, uint64_t ibVa, uint32_t dwords, uint32_t value, bool onQ1, const GfxHeld *held, uint32_t afterSdma, uint64_t value64);
	// (mes.cpp, rtLock held) M4b: a client's MES gfx queue in slot `slot` (its pages mapped into its VA, ADD_QUEUE), its removal (REMOVE_QUEUE;
	// its IBs drained first by the caller), and its doorbell
	bool mesQueueAddLocked(RtClient &c, uint32_t slot);
	void mesQueueRemoveLocked(RtClient &c, const char *why);
	void mesQueueKickLocked(RtClient &c);
	// The same by slot, for whoever owns the queue (a runtime client above, a Vulkan session in n48nkext.cpp): who it is for, its pages
	// mapped at `va` of its address space
	struct MesQueueFor { const void *owner; uint32_t pasid; uint64_t rootPhys, va; bool shadow; uint8_t priority; bool hqdHigh; const char *name; };
	bool mesSlotReady(uint32_t slot) const;
	void mesSlotClear(uint32_t slot);
	bool mesQueueAddSlotLocked(const MesQueueFor &q, uint32_t slot);
	void mesQueueRemoveSlotLocked(uint32_t slot, uint32_t pasid, uint32_t outstanding, const char *why);
	void mesQueueKickSlotLocked(uint32_t slot);
	void n48nMesOff(const char *why);   // (n48nkext.cpp) the Vulkan sessions' MES queues taken off (MES halt)
	void     gfxPump();
	void     gfxPumpArm();
	static void gfxPumpTick(thread_call_param_t self, thread_call_param_t);
	void     gfxQueue1Unmap(const char *why);
	void     gfxQueue1Kick(uint64_t wptrDwords);
	bool     gfxRing0Answers(uint32_t &scratch);
	GpuTimeline::Ring timeline;                            // debug.rdna4_gputimeline (timelineOn)
	GpuTimeline::Record *timelineRecords { nullptr };
	uint64_t tlAsked { 0 }, tlGot { 0 };                   // the submitting call's lock scope (rtSubmitGfxIb), for its record
	// Submissions the ring may hold: with the timeline on, each also has 14 dwords of stamps, and 64 of 37 fit the 2816 dwords n48n
	// leaves the clients (n48nkext.cpp)
	uint32_t gfxPendingCap() const { return timelineOn ? kMaxGfxOutstanding / 2 : kMaxGfxOutstanding; }
	IOReturn gfxClientReady() const;                       // kIOReturnSuccess when a client may use the ring now
	void     gfxClientRetire(RtClient &client);
	IOReturn gfxClientEmit(RtClient &client, uint64_t ibVa, uint32_t dwords, uint32_t &fence, uint32_t afterSdma = 0);
	bool     gfxClientWait(RtClient &client, uint32_t fence, uint32_t timeoutMs, uint64_t &ns, const char *why, bool pause = false,
	                       uint32_t firstPoll = 0);   // firstPoll: the busy polls already made (rtWaitGfxFence's, unlocked)
	bool     pauseUnlocked(const RtClient &client, const void *owner);
	void     gfxClientWedge(const char *why);
	bool     gfxRingRelease(uint32_t vmid, const volatile uint32_t *fenceWord, uint32_t fence, const char *why);   // end one address space's hung work
	void     gfxLogWaves(const char *why);   // where the shader waves are, at a gfx hang
	void     dumpWave(const char *why, uint64_t pc, uint32_t at, uint32_t vmid);   // one stuck wave's registers and code
	bool     clientRead(int slot, uint64_t va, void *out, uint32_t bytes);   // a client's memory by its GPU VA (caller holds rtLock)
	void     gfxClientDrain(RtClient &client, const char *why);
	void     quarantineLocked(const void *owner, RtClient &client);
	void     gfxClientReset();                             // a fresh gfx ring: nothing is pending
	bool     gfxClientSelfTest();                          // rdna4-gfxclient=1 (bring-up thread)
	static bool requestedGfxClient();

	// DMA between host memory and VRAM (runtime.cpp). One pinned, physically
	// contiguous bounce buffer; the GC hub's AGP aperture maps system memory
	// up to its end (amdgpu's layout: MC = agpStart + bus address), and SDMA
	// copies through it. Proven by a read-then-write self-test before use.
	static constexpr uint32_t kBounceBytes    = 16u << 20;
	static constexpr uint32_t kDmaTestOffset  = 28u << 20;   // pool scratch, 128 KiB
	static constexpr uint32_t kDevHeapGranule = 64u << 10;
	IOBufferMemoryDescriptor *bounce { nullptr };
	IODMACommand  *bounceDma { nullptr };
	uint8_t       *bounceVa { nullptr };
	uint64_t       bounceBus { 0 };           // the device's address for it
	uint64_t       agpStart { 0 };            // MC address of bus address 0
	uint64_t       agpEnd { 0 };              // last MC address the AGP aperture reaches (agpReach extends it)
	bool agpReach(uint64_t busEnd);            // make the aperture reach bus address busEnd - 1
	bool vramZero(uint64_t mc, uint64_t bytes); // the copy engine fills [mc, mc + bytes) with 0; caller holds rtLock
	bool           dmaReady { false };
	bool           busMasterSet { false }, busMasterWas { false };
	GpuHeap::Heap  devHeap;                   // VRAM offsets
	uint8_t       *devHeapMap { nullptr };
	uint32_t       devHeapMapBytes { 0 };
	bool dmaInit();
	// The page of system memory faults are answered from, as amdgpu's dummy page (runtime.cpp, faultPageToSystem).
	IOBufferMemoryDescriptor *faultPage { nullptr };
	IODMACommand  *faultPageDma { nullptr };
	uint64_t       faultPageBus { 0 };
	void faultPageToSystem();
	bool vmJobFaulted(uint32_t vmid);  // the hub has latched a fault for this address space: its job is dead
	void dmaTeardown(const char *why, bool keepBounce = false);  // keepBounce: the sleep's (dmaInit reuses it)
	void devHeapInit();
	bool sdmaCommitAndWait(uint32_t timeoutMs);
	bool sdmaRun(const uint32_t *pkt, uint32_t dwords, uint32_t timeoutMs);
	bool bounceCopy(uint64_t vramMc, uint32_t hostOffset, uint32_t bytes, bool toGpu);
	IOReturn dmaCopy(task_t task, mach_vm_address_t user, uint64_t mc, uint64_t length, bool toGpu);
	uint64_t vramMc(uint64_t vramOffset) const { return sv.fbMcBase + vramOffset; }
	bool gpuPhysical(uint64_t mc, uint64_t &physical) const {
		return GpuVm::mcToPhysical(mc, sv.fbMcBase, sv.gcFbOffset, physical);
	}
	// SMU mailbox (MP1): send one message, return the response code (1 = OK, 0 = sent and timed out,
	// kSmuRespNotSent = earlier pending msg blocked send, kSmuRespBad = 0xffffffff link down) and the
	// argument register after it. As amdgpu's smu_cmn_send_smc_msg_with_param, a message the SMU has not
	// answered yet is waited for (busyMs) before the next one is written.
	uint32_t smuSend(uint32_t msg, uint32_t param, uint32_t &ret, uint32_t timeoutMs, uint32_t busyMs = kSmuBusyMs);
	uint32_t smuPoll(uint32_t ms);
	static constexpr uint32_t kSmuBusyMs      = 2000;        // smu_cmn's timeout (adev->usec_timeout x 20)
	static constexpr uint32_t kSmuRespNotSent = 0xFFFFFFFEu; // earlier smuPendingMsg still unanswered; not sent
	static constexpr uint32_t kSmuRespBad     = 0xFFFFFFFFu; // MMIO readback 0xffffffff (link down)
	static constexpr uint32_t kGfxOffLateMax  = 3;           // late AllowGfxOff answers after which GFXOFF is left off (gfxOffLate)

	static uint32_t pspRead(void *ctx, uint32_t dword);
	static void     pspWrite(void *ctx, uint32_t dword, uint32_t value);
	static void     pspDelay(void *ctx, uint32_t us);
	static void     pspFlush(void *ctx);
};

#endif /* RDNA4Compute_hpp */
