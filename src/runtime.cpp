//
//  runtime.cpp
//  AMDRadeonRDNA4
//
//  The compute runtime user space reaches through RDNA4ComputeClient
//  (userclient.cpp, include/rdna4compute.h): VRAM buffers from a heap in
//  the compute pool, code objects loaded whole, and synchronous dispatches
//  on the stage-5 MEC queue through launch(). One lock serialises it all —
//  the queue has one ring and one kernarg slot.
//
//  A dispatch whose fence never comes leaves the queue in an unknown state
//  with no reset to recover it, so the runtime then refuses further
//  dispatches (RDNA4_FLAG_WEDGED) until the next boot.
//
//  Transfers: once the DMA self-test passes (RDNA4_FLAG_DMA), Write/Read go
//  through SDMA and a pinned bounce buffer in host memory, and buffers come
//  from VRAM past the BAR (gigabytes); otherwise the CPU copies through the
//  BAR into the pool's heap, as before.
//

#include "drr.hpp"
#include "compute.hpp"
#include "flip.hpp"
#include "klog.hpp"
#include "trial.hpp"
#include "userclient.hpp"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <libkern/c++/OSObject.h>
#include <sys/proc.h>

#define RLOG(fmt, ...)  rdna4Log("AMDRadeonRDNA4: runtime: " fmt "\n", ## __VA_ARGS__)
#define CLOG(...) RLOG(__VA_ARGS__)

using namespace GfxReg;

namespace {

bool reportHostRefusal(HostRefusals::Window &window, uint64_t &repeats) {
	uint64_t nowNs;
	absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
	return window.record(nowNs, repeats);
}

uint64_t hostFailureTimeUs() {
	clock_sec_t seconds;
	clock_usec_t micros;
	clock_get_calendar_microtime(&seconds, &micros);
	return static_cast<uint64_t>(seconds) * 1000000 + micros;
}

bool detailedFlipTrace() {
	return rdna4TraceLevel >= 2;
}

constexpr Reg kQuiesceIhRbCntl { 0, 0x0080 };
constexpr uint32_t kQuiesceBad = 0xffffffffu;
constexpr uint32_t kQuiesceIhEnable = 1u << 0;
constexpr uint32_t kQuiesceIhWptrWriteback = 1u << 8;
constexpr uint32_t kQuiesceIhIntr = 1u << 17;

class RDNA4PresentContext : public OSObject {
	OSDeclareDefaultStructors(RDNA4PresentContext);

public:
	RDNA4Compute *compute { nullptr };
	bool init() override { return OSObject::init(); }
};

OSDefineMetaClassAndStructors(RDNA4PresentContext, OSObject);

// Handles: (generation << 16) | (slot + 1), so 0 is never one and a stale
// handle of a reused slot does not match.
uint64_t makeHandle(uint32_t slot, uint16_t gen) {
	return (static_cast<uint64_t>(gen) << 16) | (slot + 1);
}

bool slotOf(uint64_t h, uint32_t max, uint32_t &slot, uint16_t &gen) {
	const uint32_t s = static_cast<uint32_t>(h & 0xffff);
	if ((h >> 32) || !s || s > max)
		return false;
	slot = s - 1;
	gen = static_cast<uint16_t>(h >> 16);
	return true;
}

uint16_t nextGen(uint16_t g) { return static_cast<uint16_t>(g == 0xffff ? 1 : g + 1); }

bool fenceReached(uint32_t current, uint32_t wanted) {
	return static_cast<int32_t>(current - wanted) >= 0;
}

uint32_t nextFence(uint32_t previous) {
	uint32_t value = previous + 1;
	return value ? value : 1;
}

constexpr uint64_t kCopyChunk = 4ull << 20;   // wired at a time
constexpr uint32_t kCodePad = 0x100;          // zeroed past the image: instruction prefetch

}   // namespace

// debug.rdna4_gputimeline's runtime (gfxClientReset sets it): Locked reports rtLock's long waits and holds to it
RDNA4Compute *gTimelineCompute { nullptr };

namespace {

// The runtime's lock, held for a scope. Held or waited for 50 ms or more: logged with the line that took it (the pointer stood for a second
// at times, 2026-11-20: who holds the lock that long). With the timeline on, a wait or hold of 50 us or more is a lock record there.
struct Locked {
	IOLock *l;
	int line;
	uint64_t asked, got;
	explicit Locked(IOLock *lock, int at = __builtin_LINE()) : l(lock), line(at), asked(mach_absolute_time()) {
		IOLockLock(l);
		got = mach_absolute_time();
		if (RDNA4Compute *t = gTimelineCompute)
			t->rtLockPaused = 0;
	}
	~Locked() {
		RDNA4Compute *t = gTimelineCompute;
		if (t && t->timelineOn && l == t->runtimeLock())
			t->timelineLock(line, asked, got, mach_absolute_time(), t->rtLockPaused);
		IOLockUnlock(l);
		uint64_t held = 0, waited = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - got, &held);
		absolutetime_to_nanoseconds(got - asked, &waited);
		if (held >= 50000000 || waited >= 50000000)
			RLOG("lock: line %d waited %llu ms for it and held it %llu ms", line, waited / 1000000, held / 1000000);
	}
};

// Copy between a user range and kernel memory, `length` bytes.
IOReturn userCopy(task_t task, mach_vm_address_t user, void *kernel, uint64_t length, bool fromUser) {
	for (uint64_t done = 0; done < length;) {
		const uint64_t n = length - done < kCopyChunk ? length - done : kCopyChunk;
		IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
			user + done, n, fromUser ? kIODirectionOut : kIODirectionIn, task);
		if (!md)
			return kIOReturnNoMemory;
		IOReturn r = md->prepare();
		if (r == kIOReturnSuccess) {
			uint8_t *k = static_cast<uint8_t *>(kernel) + done;
			const IOByteCount c = fromUser ? md->readBytes(0, k, n) : md->writeBytes(0, k, n);
			if (c != n)
				r = kIOReturnVMError;
			md->complete();
		}
		md->release();
		if (r != kIOReturnSuccess)
			return r;
		done += n;
	}
	return kIOReturnSuccess;
}

} // namespace

// IOKit/IOMessage.h defines the will-power-off and will-restart messages
// delivered by RootDomain.h's registerPrioritySleepWakeInterest().  This is
// the same shutdown boundary used by xnu's GPU drivers; it is deliberately
// independent of the optional rdna4-pm user-client power table.
IOReturn RDNA4Compute::systemPowerMessage(void *target, void *, UInt32 messageType,
                                           IOService *, void *, vm_size_t) {
        auto *self = static_cast<RDNA4Compute *>(target);
        if (self && (messageType == kIOMessageSystemWillPowerOff ||
                     messageType == kIOMessageSystemWillRestart))
                self->quiesceForShutdown(messageType == kIOMessageSystemWillRestart ?
                                         "system restart" : "system power off");
        return kIOReturnSuccess;
}

void RDNA4Compute::registerShutdownInterest() {
        if (shutdownInterest)
                return;
        shutdownInterest = registerPrioritySleepWakeInterest(systemPowerMessage, this);
        CLOG("quiesce: shutdown interest %s",
             shutdownInterest ? "registered" : "unavailable");
}

void RDNA4Compute::defensiveStart() {
        if (!env.pci || !env.disc)
                return;
        // Survey every producer before writing any engine register.  A cold
        // card reports reset values (including zero), which is not evidence
        // that an engine is running; only positive activity justifies the
        // defensive shutdown below.
        const uint32_t ih = rd(IpDiscovery::HwOsssys, kQuiesceIhRbCntl);
        uint32_t sdmaRb[GfxReg::kSdmaInstances] {};
        uint32_t sdmaMcu[GfxReg::kSdmaInstances] {};
        for (uint32_t instance = 0; instance < GfxReg::kSdmaInstances; instance++) {
                sdmaRb[instance] = rd(IpDiscovery::HwGc, sdma(instance, SdmaQ0RbCntl));
                sdmaMcu[instance] = rd(IpDiscovery::HwGc, sdma(instance, SdmaMcuCntl));
        }
        // Reset values are not evidence that the CP is running.  In
        // particular, do not touch GRBM_GFX_CNTL on a cold card: the RLC
        // survey must first show a live CP by one of its positive indicators.
        const bool cpCanRun =
                (sv.rlcBootload != kQuiesceBad && (sv.rlcBootload & kRlcBootComplete)) ||
                (sv.mecPc != kQuiesceBad && sv.mecPc != 0) ||
                (sv.mePc != kQuiesceBad && sv.mePc != 0) ||
                (sv.rlcCntl != kQuiesceBad && (sv.rlcCntl & kRlcEnableF32));
        if (!cpCanRun)
                CLOG("quiesce: defensive start skipped CP/HQD survey; RLC/CP is not running");
        bool hqdActive[2][4] {};   // GC 12.0.x: 2 MEC pipes x 4 queues (gfx_v12_0.c:1415-1423)
        uint32_t hqdVmid[2][4] {};
        uint32_t gfxActive = kQuiesceBad;
        uint32_t me = kQuiesceBad;
        uint32_t mec = kQuiesceBad;
        if (cpCanRun) {
                for (uint32_t pipe = 0; pipe < 2; pipe++) {
                        for (uint32_t queue = 0; queue < 4; queue++) {
                                grbmSelect(1, pipe, queue, 0);
                                const uint32_t active = rdGc(CpHqdActive);
                                hqdActive[pipe][queue] = active != kQuiesceBad && (active & 1);
                                hqdVmid[pipe][queue] = rdGc(CpHqdVmid) & 0xf;
                        }
                }
                grbmSelect(0, 0, 0, 0);
                gfxActive = rdGc(CpRbActive);
                me = rdGc(CpMeCntl);
                mec = rdGc(CpMecRs64Cntl);
        }
        const bool inheritedGfx = cpCanRun && gfxActive != kQuiesceBad && (gfxActive & 1);
        bool inheritedHqd = false;
        for (uint32_t pipe = 0; pipe < 2; pipe++)
                for (uint32_t queue = 0; queue < 4; queue++)
                        inheritedHqd |= hqdActive[pipe][queue];

        bool found = ih != kQuiesceBad &&
                     (ih & (kQuiesceIhEnable | kQuiesceIhIntr | kQuiesceIhWptrWriteback));
        for (uint32_t instance = 0; instance < GfxReg::kSdmaInstances; instance++)
                found |= sdmaRb[instance] != kQuiesceBad && (sdmaRb[instance] & kSdmaRbEnable);
        found |= inheritedHqd || inheritedGfx;

        if (ih != kQuiesceBad && (ih & (kQuiesceIhEnable | kQuiesceIhIntr | kQuiesceIhWptrWriteback))) {
                CLOG("quiesce: defensive start disabling inherited IH RB_CNTL 0x%08x", ih);
                wr(IpDiscovery::HwOsssys, kQuiesceIhRbCntl,
                   ih & ~(kQuiesceIhEnable | kQuiesceIhIntr | kQuiesceIhWptrWriteback));
        }
        for (uint32_t instance = 0; instance < GfxReg::kSdmaInstances; instance++) {
                const uint32_t rb = sdmaRb[instance];
                if (rb == kQuiesceBad || !(rb & kSdmaRbEnable))
                        continue;
                const uint32_t mcu = sdmaMcu[instance];
                CLOG("quiesce: defensive start disabling inherited SDMA%u RB 0x%08x MCU 0x%08x",
                     instance, rb, mcu);
                wr(IpDiscovery::HwGc, sdma(instance, SdmaQ0RbCntl),
                   rb & ~(kSdmaRbEnable | kSdmaRbRptrWriteback));
                wr(IpDiscovery::HwGc, sdma(instance, SdmaQ0Doorbell), 0);
                if (mcu != kQuiesceBad)
                        wr(IpDiscovery::HwGc, sdma(instance, SdmaMcuCntl), mcu | kSdmaMcuHalt);
        }
        if (cpCanRun) {
                for (uint32_t pipe = 0; pipe < 2; pipe++) {
                        for (uint32_t queue = 0; queue < 4; queue++) {
                                if (!hqdActive[pipe][queue])
                                        continue;
                                const uint32_t vmid = hqdVmid[pipe][queue];
                                grbmSelect(1, pipe, queue, vmid);
                                CLOG("quiesce: defensive start draining HQD ME1 pipe%u queue%u VMID%u",
                                     pipe, queue, vmid);
                                wr(IpDiscovery::HwGc, CpHqdDequeueReq, 1);
                                for (uint32_t us = 0; us < 100000 && (rdGc(CpHqdActive) & 1); us += 10)
                                        IODelay(10);
                                if (rdGc(CpHqdActive) & 1)
                                        CLOG("quiesce: defensive HQD pipe%u queue%u VMID%u did not drain",
                                             pipe, queue, vmid);
                                wr(IpDiscovery::HwGc, CpHqdDequeueReq, 0);
                        }
                }
                grbmSelect(0, 0, 0, 0);
        }
        if (inheritedGfx || inheritedHqd) {
                CLOG("quiesce: defensive start halting inherited GFX/MEC CP_RB_ACTIVE 0x%08x",
                     gfxActive);
                if (me != kQuiesceBad)
                        wr(IpDiscovery::HwGc, CpMeCntl, me | kCpMePfpHalt | kCpMeMeHalt);
                if (inheritedHqd && mec != kQuiesceBad)
                        wr(IpDiscovery::HwGc, CpMecRs64Cntl, mec | kRs64Halt);
        }
        if (found && (env.pci->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster)) {
                CLOG("quiesce: defensive start clearing inherited PCI bus master last");
                env.pci->setBusMasterEnable(false);
        }
        if (!found)
                CLOG("quiesce: defensive start found no inherited activity; PCI bus master untouched");
}

void RDNA4Compute::quiesceForShutdown(const char *why) {
        bool alreadyQuiesced = false;
        if (rtLock) {
                IOLockLock(rtLock);
                alreadyQuiesced = __atomic_load_n(&shutdownQuiesced, __ATOMIC_ACQUIRE);
                if (!alreadyQuiesced) {
                        __atomic_store_n(&shutdownQuiesced, true, __ATOMIC_RELEASE);
                        rtReady = false;
                }
                IOLockUnlock(rtLock);
        } else {
                alreadyQuiesced = __atomic_load_n(&shutdownQuiesced, __ATOMIC_ACQUIRE);
                __atomic_store_n(&shutdownQuiesced, true, __ATOMIC_RELEASE);
        }
        if (alreadyQuiesced)
                return;
        CLOG("quiesce: begin %s", why ? why : "shutdown");
        rdna4Step("quiesce: waiting for the bring-up");

        // Do not tear down MMIO while a bring-up stage is using it. The
        // bring-up thread checks the flag between every stage and wakes this
        // waiter when it has stopped. A stuck stage is bounded so shutdown
        // still reaches the final Bus Master gate.
        if (rtLock) {
                uint64_t span = 0;
                nanoseconds_to_absolutetime(2000000000ull, &span);
                const uint64_t deadline = mach_absolute_time() + span;
                IOLockLock(rtLock);
                while (bringupRunning && mach_absolute_time() < deadline)
                        IOLockSleepDeadline(rtLock, &bringupRunning, deadline, THREAD_UNINT);
                if (bringupRunning)
                        CLOG("quiesce: bring-up did not stop within 2 s; continuing bounded shutdown");
                IOLockUnlock(rtLock);
        }
        if (!env.pci || !env.disc) {
                stopPresentationTimer();
                CLOG("quiesce: no GPU environment; complete");
                return;
        }

        // amdgpu fini order: interrupt producers, every HQD/MEC, GFX, SDMA,
        // presentation work, then the PCI bus-master gate last. Each poll is
        // bounded so a broken engine cannot hold system restart indefinitely.
        // W27: GFXOFF is lifted before the first GC access of the quiesce (this also clears
        // the persistent flag). If it cannot be lifted every GC access below is dropped.
        bootQueueLive = false;
        gcSnapValid = false;
        rdna4Step("quiesce: lifting GFXOFF (gcWake)");
        gcWake(0xfffffffeu);
        rdna4Step("quiesce: interrupts off");
        if (gcState == kGcHold)
                CLOG("quiesce: GFXOFF could not be lifted; the GC quiesce steps are dropped and engines may keep running");
        if (ihActive)
                ihStop();
        const uint32_t ih = rd(IpDiscovery::HwOsssys, kQuiesceIhRbCntl);
        wr(IpDiscovery::HwOsssys, kQuiesceIhRbCntl,
           ih & ~(kQuiesceIhEnable | kQuiesceIhIntr | kQuiesceIhWptrWriteback));
        wr(IpDiscovery::HwGc, CpMe1Pipe0IntCntl,
           rd(IpDiscovery::HwGc, CpMe1Pipe0IntCntl) & ~kCpTimeStampIntEnable);
        wr(IpDiscovery::HwGc, CpMe1Pipe1IntCntl,
           rd(IpDiscovery::HwGc, CpMe1Pipe1IntCntl) & ~kCpTimeStampIntEnable);

        rdna4Step("quiesce: restoring the desktop");
        // Restore the desktop while the display engine still has a valid
        // source surface. Pending client presents are completed as aborted by
        // restorePresentationLocked; simply dropping them would leave the
        // user's last frame latched across restart.
        if (rtLock) {
                IOLockLock(rtLock);
                if (presentActive)
                        CLOG("quiesce: present active; restoring desktop before reset");
                (void)restorePresentationLocked("shutdown");
                IOLockUnlock(rtLock);
        }
        stopPresentationTimer();

        auto drain = [this](uint32_t pipe, uint32_t queue, uint32_t vmid) {
                grbmSelect(1, pipe, queue, vmid);
                if (!(rdGc(CpHqdActive) & 1))
                        return;
                CLOG("quiesce: dequeue HQD ME1 pipe%u queue%u VMID%u", pipe, queue, vmid);
                wr(IpDiscovery::HwGc, CpHqdDequeueReq, 1);
                for (uint32_t us = 0; us < 100000 && (rdGc(CpHqdActive) & 1); us += 10)
                        IODelay(10);
                if (rdGc(CpHqdActive) & 1)
                        CLOG("quiesce: HQD pipe%u queue%u VMID%u drain timed out; continuing",
                             pipe, queue, vmid);
                wr(IpDiscovery::HwGc, CpHqdDequeueReq, 0);
        };
        if (rtLock) {
                IOLockLock(rtLock);
        }
        rdna4Step("quiesce: draining HQDs");
        drain(0, 0, 0);
        for (const RtClient &client : clients)
                if (client.active)
                        drain(client.pipe, client.queue, client.vmid);
        grbmSelect(0, 0, 0, 0);
        wr(IpDiscovery::HwGc, CpMecRs64Cntl,
           rd(IpDiscovery::HwGc, CpMecRs64Cntl) | kRs64Halt);
        wr(IpDiscovery::HwGc, CpMeCntl,
           rd(IpDiscovery::HwGc, CpMeCntl) | kCpMePfpHalt | kCpMeMeHalt);

        for (uint32_t instance = 0; instance < GfxReg::kSdmaInstances; instance++) {
                const auto rb = sdma(instance, SdmaQ0RbCntl);
                const auto mcu = sdma(instance, SdmaMcuCntl);
                wr(IpDiscovery::HwGc, rb, rd(IpDiscovery::HwGc, rb) &
                   ~(kSdmaRbEnable | kSdmaRbRptrWriteback));
                wr(IpDiscovery::HwGc, sdma(instance, SdmaQ0Doorbell), 0);
                wr(IpDiscovery::HwGc, mcu, rd(IpDiscovery::HwGc, mcu) | kSdmaMcuHalt);
        }
        wr(IpDiscovery::HwGc, sdma(0, SdmaCntl),
           rd(IpDiscovery::HwGc, sdma(0, SdmaCntl)) & ~1u);
        if (rtLock)
                IOLockUnlock(rtLock);

        rdna4Step("quiesce: DMA teardown");
        // dmaTeardown clears the AGP aperture before releasing its memory and
        // clears PCI Command.BusMaster only here, after all producers stopped.
        dmaTeardown(why ? why : "system shutdown");
        if (env.pci && (env.pci->configRead16(kIOPCIConfigCommand) & kIOPCICommandBusMaster)) {
                CLOG("quiesce: bus master remained set; clearing it as final gate");
                env.pci->setBusMasterEnable(false);
        }
        CLOG("quiesce: complete %s", why ? why : "shutdown");
}

void RDNA4Compute::publishRuntime(uint32_t stage) {
	if (!initRuntimeHeap()) {
		RLOG("not published: %s", !rtLock ? "no lock" : "no room for a heap in the pool");
		publishResult("runtime", "FAIL runtime heap");
		return;
	}
	IOLockLock(rtLock);
	// After a sleep that kept the clients: their memory back first (else discarded, and the heaps made anew).
	if (sleepKept && !sleepRestoreLocked() && !initRuntimeHeap()) {
		IOLockUnlock(rtLock);
		RLOG("not published: no heap after the discarded wake");
		publishResult("runtime", "FAIL runtime heap");
		return;
	}
	rtStage = stage;
	rtReady = true;
	IOLockUnlock(rtLock);
	mesBootArm();   // rdna4-mes: MES and its clients' queues, at boot and after each wake (a sleep halts it)
	if (rtService) {
		// Wake re-bring-up keeps the original IOService and its user clients;
		// only the hardware/runtime state was rebuilt.
		rtService->setProperty("HeapBytes", devHeap.size() ? devHeap.size() : heap.size(), 64);
		rtService->setProperty("DMA", dmaReady);
		rtService->setProperty("Scratch", vmEnabled && scratchEngines());   // RDNA4_FLAG_SCRATCH, for air2amdgpu --serve
		if (__atomic_load_n(&resumePending, __ATOMIC_ACQUIRE)) {
			resumed = true;
			__atomic_store_n(&powerSleeping, false, __ATOMIC_RELEASE);
			powerSleepClear();
		}
		RLOG("user-space runtime up again: %s", RDNA4_COMPUTE_SERVICE);
		publishResult("runtime", "PASS service ready");
		return;
	}

	auto *svc = OSTypeAlloc(RDNA4ComputeService);
	if (!svc || !svc->init()) {
		OSSafeReleaseNULL(svc);
		RLOG("not published: could not create the service");
		publishResult("runtime", "FAIL service allocation");
		return;
	}
	svc->compute = this;
	gComputeService = svc;
	svc->setProperty("IOUserClientClass", "IOAccelRDNA4ComputeClient");   // RDNA4ComputeClient (userclient.hpp)
	svc->setProperty("ABI", static_cast<uint64_t>(RDNA4_COMPUTE_ABI), 32);
	svc->setProperty("HeapBytes", devHeap.size() ? devHeap.size() : heap.size(), 64);
	svc->setProperty("DMA", dmaReady);
	// RDNA4_FLAG_SCRATCH without a client: air2amdgpu --serve (the paravirtual host's translator) reads it to translate kernels that need
	// scratch, which the host hands to the runtime's dispatch (batchDispatch)
	svc->setProperty("Scratch", vmEnabled && scratchEngines());
	if (!svc->attach(env.pci)) {
		svc->release();
		RLOG("not published: could not attach to the GPU");
		publishResult("runtime", "FAIL service attach");
		return;
	}
	if (requestedPowerManagement()) {
		if (!svc->registerPowerManagement(env.pci)) {
			RLOG("not published: power management registration failed");
			svc->terminate();
			svc->release();
			publishResult("runtime", "FAIL power management registration");
			return;
		}
	} else {
		RLOG("power management disabled (rdna4-pm=1 required)");
	}
	svc->registerService();
	rtService = svc;             // the registry keeps it
	svc->release();
	if (dmaReady)
		RLOG("user-space runtime up: %s, DMA transfers, %llu MiB of VRAM for buffers at MC 0x%llx",
		     RDNA4_COMPUTE_SERVICE, devHeap.size() >> 20, vramMc(devHeap.base()));
	else
		RLOG("user-space runtime up: %s, CPU transfers, heap %llu MiB at MC 0x%llx",
		     RDNA4_COMPUTE_SERVICE, heap.size() >> 20, poolMc(kHeapOffset));
	publishResult("runtime", "PASS service ready");
	if (featureAllowed("flip")) {
		if (!initPresentationTimer())
			RLOG("present async disabled: no runtime work-loop timer");
		else
			RLOG("present timer installed: rdna4-flip is enabled");
	} else {
		RLOG("present selectors/timer disabled: rdna4-flip is not enabled");
	}
}

/* Per-client accounting (rdna4-vmshared=2): one client cannot take the global tables. */
bool RDNA4Compute::clientOverQuota(const void *owner, bool program) const {
	if (vmShared != 2)
		return false;
	const RtClient *c = clientFor(owner);
	if (!c)
		return false;
	return program ? c->programCount >= kClientPrograms : c->bufferCount >= kClientBuffers;
}

RDNA4Compute::RtBuffer *RDNA4Compute::bufferFor(const void *owner, uint64_t handle) {
	uint32_t slot;
	uint16_t gen;
	if (!owner || !slotOf(handle, bufferCap(), slot, gen))
		return nullptr;
	RtBuffer &b = buffers[slot];
	return b.owner == owner && b.gen == gen ? &b : nullptr;
}

RDNA4Compute::RtProgram *RDNA4Compute::programFor(const void *owner, uint64_t handle) {
	uint32_t slot;
	uint16_t gen;
	if (!owner || !slotOf(handle, programCap(), slot, gen))
		return nullptr;
	RtProgram &p = programs[slot];
	return p.owner == owner && p.gen == gen ? &p : nullptr;
}

RDNA4Compute::RtClient *RDNA4Compute::clientFor(const void *owner) {
	if (!owner)
		return nullptr;
	for (uint32_t i = 0; i < activeClientHighWater; i++)
		if (clients[i].active && clients[i].owner == owner)
			return &clients[i];
	return nullptr;
}

const RDNA4Compute::RtClient *RDNA4Compute::clientFor(const void *owner) const {
	if (!owner)
		return nullptr;
	for (uint32_t i = 0; i < activeClientHighWater; i++)
		if (clients[i].active && clients[i].owner == owner)
			return &clients[i];
	return nullptr;
}

/* Without rdna4-vm every connection still has a client record (W9 tracks
 * aborted clients across sleep), but no page tables or queue: only paths
 * that map memory or use the client's queue ask for this one. */
RDNA4Compute::RtClient *RDNA4Compute::vmClientFor(const void *owner) {
	RtClient *c = clientFor(owner);
	return vmEnabled && c && hasTables(*c) ? c : nullptr;
}

IOReturn RDNA4Compute::ownerStateLocked(const void *owner) const {
	if (!rtReady)
		return kIOReturnNotReady;
	if (const RtClient *c = clientFor(owner))
		return c->aborted ? kIOReturnAborted : kIOReturnSuccess;
	return kIOReturnSuccess;
}

uint32_t RDNA4Compute::findFreeBufferSlot() const {
	const uint32_t cap = bufferCap();
	const uint32_t start = bufferNextHint < cap ? bufferNextHint : 0;
	for (uint32_t i = start; i < cap; i++)
		if (!buffers[i].owner)
			return i;
	for (uint32_t i = 0; i < start; i++)
		if (!buffers[i].owner)
			return i;
	return cap;
}

RDNA4Compute::RtBuffer *RDNA4Compute::findClientIbBuffer(RtClient &c, const void *owner, uint64_t ibVa, uint64_t ibBytes) {
	auto contains = [&](const RtBuffer &b) {
		return b.owner == owner && (b.device || b.host) && b.va && ibVa >= b.va &&
		       ibVa - b.va <= b.bytes && ibBytes <= b.bytes - (ibVa - b.va);
	};
	auto promote = [&](uint32_t mruIdx, uint32_t bufIdx) {
		for (uint32_t k = mruIdx; k > 0; k--)
			c.ibSlots[k] = c.ibSlots[k - 1];
		c.ibSlots[0] = bufIdx;
	};
	for (uint32_t m = 0; m < RtClient::kIbMruSlots; m++) {
		const uint32_t s = c.ibSlots[m];
		if (s < kBufferSlots && contains(buffers[s])) {
			if (m > 0)
				promote(m, s);
			return &buffers[s];
		}
	}
	const uint32_t cap = bufferCap();
	for (uint32_t i = 0; i < cap; i++) {
		if (contains(buffers[i])) {
			promote(RtClient::kIbMruSlots - 1, i);
			return &buffers[i];
		}
	}
	return nullptr;
}

void RDNA4Compute::markClientActive(uint32_t slot) {
	clients[slot].active = true;
	if (slot + 1 > activeClientHighWater)
		activeClientHighWater = slot + 1;
}

void RDNA4Compute::releaseClientSlot(RtClient &c) {
	c = RtClient {};
	while (activeClientHighWater > 0 && !clients[activeClientHighWater - 1].active)
		activeClientHighWater--;
}

void RDNA4Compute::classifyClientGfx(RtClient &c, const char *name) {
	c.gfxIsKernel = !strcmp(name, "kernel_task");
	c.gfxQueue = strcmp(name, "WindowServer") && !c.gfxIsKernel ? 1 : 0;
	c.gfxQueueChosen = true;
}

/* ---- sparse page tables (rdna4-vmshared=2; ptpages.hpp) ------------------------------------------------ */

bool RDNA4Compute::sparseAllocChunk(void *ctx, uint64_t &off) {
	return static_cast<RDNA4Compute *>(ctx)->devHeap.alloc(PtPages::kChunkPages * PtPages::kPageBytes, off);
}

void RDNA4Compute::sparseFreeChunk(void *ctx, uint64_t off) {
	static_cast<RDNA4Compute *>(ctx)->devHeap.free(off);
}

/* Modes 0/1: the shadow entry at logical byte offset `off` of the client's contiguous table image (GpuVmTable::legacyEntry / legacyPhys, which the host
 * test compares against the pre-S8 code). Sparse clients never come through here: they use the tree below. */
uint64_t *RDNA4Compute::ptEntry(RtClient &c, uint64_t off) {
	return GpuVmTable::legacyEntry(c.tableShadow, off);
}

bool RDNA4Compute::ptPhys(RtClient &c, uint64_t off, uint64_t &phys) {
	phys = GpuVmTable::legacyPhys(c.rootPhys, off);
	return true;
}

/* ---- the tree (rdna4-vmshared=2) ---- */

uint64_t *RDNA4Compute::sparseAllocShadow(void *ctx) {
	auto *self = static_cast<RDNA4Compute *>(ctx);
	if (self->sparseShadowPages >= kSparseShadowMax)
		return nullptr;
	auto *mem = static_cast<uint64_t *>(IOMalloc(0x1000));
	if (!mem)
		return nullptr;
	bzero(mem, 0x1000);
	self->sparseShadowPages++;
	return mem;
}

void RDNA4Compute::sparseFreeShadow(void *ctx, uint64_t *page) {
	auto *self = static_cast<RDNA4Compute *>(ctx);
	IOFree(page, 0x1000);
	if (self->sparseShadowPages)
		self->sparseShadowPages--;
}

bool RDNA4Compute::sparsePhysOf(void *ctx, uint64_t heapOffset, uint64_t &physical) {
	auto *self = static_cast<RDNA4Compute *>(ctx);
	return self->gpuPhysical(self->vramMc(heapOffset), physical);
}

bool RDNA4Compute::treePageThunk(void *ctx, uint32_t level, uint64_t key, bool create, uint64_t *&entries, uint64_t &phys, uint32_t &id) {
	auto *t = static_cast<TreeCtx *>(ctx);
	PtPages::Page page;
	if (!t->c->sp->s.get(t->self->sparseHost(), level, key, create, page))
		return false;
	entries = page.entries;
	phys = page.phys;
	id = page.id;
	return true;
}

void RDNA4Compute::treeDirtyThunk(void *ctx, uint32_t id) {
	auto *t = static_cast<TreeCtx *>(ctx);
	t->c->sp->s.markDirty(id);
}

/* Dirty shadow pages go to their VRAM pages in batches of up to 64 (256 KiB in staging, 518 dwords in the 1024-dword SDMA ring).
 * Pages are temporarily cleaned during collection so nextDirty() advances, and re-marked dirty if emission or SDMA wait fails. */
bool RDNA4Compute::sparseSync(RtClient &c) {
	if (!c.sp || !poolCpu || !devHeap.size())
		return false;
	static constexpr uint32_t kBatchMax = 64;
	uint32_t batchIds[kBatchMax];
	uint32_t id = 0;
	uint64_t *shadow = nullptr, heapOffset = 0;
	while (c.sp->s.nextDirty(id, shadow, heapOffset)) {
		(void)gcEnsureAwake(0xfffffff3u);
		uint32_t count = 0;
		bool emitOk = true;
		do {
			const uint32_t stageOff = kVmTableStage + count * 0x1000;
			memcpy(poolWc + stageOff, shadow, 0x1000);
			uint32_t pkt[Sdma::kCopyDwords];
			if (!Sdma::copyLinear(pkt, poolMc(stageOff), vramMc(heapOffset), 0x1000) ||
			    !sdmaRing.emit(pkt, Sdma::kCopyDwords)) {
				emitOk = false;
				batchIds[count++] = id;
				break;
			}
			batchIds[count++] = id;
			c.sp->s.clean(id);
		} while (count < kBatchMax && c.sp->s.nextDirty(id, shadow, heapOffset));

		__builtin_ia32_sfence();
		(void)*reinterpret_cast<volatile uint32_t *>(poolCpu + kVmTableStage);
		flushHdp();

		if (!emitOk || !sdmaCommitAndWait(2000)) {
			for (uint32_t i = 0; i < count; i++)
				c.sp->s.markDirty(batchIds[i]);
			RLOG("vmid %u: sparse page-table SDMA sync failed (%u page(s), first page %u)", c.vmid, count, batchIds[0]);
			return false;
		}
	}
	return true;
}

/* The root (always the first page, so id 0) is the client's page directory; nothing below it exists until a mapping needs it. */
bool RDNA4Compute::sparseOpen(RtClient &c, uint32_t quotaPages) {
	c.sp = static_cast<SparseTables *>(IOMalloc(sizeof(SparseTables)));
	if (!c.sp)
		return false;
	bzero(c.sp, sizeof(SparseTables));
	c.sp->s.init(quotaPages);
	PtPages::Page root;
	uint64_t *shadow = nullptr, heapOffset = 0;
	if (!c.sp->s.get(sparseHost(), 0, 0, true, root) || root.id != 0 || !c.sp->s.pageAt(0, shadow, heapOffset)) {
		sparseTeardown(c, false);
		return false;
	}
	c.rootMc = vramMc(heapOffset);
	c.rootPhys = root.phys;
	if (!sparseSync(c)) {
		sparseTeardown(c, true);
		return false;
	}
	return true;
}

/* Give a sparse client's table memory back. With clearVram the VRAM pages are first overwritten with zeros (a stale PTE page must not be
 * readable through a reused chunk); after a resume the VRAM is gone and only the host memory is freed. */
void RDNA4Compute::sparseTeardown(RtClient &c, bool clearVram) {
	if (!c.sp)
		return;
	if (clearVram) {
		for (uint32_t id = 0; id < c.sp->s.idCount(); id++) {
			uint64_t *shadow = nullptr, heapOffset = 0;
			if (!c.sp->s.pageAt(id, shadow, heapOffset))
				continue;
			bzero(shadow, 0x1000);
			c.sp->s.markDirty(id);
		}
		(void)sparseSync(c);
	}
	c.sp->s.releaseAll(sparseHost(), clearVram);
	IOFree(c.sp, sizeof(SparseTables));
	c.sp = nullptr;
	c.rootMc = c.rootPhys = 0;
}

uint64_t *RDNA4Compute::ptEntryThunk(void *ctx, uint64_t off) {
	auto *p = static_cast<PtCtx *>(ctx);
	return p->self->ptEntry(*p->c, off);
}

bool RDNA4Compute::ptPhysThunk(void *ctx, uint64_t off, uint64_t &phys) {
	auto *p = static_cast<PtCtx *>(ctx);
	return p->self->ptPhys(*p->c, off, phys);
}

bool RDNA4Compute::vmMap(RtClient &c, uint64_t va, uint64_t mc, uint64_t bytes, bool executable, bool dcc) {
	if (!poolCpu || !hasTables(c) || !bytes || (va & (GpuVm::kPageBytes - 1)) ||
	    (mc & (GpuVm::kPageBytes - 1)))
		return false;
	uint64_t physical = 0;
	if (!gpuPhysical(mc, physical))
		return false;
	if (bytes > ~0ull - (GpuVm::kPageBytes - 1))
		return false;   // the round-up would wrap (to a small size that passes the checks below)
	const uint64_t end = va + ((bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1));
	if (end < va || end > GpuVm::kVaEnd)
		return false;
	if (c.sp) {
		/* Sparse tables: GpuVmTable::treeMapVram creates the directories and PT pages the range needs; the pages it changed are synced. */
		TreeCtx tc { this, &c };
		const GpuVmTable::Tree tree { treePageThunk, treeDirtyThunk, &tc };
		if (!GpuVmTable::treeMapVram(tree, vmPolicy(), va, end, physical, executable, dcc)) {
			/* treeMapVram clears any prefix it installed in the shadow. Sync
			 * that rollback too, or VRAM may retain a partial mapping. */
			if (!sparseSync(c))
				RLOG("vmid %u: failed to sync sparse VRAM-map rollback", c.vmid);
			return false;
		}
		if (sparseSync(c))
			return true;

		/* The shadow map is complete, but a failed SDMA may have copied only
		 * some of its page-table pages. This VA came from vaTake(), so it is a
		 * fresh allocation, not an existing mapping to preserve. Clear the
		 * whole range and push that rollback before reporting map failure. */
		RLOG("vmid %u: sparse VRAM-map sync failed; rolling back VA 0x%llx-0x%llx",
		     c.vmid, va, end);
		GpuVmTable::treeUnmap(tree, va, end);
		if (!sparseSync(c))
			RLOG("vmid %u: sparse VRAM-map rollback sync also failed; dirty pages retained for retry", c.vmid);
		return false;
	}
	/* The entries are written by GpuVmTable::mapVram (src/gpuvmtable.cpp): the pre-S8 loop, byte-compared against the old code by the host test. */
	PtCtx ctx { this, &c };
	const GpuVmTable::Access access { ptEntryThunk, ptPhysThunk, &ctx };
	GpuVmTable::Span span;
	if (!GpuVmTable::mapVram(access, vmPolicy(), kVmTableBytes, va, end, physical, executable, span, dcc))
		return false;
	/* The root, PDB1, and the PDB0 entry that points at the PT all have to
	 * reach VRAM before the queue can walk this mapping. */
	/* The root and directory pages when a PDE was written (the first mapping in a 2 MiB range: once written, a PDE stays), then the leaf
	 * pages the span touched in one copy: each sync is an SDMA job, and its round trip, not its size, is what a mapping costs. */
	if (c.tableCpu)
		return span.firstPt != ~0ull && vmSyncCpu(c, va, end);
	return span.firstPt != ~0ull &&
	       (!span.directories || (vmTableSync(c, 0, 0x3000) &&
	                              vmTableSync(c, GpuVmTable::kDenseUpperPdb0, GpuVmTable::kDenseUpperPt - GpuVmTable::kDenseUpperPdb0))) &&
	       vmTableSync(c, static_cast<uint32_t>(span.firstPt), static_cast<uint32_t>(span.lastPt - span.firstPt + 0x1000));
}

bool RDNA4Compute::vmMapHost(RtClient &c, uint64_t va, const uint64_t *pageBuses,
                             uint64_t bytes, bool executable, bool readOnly) {
	if (!poolCpu || !hasTables(c) || !pageBuses || !bytes ||
	    (va & (GpuVm::kPageBytes - 1)))
		return false;
	const uint64_t mapped = (bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1);
	const uint64_t end = va + mapped;
	if (mapped < bytes || end < va || end > GpuVm::kVaEnd)
		return false;
	if (c.sp) {
		TreeCtx tc { this, &c };
		const GpuVmTable::Tree tree { treePageThunk, treeDirtyThunk, &tc };
		if (!GpuVmTable::treeMapHost(tree, vmPolicy(), va, end, pageBuses, executable, readOnly)) {
			/* Flush the rollback as well as the successful path: a prefix PTE
			 * may already have reached VRAM before a later allocation failed. */
			if (!sparseSync(c))
				RLOG("vmid %u: failed to sync sparse host-map rollback", c.vmid);
			return false;
		}
		return sparseSync(c);
	}
	PtCtx ctx { this, &c };
	const GpuVmTable::Access access { ptEntryThunk, ptPhysThunk, &ctx };
	GpuVmTable::Span span;
	if (!GpuVmTable::mapHost(access, vmPolicy(), kVmTableBytes, va, end, pageBuses, executable, span, readOnly))
		return false;
	/* The root and directory pages when a PDE was written (the first mapping in a 2 MiB range: once written, a PDE stays), then the leaf
	 * pages the span touched in one copy: each sync is an SDMA job, and its round trip, not its size, is what a mapping costs. */
	if (c.tableCpu)
		return span.firstPt != ~0ull && vmSyncCpu(c, va, end);
	return span.firstPt != ~0ull &&
	       (!span.directories || (vmTableSync(c, 0, 0x3000) &&
	                              vmTableSync(c, GpuVmTable::kDenseUpperPdb0, GpuVmTable::kDenseUpperPt - GpuVmTable::kDenseUpperPdb0))) &&
	       vmTableSync(c, static_cast<uint32_t>(span.firstPt), static_cast<uint32_t>(span.lastPt - span.firstPt + 0x1000));
}

bool RDNA4Compute::initRuntimeHeap() {
	if (!rtLock || !poolCpu || pool.size <= kHeapOffset)
		return false;
	// Heaps kept across a sleep (sleepKept) still need the wake's DMA; a heap discarded after a failed restore is made anew.
	if (heap.size() && (dmaReady || !sleepKept))
		return true;
	/* DMA first: its self-test drives SDMA directly, before any client can;
	 * then the interrupts (W1), off for one boot if the last one hung in
	 * "ih: ...". */
	const bool dmaNew = !dmaReady && dmaInit();
	if (dmaReady && !devHeap.size())
		devHeapInit();
	if (dmaNew) {
		faultPageToSystem();
		if (featureAllowed("ih"))
			ihInit();
	}
	if (!heap.size()) {
		heap.init(kHeapOffset, pool.size - kHeapOffset, 4096, heapMap, sizeof(heapMap));
		n48nKeep();   // after a sleep: pool memory a process still maps stays out of the new heap
	}
	return heap.size() != 0;
}

void RDNA4Compute::vmUnmap(RtClient &c, uint64_t va, uint64_t bytes, bool deferSparseSync) {
	if (!poolCpu || !hasTables(c) || !bytes || va & (GpuVm::kPageBytes - 1) || bytes > ~0ull - (GpuVm::kPageBytes - 1))
		return;   // (the last: the round-up would wrap)
	c.tlbSeq++;      /* a removed PTE: the next job on any VMID this client owns flushes first (amdgpu's tlb_seq) */
	const uint64_t end = va + ((bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1));
	if (c.sp) {
		TreeCtx tc { this, &c };   // treeUnmap never backs a page just to clear a PTE in it
		const GpuVmTable::Tree tree { treePageThunk, treeDirtyThunk, &tc };
		GpuVmTable::treeUnmap(tree, va, end);
		if (!deferSparseSync && !sparseSync(c))
			RLOG("vmid %u: page-table unmap sync failed", c.vmid);
		if (!deferSparseSync && c.mesSlot >= 0 && c.mesTlbSeq != c.tlbSeq) {
			mesTlbFlushLocked();   // M4b: MES's VMIDs are not flushed at a pool grab
			c.mesTlbSeq = c.tlbSeq;
		}
		return;
	}
	PtCtx ctx { this, &c };
	const GpuVmTable::Access access { ptEntryThunk, ptPhysThunk, &ctx };
	GpuVmTable::Span span;
	GpuVmTable::unmap(access, kVmTableBytes, va, end, span);
	if (span.firstPt != ~0ull && c.tableCpu)
		(void)vmSyncCpu(c, va, end);
	else if (span.firstPt != ~0ull && !vmTableSync(c, static_cast<uint32_t>(span.firstPt), static_cast<uint32_t>(span.lastPt - span.firstPt + 0x1000)))
		RLOG("vmid %u: page-table unmap sync failed", c.vmid);   // one SDMA job for the span, as vmMapHost
}

/* Tables in the pool (rtPreferCpuTables): only the entries of [va, end) copied through the BAR, its PDB0 entries and its PTEs (the dense
 * layout keeps both in VA order within a GiB), then HDP flushed. Whole pages were 16 KiB of uncached BAR writes for a mapping of a few dozen pages. */
bool RDNA4Compute::vmSyncCpu(RtClient &c, uint64_t va, uint64_t end) {
	const auto *shadow = reinterpret_cast<const uint8_t *>(c.tableShadow);

	if (va < GpuVm::kVaStart || end <= va || end > GpuVm::kVaStart + GpuVmTable::kDenseVaBytes)
		return false;

	// a GiB at a time: each has its PDB0 page, and its PT pages follow on from the GiB before only from the second on
	for (uint64_t at = va; at < end;) {
		const uint64_t gibEnd = GpuVm::kVaStart + ((((at - GpuVm::kVaStart) >> 30) + 1) << 30), to = end < gibEnd ? end : gibEnd;
		const uint64_t pde = GpuVmTable::densePde(at), pdeEnd = GpuVmTable::densePde(to - 1) + 8;
		const uint64_t pte = GpuVmTable::densePte(at), pteEnd = GpuVmTable::densePte(to - 1) + 8;

		if (pteEnd > kVmTableBytes)
			return false;

		memcpy(poolWc + c.tableOffset + pde, shadow + pde, pdeEnd - pde);
		memcpy(poolWc + c.tableOffset + pte, shadow + pte, pteEnd - pte);
		at = to;
	}

	__builtin_ia32_sfence();   // the write-combined writes out before the read that posts them
	(void)*reinterpret_cast<volatile uint32_t *>(poolCpu + c.tableOffset);
	flushHdp();
	return true;
}

bool RDNA4Compute::vmTableSync(RtClient &c, uint32_t offset, uint32_t bytes) {
	if (c.sp)
		return sparseSync(c);       // the tree tracks what changed; (offset, bytes) only describe the contiguous image
	if (!hasTables(c) || offset > kVmTableBytes || bytes > kVmTableBytes - offset ||
	    !poolCpu || !devHeap.size() || offset & 0xfff || bytes & 0xfff) {
		RLOG("vmid %u: page-table sync arguments rejected (offset 0x%x bytes 0x%x)",
		     c.vmid, offset, bytes);
		return false;
	}
	if (c.tableCpu) {   // rtPreferCpuTables: written through the BAR, no SDMA job
		memcpy(poolWc + c.tableOffset + offset, reinterpret_cast<uint8_t *>(c.tableShadow) + offset, bytes);
		__builtin_ia32_sfence();
		(void)*reinterpret_cast<volatile uint32_t *>(poolCpu + c.tableOffset + offset);
		flushHdp();
		return true;
	}
	if (vmTableCpu) {
		/* W22 variant T: the table lives in the CPU-visible pool and is written
		 * by the CPU through the BAR (amdgpu_vm_cpu style), then an HDP flush. */
		memcpy(poolCpu + vmTableCpu + offset, reinterpret_cast<uint8_t *>(c.tableShadow) + offset, bytes);
		(void)*reinterpret_cast<volatile uint32_t *>(poolCpu + vmTableCpu + offset);
		flushHdp();
		return true;
	}
	/* Through the staging area 2 MiB at a time: it is 4 MiB, the table larger (the client's queue pages follow it). */
	for (uint32_t at = offset; at < offset + bytes;) {
		const uint32_t n = offset + bytes - at < (2u << 20) ? offset + bytes - at : 2u << 20;
		memcpy(poolWc + kVmTableStage, reinterpret_cast<uint8_t *>(c.tableShadow) + at, n);
		__builtin_ia32_sfence();
		(void)*reinterpret_cast<volatile uint32_t *>(poolCpu + kVmTableStage);
		flushHdp();
		uint32_t pkt[Sdma::kCopyDwords];
		if (!Sdma::copyLinear(pkt, poolMc(kVmTableStage), c.rootMc + at, n)) {
			RLOG("vmid %u: page-table COPY_LINEAR encoding failed", c.vmid);
			return false;
		}
		if (!sdmaRun(pkt, Sdma::kCopyDwords, 2000)) {
			RLOG("vmid %u: page-table SDMA sync failed (offset 0x%x bytes 0x%x)",
			     c.vmid, at, n);
			return false;
		}
		at += n;
	}
	return true;
}

// GCVM_CONTEXTn_CNTL for a client's VMID (also what MES is told to write for the VMIDs it hands out: ADD_QUEUE vm_context_cntl)
uint32_t RDNA4Compute::vmContextCntl() {
	// W42 (Linux ground truth): GCVM_CONTEXT1..15_CNTL read 0x03fffc07 under amdgpu: the fault-enable defaults are bits 10..25 (16 bits;
	// the header names only 10..23, bits 24-25 are reset defaults Linux keeps through its read-modify-write). Ours wrote 0x00fffc07.
	const uint32_t faultDefaults = ((1u << 16) - 1) << 10;
	// GC 12's layout: enable 0, depth [2:1], block size [7:4], RETRY_PERMISSION_OR_INVALID_PAGE_FAULT 8 (left 0, as
	// amdgpu has it on this card: a fault is final), the fault enables from 10 (gc_12_0_0_sh_mask.h).
	return kVmCtxEnable | (GpuVm::kDepth << 1) | ((GpuVm::kBlockSize - 9) << 4) | faultDefaults;
}

bool RDNA4Compute::vmContextInit(RtClient &c) {
	if (c.vmid < 1 || c.vmid > 15 || !c.rootPhys)
		return false;
	const uint32_t n = c.vmid - 1;
	const uint32_t cntl = vmContextCntl();
	wr(IpDiscovery::HwGc, Reg { 0, GcCtx1Cntl.dword + n }, cntl);
	wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtBaseLo.dword + 2 * n },
	   static_cast<uint32_t>(GpuVm::encodePde(c.rootPhys, GpuVm::kValid, 0)));
	wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtBaseHi.dword + 2 * n },
	   static_cast<uint32_t>(GpuVm::encodePde(c.rootPhys, GpuVm::kValid, 0) >> 32));
	wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtStartLo.dword + 2 * n }, 0);
	wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtStartHi.dword + 2 * n }, 0);
	wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtEndLo.dword + 2 * n }, 0xffffffff);
	wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtEndHi.dword + 2 * n }, 0xffff);
	return rdGc(Reg { 0, GcCtx1Cntl.dword + n }) == cntl;
}

/* Invalidate the VMID(s) the client's translations can be cached in: its fixed VMID, or (rdna4-vmshared=2) each VMID the pool has bound to it. A client with
 * none bound has nothing cached; its removed PTEs are caught by tlbSeq at its next grab (amdgpu's tlb_seq). */
bool RDNA4Compute::vmInvalidateOwned(RtClient &c, const char *tag) {
	if (vmShared != 2)
		return vmInvalidate(c.vmid, tag);
	if (c.mesSlot >= 0 && c.mesTlbSeq != c.tlbSeq) {
		mesTlbFlushLocked();
		c.mesTlbSeq = c.tlbSeq;
	}
	bool ok = true;
	for (uint32_t v = Vmid::kFirst; v <= Vmid::kLast; v++)
		if (vmPool.ownerOf(v) == reinterpret_cast<uintptr_t>(&c))
			ok &= vmInvalidate(v, tag);
	return ok;
}

bool RDNA4Compute::vmInvalidate(uint32_t vmid, const char *tag) {
	const Reg req { 0, GcInvEng0Req.dword + kGcInvEngGart }, ack { 0, GcInvEng0Ack.dword + kGcInvEngGart };
	/* gfxhub_v12_0_get_invalidate_req: legacy flush of L2 PTEs, PDE0-2 and
	 * L1 PTEs, with CLEAR_PROTECTION_FAULT_STATUS_ADDR (bit 24) left 0.
	 * Fault status is cleared through FAULT_CNTL instead (gcFaultClear). */
	const uint32_t request = (1u << vmid) | (1u << 19) | (1u << 20) | (1u << 21) | (1u << 22) |
	                         (1u << 23);
	wr(IpDiscovery::HwGc, req, request);
	for (uint32_t us = 0; us < 100000; us += 10) {
		if (rdGc(ack) & (1u << vmid))
			return true;
		IODelay(10);
	}
	RLOG("vmid %u: VM invalidate timeout (%s), REQ 0x%08x ACK 0x%08x", vmid, tag,
	     rdGc(req), rdGc(ack));
	publishResult("vm", "FAIL invalidate timeout");
	return false;
}

RDNA4Compute::DetachedHost RDNA4Compute::detachHost(RtBuffer &b) {
	DetachedHost h;
	if (!b.host)
		return h;
	h.memory = b.hostMemory;
	h.map = b.hostMap;
	h.dma = b.hostDma;
	h.imported = b.hostImported;
	b.hostMemory = nullptr;
	b.hostMap = nullptr;
	b.hostDma = nullptr;
	b.hostImported = false;
	b.hostUser = 0;
	b.host = false;
	return h;
}

void RDNA4Compute::releaseDetachedHost(DetachedHost &h) {
	if (h.map) {
		h.map->release();
		h.map = nullptr;
	}
	if (h.dma) {
		(void)h.dma->clearMemoryDescriptor();
		h.dma->release();
		h.dma = nullptr;
	}
	if (h.memory) {
		if (h.imported)   // the client's own pages, wired by rtImportHost
			h.memory->complete();
		h.memory->release();
		h.memory = nullptr;
	}
	h.imported = false;
}

void RDNA4Compute::releaseHost(RtBuffer &b) {
	DetachedHost h = detachHost(b);
	releaseDetachedHost(h);
}

/* As releaseHost, for a buffer whose unmap the GPU did not confirm: a translation it still caches may reach the pages,
 * so they and their bus mapping stay wired for the rest of the boot. Only the process loses its view of them. */
void RDNA4Compute::leakHost(RtBuffer &b) {
	if (!b.host)
		return;

	if (b.hostMap) {
		b.hostMap->release();
		b.hostMap = nullptr;
	}

	b.hostDma = nullptr;
	b.hostMemory = nullptr;
	b.hostUser = 0;
	b.host = false;
}

void RDNA4Compute::retireIbFences(RtClient &c) {
	if (!c.fenceCpu)
		return;
	const uint32_t current = *c.fenceCpu;
	uint32_t retired = 0;
	while (retired < c.ibOutstanding && fenceReached(current, c.ibFences[retired]))
		retired++;
	if (!retired)
		return;
	for (uint32_t i = retired; i < c.ibOutstanding; i++)
		c.ibFences[i - retired] = c.ibFences[i];
	c.ibOutstanding -= retired;
}

/* Boot-time proof of one translated MEC queue.  User clients never enter this
 * path: it runs before the runtime service is published. */
bool RDNA4Compute::vmBootSelfTest() {
	if (!initRuntimeHeap()) {
		publishResult("vm", "FAIL runtime heap");
		return false;
	}
	RtClient c {};
	const uint32_t vmid = 8, pipe = 0, queue = 1, doorbell = 0x1a;
	{
		/* Negative control: rdna4-vm-ispte=0 leaves bit 63 off every leaf PTE (the round 2-4
		 * encoding); the first VMID 8 access must then fault with MAPPING_ERROR (0x00800b3b). */
		uint32_t isPte = 1;
		vmIsPteOff = PE_parse_boot_argn("rdna4-vm-ispte", &isPte, sizeof(isPte)) && !isPte;
		uint32_t exec = 1;
		vmExecOff = PE_parse_boot_argn("rdna4-vm-exec", &exec, sizeof(exec)) && !exec;
		if (vmExecOff)
			RLOG("vm: rdna4-vm-exec=0: only the ring and IB pages are EXECUTABLE (negative control, "
			     "expect fault 0x00800880 on the EOP page)");
		if (vmIsPteOff)
			RLOG("vm: rdna4-vm-ispte=0: IS_PTE (bit 63) is NOT set on leaf PTEs (negative control, "
			     "expect fault 0x00800b3b)");
	}
	const uint32_t qoff = kVmQueueBase;
	/* The same client-VA layout as rtOpen: the EOP buffer, rptr report and
	 * wptr poll are addresses in the queue's VMID, as KFD programs them
	 * (kfd_mqd_manager_v12: eop_ring_buffer_address, read_ptr, write_ptr).
	 * Only the MQD stays a VMID0 MC address (hqdInitFor). */
	const uint64_t qva = GpuVm::kVaStart;
	const uint64_t eva = qva + 0x1000, rva = qva + 0x2000, wva = qva + 0x3000;
	const uint64_t dataVa = qva + 0x4000, fenceVa = qva + 0x5000;
	const uint32_t dataOff = qoff + kVmKernarg;
	uint64_t table = 0;
	if (!devHeap.size() || !devHeap.alloc(kVmTableBytes, table))
		return false;
	c.vmid = vmid;
	c.pipe = pipe;
	c.queue = queue;
	c.tableOffset = table;
	c.rootMc = vramMc(table);
	if (!gpuPhysical(c.rootMc, c.rootPhys)) {
		devHeap.free(table);
		return false;
	}
	c.tableShadow = reinterpret_cast<uint64_t *>(IOMalloc(kVmTableBytes));
	if (!c.tableShadow) {
		devHeap.free(table);
		return false;
	}
	bzero(c.tableShadow, kVmTableBytes);
	GpuVmTable::denseRoot(c.tableShadow, c.rootPhys);
	for (uint32_t off = 0; off < 0x7000; off += 4)
		*poolDw(qoff + off) = 0;
	c.kernargCpu = nullptr;
	c.fenceCpu = poolDw(qoff + kVmFence);
	const bool qMap = vmMap(c, qva, poolMc(qoff + kVmPq), kPqSize, true);   /* the CP fetches the ring with EXE */
	const bool eMap = qMap && vmMap(c, eva, poolMc(qoff + kVmEop), 0x1000, false);
	const bool rMap = eMap && vmMap(c, rva, poolMc(qoff + kVmRptr), 0x1000, false);
	const bool wMap = rMap && vmMap(c, wva, poolMc(qoff + kVmWptr), 0x1000, false);
	const bool dMap = wMap && vmMap(c, dataVa, poolMc(dataOff), 0x1000, false);
	const bool fMap = dMap && vmMap(c, fenceVa, poolMc(qoff + kVmFence), 0x1000, false);
	const bool qInit = fMap && c.pm4.init(poolDw(qoff + kVmPq), qva, kPqSize);
	if (!qInit) {
		RLOG("vm: boot page-table setup q=%d eop=%d r=%d w=%d data=%d fence=%d pm4=%d",
		     qMap, eMap, rMap, wMap, dMap, fMap, qInit);
		RLOG("vm: boot page-table or queue setup failed");
		IOFree(c.tableShadow, kVmTableBytes);
		devHeap.free(table);
		return false;
	}
	/* gfx_v12_0_init_compute_vmid: every KFD VMID (8-15) gets SH_MEM_CONFIG
	 * and SH_MEM_BASES (LDS_APP_BASE 1, SCRATCH_APP_BASE 2) before use.  The
	 * register is SH_MEM_BASES = 0x09e3 (gc_12_0_0_offset.h:9259); ShMemBases used to
	 * be 0x09e5 (SQ_DEBUG) in gfxregs.hpp; fixed with the emulator map. */
	/* SPI_GDBG_PER_VMID_CNTL.TRAP_EN (gfx_v12_0.c:1806-1809) is not set: there is
	 * no trap handler. */
	trail("vm: compute vmid apertures");
	for (uint32_t v = 8; v <= 15; v++) {
		grbmSelect(0, 0, 0, v);
		wr(IpDiscovery::HwGc, ShMemConfig, kShMemConfigDefault);
		wr(IpDiscovery::HwGc, ShMemBases, kShMemBasesDefault);
	}
	grbmSelect(0, 0, 0, 0);
	trail("vm: VM context enable");
	bool context = vmContextInit(c);
	if (!context)
		RLOG("vm: boot VM context setup failed (VMID %u)", vmid);
	bool hqd = false, inactive = true, fence = false, data = false, clean = false;
	uint32_t forceFail = 0;
	(void)PE_parse_boot_argn("rdna4-vm-force-fail", &forceFail, sizeof(forceFail));
	/* rdna4-vm-diag (default 0 = off): which hardware-writing diagnostics may run
	 * after the baseline queue fails.  bit0 E4 (IB in VMID 8 from a scratch VMID0
	 * queue), bit1 a (TAP_*_PHYSICAL), bit2 b (ctx0 covers the tables), bit3 c
	 * (MC-form pointers), bit4 E2 (mirror LOCAL_FB/LOCAL_SYSMEM), bit5 d (IS_PTE on
	 * leaf PTEs), bit6 e (no SNOOPED), bit7 g (EXECUTABLE), bit8 T (tables built by
	 * the CPU).  Any bit also runs the control test.  The E1 register dumps
	 * and the SDMA table readback are read-only and always on with rdna4-vm=1.
	 * The force-fail test hook only counts together with a diag mask. */
	uint32_t curPipe = pipe, curQueue = queue, curDoorbell = doorbell, curVmid = vmid;
	uint32_t diag = 0;
	(void)PE_parse_boot_argn("rdna4-vm-diag", &diag, sizeof(diag));
	diag &= 0xfff;
	if (!diag)
		forceFail = 0;

	/* W17 diagnostics: page-table readback (through SDMA: the tables live in
	 * VRAM past the BAR) next to the shadow copy.  It proves the SDMA writes
	 * landed, not how the walker interprets the entries. */
	auto inVram = [this](uint64_t mc) { return mc >= sv.fbMcBase && mc <= sv.fbMcTop; };
	auto dumpSetup = [&](const char *tag) {
		RLOG("vm: diag%s: rootMc 0x%llx rootPhys 0x%llx (FB_OFFSET 0x%x, fbMcBase 0x%llx)", tag,
		     static_cast<unsigned long long>(c.rootMc), static_cast<unsigned long long>(c.rootPhys),
		     sv.gcFbOffset, static_cast<unsigned long long>(sv.fbMcBase));
		const uint32_t n = vmid - 1;
		RLOG("vm: diag%s: CONTEXT%u CNTL 0x%08x BASE 0x%08x:%08x START 0x%08x:%08x END 0x%08x:%08x",
		     tag, vmid, rdGc(Reg { 0, GcCtx1Cntl.dword + n }),
		     rdGc(Reg { 0, GcCtx1PtBaseHi.dword + 2 * n }), rdGc(Reg { 0, GcCtx1PtBaseLo.dword + 2 * n }),
		     rdGc(Reg { 0, GcCtx1PtStartHi.dword + 2 * n }), rdGc(Reg { 0, GcCtx1PtStartLo.dword + 2 * n }),
		     rdGc(Reg { 0, GcCtx1PtEndHi.dword + 2 * n }), rdGc(Reg { 0, GcCtx1PtEndLo.dword + 2 * n }));
		RLOG("vm: diag%s: L2_CNTL 0x%08x CNTL2 0x%08x CNTL3 0x%08x CNTL4 0x%08x TLB 0x%08x FAULT_CNTL 0x%08x",
		     tag, rdGc(GcL2Cntl), rdGc(GcL2Cntl2), rdGc(GcL2Cntl3), rdGc(GcL2Cntl4),
		     rdGc(GcMxL1TlbCntl), rdGc(GcL2FaultCntl));
		RLOG("vm: diag%s: invalidate engine 17 REQ 0x%08x ACK 0x%08x SEM 0x%08x, L2_STATUS 0x%08x", tag,
		     rdGc(Reg { 0, GcInvEng0Req.dword + kGcInvEngGart }),
		     rdGc(Reg { 0, GcInvEng0Ack.dword + kGcInvEngGart }),
		     rdGc(Reg { 0, GcInvEng0Sem.dword + kGcInvEngGart }), rdGc(GcL2Status));
		RLOG("vm: diag%s: CONTEXT0 CNTL 0x%08x BASE 0x%08x:%08x START 0x%08x:%08x END 0x%08x:%08x", tag,
		     rdGc(GcCtx0Cntl), rdGc(GcCtx0PtBaseHi), rdGc(GcCtx0PtBaseLo), rdGc(GcCtx0PtStartHi),
		     rdGc(GcCtx0PtStartLo), rdGc(GcCtx0PtEndHi), rdGc(GcCtx0PtEndLo));
	};
	/* E1: both hubs' MC-window and aperture registers (vmDumpHubWindows), and
	 * the four windows E2 may mirror.  On this card the firmware (IMU/SMU) has
	 * already mirrored most of the MM hub into the GC hub by the time we run
	 * (hw log 202618 line 262); amdgpu's imu_v12_init_gfxhub_settings copies
	 * exactly these four: LOCAL_FB and LOCAL_SYSMEM start/end. */
	struct Mir { const char *name; uint32_t gc, mm; };
	static const Mir mir[] = {
		{ "LOCAL_FB_START", 0x15b1, 0x04d1 }, { "LOCAL_FB_END", 0x15b2, 0x04d2 },
		{ "LOCAL_SYSMEM_START", 0x15ae, 0x04ce }, { "LOCAL_SYSMEM_END", 0x15af, 0x04cf },
	};
	const uint32_t nMir = sizeof(mir) / sizeof(mir[0]);
	auto dumpWindows = [&](const char *tag) { vmDumpHubWindows(tag); };
	auto dumpTables = [&](const char *tag) {
		const uint32_t bytes = 0x4000;
		for (uint32_t i = 0; i < bytes / 4; i++)
			*poolDw(kVmTableStage + i * 4) = 0xdeadbeef;
		flushHdp();
		uint32_t pkt[Sdma::kCopyDwords];
		if (!Sdma::copyLinear(pkt, c.rootMc, poolMc(kVmTableStage), bytes) ||
		    !sdmaRun(pkt, Sdma::kCopyDwords, 2000)) {
			RLOG("vm: diag%s: page-table readback via SDMA failed", tag);
			logGcFault("vm: diag readback");
			return;
		}
		const uint64_t *got = reinterpret_cast<const uint64_t *>(poolCpu + kVmTableStage);
		struct Ent { const char *name; uint32_t off; };
		const Ent ents[] = {
			{ "PDB2[0]", 0 },
			{ "PDB1[idx]", 0x1000 + GpuVm::index(qva, 1) * 8 },
			{ "PDB0[idx]", 0x2000 + GpuVm::index(qva, 2) * 8 },
			{ "PT[pq]", 0x3000 + GpuVm::index(qva, 3) * 8 },
			{ "PT[eop]", 0x3000 + GpuVm::index(eva, 3) * 8 },
			{ "PT[rptr]", 0x3000 + GpuVm::index(rva, 3) * 8 },
			{ "PT[wptr]", 0x3000 + GpuVm::index(wva, 3) * 8 },
			{ "PT[data]", 0x3000 + GpuVm::index(dataVa, 3) * 8 },
			{ "PT[fence]", 0x3000 + GpuVm::index(fenceVa, 3) * 8 },
		};
		for (uint32_t i = 0; i < sizeof(ents) / sizeof(ents[0]); i++) {
			const uint64_t want = c.tableShadow[ents[i].off / 8], have = got[ents[i].off / 8];
			RLOG("vm: diag%s: %s @+0x%x hw 0x%016llx expected 0x%016llx %s", tag, ents[i].name,
			     ents[i].off, static_cast<unsigned long long>(have),
			     static_cast<unsigned long long>(want), have == want ? "ok" : "MISMATCH");
		}
		struct Page { const char *name; uint64_t mc; };
		const Page pages[] = {
			{ "pq", poolMc(qoff + kVmPq) }, { "eop", poolMc(qoff + kVmEop) },
			{ "rptr", poolMc(qoff + kVmRptr) }, { "wptr", poolMc(qoff + kVmWptr) },
			{ "data", poolMc(dataOff) }, { "fence", poolMc(qoff + kVmFence) },
		};
		for (uint32_t i = 0; i < sizeof(pages) / sizeof(pages[0]); i++)
			RLOG("vm: diag%s: %s page MC 0x%llx is %s", tag, pages[i].name,
			     static_cast<unsigned long long>(pages[i].mc),
			     inVram(pages[i].mc) ? "VRAM" : "SYSMEM");
	};
	const uint64_t ibVa = qva + 0x6000;      /* E4's IB page (VMID 8 VA) */
	const uint32_t ibOff = dataOff;           /* same physical page as the data word, IB at +0x100 */
	auto buildTables = [&]() -> bool {
		bzero(c.tableShadow, kVmTableBytes);
		GpuVmTable::denseRoot(c.tableShadow, c.rootPhys);
		return vmMap(c, qva, poolMc(qoff + kVmPq), kPqSize, true) &&
		       vmMap(c, eva, poolMc(qoff + kVmEop), 0x1000, false) &&
		       vmMap(c, rva, poolMc(qoff + kVmRptr), 0x1000, false) &&
		       vmMap(c, wva, poolMc(qoff + kVmWptr), 0x1000, false) &&
		       vmMap(c, dataVa, poolMc(dataOff), 0x1000, false) &&
		       vmMap(c, fenceVa, poolMc(qoff + kVmFence), 0x1000, false) &&
		       vmMap(c, ibVa, poolMc(ibOff), 0x1000, true);
	};
	auto hqdStop = [&]() {
		grbmSelect(1, curPipe, curQueue, curVmid);
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 1);
		bool idle = false;
		for (uint32_t us = 0; us < 100000; us += 10) {
			if (!(rdGc(CpHqdActive) & 1)) { idle = true; break; }
			IODelay(10);
		}
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 0);
		if (!idle)
			RLOG("vm: boot HQD dequeue timed out (ACTIVE 0x%08x)", rdGc(CpHqdActive));
		grbmSelect(0, 0, 0, 0);
		return idle;
	};
	/* One activation + kick + wait of the test queue; the caller has set up
	 * the context.  Returns whether fence, data and a clean fault status all
	 * came out right (fence/data/clean are left set for the caller). */
	auto attempt = [&](const char *tag, bool first) -> bool {
		/* A fault latched before this test (an earlier boot, another
		 * engine) would be blamed on the queue below: show it, then clear
		 * it the way amdgpu does. */
		const uint32_t stale = rdGc(GcL2FaultStatusLo);
		if (stale)
			logGcFault("vm: boot: fault latched before the test");
		gcFaultClear();
		trail(first ? "vm: context invalidate" : "vm: variant invalidate");
		(void)vmInvalidate(curVmid, "boot context enable");
		if (!first) {
			/* A fresh queue: clear the report/poll/data/fence pages and the
			 * ring, and start the PM4 writer over. */
			for (uint32_t off = 0; off < 0x6000; off += 4)
				*poolDw(qoff + off) = 0;
			c.pm4.init(poolDw(qoff + kVmPq), qva, kPqSize);
		}
		trail(first ? "vm: HQD activate" : "vm: variant HQD activate");
		hqd = hqdInitFor(false, curPipe, curQueue, curVmid, poolMc(qoff + kVmMqd),
		                 eva >> 8, qva >> 8, rva, wva, curDoorbell);
		*poolDw(dataOff) = 0;
		*c.fenceCpu = 0;
		flushHdp();
		uint32_t pkt[8];
		const uint32_t value = 0x564d0001;
		c.pm4.emit(pkt, Pm4::writeData(pkt, dataVa, 0x600df00d));
		c.pm4.emit(pkt, Pm4::releaseMem(pkt, fenceVa, value));
		/* Anything set here came from the activation (the MQD access), not
		 * from the packets: one line makes a failure below attributable. */
		RLOG("vm: boot%s: fault status before the kick 0x%08x (stale 0x%08x, cleared)", tag,
		     rdGc(GcL2FaultStatusLo), stale);
		trail(first ? "vm: queue kick" : "vm: variant queue kick");
		pm4Kick(c.pm4, curDoorbell, c.pm4.wptr());
		fence = false;
		for (uint32_t us = 0; us < 200000 && !fence; us += 10) {
			fence = *c.fenceCpu == value;
			if (!fence)
				IODelay(10);
		}
		data = *poolDw(dataOff) == 0x600df00d;
		/* The queue's own accesses (MQD, ring, EOP, rptr report, WRITE_DATA,
		 * fence) must all translate: any GC hub fault here is a setup bug,
		 * even when the fault-default page let the fence land. */
		const uint32_t status = rdGc(GcL2FaultStatusLo);
		clean = status == 0;
		if (!fence || !data || !clean) {
			RLOG("vm: boot%s queue test failed (fence 0x%08x, data 0x%08x, fault status 0x%08x)", tag,
			     *c.fenceCpu, *poolDw(dataOff), status);
			/* One bounded dump for the real-card log: where the HQD stopped,
			 * what the CP reported, and what the doorbell holds. */
			grbmSelect(1, curPipe, curQueue, curVmid);
			{
				const uint32_t dbc = rdGc(CpHqdPqDoorbell);
				RLOG("vm: boot%s: MEC pipe %u queue %u, HQD doorbell control 0x%08x: the MEC %s the doorbell",
				     tag, curPipe, curQueue, dbc, (dbc >> 31) ? "did NOT service (HIT still set)" : "consumed");
			}
			RLOG("vm: boot%s HQD: MQD 0x%08x:%08x MQD_CONTROL 0x%08x EOP 0x%08x:%08x "
			     "rptr report 0x%08x:%08x wptr poll 0x%08x:%08x", tag,
			     rdGc(CpMqdBaseAddrHi), rdGc(CpMqdBaseAddr), rdGc(CpMqdControl),
			     rdGc(CpHqdEopBaseHi), rdGc(CpHqdEopBase), rdGc(CpHqdPqRptrReportHi),
			     rdGc(CpHqdPqRptrReport), rdGc(CpHqdPqWptrPollHi), rdGc(CpHqdPqWptrPoll));
			grbmSelect(0, 0, 0, 0);
			RLOG("vm: boot%s ring: wptr %llu dwords, rptr report in memory 0x%08x, "
			     "doorbell dword %u readback 0x%llx", tag,
			     static_cast<unsigned long long>(c.pm4.wptr()), *poolDw(qoff + kVmRptr), curDoorbell,
			     static_cast<unsigned long long>(doorbells[curDoorbell / 2]));
			logComputeQueueState("vm: boot", curPipe, curQueue, curVmid);
			return false;
		}
		return true;
	};
	if (context) {
		dumpSetup(" before kick");
		dumpWindows(" before kick");
		dumpTables(" before kick");
		/* F (bit 9): amdgpu's fault handling.  GCVM_L2_CNTL.ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY = 1
		 * (gfxhub_v12_0.c:248) and GCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR = the dummy page
		 * (gfxhub_v12_0.c:186-191, amdgpu's adev->dummy_page_addr, a system page), so a
		 * faulting access is answered from the dummy page instead of stalling its engine.
		 * With the bit set the address is a SYSTEM address, so the page must be host memory
		 * that is ours: a zeroed, DMA-mapped page allocated here, scrubbed and freed after.
		 * (A VRAM page would be read as a host physical address with this bit set.) */
		IOBufferMemoryDescriptor *fpMem = nullptr;
		IODMACommand *fpDma = nullptr;
		uint32_t fpSavedL2 = 0, fpSavedLo = 0, fpSavedHi = 0;
		bool fpOn = false;
		if (diag & 512) {
			uint64_t fpBus = 0;
			bool fpOk = dmaReady && busMasterSet;
			if (fpOk) {
				fpMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
					kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 0x1000,
					0x000000fffffff000ull);
				UInt64 off = 0;
				IODMACommand::Segment64 seg {};
				UInt32 nseg = 1;
				fpDma = IODMACommand::withSpecification(kIODMACommandOutputHost64, 40, 0,
				                                        IODMACommand::kMapped, 0, 1);
				fpOk = fpMem && fpDma && fpMem->getBytesNoCopy() &&
				       fpDma->setMemoryDescriptor(fpMem) == kIOReturnSuccess &&
				       fpDma->gen64IOVMSegments(&off, &seg, &nseg) == kIOReturnSuccess && nseg == 1 &&
				       seg.fLength >= 0x1000 && !(seg.fIOVMAddr & 0xfff);
				if (fpOk) {
					bzero(fpMem->getBytesNoCopy(), 0x1000);
					fpMem->performOperation(kIOMemoryIncoherentIOFlush, 0, 0x1000);
					fpBus = seg.fIOVMAddr;
				}
			}
			if (!fpOk) {
				RLOG("vm: F: no DMA-mapped dummy page (DMA %s); fault default page left as it was",
				     dmaReady ? "up" : "not up");
			} else {
				trail("vm: F fault default page");
				fpSavedL2 = rdGc(GcL2Cntl);
				fpSavedLo = rdGc(GcL2FaultDefaultLo);
				fpSavedHi = rdGc(GcL2FaultDefaultHi);
				wr(IpDiscovery::HwGc, GcL2FaultDefaultLo, static_cast<uint32_t>(fpBus >> 12));
				wr(IpDiscovery::HwGc, GcL2FaultDefaultHi, static_cast<uint32_t>(fpBus >> 44));
				wr(IpDiscovery::HwGc, GcL2Cntl, fpSavedL2 | kL2DefaultPageToSys);
				(void)gcHubFlush();
				fpOn = true;
				RLOG("vm: F: fault default page = system page bus 0x%llx, L2_CNTL 0x%08x -> 0x%08x "
				     "(was default addr 0x%08x:%08x)", static_cast<unsigned long long>(fpBus),
				     fpSavedL2, rdGc(GcL2Cntl), fpSavedHi, fpSavedLo);
			}
		}
		if (forceFail) {
			/* Test hook (off by default): break the context's range so the
			 * baseline faults and the diagnostics below run. */
			RLOG("vm: boot: rdna4-vm-force-fail set, END_ADDR forced to 0 for the baseline");
			wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtEndLo.dword + 2 * (vmid - 1) }, 0);
			wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtEndHi.dword + 2 * (vmid - 1) }, 0);
		}
		(void)attempt("", true);
		if (forceFail == 2 && !(fence && data && clean)) {
			/* Test hook, mode 2: the fault is "HQD side only": put the context back,
			 * so the tests below (an IB through the same tables) pass in the emulator. */
			if (hqdStop())
				hqd = false;
			(void)vmContextInit(c);
			(void)vmInvalidate(vmid, "force-fail 2");
		}
		if (!(fence && data && clean)) {
			const bool baseFence = fence, baseData = data, baseClean = clean;
			dumpWindows(" after fault");
			/* Diagnostics (only with rdna4-vm-diag).  Round 3 on the card showed that
			 * after the first VM fault the same HQD slot is not serviced again (its
			 * doorbell HIT stays set, no fault is latched), so every test below gets
			 * a FRESH queue slot on MEC pipes 1-3 (pipe 0 hosts the kernel ring and
			 * the baseline queue), and the IB probe (E4) runs first, as a scratch
			 * VMID0 queue of its own, so a fault can never wedge the kernel ring.
			 * Each test changes one thing, logs its fault status and puts the
			 * setting back.  A passing test is only reported; the runtime stays
			 * disabled this boot.  A dequeue that times out abandons the rest. */
			bool abandon = !diag;
			if (!diag) {
				RLOG("vm: baseline failed; write diagnostics are off (rdna4-vm-diag=4065 runs "
				     "F, E4, control, o, V, d, e, g, T; 30 runs a, b, c, E2)");
			} else if (!hqdStop()) {
				RLOG("vm: HQD dequeue timed out; diagnostics abandoned");
				abandon = true;
			} else {
				hqd = false;   /* stopped: nothing left to dequeue at the end */
				(void)vmInvalidate(vmid, "variant cleanup");
			}
			const uint32_t savedL4 = rdGc(GcL2Cntl4);
			const uint32_t savedC0[4] = { rdGc(GcCtx0PtStartLo), rdGc(GcCtx0PtStartHi),
			                              rdGc(GcCtx0PtEndLo), rdGc(GcCtx0PtEndHi) };
			const uint64_t savedPhys = c.rootPhys, savedMc = c.rootMc;

			bool e4Wedged = false;
			/* E4: one IB fetched in VMID 8 from a scratch VMID 0 (privileged, like
			 * amdgpu's kernel compute rings, gfx_v12_0.c:3250-3251) queue on MEC
			 * pipe 1 queue 3, slot 7's pool area (unused at boot).  Passes: tables
			 * and hub are fine and the fault is HQD-side.  Faults: hub or tables. */
			if (!abandon && (diag & 1)) {
				trail("vm: E4 IB probe");
				const uint32_t q7 = kVmQueueBase + 7 * kVmQueueStride, db = 0x32;
				for (uint32_t off = 0; off < 0x7000; off += 4)
					*poolDw(q7 + off) = 0;
				uint32_t ibPkt[8];
				const uint32_t ibDw = Pm4::writeData(ibPkt, dataVa, 0x600df00e);
				for (uint32_t i = 0; i < ibDw; i++)
					*poolDw(ibOff + 0x100 + i * 4) = ibPkt[i];
				*poolDw(dataOff) = 0;
				flushHdp();
				Pm4::Queue eq;
				const bool mapped = ibDw && vmMap(c, ibVa, poolMc(ibOff), 0x1000, true);
				const bool queueOk = mapped && eq.init(poolDw(q7 + kVmPq), poolMc(q7 + kVmPq), kPqSize);
				gcFaultClear();
				(void)vmInvalidate(vmid, "E4");
				bool e4Fence = false, e4Hqd = false;
				volatile uint32_t *e4FenceCpu = poolDw(q7 + kVmFence);
				const uint32_t seq = 0x564d0004;
				if (queueOk) {
					e4Hqd = hqdInitFor(false, 1, 3, 0, poolMc(q7 + kVmMqd), poolMc(q7 + kVmEop) >> 8,
					                   poolMc(q7 + kVmPq) >> 8, poolMc(q7 + kVmRptr),
					                   poolMc(q7 + kVmWptr), db);
					uint32_t pkt[8];
					if (e4Hqd &&
					    eq.emit(pkt, Pm4::indirectBufferCompute(pkt, ibVa + 0x100, ibDw, vmid)) &&
					    eq.emit(pkt, Pm4::releaseMem(pkt, poolMc(q7 + kVmFence), seq))) {
						pm4Kick(eq, db, eq.wptr());
						for (uint32_t us = 0; us < 200000 && !e4Fence; us += 10) {
							e4Fence = *e4FenceCpu == seq;
							if (!e4Fence)
								IODelay(10);
						}
					}
				}
				const uint32_t e4Status = rdGc(GcL2FaultStatusLo);
				RLOG("vm: E4: IB from a VMID0 queue (pipe 1 queue 3), fetched in VMID %u: mapped %d "
				     "queue %d fence %d data 0x%08x fault status 0x%08x => %s", vmid, mapped, e4Hqd,
				     e4Fence, *poolDw(dataOff), e4Status,
				     e4Fence && *poolDw(dataOff) == 0x600df00e && !e4Status
				         ? "PASS (walker and tables work; the VMID 8 HQD is the problem)"
				         : "fail (hub or tables)");
				if (e4Status)
					logGcFault("vm: E4");
				if (e4Hqd) {
					grbmSelect(1, 1, 3, 0);
					{
						const uint32_t dbc = rdGc(CpHqdPqDoorbell);
						RLOG("vm: E4: doorbell control 0x%08x: the MEC %s the doorbell", dbc,
						     (dbc >> 31) ? "did NOT service (HIT still set)" : "consumed");
					}
					wr(IpDiscovery::HwGc, CpHqdDequeueReq, 1);
					bool idle = false;
					for (uint32_t us = 0; us < 100000 && !idle; us += 10) {
						idle = !(rdGc(CpHqdActive) & 1);
						if (!idle)
							IODelay(10);
					}
					wr(IpDiscovery::HwGc, CpHqdDequeueReq, 0);
					grbmSelect(0, 0, 0, 0);
					if (!idle)
						RLOG("vm: E4: scratch queue did not dequeue (pipe 1 is not used again; tests move to pipe 2)");
						e4Wedged = true;
				}
				gcFaultClear();
				(void)vmInvalidate(vmid, "E4 clean");
			}

			/* The queue tests: control (nothing changed), then one change each. */
			enum { kControl, kA, kB, kC, kE2, kD, kE, kG, kT, kO, kV, kTests };
			static const uint32_t bitOf[kTests] = { 0, 2, 4, 8, 16, 32, 64, 128, 256, 1024, 2048 };
			static const char *const nameOf[kTests] = {
				" control (no change, fresh pipe)", " variant a (TAP_*_PHYSICAL=1)",
				" variant b (ctx0 covers tables)", " variant c (MC-form table pointers)",
				" variant E2 (GC windows := MM)", " variant d (OLD encoding: NO IS_PTE on leaf PTEs)",
				" variant e (SNOOPED on VRAM PTEs)", " variant g (OLD encoding: leaf PTEs not EXECUTABLE except ring/IB)",
				" variant T (tables built by the CPU in the pool)",
				" variant o (context reprogrammed in amdgpu's order + L2 invalidate)",
				" variant V (control on VMID 12)" };
			uint32_t savedWin[4] = {};
			bool passed[kTests] = {}, ran[kTests] = {};
			/* Safe tests first, hub-writing ones last.  GC 12.0.x has only MEC pipes 0-1 with
			 * queues 0-3 (gfx_v12_0.c:1415-1423; the round-4 control on "pipe 2" aliased the
			 * kernel ring): pipe 0 queue 0 is the kernel ring, queue 1 the baseline, pipe 1
			 * queue 3 E4's scratch queue; the tests take pipe 1 queues 0-2, then pipe 0
			 * queues 2-3, and reuse them round-robin when there are more tests than slots
			 * (a reused slot that took a fault may show "not serviced", the log says so). */
			static const uint32_t order[kTests] = { kControl, kO, kV, kD, kE, kG, kT, kA, kB, kC, kE2 };
			static const uint8_t slotPipe[5] = { 1, 1, 1, 0, 0 };
			static const uint8_t slotQueue[5] = { 0, 1, 2, 2, 3 };
			const uint32_t slotFirst = e4Wedged ? 3 : 0, slotCount = 5 - slotFirst;
			uint32_t slot = 0;
			for (uint32_t oi = 0; oi < kTests; oi++) {
				const uint32_t v = order[oi];
				if (abandon || (v == kControl ? !diag : !(diag & bitOf[v])))
					continue;
				const char *tag = nameOf[v];
				RLOG("vm: variant:%s", tag);
				trail("vm: variant apply");
				if (v == kE2) {
					/* Mirror only the windows that differ (APT_CNTL, CACHEABLE_DRAM_* and
					 * NB_TOP_OF_DRAM_* are never copied: the MM value is not the right
					 * one for them).  A locked register shows in the readback. */
					uint32_t written = 0;
					RLOG("vm: E2: before any write, GC LOCAL_FB 0x%08x..0x%08x LOCAL_SYSMEM 0x%08x..0x%08x; "
					     "MM LOCAL_FB 0x%08x..0x%08x LOCAL_SYSMEM 0x%08x..0x%08x",
					     rdGc(Reg { 0, mir[0].gc }), rdGc(Reg { 0, mir[1].gc }),
					     rdGc(Reg { 0, mir[2].gc }), rdGc(Reg { 0, mir[3].gc }),
					     rd(IpDiscovery::HwMmhub, Reg { 0, mir[0].mm }),
					     rd(IpDiscovery::HwMmhub, Reg { 0, mir[1].mm }),
					     rd(IpDiscovery::HwMmhub, Reg { 0, mir[2].mm }),
					     rd(IpDiscovery::HwMmhub, Reg { 0, mir[3].mm }));
					for (uint32_t i = 0; i < nMir; i++) {
						savedWin[i] = rdGc(Reg { 0, mir[i].gc });
						const uint32_t m = rd(IpDiscovery::HwMmhub, Reg { 0, mir[i].mm });
						if (m == savedWin[i])
							continue;
						wr(IpDiscovery::HwGc, Reg { 0, mir[i].gc }, m);
						written++;
						RLOG("vm: E2: %s GC 0x%08x -> 0x%08x, reads back 0x%08x", mir[i].name,
						     savedWin[i], m, rdGc(Reg { 0, mir[i].gc }));
					}
					if (!written) {
						RLOG("vm: E2: the four mirrored windows are already equal on both hubs; skipped");
						continue;
					}
					(void)gcHubFlush();
				} else if (v == kA) {
					wr(IpDiscovery::HwGc, GcL2Cntl4, savedL4 | kL2Cntl4TapPhysMask);
				} else if (v == kB) {
					/* Flat context-0 entries for the table pages: pfn -> same
					 * VRAM physical page, in the (otherwise unused) ctx0 table. */
					const uint64_t first = c.rootPhys >> 12;
					for (uint32_t i = 0; i < 8; i++) {
						const uint64_t pte = GpuVm::encodePte(c.rootPhys + i * 0x1000ull,
						                                      GpuVm::kValid | GpuVm::kReadable |
						                                      GpuVm::kWritable, false);
						*poolDw(kPtOffset + i * 8) = static_cast<uint32_t>(pte);
						*poolDw(kPtOffset + i * 8 + 4) = static_cast<uint32_t>(pte >> 32);
					}
					flushHdp();
					wr(IpDiscovery::HwGc, GcCtx0PtStartLo, static_cast<uint32_t>(first));
					wr(IpDiscovery::HwGc, GcCtx0PtStartHi, static_cast<uint32_t>(first >> 32));
					wr(IpDiscovery::HwGc, GcCtx0PtEndLo, static_cast<uint32_t>(first + 7));
					wr(IpDiscovery::HwGc, GcCtx0PtEndHi, static_cast<uint32_t>((first + 7) >> 32));
					(void)gcHubFlush();
				} else if (v == kC) {
					c.rootPhys = c.rootMc;
					if (!buildTables() || !vmContextInit(c))
						RLOG("vm: variant c: table rebuild failed");
				} else if (v == kD || v == kE || v == kG) {
					/* PTE flag variants against the default (amdgpu's) encoding, rebuilt
					 * through the normal table path.  d: the round 2-4 encoding without
					 * IS_PTE; e: SNOOPED added to VRAM PTEs; g: every leaf EXECUTABLE. */
					vmPteSet = v == kE ? GpuVm::kSnooped : 0;
					vmPteClear = v == kD ? GpuVm::kIsPte : v == kG ? GpuVm::kExecutable : 0;
					if (!buildTables())
						RLOG("vm: variant: table rebuild failed");
				} else if (v == kO) {
					/* The context in the order amdgpu ends up with: disabled, base, range,
					 * caches invalidated (gfxhub_v12_0_init_cache_regs CNTL2 pulses), then
					 * enabled (setup_vmid_config writes range and CNTL before any base is
					 * flushed in by the ring, gmc_v12_0_emit_flush_gpu_tlb). */
					const uint32_t n = curVmid - 1;
					const uint32_t cntl = kVmCtxEnable | (GpuVm::kDepth << 1) |
						((GpuVm::kBlockSize - 9) << 4) | (((1u << 16) - 1) << 10);   // W42: bits 10..25 as Linux
					wr(IpDiscovery::HwGc, Reg { 0, GcCtx1Cntl.dword + n }, 0);
					wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtBaseLo.dword + 2 * n },
					   static_cast<uint32_t>(GpuVm::encodePde(c.rootPhys, GpuVm::kValid, 0)));
					wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtBaseHi.dword + 2 * n },
					   static_cast<uint32_t>(GpuVm::encodePde(c.rootPhys, GpuVm::kValid, 0) >> 32));
					wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtStartLo.dword + 2 * n }, 0);
					wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtStartHi.dword + 2 * n }, 0);
					wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtEndLo.dword + 2 * n }, 0xffffffff);
					wr(IpDiscovery::HwGc, Reg { 0, GcCtx1PtEndHi.dword + 2 * n }, 0xf);
					wr(IpDiscovery::HwGc, GcL2Cntl2,
					   rdGc(GcL2Cntl2) | kL2InvalidateL1Tlbs | kL2InvalidateL2Cache);
					wr(IpDiscovery::HwGc, Reg { 0, GcCtx1Cntl.dword + n }, cntl);
				} else if (v == kV) {
					/* The same context and tables on another KFD VMID: is VMID 8 special? */
					curVmid = 12;
					c.vmid = curVmid;
					if (!vmContextInit(c))
						RLOG("vm: variant V: VMID %u context setup failed", curVmid);
				} else if (v == kT) {
					/* The same tables written by the CPU through the BAR (amdgpu_vm_cpu
					 * style + HDP flush) into the CPU-visible pool, no SDMA involved. */
					vmTableCpu = kVmTableCpu;
					c.rootMc = poolMc(kVmTableCpu);
					if (!gpuPhysical(c.rootMc, c.rootPhys) || !buildTables() || !vmContextInit(c))
						RLOG("vm: variant T: table build failed");
				}
				gcFaultClear();
				dumpSetup(tag);
				if (v == kC || v == kT || v == kD)
					dumpTables(tag);
				/* A fresh queue slot for every test where the ASIC has one. */
				const uint32_t si = slotFirst + slot % slotCount;
				curPipe = slotPipe[si];
				curQueue = slotQueue[si];
				curDoorbell = 0x1a + 2 * (si + 1);
				slot++;
				ran[v] = true;
				passed[v] = attempt(tag, false);
				RLOG("vm: variant:%s -> %s (fault status 0x%08x)", tag, passed[v] ? "PASS" : "fail",
				     rdGc(GcL2FaultStatusLo));
				if (!hqdStop()) {
					RLOG("vm: variant: HQD dequeue timed out; the rest is abandoned");
					abandon = true;
					hqd = true;    /* still active: the final cleanup retries this slot */
				} else {
					hqd = false;
				}
				trail("vm: variant restore");
				if (v == kE2) {
					for (uint32_t i = 0; i < nMir; i++)
						if (rdGc(Reg { 0, mir[i].gc }) != savedWin[i])
							wr(IpDiscovery::HwGc, Reg { 0, mir[i].gc }, savedWin[i]);
					(void)gcHubFlush();
				} else if (v == kA) {
					wr(IpDiscovery::HwGc, GcL2Cntl4, savedL4);
				} else if (v == kB) {
					for (uint32_t i = 0; i < 16; i++)
						*poolDw(kPtOffset + i * 4) = 0;
					flushHdp();
					wr(IpDiscovery::HwGc, GcCtx0PtStartLo, savedC0[0]);
					wr(IpDiscovery::HwGc, GcCtx0PtStartHi, savedC0[1]);
					wr(IpDiscovery::HwGc, GcCtx0PtEndLo, savedC0[2]);
					wr(IpDiscovery::HwGc, GcCtx0PtEndHi, savedC0[3]);
					(void)gcHubFlush();
				} else if (v == kV) {
					wr(IpDiscovery::HwGc, Reg { 0, GcCtx1Cntl.dword + curVmid - 1 }, 0);
					(void)vmInvalidate(curVmid, "variant V restore");
					curVmid = vmid;
					c.vmid = vmid;
				} else if (v == kC || v == kD || v == kE || v == kG || v == kT) {
					vmPteSet = vmPteClear = 0;
					vmTableCpu = 0;
					c.rootPhys = savedPhys;
					c.rootMc = savedMc;
					if (!buildTables() || !vmContextInit(c))
						RLOG("vm: variant: table restore failed");
				}
				gcFaultClear();
				(void)vmInvalidate(vmid, "variant restore");
			}
			if (diag) {
				RLOG("vm: variants (ran/PASS): control %d/%d, o %d/%d, V %d/%d, a %d/%d, b %d/%d, c %d/%d, E2 %d/%d, d %d/%d, "
				     "e %d/%d, g %d/%d, T %d/%d (baseline failed; runtime stays disabled)",
				     ran[kControl], passed[kControl], ran[kO], passed[kO], ran[kV], passed[kV], ran[kA], passed[kA], ran[kB], passed[kB],
				     ran[kC], passed[kC], ran[kE2], passed[kE2], ran[kD], passed[kD], ran[kE], passed[kE],
				     ran[kG], passed[kG], ran[kT], passed[kT]);
			}
			fence = baseFence; data = baseData; clean = baseClean;
		}
		if (fpOn) {
			trail("vm: F restore");
			wr(IpDiscovery::HwGc, GcL2Cntl, fpSavedL2);
			wr(IpDiscovery::HwGc, GcL2FaultDefaultLo, fpSavedLo);
			wr(IpDiscovery::HwGc, GcL2FaultDefaultHi, fpSavedHi);
			(void)gcHubFlush();
			RLOG("vm: F: fault default page restored (L2_CNTL 0x%08x); dummy page first dwords 0x%08x 0x%08x",
			     rdGc(GcL2Cntl), *reinterpret_cast<volatile uint32_t *>(fpMem->getBytesNoCopy()),
			     *(reinterpret_cast<volatile uint32_t *>(fpMem->getBytesNoCopy()) + 1));
		}
		/* The host page goes away only once the hub is idle (nothing can still be
		 * answered from it): GCVM_L2_STATUS L2_BUSY [0] and CONTEXT_DOMAIN_BUSY [16:1]
		 * clear, plus a short settle.  If the hub does not go idle the page is kept
		 * (deliberately leaked until reboot) rather than freed under a live engine. */
		bool fpHubIdle = true;
		if (fpOn) {
			fpHubIdle = false;
			for (uint32_t ms = 0; ms < 100 && !fpHubIdle; ms++) {
				fpHubIdle = !(rdGc(GcL2Status) & 0x1ffffu);
				if (!fpHubIdle)
					IOSleep(1);
			}
			IOSleep(5);
			RLOG("vm: F: hub %s before the dummy page is released (GCVM_L2_STATUS 0x%08x)",
			     fpHubIdle ? "idle" : "NOT idle: the page is kept", rdGc(GcL2Status));
		}
		if (fpHubIdle) {
			if (fpDma) {
				(void)fpDma->clearMemoryDescriptor();
				fpDma->release();
			}
			if (fpMem)
				fpMem->release();
		}
	}
	if (context && (hqd || !fence)) {
		trail("vm: HQD dequeue");
		if (curPipe != pipe || curQueue != queue)
			RLOG("vm: final dequeue of the last test slot (pipe %u queue %u)", curPipe, curQueue);
		grbmSelect(1, curPipe, curQueue, curVmid);
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 1);
		inactive = false;
		for (uint32_t us = 0; us < 100000; us += 10) {
			if (!(rdGc(CpHqdActive) & 1)) { inactive = true; break; }
			IODelay(10);
		}
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 0);
		if (!inactive)
			RLOG("vm: boot HQD dequeue timed out (ACTIVE 0x%08x)", rdGc(CpHqdActive));
		grbmSelect(0, 0, 0, 0);
	}
	bool flushed = true;
	if (context) {
		trail("vm: invalidate");
		flushed = vmInvalidate(vmid, "boot self-test");
		if (!flushed)
			RLOG("vm: boot invalidation failed (VMID %u)", vmid);
		wr(IpDiscovery::HwGc, Reg { 0, GcCtx1Cntl.dword + vmid - 1 }, 0);
	}
	IOFree(c.tableShadow, kVmTableBytes);
	devHeap.free(table);
	if (context && !clean) {
		gcFaultClear();
		scrubFaultPage();   // D15: a faulting write may have left data there
	}
	const bool ok = context && hqd && fence && data && clean && inactive && flushed;
	if (ok)
		publishResult("vm", "PASS boot self-test");
	else if (flushed)
		publishResult("vm", "FAIL boot self-test");
	return ok;
}

void RDNA4Compute::logClientFault(RtClient &c, const char *tag) {
	const uint32_t status = rdGc(GcL2FaultStatusLo);
	if (!status)
		return;
	RLOG("vmid %u: %s: GC hub fault status 0x%08x (fault VMID %u) VA 0x%llx", c.vmid, tag,
	     status, (status >> 20) & 0xf, gcFaultVa());
	gcFaultClear();
	vmInvalidate(c.vmid, "fault clear");
	scrubFaultPage();
}

// A faulting access is redirected to the one L2 fault-default page, for every
// VMID (amdgpu's dummy page works the same way). A faulting write leaves its
// data there, and the next client's faulting read would get it. Every path
// that handles a client fault scrubs the page. A write and a read faulting at
// the same moment can still meet; the page tables are the isolation, this
// closes the lingering channel.
void RDNA4Compute::scrubFaultPage() {
	for (uint32_t i = 0; i < 0x1000 / 4; i++)
		*poolDw(kScratchOffset + i * 4) = 0;
	flushHdp();
	if (faultPageBus)
		bzero(faultPage->getBytesNoCopy(), 0x1000);
}

// A fault in a client's address space ends the job that caused it. On this card nothing tries the access again:
// not with the dummy page mapped at the address milliseconds later, and not with the context's retry bit set
// (2026-10-07, docs/vm-client-rootcause.md sections 13 to 16). amdgpu sets the context up the same way ("no-retry
// XNACK"), prints such a fault, and gets the queue back with a reset. So a wait for a client's job does not run
// out its timeout once the hub has latched a fault for the client's address space: it ends there, the queue is
// reset, and the client is told its job faulted (kIOReturnVMError), not that it timed out.
//
// The hub holds the first fault it latched until that is cleared, and records none after it. The graphics ring
// leaves an entry there with every submission (address space 0, CPG, address 0: the stray fetch gfxring.cpp
// describes), and behind it a client's fault went unseen (2026-10-07, with a Vulkan program presenting beside the
// self-test: both fault tests ran into their timeout). Nobody waits for address space 0's, so such an entry is
// cleared here; that is also why this is called before a job is kicked, with 0.
// ponytail: a client's fault that arrives while such an entry sits there is still lost, and its job then ends by
// timeout; the waits look every 10 us at first and every millisecond after, so the gap is small. Closing it
// needs the hub's fault interrupt.
bool RDNA4Compute::vmJobFaulted(uint32_t vmid) {
	const uint32_t status = rdGc(GcL2FaultStatusLo);
	if (!status || status == 0xffffffffu)
		return false;
	const uint32_t faulted = (status >> 20) & 0xf;
	if (!faulted)
		gcFaultClear();
	return vmid && faulted == vmid;
}

// Where a faulting access goes. The hub's bring-up points the L2 fault default at a scratch page in VRAM, with
// ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY off. amdgpu points it at a page of system memory with that bit on (its
// dummy page: gfxhub_v12_0_init_system_aperture_regs, gfxhub_v12_0_init_cache_regs), and the kext's own comparison
// with Linux has listed the difference on every boot. On the card a shader that faulted with the VRAM page never
// finished and its queue could not be recovered (2026-10-07, docs/vm-client-rootcause.md section 12). So, once the
// card can reach host memory: one wired page, for good, as Linux has it. rdna4-faultpage=0 keeps the VRAM page.
// Runs again after a wake, when the hub's bring-up has put its own value back.
void RDNA4Compute::faultPageToSystem() {
	uint32_t wanted = 1;
	(void)PE_parse_boot_argn("rdna4-faultpage", &wanted, sizeof(wanted));
	if (!wanted || !dmaReady || !busMasterSet) {
		RLOG("fault default page: left in VRAM (%s)", !wanted ? "rdna4-faultpage=0" : "the card cannot reach host memory");
		return;
	}
	if (!faultPageBus) {
		// As the bounce buffer: wired, and within the 40 bits the DMA specification below allows.
		faultPage = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
			kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 0x1000, 0x000000fffffff000ull);
		faultPageDma = IODMACommand::withSpecification(kIODMACommandOutputHost64, 40, 0, IODMACommand::kMapped, 0, 1);
		UInt64 offset = 0;
		IODMACommand::Segment64 segment {};
		UInt32 segments = 1;
		if (faultPage && faultPageDma && faultPage->getBytesNoCopy() &&
		    faultPageDma->setMemoryDescriptor(faultPage) == kIOReturnSuccess &&
		    faultPageDma->gen64IOVMSegments(&offset, &segment, &segments) == kIOReturnSuccess && segments == 1 &&
		    segment.fLength >= 0x1000 && !(segment.fIOVMAddr & 0xfff)) {
			faultPageBus = segment.fIOVMAddr;
		} else {
			if (faultPageDma) {
				(void)faultPageDma->clearMemoryDescriptor();
				faultPageDma->release();
				faultPageDma = nullptr;
			}
			OSSafeReleaseNULL(faultPage);
			RLOG("fault default page: left in VRAM (no page of host memory the card can reach)");
			return;
		}
	}
	bzero(faultPage->getBytesNoCopy(), 0x1000);
	const uint32_t before = rdGc(GcL2Cntl);
	wr(IpDiscovery::HwGc, GcL2FaultDefaultLo, static_cast<uint32_t>(faultPageBus >> 12));
	wr(IpDiscovery::HwGc, GcL2FaultDefaultHi, static_cast<uint32_t>(faultPageBus >> 44));
	wr(IpDiscovery::HwGc, GcL2Cntl, before | kL2DefaultPageToSys);
	(void)gcHubFlush();
	RLOG("fault default page: a page of system memory at bus 0x%llx, GCVM_L2_CNTL 0x%08x -> 0x%08x (as amdgpu's dummy page)",
	     faultPageBus, before, rdGc(GcL2Cntl));
}

void rdna4Step(const char *what) {
	uint32_t ms = 0;
	if (!PE_parse_boot_argn("rdna4-steptrace", &ms, sizeof(ms)) || !ms)
		return;
	rdna4Log("AMDRadeonRDNA4: step: %s\n", what);
	IOSleep(ms);
}

bool RDNA4Compute::rtClientIsolated(const void *owner) {
	Locked g(rtLock);
	return vmEnabled && vmClientFor(owner);
}

IOReturn RDNA4Compute::rtOpen(const void *owner) {
	rdna4Step("rtOpen: taking rtLock");
	const IOReturn r = rtOpenInner(owner);
	rdna4Step(r == kIOReturnSuccess ? "rtOpen: done" : "rtOpen: failed");
	if (r != kIOReturnSuccess) {
		char why[48];
		snprintf(why, sizeof(why), "open FAILED 0x%x", r);
		vmOpTrace(why, 0, 0, 0);
		return r;
	}
	Locked g(rtLock);
	if (RtClient *c = clientFor(owner); c && c->pid < 0) {   // (runs on the opening process's thread: IOUserClient::start)
		c->pid = proc_selfpid();
		proc_selfname(c->proc, sizeof(c->proc));
		classifyClientGfx(*c, c->proc);
		RLOG("client slot %d (PASID %u) is pid %d (%s)", static_cast<int>(c - clients), c->pasid, c->pid, c->proc);
	}
	return r;
}

IOReturn RDNA4Compute::rtOpenInner(const void *owner) {
	Locked g(rtLock);
	rdna4Step("rtOpen: rtLock taken");
	if (!rtReady)
		return kIOReturnNotReady;
	if (RtClient *old = clientFor(owner))
		return old->aborted ? kIOReturnAborted : kIOReturnSuccess;
	RtClient *c = nullptr;
	uint32_t slot = 0;
	for (; slot < clientCap(); slot++)
		if (!clients[slot].active) { c = &clients[slot]; break; }
	if (!c)
		return kIOReturnNoResources;
	if (!vmEnabled) {
		*c = RtClient {};
		c->owner = owner;
		markClientActive(slot);
		return kIOReturnSuccess;
	}
	if (vmShared == 2)
		return rtOpenPooled(owner, slot, c);
	if (vmShared)
		return rtOpenShared(owner, slot, c);
	uint32_t vmid = 0;
	for (vmid = 8; vmid <= 15 && vmidUsed[vmid]; vmid++) {}
	if (vmid > 15)
		return kIOReturnNoResources;
	/* GC 12.0.x has one MEC with 2 pipes of 4 queues (gfx_v12_0.c:1415-1423): pipe
	 * and queue numbers above that alias real slots (round 4: a queue on "pipe 2"
	 * read back the kernel ring's HQD), so at most 7 client queues exist. */
	uint32_t pipe = 0, queue = 0;
	for (; pipe < 2; pipe++) {
		for (queue = 0; queue < 4; queue++)
			if (!(pipe == 0 && queue == 0) && !queueUsed[pipe][queue])
				break;
		if (queue < 4)
			break;
	}
	if (pipe == 2)
		return kIOReturnNoResources;
	uint64_t table = 0;
	if (!devHeap.size() || !devHeap.alloc(kVmTableBytes, table))
		return kIOReturnNoMemory;
	if (kVmQueueBase + slot * kVmQueueStride + kVmKernarg + 0x1000 > pool.size) {
		devHeap.free(table);
		return kIOReturnNoMemory;
	}
	*c = RtClient {};
	c->owner = owner; c->vmid = vmid; c->pipe = pipe; c->queue = queue;
	c->tableOffset = table; c->rootMc = vramMc(table);
	if (!gpuPhysical(c->rootMc, c->rootPhys)) {
		devHeap.free(table); *c = RtClient {};
		return kIOReturnNoMemory;
	}
	c->tableShadow = reinterpret_cast<uint64_t *>(IOMalloc(kVmTableBytes));
	if (!c->tableShadow) {
		devHeap.free(table); *c = RtClient {};
		return kIOReturnNoMemory;
	}
	bzero(c->tableShadow, kVmTableBytes);
	GpuVmTable::denseRoot(c->tableShadow, c->rootPhys);
	const uint32_t qoff = kVmQueueBase + slot * kVmQueueStride;
	for (uint32_t off = 0; off < 0x7000; off += 4)
		*poolDw(qoff + off) = 0;
	c->kernargCpu = poolDw(qoff + kVmKernarg);
	c->queueCpu = poolDw(qoff + kVmPq);
	c->fenceCpu = poolDw(qoff + kVmFence);
	c->gfxFenceCpu = poolDw(qoff + kVmFence + kGfxFenceSlot);   // W12k: the client's gfx fence dword, in the same page (zeroed just above)
	c->gfxFenceMc = poolMc(qoff + kVmFence + kGfxFenceSlot);
	c->sdmaFenceCpu = poolDw(qoff + kVmFence + kSdmaFenceSlot);
	c->sdmaFenceMc = poolMc(qoff + kVmFence + kSdmaFenceSlot);
	c->timelineCpu = reinterpret_cast<volatile uint64_t *>(poolDw(qoff + kVmFence + kTimelineBase));
	const uint64_t qva = c->nextVa; c->nextVa += 0x1000;
	const uint64_t eva = c->nextVa; c->nextVa += 0x1000;
	const uint64_t rva = c->nextVa; c->nextVa += 0x1000;
	const uint64_t wva = c->nextVa; c->nextVa += 0x1000;
	c->fenceVa = c->nextVa; c->nextVa += 0x1000;
	c->kernargVa = c->nextVa; c->nextVa += 0x1000;
	c->queueVa = qva;
	c->mqdMc = poolMc(qoff + kVmMqd);
	c->eopVa = eva;
	c->rptrVa = rva;
	c->wpollVa = wva;
	if (!vmMap(*c, qva, poolMc(qoff + kVmPq), kPqSize, true) ||
	    !vmMap(*c, eva, poolMc(qoff + kVmEop), 0x1000, false) ||
	    !vmMap(*c, rva, poolMc(qoff + kVmRptr), 0x1000, false) ||
	    !vmMap(*c, wva, poolMc(qoff + kVmWptr), 0x1000, false) ||
	    !vmMap(*c, c->fenceVa, poolMc(qoff + kVmFence), 0x1000, false) ||
	    !vmMap(*c, c->kernargVa, poolMc(qoff + kVmKernarg), 0x1000, false) ||
	    !c->pm4.init(poolDw(qoff + kVmPq), qva, kPqSize) || !vmContextInit(*c)) {
		IOFree(c->tableShadow, kVmTableBytes); devHeap.free(table); *c = RtClient {};
		return kIOReturnNoMemory;
	}
	c->doorbell = (0x0d + slot) * 2;
	/* A VMID taken by a new owner is flushed before first use (amdgpu_vmid_grab
	 * sets needs_flush, amdgpu_vm_flush emits it): no stale translations from
	 * an earlier client or an earlier boot. A timeout is logged, not fatal. */
	(void)vmInvalidate(vmid, "client context enable");
	vmidUsed[vmid] = true; queueUsed[pipe][queue] = true;
	if (!hqdInitFor(false, pipe, queue, vmid, poolMc(qoff + kVmMqd), eva >> 8, qva >> 8,
	               rva, wva, c->doorbell)) {
		vmidUsed[vmid] = false; queueUsed[pipe][queue] = false;
		IOFree(c->tableShadow, kVmTableBytes); devHeap.free(table); *c = RtClient {};
		return kIOReturnNotResponding;
	}
	markClientActive(slot);
	RLOG("vmid %u: client queue activated MEC1 pipe %u queue %u, PDB2 MC 0x%llx physical 0x%llx, doorbell dword %u",
	     vmid, pipe, queue, c->rootMc, c->rootPhys, c->doorbell);
	vmOpTrace("open", vmid, pipe, queue);
	if (!vmSurveyClientDone) {
		vmSurveyClientDone = true;
		vmSurvey("after the first client opened");
	}
	return kIOReturnSuccess;
}

/* rdna4-vmshared=1 (vmshared.cpp): the client has a VMID and page tables but no queue. Same VA layout for the pages it keeps (kernarg, fence), plus
 * the IB page the kernel writes each dispatch into. */
IOReturn RDNA4Compute::rtOpenShared(const void *owner, uint32_t slot, RtClient *c) {
	rdna4Step("rtOpenShared: shared queues (vmSharedEnsure)");
	if (!vmSharedEnsure())
		return kIOReturnNotReady;
	rdna4Step("rtOpenShared: shared queues up; page table");
	uint32_t vmid = 0;
	for (vmid = 8; vmid <= 15 && vmidUsed[vmid]; vmid++) {}
	if (vmid > 15)
		return kIOReturnNoResources;
	// The slot's own queue, or the other one if a dead job took that out of service (vmshared.cpp, recoverSharedQueue).
	uint32_t sq = slot & 1;
	if (sharedQ[sq].wedged || !sharedQ[sq].up)
		sq ^= 1;
	if (sharedQ[sq].wedged || !sharedQ[sq].up)
		return kIOReturnNotResponding;
	uint64_t table = 0;
	const bool cpu = owner == cpuTableOwner && heap.alloc(kVmTableBytes, table);
	if (!cpu && (!devHeap.size() || !devHeap.alloc(kVmTableBytes, table)))
		return kIOReturnNoMemory;
	auto freeTable = [&]() { cpu ? heap.free(table) : devHeap.free(table); };
	if (kVmQueueBase + slot * kVmQueueStride + kVmIb + 0x1000 > pool.size) {
		freeTable();
		return kIOReturnNoMemory;
	}
	*c = RtClient {};
	c->owner = owner; c->vmid = vmid; c->shared = true; c->sq = static_cast<uint8_t>(sq);
	c->pipe = sharedQ[sq].pipe; c->queue = sharedQ[sq].queue;   // for reporting; the client owns no HQD
	c->tableOffset = table; c->rootMc = cpu ? poolMc(table) : vramMc(table);
	c->tableCpu = cpu;
	if (!gpuPhysical(c->rootMc, c->rootPhys)) {
		freeTable(); *c = RtClient {};
		return kIOReturnNoMemory;
	}
	c->tableShadow = reinterpret_cast<uint64_t *>(IOMalloc(kVmTableBytes));
	if (!c->tableShadow) {
		freeTable(); *c = RtClient {};
		return kIOReturnNoMemory;
	}
	bzero(c->tableShadow, kVmTableBytes);
	GpuVmTable::denseRoot(c->tableShadow, c->rootPhys);
	if (cpu) {   // the whole table once (the pool's heap holds whatever was there): later syncs copy only the entries they change
		/* Zeroed by SDMA and only the root's and directories' pages written through the BAR: CPU writes to the pool make some
		 * 12 MB/s, the whole table a stall of 650 ms in the client's first draw (the boot's progress bar stopped). */
		uint32_t fill[Sdma::kFillDwords];
		Sdma::constFill(fill, poolMc(table), 0, kVmTableBytes);
		const bool zeroed = sdmaRun(fill, Sdma::kFillDwords, 2000);

		memcpy(poolWc + table, c->tableShadow, zeroed ? 0x3000 : kVmTableBytes);
		__builtin_ia32_sfence();
		(void)*reinterpret_cast<volatile uint32_t *>(poolCpu + table);
		flushHdp();
	}
	const uint32_t qoff = kVmQueueBase + slot * kVmQueueStride;
	c->poolOff = qoff;
	rdna4Step("rtOpenShared: zeroing the client's pool pages (CPU writes to VRAM)");
	for (uint32_t off = 0; off < 0x8000; off += 4)
		*poolDw(qoff + off) = 0;
	rdna4Step("rtOpenShared: HDP flush");
	flushHdp();
	rdna4Step("rtOpenShared: mapping fence, kernarg and IB pages");
	c->kernargCpu = poolDw(qoff + kVmKernarg);
	c->fenceCpu = poolDw(qoff + kVmFence);
	/* W12k: the client's gfx fence dword (same page, zeroed above): without it a shared-queue client cannot submit gfx IBs (Kiln's boot 13 dry run:
	 * SubmitGfxIb 'resource shortage', gfx-client 'setup'); rtOpenInner sets the same two fields. */
	c->gfxFenceCpu = poolDw(qoff + kVmFence + kGfxFenceSlot);
	c->gfxFenceMc = poolMc(qoff + kVmFence + kGfxFenceSlot);
	c->sdmaFenceCpu = poolDw(qoff + kVmFence + kSdmaFenceSlot);
	c->sdmaFenceMc = poolMc(qoff + kVmFence + kSdmaFenceSlot);
	c->timelineCpu = reinterpret_cast<volatile uint64_t *>(poolDw(qoff + kVmFence + kTimelineBase));
	/* The same VA slots as the HQD path (six pages), of which the queue's four stay unmapped, then the IB page. */
	c->nextVa += 4 * 0x1000;
	c->fenceVa = c->nextVa; c->nextVa += 0x1000;
	c->kernargVa = c->nextVa; c->nextVa += 0x1000;
	c->ibVa = c->nextVa; c->nextVa += 0x1000;
	if (!vmMap(*c, c->fenceVa, poolMc(qoff + kVmFence), 0x1000, false) ||
	    !vmMap(*c, c->kernargVa, poolMc(qoff + kVmKernarg), 0x1000, false) ||
	    !vmMap(*c, c->ibVa, poolMc(qoff + kVmIb), 0x1000, true) || (rdna4Step("rtOpenShared: VM context"), !vmContextInit(*c))) {
		IOFree(c->tableShadow, kVmTableBytes); freeTable(); *c = RtClient {};
		return kIOReturnNoMemory;
	}
	c->doorbell = sharedQ[sq].doorbell;
	rdna4Step("rtOpenShared: TLB invalidate");
	(void)vmInvalidate(vmid, "client context enable");
	rdna4Step("rtOpenShared: TLB invalidate done");
	vmidUsed[vmid] = true;
	markClientActive(slot);
	RLOG("vmid %u: shared-queue client (rdna4-vmshared) on shared queue %u (MEC1 pipe %u queue %u, VMID 0), PDB2 MC 0x%llx, IB VA 0x%llx",
	     vmid, sq, sharedQ[sq].pipe, sharedQ[sq].queue, c->rootMc, c->ibVa);
	vmOpTrace("open", vmid, c->pipe, c->queue);
	if (!vmSurveyClientDone) {
		vmSurveyClientDone = true;
		vmSurvey("after the first client opened");
	}
	return kIOReturnSuccess;
}

/* rdna4-vmshared=2: a client is an address space (sparse tables), a PASID and three pool pages; it holds no VMID and no queue until it submits. */
IOReturn RDNA4Compute::rtOpenPooled(const void *owner, uint32_t slot, RtClient *c) {
	if (!vmSharedEnsure())
		return kIOReturnNotReady;
	// The slot's own queue, or the other one if a dead job took that out of service, as rtOpenShared does: without this every
	// process opened on an odd (or even) slot after a wedge was refused the GPU until a reboot (iconservicesagent's own job wedged
	// queue 1, and VideoToolbox's decoder services then had no Metal device, 2026-11-29).
	uint32_t sq = slot & 1;
	if (sharedQ[sq].wedged || !sharedQ[sq].up)
		sq ^= 1;
	if (sharedQ[sq].wedged || !sharedQ[sq].up)
		return kIOReturnNotResponding;
	uint32_t area = 0;
	if (!PtPages::areaFor(kVmDynBase, kVmDynStride, slot, kGfxOffset, area) || area + kVmDynStride > pool.size)
		return kIOReturnNoMemory;   // the old 64 KiB-slot layout put slot 64 on the gfx ring; this one is checked against it
	if (!devHeap.size())
		return kIOReturnNoMemory;
	*c = RtClient {};
	c->owner = owner; c->shared = true; c->sq = static_cast<uint8_t>(sq);
	c->pipe = sharedQ[sq].pipe; c->queue = sharedQ[sq].queue;
	c->pasid = slot + 1;
	c->poolOff = area - kVmFence;       // poolOff + kVmFence / kVmKernarg / kVmIb are the three pages of the area
	if (!sparseOpen(*c, PtPages::kMaxPages)) {
		*c = RtClient {};
		return kIOReturnNoMemory;
	}
	for (uint32_t off = 0; off < kVmDynStride; off += 4)
		*poolDw(area + off) = 0;
	flushHdp();
	c->kernargCpu = poolDw(c->poolOff + kVmKernarg);
	c->fenceCpu = poolDw(c->poolOff + kVmFence);
	/* W12k: the client's gfx fence dword (same page, zeroed above), as rtOpenInner and rtOpenShared set it: without it SubmitGfxIb answers
	 * 'resource shortage' and the gfx client self-test fails 'setup' (Kiln's boot 13 + rdna4-vmshared=2 dry run). */
	c->gfxFenceCpu = poolDw(c->poolOff + kVmFence + kGfxFenceSlot);
	c->gfxFenceMc = poolMc(c->poolOff + kVmFence + kGfxFenceSlot);
	c->sdmaFenceCpu = poolDw(c->poolOff + kVmFence + kSdmaFenceSlot);
	c->sdmaFenceMc = poolMc(c->poolOff + kVmFence + kSdmaFenceSlot);
	c->timelineCpu = reinterpret_cast<volatile uint64_t *>(poolDw(c->poolOff + kVmFence + kTimelineBase));
	c->nextVa += 4 * 0x1000;
	c->fenceVa = c->nextVa; c->nextVa += 0x1000;
	c->kernargVa = c->nextVa; c->nextVa += 0x1000;
	c->ibVa = c->nextVa; c->nextVa += 0x1000;
	if (!vmMap(*c, c->fenceVa, poolMc(c->poolOff + kVmFence), 0x1000, false) ||
	    !vmMap(*c, c->kernargVa, poolMc(c->poolOff + kVmKernarg), 0x1000, false) ||
	    !vmMap(*c, c->ibVa, poolMc(c->poolOff + kVmIb), 0x1000, true)) {
		sparseTeardown(*c, true);
		*c = RtClient {};
		return kIOReturnNoMemory;
	}
	c->doorbell = sharedQ[sq].doorbell;
	markClientActive(slot);
	RLOG("client slot %u (PASID %u) opened on shared queue %u: %u table pages (%u chunk), no VMID until its first job, %u shadow pages wired in all",
	     slot, c->pasid, sq, c->sp->s.pages(), c->sp->s.chunksHeld(), sparseShadowPages);
	vmOpTrace("open (pooled)", 0, c->pipe, c->queue);
	if (!vmSurveyClientDone) {
		vmSurveyClientDone = true;
		vmSurvey("after the first client opened");
	}
	return kIOReturnSuccess;
}

bool RDNA4Compute::initPresentationTimer() {
	if (presentTimer)
		return true;
	if (!env.owner || !(presentWorkLoop = env.owner->getWorkLoop()))
		return false;
	auto *context = OSTypeAlloc(RDNA4PresentContext);
	if (!context || !context->init()) {
		OSSafeReleaseNULL(context);
		presentWorkLoop = nullptr;
		return false;
	}
	context->compute = this;
	presentContext = context;
	presentTimer = IOTimerEventSource::timerEventSource(context, presentTimerAction);
	if (!presentTimer || presentWorkLoop->addEventSource(presentTimer) != kIOReturnSuccess) {
		OSSafeReleaseNULL(presentTimer);
		context->compute = nullptr;
		context->release();
		presentContext = nullptr;
		presentWorkLoop = nullptr;
		return false;
	}
	return true;
}

void RDNA4Compute::stopPresentationTimer() {
	idleStop();        // P2: the idle accounting's poll timer goes away with the presentation timer (shutdown/quiesce)
	if (presentTimer) {
		presentTimer->cancelTimeout();
		if (presentWorkLoop)
			presentWorkLoop->removeEventSource(presentTimer);
		presentTimer->release();
		presentTimer = nullptr;
	}
	if (presentContext) {
		static_cast<RDNA4PresentContext *>(presentContext)->compute = nullptr;
		presentContext->release();
		presentContext = nullptr;
	}
	presentWorkLoop = nullptr;
}

void RDNA4Compute::schedulePresentationTimer() {
	if (presentTimer) {
		presentTimer->setTimeoutMS(1);
	}
}

void RDNA4Compute::schedulePresentationRetry() {
	// This is deliberately a racy hint: a present submission arms the timer,
	// while a busy client must not turn the framebuffer work loop into a 1 kHz
	// lock-poll.  If work is still pending, retry after a bounded backoff.
	if (presentTimer && presentPending) {
		presentTimer->setTimeoutMS(8);
		if (detailedFlipTrace())
			RLOG("present timer: retry armed in 8 ms (%u pending)", presentPending);
	}
}

void RDNA4Compute::presentTimerAction(OSObject *owner, IOTimerEventSource *) {
	auto *context = static_cast<RDNA4PresentContext *>(owner);
	if (context && context->compute)
		context->compute->presentTimerTick();
}

RDNA4Compute::PresentSlot *RDNA4Compute::presentSlot(uint64_t id, const void *owner) {
	for (PresentSlot &slot : presentSlots)
		if (slot.state && slot.id == id && slot.owner == owner)
			return &slot;
	return nullptr;
}

void RDNA4Compute::completePresentLocked(PresentSlot &slot, IOReturn result, uint64_t frame) {
	if (slot.state == 1 && presentPending)
		presentPending--;
	slot.state = 2;
	slot.result = result;
	slot.frame = frame;
}

void RDNA4Compute::dropPendingPresentsLocked(IOReturn result) {
	for (PresentSlot &slot : presentSlots)
		if (slot.state == 1)
			completePresentLocked(slot, result, 0);
	if (!presentActive) {
		presentOwner = nullptr;
		presentHandle = 0;
		presentOffset = 0;
		presentSurface = {};
	}
}

void RDNA4Compute::presentTimerTick() {
	uint64_t id = 0;
	const void *owner = nullptr;
	Flip::Surface surface {};
	if (!rtLock || !IOLockTryLock(rtLock)) {
		// The framebuffer work-loop timer must never wait behind a client
		// dispatch, SDMA transfer, or restore.  Retry only while a present is
		// pending, with a backoff rather than a 1 ms lock poll.
		if (detailedFlipTrace())
			RLOG("present timer: rtLock busy; retry");
		schedulePresentationRetry();
		return;
	}
	checkPresentationTimeoutLocked();
	for (const PresentSlot &slot : presentSlots) {
		if (slot.state == 1 && (!id || slot.id < id)) {
			id = slot.id;
			owner = slot.owner;
		}
	}
	if (id)
		surface = presentSurface;
	IOLockUnlock(rtLock);
	if (!id) {
		if (detailedFlipTrace())
			RLOG("present timer: wake with no pending slot");
		return;
	}
	if (!presentNoVblankTicks && detailedFlipTrace())
		RLOG("present timer: service id %llu on OTG%u HUBP%u", id, surface.otg, surface.hubp);

	uint64_t frame = 0;
	// A one-millisecond bounded poll avoids the old 100 ms work-loop stall,
	// while still giving the emulator/card a chance to advance the frame
	// counter between timer callbacks.  Re-arming remains bounded below.
	if (!Flip::waitNextVblank(*this, surface.otg, 1, frame)) {
		if (detailedFlipTrace() &&
		    (!presentNoVblankTicks || (presentNoVblankTicks % 25) == 24))
			RLOG("present timer: id %llu no vblank in 1 ms (retry %u)", id,
			     presentNoVblankTicks + 1);
		if (!IOLockTryLock(rtLock)) {
			if (detailedFlipTrace())
				RLOG("present timer: rtLock busy after vblank miss; retry");
			schedulePresentationRetry();
			return;
		}
		PresentSlot *slot = presentSlot(id, owner);
		if (slot && slot->state == 1 && ++presentNoVblankTicks >= 100) {
			completePresentLocked(*slot, kIOReturnTimeout, 0);
			for (PresentSlot &pending : presentSlots)
				if (pending.state == 1)
					completePresentLocked(pending, kIOReturnTimeout, 0);
			if (presentActive)
				(void)restorePresentationLocked("present vblank timeout");
			else
				clearPresentationLocked();
			presentNoVblankTicks = 0;
		}
		const bool again = presentPending != 0;
		IOLockUnlock(rtLock);
		if (again)
			schedulePresentationTimer();
		return;
	}
	if (detailedFlipTrace())
		RLOG("present timer: id %llu saw vblank frame %llu; attempting latch", id, frame);

	if (!IOLockTryLock(rtLock)) {
		if (detailedFlipTrace())
			RLOG("present timer: rtLock busy after vblank; retry");
		schedulePresentationRetry();
		return;
	}
	presentNoVblankTicks = 0;
	checkPresentationTimeoutLocked();
	PresentSlot *slot = presentSlot(id, owner);
	if (slot && slot->state == 1) {
		RtBuffer *buffer = bufferFor(owner, slot->handle);
		const uint64_t bytes = Flip::surfaceBytes(surface.pitch, surface.height);
		if (!buffer || !buffer->device || (slot->offset & 255u) ||
		    slot->offset > buffer->bytes || bytes > buffer->bytes - slot->offset ||
		    slot->offset > ~0ull - buffer->mc) {
			completePresentLocked(*slot, kIOReturnAborted, 0);
		} else {
			// Arm rollback before touching the address: flipTo is allowed to
			// report failure after the user address has latched.
			presentActive = true;
			presentOwner = owner;
			presentHandle = slot->handle;
			presentOffset = slot->offset;
			presentStarted = mach_absolute_time();
			presentSurface = surface;
			if (detailedFlipTrace())
				RLOG("present timer: id %llu flip target 0x%llx", id, buffer->mc + slot->offset);
			if (!Flip::flipTo(*this, surface, buffer->mc + slot->offset, "present async",
			                  nullptr, true)) {
				completePresentLocked(*slot, kIOReturnNotResponding, 0);
				RLOG("present timer: id %llu latch failed; restoring desktop", id);
				(void)restorePresentationLocked("present async failure");
			} else {
				completePresentLocked(*slot, kIOReturnSuccess, frame);
				if (detailedFlipTrace())
					RLOG("present timer: id %llu complete at frame %llu", id, frame);
			}
		}
	}
	if (!presentActive && !presentPending)
		clearPresentationLocked();
	const bool again = presentPending != 0;
	IOLockUnlock(rtLock);
	if (again)
		schedulePresentationTimer();
}

void RDNA4Compute::clearPresentationLocked() {
	presentActive = false;
	presentOwner = nullptr;
	presentHandle = 0;
	presentOffset = 0;
	presentStarted = 0;
	presentSurface = {};
	presentNoVblankTicks = 0;
}

IOReturn RDNA4Compute::restorePresentationLocked(const char *why) {
	dropPendingPresentsLocked(kIOReturnAborted);
	if (!presentActive) {
		clearPresentationLocked();
		return kIOReturnSuccess;
	}
	const bool restored = Flip::flipTo(*this, presentSurface, presentSurface.desktop,
	                                   why ? why : "restore");
	if (restored) {
		RLOG("present: restored desktop (%s)", why ? why : "requested");
		clearPresentationLocked();
		return kIOReturnSuccess;
	}
	RLOG("present: desktop restore failed (%s)", why ? why : "requested");
	// flipTo can fail after the user address has latched. Keep the state
	// armed so a later client call retries the 30 s auto-restore.
	presentStarted = mach_absolute_time();
	return kIOReturnNotResponding;
}

void RDNA4Compute::checkPresentationTimeoutLocked() {
	if (!presentActive)
		return;
	uint64_t span = 0;
	nanoseconds_to_absolutetime(30000000000ull, &span);
	if (mach_absolute_time() - presentStarted >= span)
		(void)restorePresentationLocked("timeout");
}

// The Metal driver's held-surface settings for the info call (RDNA4_FLAG_HELD): each on unless its boot-arg is 0.
static uint64_t heldFlags() {
	uint32_t v = 1;
	uint64_t flags = RDNA4_FLAG_HELD;
	if (!PE_parse_boot_argn("rdna4-appheld", &v, sizeof(v)) || v)
		flags |= RDNA4_FLAG_APPHELD;
	v = 1;
	if (!PE_parse_boot_argn("rdna4-nativeheld", &v, sizeof(v)) || v)
		flags |= RDNA4_FLAG_NATIVEHELD;
	return flags;
}

IOReturn RDNA4Compute::rtInfo(const void *owner, uint64_t out[9]) {
	rdna4Step("rtInfo");
	Locked g(rtLock);
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	checkPresentationTimeoutLocked();
	out[0] = RDNA4_COMPUTE_ABI;
	out[1] = rtStage;
	out[2] = (rtReady ? RDNA4_FLAG_READY : 0) | (rtWedged ? RDNA4_FLAG_WEDGED : 0) |
	         (dmaReady ? RDNA4_FLAG_DMA : 0) | heldFlags();
	const bool dev = dmaReady && devHeap.size();          // where buffers come from
	const GpuHeap::Heap &h = dev ? devHeap : heap;
	out[3] = h.size();
	out[4] = h.freeBytes();
	out[5] = dev ? vramMc(devHeap.base()) : poolMc(kHeapOffset);
	rdna4Step("rtInfo: done");
	RtClient *c = vmClientFor(owner);
	out[6] = c ? c->vmid : 0;
	out[7] = c ? c->pipe : 0;
	out[8] = c ? c->queue : 0;
	if (vmEnabled && c)
		out[2] |= RDNA4_FLAG_VM;
	if (resumed)
		out[2] |= RDNA4_FLAG_RESUMED;
	if (vmEnabled && c && gfxClientReady() == kIOReturnSuccess)
		out[2] |= RDNA4_FLAG_GFX | RDNA4_FLAG_GFX_WORKLOAD;
	if (vmEnabled && c && sdma1Up)
		out[2] |= RDNA4_FLAG_SDMA_ASYNC;
	if (vmEnabled && c && gfxClientReady() == kIOReturnSuccess)
		out[2] |= RDNA4_FLAG_TIMELINE;
	if (vmEnabled && c && scratchEngines())
		out[2] |= RDNA4_FLAG_SCRATCH;
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtSensors(const void *owner, RDNA4Sensors &out) {
	{
		Locked g(rtLock);
		const IOReturn state = ownerStateLocked(owner);
		if (state != kIOReturnSuccess)
			return state;
	}
	return readMetricsTable(&out, nullptr, kSmuBusyMs, kSmuBusyMs, true) ? kIOReturnSuccess : kIOReturnNotResponding;
}

IOReturn RDNA4Compute::rtSensorsEx(const void *owner, RDNA4SensorsEx &out) {
	{
		Locked g(rtLock);
		const IOReturn state = ownerStateLocked(owner);
		if (state != kIOReturnSuccess)
			return state;
	}
	return readMetricsTable(nullptr, &out, kSmuBusyMs, kSmuBusyMs, true) ? kIOReturnSuccess : kIOReturnNotResponding;
}

bool RDNA4Compute::statisticsSample(RDNA4Sensors &s, RDNA4SensorsEx &ex, uint64_t &heapBytes, uint64_t &heapFree) {
	{
		Locked g(rtLock);
		if (!rtReady)
			return false;
		const GpuHeap::Heap &h = dmaReady && devHeap.size() ? devHeap : heap;   // (where buffers come from, as rtInfo)
		heapBytes = h.size();
		heapFree = h.freeBytes();
	}
	return readMetricsTable(&s, &ex, kSmuBusyMs, kSmuBusyMs, true);
}

IOReturn RDNA4Compute::rtSleepTest(const void *owner, uint32_t phase) {
	uint32_t enabled = 0;
	if (!requestedPowerManagement() ||
	    !PE_parse_boot_argn("rdna4-sleeptest", &enabled, sizeof(enabled)) || !enabled)
		return kIOReturnUnsupported;
	if (phase != 1 && phase != 2)
		return kIOReturnBadArgument;
	/* IOUserClient::initWithTask already requires kIOClientPrivilegeAdministrator;
	 * this selector is therefore root-only along with the rest of this service. */
	{
		Locked g(rtLock);
		if (!clientFor(owner))
			return kIOReturnNotFound;
	}
	if (phase == 1) {
		RLOG("power: debug sleep selector phase 1");
		powerSleepRequest();
		powerWillSleep();
	} else {
		RLOG("power: debug sleep selector phase 2");
		powerDidWake();
	}
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtQuiesce(const void *owner) {
	/* The user client is administrator-only.  This selector deliberately calls
	 * the same path as the root-domain shutdown/restart notification so that a
	 * monitor reset can compare a stopped card with an inherited live card. */
	uint32_t enabled = 0;
	if (!PE_parse_boot_argn("rdna4-quiesce-test", &enabled, sizeof(enabled)) || !enabled)
		return kIOReturnUnsupported;
	{
		Locked g(rtLock);
		if (!clientFor(owner))
			return kIOReturnNotFound;
	}
	quiesceForShutdown("debug quiesce");
	return kIOReturnSuccess;
}

// Contents are zero (allocLocked): the memory may have been another client's.
IOReturn RDNA4Compute::rtAlloc(const void *owner, uint64_t bytes, uint64_t &handle, uint64_t &gpu, bool dcc) {
	Locked g(rtLock);
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	return allocLocked(owner, bytes, handle, gpu, dcc);
}

// A client's VA in 64 KiB granules, one bit each, per client slot: taken first fit, given back exactly; the dense tables' 4 GiB from
// kVaStart, the sparse ones' 16 GiB. The list of holes it replaces held 32: a range freed with them all taken was lost, and the
// paravirtual host's churn of mappings and shadows filled the client's VA within minutes (Mission Control: every draw then failed to
// map); the sparse tables kept the list until WindowServer's VA on our accelerator ran out the same way after 11 minutes (2026-11-21).
// The VA below nextVa when the bitmap is first used (the client's queue, fence and kernarg pages, taken by bumping nextVa) is marked taken.
uint64_t *RDNA4Compute::vaBitsOf(RtClient &c)
{
	uint64_t *&bits = vaBits[&c - clients];

	if (!bits)   // kept for the slot once made (8 KiB)
		bits = static_cast<uint64_t *>(IOMalloc(kSparseVaGranules / 8));

	if (!bits)
		return nullptr;

	if (!c.vaBitsReady) {
		const uint64_t below = c.nextVa > GpuVm::kVaStart ? (c.nextVa - GpuVm::kVaStart + 0xffff) >> 16 : 0;

		memset(bits, 0, kSparseVaGranules / 8);

		for (uint64_t g = 0; g < below && g < kSparseVaGranules; g++)
			bits[g / 64] |= 1ull << (g % 64);

		c.vaFirstFree = static_cast<uint32_t>(below < kSparseVaGranules ? below : kSparseVaGranules);
		c.vaBitsReady = true;
	}

	return bits;
}

// VA for a buffer of `bytes`, 64 KiB aligned; 0 if there is none.
uint64_t RDNA4Compute::vaTake(RtClient &c, uint64_t bytes)
{
	const uint64_t size = (bytes + 0xffff) & ~0xffffull, n = size >> 16, granules = c.sp ? kSparseVaGranules : kVaGranules;
	uint64_t *bits = vaBitsOf(c);

	if (!bits || !n || n > granules)
		return 0;

	const uint64_t startAt = c.vaFirstFree < granules ? c.vaFirstFree : 0;
	uint64_t firstFree = granules;
	for (uint64_t g = startAt; g + n <= granules;) {
		if (!(g % 64) && bits[g / 64] == ~0ull) {   // a word all taken
			g += 64;
			continue;
		}
		if (firstFree == granules) {
			if (!(g % 64) && bits[g / 64] != ~0ull) {
				firstFree = g + static_cast<uint64_t>(__builtin_ctzll(~bits[g / 64]));
			} else if (!(bits[g / 64] >> (g % 64) & 1)) {
				firstFree = g;
			}
		}

		uint64_t run = 0;

		while (run < n && !(bits[(g + run) / 64] >> ((g + run) % 64) & 1))
			run++;

		if (run < n) {
			g += run + 1;
			continue;
		}

		for (uint64_t i = g; i < g + n; i++)
			bits[i / 64] |= 1ull << (i % 64);

		const uint64_t va = GpuVm::kVaStart + (g << 16);

		c.nextVa = va + size > c.nextVa ? va + size : c.nextVa;
		if (firstFree == granules || firstFree == g) {
			uint64_t next = g + n;
			while (next < granules && (bits[next / 64] >> (next % 64) & 1))
				next++;
			c.vaFirstFree = static_cast<uint32_t>(next);
		} else {
			c.vaFirstFree = static_cast<uint32_t>(firstFree);
		}

		return va;
	}

	if (firstFree < granules)
		c.vaFirstFree = static_cast<uint32_t>(firstFree);
	vaFull(c, bits, granules, size);

	return 0;
}

// (why a buffer got no VA: WindowServer's 4 GiB ran out with three 4K video players, and the texture it then lacked aborted it, 2026-12-02)
void RDNA4Compute::vaFull(const RtClient &c, const uint64_t *bits, uint64_t granules, uint64_t size)
{
	static uint32_t logged;
	uint64_t used = 0, run = 0, largest = 0;

	if (logged >= 8)
		return;

	logged++;

	for (uint64_t g = 0; g < granules; g++) {
		const bool taken = bits[g / 64] >> (g % 64) & 1;

		used += taken;
		run = taken ? 0 : run + 1;
		largest = run > largest ? run : largest;
	}

	RLOG("vmid %u: no VA for %llu bytes: %llu of %llu MiB taken, the largest free run %llu MiB", c.vmid, size, used >> 4, granules >> 4,
	     largest >> 4);
}

// A freed buffer's VA back to the client.
void RDNA4Compute::vaGive(RtClient &c, uint64_t va, uint64_t bytes)
{
	uint64_t size = (bytes + 0xffff) & ~0xffffull;
	uint64_t *bits = vaBitsOf(c);

	if (!bits || va < GpuVm::kVaStart)
		return;

	const uint64_t first = (va - GpuVm::kVaStart) >> 16;
	if (first < c.vaFirstFree)
		c.vaFirstFree = static_cast<uint32_t>(first);
	for (uint64_t g = first; g < kSparseVaGranules && size; g++, size -= 0x10000)
		bits[g / 64] &= ~(1ull << (g % 64));
}

// The caller gets kIOReturnNoMemory, which says nothing of why: with no line here, an app that had used up its page-table quota looked like
// any other failed allocation.
void RDNA4Compute::reportNotMapped(RtClient &c, uint64_t bytes, uint64_t va)
{
	uint64_t repeats;

	if (reportHostRefusal(c.hostRefusals.gpuMapping, repeats))
		RLOG("buffer not mapped: unix_us=%llu pid %d (%s) %llu bytes at VA 0x%llx (0: no free addresses), table pages %u of %u, "
		     "%u shadow pages of %u in all, repeats=%llu", hostFailureTimeUs(), c.pid, c.proc, bytes, va, c.sp ? c.sp->s.pages() : 0,
		     c.sp ? c.sp->s.quota() : 0, sparseShadowPages, kSparseShadowMax, repeats);
}

// rtAlloc under rtLock: a buffer of the owner's, mapped into its VM.
IOReturn RDNA4Compute::allocLocked(const void *owner, uint64_t bytes, uint64_t &handle, uint64_t &gpu, bool dcc) {
	RtClient *c = vmClientFor(owner);
	if (vmEnabled && !c)
		return kIOReturnNoResources;
	const bool dev = dmaReady && devHeap.size();
	GpuHeap::Heap &h = dev ? devHeap : heap;
	if (!bytes || bytes > h.size())
		return kIOReturnBadArgument;
	// DCC (AMDGPU_PTE_DCC): the device heap's 64 KiB granules and the client VA's 64 KiB granules align the mapping; require it.
	if (dcc && (!dev || (bytes & 0xffffull)))
		return kIOReturnBadArgument;
	const uint32_t slot = findFreeBufferSlot();
	if (slot == bufferCap() || clientOverQuota(owner, false))
		return kIOReturnNoResources;
	uint64_t off;
	if (!h.alloc(bytes, off)) {
		uint64_t repeats;
		if (c && reportHostRefusal(c->hostRefusals.videoMemory, repeats))
			RLOG("no video memory: unix_us=%llu pid %d (%s) %llu bytes, %llu of %llu MiB free repeats=%llu",
			     hostFailureTimeUs(), c->pid, c->proc, bytes, h.freeBytes() >> 20, h.size() >> 20, repeats);
		return kIOReturnNoMemory;
	}

	// Zeroed: the heaps hand out what other clients left. Without the copy engine the CPU zeroes the pool it reaches.
	const uint64_t length = h.lengthOf(off);

	if (dmaReady) {
		if (!vramZero(dev ? vramMc(off) : poolMc(off), length)) {
			h.free(off);
			return kIOReturnNotResponding;
		}
	} else {
		memset(poolWc + off, 0, length);
		__builtin_ia32_sfence();
		flushHdp();
	}

	RtBuffer &b = buffers[slot];
	const uint16_t generation = nextGen(b.gen);
	b = RtBuffer {};
	b.owner = owner;
	b.offset = off;
	b.bytes = bytes;
	b.mc = dev ? vramMc(off) : poolMc(off);
	b.gen = generation;
	b.device = dev;
	b.dcc = dcc;
	if (c) {
		b.va = vaTake(*c, bytes);
		if (!b.va || !vmMap(*c, b.va, b.mc, bytes, true, dcc)) {   /* IBs live in user buffers: R|W|X like Mesa (ac_linux_drm.c:235) */
			reportNotMapped(*c, bytes, b.va);
			if (b.va)
				vaGive(*c, b.va, bytes);
			h.free(b.offset); b.owner = nullptr;
			return kIOReturnNoMemory;
		}
	}
	bufferNextHint = slot + 1 < bufferCap() ? slot + 1 : 0;
	if (RtClient *cl = c ? c : clientFor(owner))
		cl->bufferCount++;
	handle = makeHandle(slot, b.gen);
	gpu = c ? b.va : b.mc;
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtAllocHost(const void *owner, task_t task, uint64_t bytes,
                                   uint64_t flags, uint64_t &handle, uint64_t &gpu,
                                   uint64_t &user) {
	{
		Locked g(rtLock);
		IOReturn r = hostChecks(owner, bytes, flags);
		if (r != kIOReturnSuccess)
			return r;
	}
	const uint64_t rounded = (bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1);
	IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithOptions(
		kernel_task, kIODirectionInOut, rounded, GpuVm::kPageBytes);
	if (!memory)
		return kIOReturnNoMemory;
	IOMemoryMap *map = memory->createMappingInTask(task, 0, kIOMapAnywhere);
	if (!map) {
		memory->release();
		return kIOReturnNoMemory;
	}
	return mapHostUnlocked(owner, memory, map, map->getAddress(), false, bytes, flags, handle, gpu, user);
}

// A range of the caller's own memory (an IOSurface's, the native Metal device's drawables: docs/native-metal-spike.md) wired and mapped
// into its GPU address space, as rtAllocHost maps the memory it allocates; unwired when the buffer is freed.
IOReturn RDNA4Compute::rtImportHost(const void *owner, task_t task, uint64_t address, uint64_t bytes, uint64_t flags,
                                    uint64_t &handle, uint64_t &gpu) {
	if (address & (GpuVm::kPageBytes - 1))
		return kIOReturnBadArgument;
	{
		Locked g(rtLock);
		IOReturn r = hostChecks(owner, bytes, flags, false);
		if (r != kIOReturnSuccess)
			return r;
	}
	const uint64_t rounded = (bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1);
	// read-only memory (RDNA4_HOST_READ_ONLY): wired for the device to read (kIODirectionOut), mapped without WRITEABLE (mapHostUnlocked)
	IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, rounded, (flags & RDNA4_HOST_READ_ONLY) ? kIODirectionOut
	                                                                                                                  : kIODirectionInOut, task);
	if (!memory)
		return kIOReturnNoMemory;
	IOReturn r = memory->prepare();
	if (r != kIOReturnSuccess) {
		static uint32_t logged;

		if (logged++ < 8)
			RLOG("vmid %u: import of %llu bytes: wiring failed (0x%x)", vmClientFor(owner) ? vmClientFor(owner)->vmid : 0, rounded, r);
		memory->release();
		return r;
	}
	uint64_t user = 0;
	return mapHostUnlocked(owner, memory, nullptr, address, true, bytes, flags, handle, gpu, user);
}

// What a host buffer may be: a client with its own VM and DMA, flags the API knows, the per-buffer, per-client and total limits, a free slot.
IOReturn RDNA4Compute::hostChecks(const void *owner, uint64_t bytes, uint64_t flags, bool counted) {
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (!vmEnabled)
		return kIOReturnUnsupported;
	RtClient *c = vmClientFor(owner);
	if (!c || !dmaReady || !busMasterSet)
		return kIOReturnUnsupported;
	uint64_t repeats;
	if (bytes > kHostMaxBuffer) {
		if (reportHostRefusal(c->hostRefusals.bufferSize, repeats))
			RLOG("host buffer size limit: unix_us=%llu vmid=%u request %llu bytes, max %llu repeats=%llu",
			     hostFailureTimeUs(), c->vmid, bytes, kHostMaxBuffer, repeats);
		return kIOReturnNoResources;
	}
	if (!bytes || (flags & ~static_cast<uint64_t>(RDNA4_HOST_EXECUTABLE | RDNA4_HOST_READ_ONLY)))
		return kIOReturnBadArgument;
	const uint64_t rounded = (bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1);
	if (rounded < bytes || rounded > kHostMaxBuffer)
		return kIOReturnNoResources;
	const bool clientFull = counted && rounded > kHostMaxClient - c->hostBytes;
	const bool totalFull = counted && rounded > kHostMaxTotal - hostBytesTotal;
	if (clientFull || totalFull) {
		auto reportQuota = [&](HostRefusals::Window &window, const char *resource) {
			if (reportHostRefusal(window, repeats))
				RLOG("host allocation quota: unix_us=%llu vmid=%u request %llu bytes, client %llu/%llu, total %llu/%llu resource=%s repeats=%llu",
				     hostFailureTimeUs(), c->vmid, rounded, c->hostBytes, kHostMaxClient, hostBytesTotal, kHostMaxTotal, resource, repeats);
		};
		if (clientFull)
			reportQuota(c->hostRefusals.clientBytes, "client-bytes");
		if (totalFull)
			reportQuota(c->hostRefusals.totalBytes, "total-bytes");
		return kIOReturnNoResources;
	}
	const uint32_t slot = findFreeBufferSlot();
	if (slot == bufferCap()) {
		if (reportHostRefusal(c->hostRefusals.tableSlots, repeats))
			RLOG("host buffer table full: unix_us=%llu vmid=%u %u slots, request %llu bytes repeats=%llu",
			     hostFailureTimeUs(), c->vmid, bufferCap(), rounded, repeats);
		return kIOReturnNoResources;
	}
	if (clientOverQuota(owner, false)) {
		if (reportHostRefusal(c->hostRefusals.clientSlots, repeats))
			RLOG("host buffer client quota: unix_us=%llu vmid=%u %u slots, request %llu bytes repeats=%llu",
			     hostFailureTimeUs(), c->vmid, kClientBuffers, rounded, repeats);
		return kIOReturnNoResources;
	}
	return kIOReturnSuccess;
}

static IOReturn prepareHostDma(IOMemoryDescriptor *memory, uint64_t rounded, IODMACommand *&dmaOut, uint64_t *&pageBusesOut) {
	dmaOut = nullptr;
	pageBusesOut = nullptr;
	const uint64_t pageCount = rounded / GpuVm::kPageBytes;
	IODMACommand *dma = IODMACommand::withSpecification(
		kIODMACommandOutputHost64, 48, 0, IODMACommand::kMapped, 0, GpuVm::kPageBytes);
	if (!dma)
		return kIOReturnNoMemory;
	const uint64_t segBytes = pageCount * sizeof(IODMACommand::Segment64);
	IODMACommand::Segment64 *segments =
		static_cast<IODMACommand::Segment64 *>(IOMalloc(segBytes));
	uint64_t *pageBuses = static_cast<uint64_t *>(IOMalloc(pageCount * sizeof(uint64_t)));
	UInt64 dmaOffset = 0;
	UInt32 segmentCount = static_cast<UInt32>(pageCount);
	bool mapped = segments && pageBuses &&
	             dma->setMemoryDescriptor(memory) == kIOReturnSuccess &&
	             dma->gen64IOVMSegments(&dmaOffset, segments, &segmentCount) == kIOReturnSuccess;
	uint64_t page = 0;
	if (mapped) {
		for (UInt32 i = 0; i < segmentCount && mapped; i++) {
			const uint64_t address = segments[i].fIOVMAddr;
			const uint64_t length = segments[i].fLength;
			if ((address & (GpuVm::kPageBytes - 1)) ||
			    (length & (GpuVm::kPageBytes - 1)) || !length) {
				mapped = false;
				break;
			}
			for (uint64_t at = 0; at < length; at += GpuVm::kPageBytes)
				pageBuses[page++] = address + at;
		}
		mapped = mapped && page == pageCount;
	}
	if (segments)
		IOFree(segments, segBytes);
	if (!mapped) {
		(void)dma->clearMemoryDescriptor();
		dma->release();
		if (pageBuses)
			IOFree(pageBuses, pageCount * sizeof(uint64_t));
		return kIOReturnNoResources;
	}
	dmaOut = dma;
	pageBusesOut = pageBuses;
	return kIOReturnSuccess;
}

// `memory` (wired; `imported`: prepared here, completed when freed) and its user view (`map`, or none for the caller's own range at
// `userAddress`) into a buffer slot and the client's GPU address space. Takes `memory` and `map` whatever happens.
IOReturn RDNA4Compute::mapHostUnlocked(const void *owner, IOMemoryDescriptor *memory, IOMemoryMap *map, uint64_t userAddress, bool imported,
                                       uint64_t bytes, uint64_t flags, uint64_t &handle, uint64_t &gpu, uint64_t &user) {
	const uint64_t rounded = (bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1);
	const uint64_t pageCount = rounded / GpuVm::kPageBytes;
	IODMACommand *dma = nullptr;
	uint64_t *pageBuses = nullptr;
	const IOReturn dmaR = prepareHostDma(memory, rounded, dma, pageBuses);
	if (dmaR != kIOReturnSuccess) {
		if (dmaR == kIOReturnNoResources) {
			Locked g(rtLock);
			RtClient *c = vmClientFor(owner);
			uint64_t repeats;
			if (c && reportHostRefusal(c->hostRefusals.dmaMapping, repeats))
				RLOG("host DMA mapping failed: unix_us=%llu vmid=%u %llu bytes, imported %u repeats=%llu",
				     hostFailureTimeUs(), c->vmid, rounded, static_cast<unsigned>(imported), repeats);
		}
		DetachedHost cleanup { memory, map, nullptr, imported };
		releaseDetachedHost(cleanup);
		return dmaR;
	}

	DetachedHost cleanup { memory, map, dma, imported };
	IOReturn r = kIOReturnSuccess;
	{
		Locked g(rtLock);
		r = hostChecks(owner, bytes, flags, !imported);
		RtClient *c = r == kIOReturnSuccess ? vmClientFor(owner) : nullptr;
		const uint32_t slot = r == kIOReturnSuccess ? findFreeBufferSlot() : bufferCap();
		if (r != kIOReturnSuccess) {
			;
		} else if (!c || slot == bufferCap()) {
			r = kIOReturnNoResources;
		} else {
			RtBuffer &b = buffers[slot];
			const uint16_t generation = nextGen(b.gen);
			b = RtBuffer {};
			b.owner = owner;
			b.bytes = bytes;
			b.va = vaTake(*c, rounded);
			b.gen = generation;
			b.host = true;
			b.hostMemory = memory;
			b.hostImported = imported;
			b.hostDma = dma;
			b.hostMap = map;
			b.hostUser = userAddress;
			if (!b.hostUser || !b.va ||
			    b.va + rounded < b.va || b.va + rounded > GpuVm::kVaEnd ||
			    !vmMapHost(*c, b.va, pageBuses, rounded,
			               (flags & RDNA4_HOST_EXECUTABLE) != 0, (flags & RDNA4_HOST_READ_ONLY) != 0)) {
				reportNotMapped(*c, rounded, b.va);
				if (b.va) {
					vmUnmap(*c, b.va, rounded);
					vaGive(*c, b.va, rounded);
				}
				(void)detachHost(b);
				b.owner = nullptr;
				r = kIOReturnNoMemory;
			} else {
				/* No invalidation on a fresh vaTake() range, as rtMapPages: rtFree already invalidated any prior unmap. */
				bufferNextHint = slot + 1 < bufferCap() ? slot + 1 : 0;
				c->bufferCount++;
				cleanup = DetachedHost {};
				if (!imported) {   // imports allocate nothing: the VA and the buffer slots limit them (WindowServer on the native device imports every
					               // window's surface; counted, they ran it past 1 GiB and its own allocations failed, 2026-11-20)
					c->hostBytes += rounded;
					hostBytesTotal += rounded;
				}
				handle = makeHandle(slot, b.gen);
				gpu = b.va;
				user = b.hostUser;
				if (!imported || c->importLogCount++ < 8)
					RLOG("vmid %u: host buffer %llu bytes %s at GPU VA 0x%llx, user 0x%llx, %llu pages",
					     c->vmid, bytes, imported ? "imported from the client and mapped" : "mapped", b.va, b.hostUser, pageCount);
			}
		}
	}
	if (pageBuses)
		IOFree(pageBuses, pageCount * sizeof(uint64_t));
	if (r != kIOReturnSuccess)
		releaseDetachedHost(cleanup);
	return r;
}

IOReturn RDNA4Compute::rtMapPages(const void *owner, const uint64_t *pageBuses, uint64_t pages, uint64_t &handle, uint64_t &gpu) {
	Locked g(rtLock);
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (!vmEnabled)
		return kIOReturnUnsupported;
	RtClient *c = vmClientFor(owner);
	if (!c || !dmaReady || !busMasterSet)
		return kIOReturnUnsupported;
	if (!pageBuses || !pages || pages > kHostMaxBuffer / GpuVm::kPageBytes)   // the count first: the product could wrap
		return pages ? kIOReturnNoResources : kIOReturnBadArgument;
	/* Not counted in the host quota (kHostMaxClient): nothing is allocated, the pages are the guest's, and with 1 GiB the paravirtual host's
	 * cache lost the animated wallpapers' 4K textures (66-130 MiB each) every frame and mapped them again, 2.5 s of every 5 (2026-11-17).
	 * The VA is the limit (vaTake); the host's cache gives up its least recently used mappings when it runs out. */
	const uint64_t bytes = pages * GpuVm::kPageBytes;
	const uint32_t slot = findFreeBufferSlot();
	if (slot == bufferCap() || clientOverQuota(owner, false))
		return kIOReturnNoResources;

	RtBuffer &b = buffers[slot];
	const uint16_t generation = nextGen(b.gen);
	b = RtBuffer {};
	b.owner = owner;
	b.bytes = bytes;
	b.va = vaTake(*c, bytes);
	b.gen = generation;
	b.host = true;   // unmapped like a host buffer; it has no memory of its own to release
	b.mapped = true;
	if (!b.va || b.va + bytes < b.va || b.va + bytes > GpuVm::kVaEnd || !vmMapHost(*c, b.va, pageBuses, bytes, false)) {
		if (b.va) {
			vmUnmap(*c, b.va, bytes);
			vaGive(*c, b.va, bytes);
		}
		b.owner = nullptr;
		return kIOReturnNoMemory;
	}
	/* No invalidation: the range held no translation since rtFree invalidated it after its last unmap (or it was never mapped), as amdgpu
	 * flushes on unmapping and changing entries, not on adding them. */
	bufferNextHint = slot + 1 < bufferCap() ? slot + 1 : 0;
	c->bufferCount++;
	handle = makeHandle(slot, b.gen);
	gpu = b.va;
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::freeBufferLocked(const void *owner, uint64_t handle, RtBuffer *b, RtClient *c, DetachedHost &detached,
                                        IOReturn restore) {
	const bool host = b->host;
	if (c && b->va)
		vmUnmap(*c, b->va, b->bytes);
	/* Every unmap is followed by an invalidation before the memory goes back to its heap
	 * (amdgpu sets tlb_seq on a cleared PTE and flushes before the VMID's next job,
	 * amdgpu_vm.c:1272). Device buffers used to skip it: a cached translation could then
	 * still reach VRAM that the heap hands to another client. Inferred from the code, not
	 * measured on the card. When the invalidation times out the memory is never reused: the
	 * GPU may still reach it, and host pages handed back to the kernel would take its writes. */
	const bool forgotten = !c || !(b->va || host) || vmInvalidateOwned(*c, host ? "host unmap" : "device unmap");

	if (!forgotten)
		RLOG("vmid %u: %s buffer unmap invalidation timed out: its memory is kept, not reused", c->vmid, host ? "host" : "device");

	if (c && b->va && forgotten)
		vaGive(*c, b->va, b->bytes);   // after the invalidation: nothing cached reaches the range when it is mapped again
	if (host) {
		if (c && !b->mapped && !b->hostImported) {
			const uint64_t rounded = (b->bytes + GpuVm::kPageBytes - 1) &
			                         ~(GpuVm::kPageBytes - 1);
			if (c->hostBytes >= rounded)
				c->hostBytes -= rounded;
			if (hostBytesTotal >= rounded)
				hostBytesTotal -= rounded;
		}
		if (b->hostMemory && (!b->hostImported || !c || c->unmapLogCount++ < 8))
			RLOG("vmid %u: host buffer handle 0x%llx unmapped", c ? c->vmid : 0, handle);
		if (forgotten)
			detached = detachHost(*b);
		else
			leakHost(*b);
	} else if (!b->foreign && forgotten && vramMappedByOthersLocked(b->mc, b->bytes, owner)) {
		b->owner = &kOrphanOwner;   // another client still reads it (an app's drawable in WindowServer): freed once it lets go
		orphanCount++;
		if (RtClient *cl = c ? c : clientFor(owner); cl && cl->bufferCount)
			cl->bufferCount--;
		return restore;
	} else if (!b->foreign && forgotten) {
		(b->device ? devHeap : heap).free(b->offset);
	}
	b->owner = nullptr;
	if (RtClient *cl = c ? c : clientFor(owner); cl && cl->bufferCount)
		cl->bufferCount--;
	const uint32_t slot = static_cast<uint32_t>(b - buffers);
	if (slot < bufferNextHint)
		bufferNextHint = slot;
	if (b->foreign)
		reapOrphansLocked();
	return restore;
}

IOReturn RDNA4Compute::rtFree(const void *owner, uint64_t handle) {
	DetachedHost detached {};
	IOReturn restore = kIOReturnSuccess;
	volatile uint32_t *own = nullptr;
	uint32_t waitFence = 0;
	bool needWait = false;
	{
		Locked g(rtLock);
		const IOReturn state = ownerStateLocked(owner);
		if (state != kIOReturnSuccess)
			return state;
		checkPresentationTimeoutLocked();
		RtBuffer *b = bufferFor(owner, handle);
		if (!b)
			return kIOReturnBadArgument;
		if (presentActive && presentOwner == owner && presentHandle == handle)
			restore = restorePresentationLocked("buffer free");
		RtClient *c = vmClientFor(owner);
		if (c && c->gfxOutstanding && owner != idleFreeOwner) {
			gfxPump();
			gfxClientRetire(*c);
			if (c->gfxOutstanding) {
				waitFence = c->gfxFences[c->gfxOutstanding - 1];
				own = c->gfxFenceCpu;
				needWait = true;
			}
		}
		if (!needWait)
			restore = freeBufferLocked(owner, handle, b, c, detached, restore);
	}
	if (needWait) {
		uint32_t polls = 0;
		for (; own && polls < 200; polls++) {
			if (fenceReached(*own, waitFence))
				break;
			IODelay(10);
		}
		{
			Locked g(rtLock);
			const IOReturn state = ownerStateLocked(owner);
			if (state != kIOReturnSuccess)
				return restore != kIOReturnSuccess ? restore : state;
			checkPresentationTimeoutLocked();
			RtBuffer *b = bufferFor(owner, handle);
			if (!b)
				return restore;
			RtClient *c = vmClientFor(owner);
			if (c && c->gfxOutstanding) {   // W12k: an outstanding gfx IB may still use it
				if (c->gfxFenceCpu && !fenceReached(*c->gfxFenceCpu, waitFence)) {
					uint64_t ns = 0;
					(void)gfxClientWait(*c, waitFence, 2000, ns, "buffer free", true, own ? polls : 0);
					const IOReturn afterState = ownerStateLocked(owner);
					if (afterState != kIOReturnSuccess)
						return restore != kIOReturnSuccess ? restore : afterState;
					b = bufferFor(owner, handle);
					if (!b)
						return restore;
					c = vmClientFor(owner);
				} else if (c->gfxFenceCpu) {
					gfxClientRetire(*c);
				} else {
					gfxClientDrain(*c, "buffer free");
				}
			}
			restore = freeBufferLocked(owner, handle, b, c, detached, restore);
		}
	}
	releaseDetachedHost(detached);
	return restore;
}

/* `bytes` of VRAM at CPU physical address `barPhys` (in BAR0: a display's scanout) at a GPU VA of the owner's; the memory is not ours,
 * only the VA is given back when it is freed. */
bool RDNA4Compute::rtScanoutHubp(uint64_t barPhys, uint8_t &hubp, uint64_t &mc) {
	Locked g(rtLock);

	if (barPhys < sv.bar0Phys || barPhys - sv.bar0Phys >= sv.bar0Size)
		return false;

	mc = vramMc(barPhys - sv.bar0Phys);
	hubp = Flip::hubpShowing(*this, mc);

	return hubp != Flip::kNone;
}

uint64_t RDNA4Compute::rtBufferMc(const void *owner, uint64_t handle) {
	Locked g(rtLock);
	const RtBuffer *b = bufferFor(owner, handle);

	return b && !b->host && !b->foreign ? b->mc : 0;
}

bool RDNA4Compute::rtScanoutFlip(uint8_t hubp, uint64_t mc) {
	Locked g(rtLock);

	if (!Flip::request(*this, hubp, mc))
		return false;
	// Variable refresh: the flip ends the stretched blank, as Linux's manual trigger after a flip (dc.c). HUBP n feeds
	// OTG n on every pipe this driver lights.
	ModeSet::Step trigger;
	if (Drr::trigger(hubp, trigger))
		wr(IpDiscovery::HwDmu, GfxReg::Reg { trigger.seg, trigger.dword }, trigger.value);
	return true;
}

bool RDNA4Compute::rtScanoutSetRotation(uint8_t hubp, uint32_t degrees) {
	Locked g(rtLock);

	return Flip::setRotation(*this, hubp, degrees);
}

void RDNA4Compute::rtScanoutSetOdmPeer(uint8_t hubp, int8_t peer) {
	Flip::setOdmPeer(hubp, peer);
}

bool RDNA4Compute::rtScanoutShown(uint8_t hubp, uint64_t &requested, uint64_t &inUse) {
	Locked g(rtLock);

	return Flip::shown(*this, hubp, requested, inUse);
}

bool RDNA4Compute::rtScanoutUnderflowed(uint8_t hubp) {
	Locked g(rtLock);

	return Flip::underflowed(*this, hubp);
}

uint8_t RDNA4Compute::rtScanoutOtg(uint8_t hubp) {
	Locked g(rtLock);

	return Flip::otgOf(*this, hubp);
}

bool RDNA4Compute::rtScanoutScan(uint8_t otg, uint32_t &line, uint32_t &lines, uint32_t &blankStart) {
	Locked g(rtLock);

	return Flip::scan(*this, otg, line, lines, blankStart);
}

IOReturn RDNA4Compute::rtMapVram(const void *owner, uint64_t barPhys, uint64_t bytes, uint64_t &handle, uint64_t &gpu) {
	Locked g(rtLock);
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (!vmEnabled)
		return kIOReturnUnsupported;
	RtClient *c = vmClientFor(owner);
	if (!c || !bytes || bytes > sv.bar0Size || barPhys < sv.bar0Phys || barPhys - sv.bar0Phys > sv.bar0Size - bytes ||
	    (barPhys & (GpuVm::kPageBytes - 1)))
		return kIOReturnBadArgument;
	return mapMcLocked(owner, vramMc(barPhys - sv.bar0Phys), bytes, handle, gpu);
}

const char RDNA4Compute::kOrphanOwner = 0;

bool RDNA4Compute::vramMappedByOthersLocked(uint64_t mc, uint64_t bytes, const void *except) const {
	for (const RtBuffer &o : buffers)
		if (o.owner && o.owner != except && o.owner != &kOrphanOwner && o.foreign && o.mc >= mc && o.mc < mc + bytes)
			return true;
	return false;
}

void RDNA4Compute::reapOrphansLocked() {
	if (!orphanCount)
		return;
	const uint32_t cap = bufferCap();
	for (uint32_t i = 0; i < cap && orphanCount; i++) {
		RtBuffer &o = buffers[i];
		if (o.owner == &kOrphanOwner && !vramMappedByOthersLocked(o.mc, o.bytes, nullptr)) {
			(o.device ? devHeap : heap).free(o.offset);
			o.owner = nullptr;
			orphanCount--;
			if (i < bufferNextHint)
				bufferNextHint = i;
		}
	}
}

uint64_t RDNA4Compute::rtHostFirstPhys(const void *owner, uint64_t handle) {
	Locked g(rtLock);
	const RtBuffer *b = bufferFor(owner, handle);
	if (!b || !b->host || !b->hostImported || !b->hostMemory)
		return 0;
	IOByteCount length = 0;
	return b->hostMemory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
}

IOReturn RDNA4Compute::rtMapClientVram(const void *owner, const void *client, uint64_t clientHandle, uint64_t &handle, uint64_t &gpu,
                                       uint64_t &bytes, uint64_t *mc) {
	Locked g(rtLock);
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (!vmEnabled)
		return kIOReturnUnsupported;
	const RtBuffer *b = bufferFor(client, clientHandle);
	if (!b || b->host || b->foreign || !b->mc)   // VRAM the runtime gave the client (either heap) only
		return kIOReturnBadArgument;
	bytes = b->bytes;
	if (mc)
		*mc = b->mc;
	return mapMcLocked(owner, b->mc, b->bytes, handle, gpu);
}

// (rtLock held) `bytes` of VRAM at MC address `mc` mapped into owner's GPU address space, as a buffer of its that frees only the mapping.
IOReturn RDNA4Compute::mapMcLocked(const void *owner, uint64_t mc, uint64_t bytes, uint64_t &handle, uint64_t &gpu) {
	RtClient *c = vmClientFor(owner);
	if (!c)
		return kIOReturnBadArgument;
	const uint32_t slot = findFreeBufferSlot();
	if (slot == bufferCap() || clientOverQuota(owner, false))
		return kIOReturnNoResources;

	RtBuffer &b = buffers[slot];
	const uint16_t generation = nextGen(b.gen);
	b = RtBuffer {};
	b.owner = owner;
	b.bytes = (bytes + GpuVm::kPageBytes - 1) & ~(GpuVm::kPageBytes - 1);
	b.mc = mc;
	b.va = vaTake(*c, b.bytes);
	b.gen = generation;
	b.foreign = true;
	if (!b.va || !vmMap(*c, b.va, b.mc, b.bytes, false)) {
		if (b.va)
			vaGive(*c, b.va, b.bytes);
		b.owner = nullptr;
		return kIOReturnNoMemory;
	}
	bufferNextHint = slot + 1 < bufferCap() ? slot + 1 : 0;
	c->bufferCount++;
	handle = makeHandle(slot, b.gen);
	gpu = b.va;
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtCopy(const void *owner, uint64_t handle, uint64_t offset, task_t task,
                              mach_vm_address_t user, uint64_t length, bool toGpu) {
	Locked g(rtLock);
	IdleUse idle(this, "copy");          // P2: a synchronous client operation (no-op unless rdna4-gfxidle=1)
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	RtBuffer *b = bufferFor(owner, handle);
	if (!b || offset > b->bytes || length > b->bytes - offset)
		return kIOReturnBadArgument;
	if (b->host)
		return kIOReturnUnsupported;
	if (!length)
		return kIOReturnSuccess;
	if (dmaReady)
		return dmaCopy(task, user, b->mc + offset, length, toGpu);
	if (b->device)
		return kIOReturnNotReady;
	IOReturn r = userCopy(task, user, poolCpu + b->offset + offset, length, toGpu);
	if (toGpu)
		flushHdp();
	return r;
}

IOReturn RDNA4Compute::rtLoad(const void *owner, task_t task, mach_vm_address_t elf, uint64_t length,
                              const char *name, uint64_t out[9]) {
	Locked g(rtLock);
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	RtClient *c = vmClientFor(owner);
	if (vmEnabled && !c)
		return kIOReturnNoResources;
	if (!length || length > RDNA4_MAX_CODE_OBJECT)
		return kIOReturnBadArgument;
	uint32_t slot = 0;
	while (slot < programCap() && programs[slot].owner)
		slot++;
	if (slot == programCap() || clientOverQuota(owner, true))
		return kIOReturnNoResources;

	auto *file = static_cast<uint8_t *>(IOMalloc(length));
	if (!file)
		return kIOReturnNoMemory;
	IOReturn r = userCopy(task, elf, file, length, true);
	CodeObj::Kernel k {};
	CodeObj::Image img {};
	const char *why = nullptr;
	uint64_t off = 0;
	if (r != kIOReturnSuccess) {
		why = "could not read the file from the caller";
	} else if (!CodeObj::findKernel(file, length, name, k, &why) ||
	           !CodeObj::parseImage(file, length, img, &why)) {
		r = kIOReturnNotFound;
	} else if (!kernelFits(k, &why)) {
		r = kIOReturnUnsupported;
	} else if ((k.entryVa & 0xff) || k.entryVa >= img.size) {
		why = "its code is not 256-byte aligned inside the image";
		r = kIOReturnUnsupported;
	} else if (!heap.alloc(img.size + kCodePad, off)) {
		why = "no room in the heap";
		r = kIOReturnNoMemory;
	} else {
		uint8_t *dst = poolCpu + off;
		bzero(dst, static_cast<size_t>(img.size + kCodePad));
		for (uint32_t i = 0; i < img.count; i++)
			memcpy(dst + img.seg[i].vaddr, file + img.seg[i].fileOffset,
			       static_cast<size_t>(img.seg[i].fileSize));
		flushHdp();
	}
	IOFree(file, length);
	if (r != kIOReturnSuccess) {
		RLOG("load of \"%s\" refused: %s", name, why ? why : "?");
		return r;
	}

	RtProgram &p = programs[slot];
	p = { owner, off, 0, k, nextGen(p.gen), 0 };
	// The image's VA from the client's holes, given back by rtUnload: taken from the end each time, the translator's programs (reloaded
	// as its cache turns over) filled the client's 1 GiB, and then no draw could map its target.
	if (c) {
		p.vaBytes = img.size + kCodePad;
		p.va = vaTake(*c, p.vaBytes);

		if (!p.va || !vmMap(*c, p.va, poolMc(off), p.vaBytes, true)) {
			if (p.va)
				vaGive(*c, p.va, p.vaBytes);

			heap.free(off);
			p.owner = nullptr;

			return kIOReturnNoMemory;
		}
	}
	if (RtClient *cl = c ? c : clientFor(owner))
		cl->programCount++;
	out[0] = makeHandle(slot, p.gen);
	out[1] = k.kernargSize;
	out[2] = img.size;
	out[3] = k.rsrc1;
	out[4] = k.rsrc2;
	out[5] = k.rsrc3;
	out[6] = k.properties;
	out[7] = k.groupSegmentSize;
	out[8] = (c ? p.va : poolMc(off)) + k.entryVa;
	RLOG("loaded \"%s\": %llu-byte image at %s 0x%llx, entry +0x%llx, %u bytes of kernargs, "
	     "%u of LDS", name, img.size, c ? "VA" : "MC", c ? p.va : poolMc(off), k.entryVa,
	     k.kernargSize, k.groupSegmentSize);
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtUnload(const void *owner, uint64_t program) {
	Locked g(rtLock);
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	checkPresentationTimeoutLocked();
	RtProgram *p = programFor(owner, program);
	if (!p)
		return kIOReturnBadArgument;
	if (RtClient *c = vmClientFor(owner)) {
		vmUnmap(*c, p->va, heap.lengthOf(p->offset));
		/* As rtFree: invalidate before the code pages return to the heap. */
		if (!vmInvalidateOwned(*c, "program unmap"))
			RLOG("vmid %u: program unmap invalidation timed out", c->vmid);

		vaGive(*c, p->va, p->vaBytes);   // after the invalidation, as rtFree
	}
	heap.free(p->offset);
	p->owner = nullptr;
	if (RtClient *cl = clientFor(owner); cl && cl->programCount)
		cl->programCount--;
	return kIOReturnSuccess;
}

// The card's shader engine count (IP discovery gc_info), 0 when unknown. Scratch is sized by it (scratchFor).
uint32_t RDNA4Compute::scratchEngines() const {
	uint32_t ses = 0, rbPerSe = 0;
	if (!env.disc || !env.disc->gcInfo(ses, rbPerSe) || !ses || ses > 16)
		return 0;
	return ses;
}

// Scratch for a kernel with a private segment (spilled registers): kScratchWavesPerSe waves at once in each shader engine, each wave its
// lanes' private bytes plus kScratchLaneMargin (a dynamic stack has no fixed size), 256-byte units (COMPUTE_TMPRING_SIZE: WAVES [11:0],
// WAVESIZE from bit 12). WAVES counts the waves of ONE shader engine, so the chip has WAVES * shader engines slots and the buffer must
// hold that many (AMD's PAL, gfx12ShaderRing.cpp ScratchRing::CalculateWaves, divides the ring's waves by the engine count). With WAVES
// taken as the chip's total the slots of every engine past the first lay beyond the buffer: the first scratch dispatch on this card
// (2026-12-05) wrote 36 KiB past its end, a VM fault, and the compute queues stayed dead until a restart. The SPI gives every wave its
// slice of COMPUTE_DISPATCH_SCRATCH_BASE (architected flat scratch). Made once per client and grown when a kernel needs more; a buffer
// of the client's, freed with it. With no engine count (IP discovery without a GC table) there is no scratch.
bool RDNA4Compute::scratchFor(RtClient &c, const void *owner, const CodeObj::Kernel &k, Launch &l) {
	constexpr uint32_t kScratchWavesPerSe = 256, kScratchLaneMargin = 256;
	const uint32_t ses = scratchEngines();
	const uint64_t perWave = ((static_cast<uint64_t>(k.privateSegmentSize) + kScratchLaneMargin) * (k.wave32() ? 32 : 64) + 255) & ~255ull;
	const uint64_t need = perWave * kScratchWavesPerSe * ses;
	uint64_t handle, va;

	if (!ses || (perWave >> 8) > 0x7fff)
		return false;

	if (c.scratchBytes < need) {
		if (allocLocked(owner, need, handle, va) != kIOReturnSuccess)
			return false;

		c.scratchVa = va;
		c.scratchBytes = need;
		CLOG("runtime: scratch for vmid %u: %llu KiB (%llu bytes a wave, %u waves in each of %u shader engines)", c.vmid, need >> 10, perWave,
		     kScratchWavesPerSe, ses);
	}

	l.scratchVa = c.scratchVa;
	l.tmpring = kScratchWavesPerSe | static_cast<uint32_t>(perWave >> 8) << 12;

	return true;
}

IOReturn RDNA4Compute::rtDispatch(const void *owner, const RDNA4Dispatch &d, uint64_t &micros) {
	Locked g(rtLock);
	IdleUse idle(this, "dispatch");          // P2: a synchronous client operation (no-op unless rdna4-gfxidle=1)
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	RtClient *c = vmClientFor(owner);
	while (c && c->dispatching)                // one dispatch of a client at a time: its kernarg block, IB page and fence word are shared
		if (!pauseUnlocked(*c, owner))
			return kIOReturnAborted;
	if (rtWedged && !(c && c->shared)) {
		vmOpTrace("dispatch REFUSED: rtWedged", c ? c->vmid : 0, c ? c->pipe : 0, c ? c->queue : 0);
		return kIOReturnNotResponding;
	}
	if (vmEnabled && !c)
		return kIOReturnNoResources;
	if (c)
		retireIbFences(*c);
	RtProgram *p = programFor(owner, d.program);
	if (!p || d.kernargBytes > RDNA4_MAX_KERNARG || d.timeoutMs > RDNA4_MAX_TIMEOUT_MS ||
	    d.dynamicLdsBytes > RDNA4_MAX_LDS ||
	    p->k.groupSegmentSize + d.dynamicLdsBytes > RDNA4_MAX_LDS)
		return kIOReturnBadArgument;
	uint64_t items = 1;
	for (int i = 0; i < 3; i++) {
		if (!d.groups[i] || !d.groupSize[i] ||
		    static_cast<uint64_t>(d.groups[i]) * d.groupSize[i] > 0xffffffffull)
			return kIOReturnBadArgument;
		items *= d.groupSize[i];
	}
	if (items > 1024)
		return kIOReturnBadArgument;

	// The kernarg block: the caller's bytes, zero up to the kernel's size
	// (hidden arguments the caller did not fill).
	const CodeObj::Kernel &k = p->k;
	uint32_t bytes = k.kernargSize > d.kernargBytes ? k.kernargSize : d.kernargBytes;
	bytes = (bytes + 3) & ~3u;
	volatile uint32_t *kernargCpu = c ? c->kernargCpu : poolDw(kKernargOffset);
	for (uint32_t off = 0; off < bytes; off += 4)
		kernargCpu[off / 4] = 0;
	if (d.kernargBytes) {
		for (uint32_t off = 0; off < d.kernargBytes; off++)
			reinterpret_cast<volatile uint8_t *>(kernargCpu)[off] = d.kernargs[off];
	}

	const uint64_t kernarg = c ? c->kernargVa : poolMc(kKernargOffset);
	const uint32_t user[2] = { static_cast<uint32_t>(kernarg), static_cast<uint32_t>(kernarg >> 32) };
	uint32_t qseq = 0;
	if (c && c->shared && vmShared == 2) {
		/* rdna4-vmshared=2: room in the shared ring, then a VMID bound to this client's tables (reused, or an idle one rebound over MMIO). */
		if (!sharedQueueFor(*c)) {
			vmOpTrace("dispatch REFUSED: both shared queues wedged/down", c->vmid, c->pipe, c->queue);
			return kIOReturnNotResponding;
		}
		SharedQueue &sq0 = sharedQ[c->sq];
		if (!sharedReserve(c->sq, 32) || !vmAcquire(*c)) {
			vmOpTrace("dispatch REFUSED: no ring space or no VMID", c->vmid, sq0.pipe, sq0.queue);
			return kIOReturnBusy;
		}
		qseq = ++sq0.seq;
	}
	Launch l {};
	l.code = (c ? p->va : poolMc(p->offset)) + k.entryVa;
	l.rsrc1 = k.rsrc1;
	l.rsrc2 = k.rsrc2;
	l.rsrc3 = k.rsrc3;
	l.user = user;
	l.userCount = k.userSgprCount();
	for (int i = 0; i < 3; i++) {
		l.groups[i] = d.groups[i];
		l.groupSize[i] = d.groupSize[i];
	}
	l.wave32 = k.wave32();
	l.timeoutUs = (d.timeoutMs ? d.timeoutMs : 1000) * 1000;
	l.ldsBytes = k.groupSegmentSize + d.dynamicLdsBytes;
	if (k.privateSegmentSize && (!c || !scratchFor(*c, owner, k, l)))
		return kIOReturnNoMemory;
	l.useInterrupt = ihActive;
	l.preserveFence = c && c->ibOutstanding != 0;
	l.queue = c ? &c->pm4 : nullptr;
	l.vmid = c ? c->vmid : 0;
	l.pipe = c ? c->pipe : 0;
	l.queueId = c ? c->queue : 0;
	l.fenceValue = c ? nextFence(c->fence) : 0;
	if (c)
		c->fence = l.fenceValue;
	l.doorbell = c ? c->doorbell : 0;
	l.fenceAddress = c ? c->fenceVa : 0;
	l.fenceCpu = c ? c->fenceCpu : nullptr;
	l.queueCpu = c ? c->queueCpu : nullptr;
	l.queueAddress = c ? c->queueVa : 0;
	l.recoveryMqd = c ? c->mqdMc : 0;
	l.recoveryEop = c ? c->eopVa >> 8 : 0;
	l.recoveryRptr = c ? c->rptrVa : 0;
	l.recoveryWpoll = c ? c->wpollVa : 0;
	l.recoveryProofAddress = c ? c->fenceVa : 0;
	l.recoveryProofCpu = c ? c->fenceCpu : nullptr;
	if (c && c->shared) {
		/* rdna4-vmshared: the job runs on the client's shared VMID-0 queue as INDIRECT_BUFFER(vmid) + a ring-level fence to the client's
		 * fence word (an MC address). The packets are written into the client's IB page. */
		if (!sharedQueueFor(*c)) {
			vmOpTrace("dispatch REFUSED: both shared queues wedged/down", c->vmid, c->pipe, c->queue);
			return kIOReturnNotResponding;
		}
		SharedQueue &sq = sharedQ[c->sq];
		l.queue = &sq.pm;
		l.pipe = sq.pipe;
		l.queueId = sq.queue;
		l.doorbell = sq.doorbell;
		l.fenceAddress = poolMc(c->poolOff + kVmFence);
		l.ibCpu = poolDw(c->poolOff + kVmIb);
		l.ibVa = c->ibVa;
		l.ibVmid = c->vmid;          // after vmAcquire above (mode 2) or the fixed one
		l.queueCpu = nullptr;
		if (qseq) {
			l.queueFenceAddr = sq.fenceMc;
			l.queueFenceSeq = qseq;
		}
	}

	uint64_t ns = 0;
	if (c)
		vmOpTrace("dispatch entry", l.vmid, l.pipe, l.queueId);
	waitAborted = false;
	waitFaulted = false;
	/* A client's job waits with rtLock let go (launch): its shared-ring bookkeeping is done once it is in the ring, before that. */
	struct WaitCtx {
		RtClient *c;
		const void *owner;
		uint64_t ringBefore;
		uint32_t qseq;
	} w { c, owner, qseq ? sharedQ[c->sq].pm.wptr() : 0, qseq };
	if (c) {
		l.afterKick = [](RDNA4Compute *self, void *p) {
			auto &x = *static_cast<WaitCtx *>(p);
			if (x.qseq && self->sharedQ[x.c->sq].pm.wptr() > x.ringBefore) {
				/* The job is in the ring: its VMID is busy until the queue fence reaches qseq, and it holds ring space until then. */
				self->vmPool.noteSubmit(x.c->vmid, x.c->sq, x.qseq);
				self->sharedCommit(x.c->sq, x.qseq, static_cast<uint32_t>(self->sharedQ[x.c->sq].pm.wptr() - x.ringBefore));
			}
		};
		l.waitValid = [](RDNA4Compute *self, void *p) {
			const auto &x = *static_cast<WaitCtx *>(p);
			return x.c->owner == x.owner && !self->powerSleeping;
		};
		l.waitCtx = &w;
		c->dispatching = true;
	}
	const bool done = launch(l, "runtime", ns);
	micros = ns / 1000;
	if (c && c->owner != owner)                /* closed while the dispatch waited: the slot is no longer this caller's */
		return kIOReturnAborted;
	if (c)
		c->dispatching = false;
	if (c)
		vmOpTrace(done ? "dispatch done" : waitAborted ? "dispatch ABORTED (sleep requested)" : "dispatch TIMED OUT", l.vmid, l.pipe, l.queueId);
	if (!done && waitAborted) {
		/* P7: a sleep was requested while this dispatch waited. Not a timeout: no recovery, no wedge; powerWillSleep drains the HQD. */
		waitAborted = false;
		if (c)
			c->ibOutstanding = 0;
		RLOG("dispatch wait aborted: a sleep was requested");
		return kIOReturnAborted;
	}
	if (!done) {
		if (c)
			c->ibOutstanding = 0;
		if (c && c->shared) {
			const bool back = recoverSharedQueue(c->sq, c->vmid, "runtime");
			if (waitFaulted)
				RLOG("dispatch ended by a fault in address space %u after %llu us; shared queue %u %s", c->vmid, micros, c->sq,
				     back ? "recovered without a GPU reset" : "recovery failed; that queue stays wedged");
			else if (back)
				RLOG("dispatch timed out after %u ms; shared queue recovered without a GPU reset", l.timeoutUs / 1000);
			else
				RLOG("dispatch timed out after %u ms: shared queue %u recovery failed; that queue stays wedged", l.timeoutUs / 1000, c->sq);
			return waitFaulted ? kIOReturnVMError : kIOReturnTimeout;
		}
		if (recoverComputeQueue("runtime", &l)) {
			rtWedged = false;
			RLOG("dispatch timed out after %u ms; queue recovered without a GPU reset", l.timeoutUs / 1000);
		} else {
			vmOpTrace("rtWedged SET by a dispatch timeout (recovery failed)", l.vmid, l.pipe, l.queueId);
			rtWedged = true;
			RLOG("dispatch timed out after %u ms: queue recovery failed; runtime stays wedged",
			     l.timeoutUs / 1000);
		}
		return kIOReturnTimeout;
	}
	if (c) {
		retireIbFences(*c);
		logClientFault(*c, "dispatch");
	}
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtSubmitIb(const void *owner, uint64_t ibVa, uint64_t dwords,
                                  uint64_t flags, uint64_t &fence) {
	Locked g(rtLock);
	IdleUse idle(this, "submit-ib");          // P2: a synchronous client operation (no-op unless rdna4-gfxidle=1)
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (!vmEnabled)
		return kIOReturnUnsupported;
	RtClient *c = vmClientFor(owner);
	if (!c)
		return kIOReturnNoResources;
	while (c->dispatching)                     // its dispatch waits with rtLock let go and owns the client's fence word until it ends
		if (!pauseUnlocked(*c, owner))
			return kIOReturnAborted;
	if (rtWedged && !c->shared) {
		vmOpTrace("submitib REFUSED: rtWedged", c->vmid, c->pipe, c->queue);
		return kIOReturnNotResponding;
	}
	if (c->shared && !sharedQueueFor(*c)) {
		vmOpTrace("submitib REFUSED: both shared queues wedged/down", c->vmid, c->pipe, c->queue);
		return kIOReturnNotResponding;
	}
	if (!ibVa || (ibVa & 3) || !dwords || dwords > (1u << 20) || flags)
		return kIOReturnBadArgument;
	const uint64_t ibBytes = dwords * 4;
	if (ibBytes / 4 != dwords)
		return kIOReturnBadArgument;
	if (!findClientIbBuffer(*c, owner, ibVa, ibBytes))
		return kIOReturnBadArgument;
	return submitIbLocked(*c, ibVa, dwords, fence);
}

/* Put one command buffer of `c`'s on its queue (its own, or the shared one it is pinned to) with the client's fence after it. The caller holds
 * rtLock and has checked that the buffer is the client's to run. Also what the shared mode's boot test submits with (vmshared.cpp). */
IOReturn RDNA4Compute::submitIbLocked(RtClient &c, uint64_t ibVa, uint64_t dwords, uint64_t &fence) {
	(void)gcEnsureAwake(0xfffffff1u);   // GFXOFF: awake before the packets are written, not at the doorbell (gfxOffAfterWake)
	retireIbFences(c);
	/* A shared queue's ring (4 KiB) carries the jobs of up to four clients: 8 outstanding jobs of 20 dwords each keep it far from full. */
	if (c.ibOutstanding >= (c.shared ? 8u : kMaxIbOutstanding))
		return kIOReturnBusy;

	/* The same VMID-selected shader memory state as launch(): the user IB
	 * supplies the program and resource registers, while this selector only
	 * chains it and fences it. (Shared mode: SH_MEM was written for every VMID at the queues' start.) */
	uint32_t ibVmid = c.vmid;
	if (!c.shared) {
		grbmSelect(0, c.pipe, c.queue, ibVmid);
		wr(IpDiscovery::HwGc, ShMemConfig, kShMemConfigDefault);
		wr(IpDiscovery::HwGc, ShMemBases, kShMemBasesDefault);
	}
	uint32_t qseq = 0;
	if (c.shared && vmShared == 2) {
		/* rdna4-vmshared=2: ring space first, then a VMID bound to this client's tables; the job also writes the queue's own fence. */
		if (!sharedReserve(c.sq, 40) || !vmAcquire(c)) {
			vmOpTrace("submitib REFUSED: no ring space or no VMID", c.vmid, c.pipe, c.queue);
			return kIOReturnBusy;
		}
		qseq = ++sharedQ[c.sq].seq;
		ibVmid = c.vmid;    // the one the pool just granted: it was read before the grab, which handed a stale VMID to the IB packet when the pool had moved the client
	}
	const uint32_t value = nextFence(c.fence);
	uint32_t pkt[8];
	Pm4::Queue &ring = c.shared ? sharedQ[c.sq].pm : c.pm4;
	const uint64_t ringBefore = ring.wptr();
	/* Shared: the fence is a ring-level write to the client's fence word (MC address); else a write through the client's VM. */
	const uint64_t fenceAt = c.shared ? poolMc(c.poolOff + kVmFence) : c.fenceVa;
	if (!ring.emit(pkt, Pm4::acquireMem(pkt, Pm4::kGcrMemSync)) ||
	    !ring.emit(pkt, Pm4::indirectBufferCompute(pkt, ibVa, static_cast<uint32_t>(dwords), ibVmid)) ||
	    !ring.emit(pkt, Pm4::releaseMem(pkt, fenceAt, value,
	                                    ihActive && c.pipe < 2)) ||
	    (qseq && !ring.emit(pkt, Pm4::releaseMem(pkt, sharedQ[c.sq].fenceMc, qseq, false))))
		return kIOReturnNoResources;
	c.fence = value;
	(void)vmJobFaulted(0);             // an entry of the graphics ring's would hide this job's fault
	pm4Kick(ring, c.doorbell, ring.wptr());   // pm4Kick calls flushHdp() before ringing the doorbell
	if (qseq) {
		vmPool.noteSubmit(c.vmid, c.sq, qseq);
		sharedCommit(c.sq, qseq, static_cast<uint32_t>(ring.wptr() - ringBefore));
	}
	vmOpTrace("submitib kicked", c.vmid, c.pipe, c.queue);
	c.ibFences[c.ibOutstanding++] = value;
	fence = value;
	RLOG("vmid %u: submitted unprivileged compute IB VA 0x%llx, %u dwords, fence %u",
	     c.vmid, ibVa, static_cast<uint32_t>(dwords), value);
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtWaitFence(const void *owner, uint32_t fence, uint32_t timeoutMs,
                                   uint64_t &ns) {
	Locked g(rtLock);
	IdleUse idle(this, "wait-fence");          // P2: a synchronous client operation (no-op unless rdna4-gfxidle=1)
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (!vmEnabled)
		return kIOReturnUnsupported;
	RtClient *c = vmClientFor(owner);
	if (!c)
		return kIOReturnNoResources;
	if (rtWedged && !c->shared) {
		vmOpTrace("waitfence REFUSED: rtWedged", c->vmid, c->pipe, c->queue);
		return kIOReturnNotResponding;
	}
	if (timeoutMs > RDNA4_MAX_TIMEOUT_MS ||
	    static_cast<int32_t>(fence - c->fence) > 0)
		return kIOReturnBadArgument;
	if (!c->fenceCpu)
		return kIOReturnNoResources;
	if (fenceReached(*c->fenceCpu, fence)) {
		ns = 0;
		retireIbFences(*c);
		logClientFault(*c, "IB wait");
		return kIOReturnSuccess;
	}
	const uint32_t waitMs = timeoutMs ? timeoutMs : 1000;
	volatile uint32_t * const fenceCpu = c->fenceCpu;
	const uint32_t pipe = c->pipe;
	const uint32_t vmid = c->vmid;
	const bool useIh = ihActive && pipe < 2;
	bool done = false, aborted = false, faulted = false;
	const uint64_t waitStart = mach_absolute_time();
	IOLockUnlock(rtLock);
	if (useIh) {
		done = ihWaitFence(fenceCpu, fence, waitMs, true, "IB", ns);
	} else {
		const uint64_t t0 = mach_absolute_time();
		uint64_t span = 0;
		nanoseconds_to_absolutetime(static_cast<uint64_t>(waitMs) * 1000000, &span);
		for (uint32_t polls = 0;; polls++) {
			done = fenceReached(*fenceCpu, fence);
			if (done || mach_absolute_time() - t0 > span)
				break;
			if (sleepAbortWanted()) {          // P7
				aborted = true;
				break;
			}
			if (vmJobFaulted(vmid)) {
				faulted = true;
				break;
			}
			if (polls < 200)
				IODelay(10);
			else
				IOSleep(1);
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	}
	IOLockLock(rtLock);
	rtLockPaused += mach_absolute_time() - waitStart;
	if (aborted || __atomic_load_n(&powerSleeping, __ATOMIC_ACQUIRE) || (!done && waitAborted)) {
		/* P7: a sleep was requested: not a timeout, so no queue recovery and no wedge. */
		waitAborted = false;
		if (RtClient *cur = vmClientFor(owner))
			cur->ibOutstanding = 0;
		RLOG("IB fence %u wait aborted: a sleep was requested", fence);
		return kIOReturnAborted;
	}
	const IOReturn afterState = ownerStateLocked(owner);
	if (afterState != kIOReturnSuccess)
		return afterState;
	c = vmClientFor(owner);
	if (!c)
		return kIOReturnNotOpen;   // closed while it waited: its jobs went with it
	if (done) {
		retireIbFences(*c);
		logClientFault(*c, "IB wait");
		return kIOReturnSuccess;
	}
	if (rtWedged && !c->shared) {
		c->ibOutstanding = 0;
		return kIOReturnNotResponding;
	}

	if (c->shared) {
		const uint32_t fenceSeen = *c->fenceCpu, hubSeen = rdGc(GcL2FaultStatusLo), grbmSeen = rdGc(GrbmStatus);
		/* The shared queue's recovery resets this queue's waves and leaves the queue as it is (vmshared.cpp). */
		const bool ok = recoverSharedQueue(c->sq, c->vmid, "IB");
		c->ibOutstanding = 0;
		if (ok) {
			*c->fenceCpu = 0;
			flushHdp();
		}
		// One line with what the wait last saw: the state dump's lines do not all survive in the kernel log.
		RLOG("IB fence %u %s (fence word 0x%x, hub fault 0x%08x, GRBM 0x%08x); shared queue %u %s", fence,
		     faulted ? "not reached: the job faulted" : "timed out", fenceSeen, hubSeen, grbmSeen, c->sq,
		     ok ? "recovered without a GPU reset" : "recovery failed; that queue stays wedged");
		return faulted ? kIOReturnVMError : kIOReturnTimeout;
	}
	Launch l {};
	l.queue = &c->pm4;
	l.vmid = c->vmid;
	l.pipe = c->pipe;
	l.queueId = c->queue;
	l.doorbell = c->doorbell;
	l.queueCpu = c->queueCpu;
	l.queueAddress = c->queueVa;
	l.recoveryMqd = c->mqdMc;
	l.recoveryEop = c->eopVa >> 8;
	l.recoveryRptr = c->rptrVa;
	l.recoveryWpoll = c->wpollVa;
	l.recoveryProofAddress = c->fenceVa;
	l.recoveryProofCpu = c->fenceCpu;
	const bool recovered = recoverComputeQueue("IB", &l);
	c->ibOutstanding = 0;
	if (recovered) {
		/* W6's proof WRITE_DATA is not a client fence value. */
		*c->fenceCpu = 0;
		flushHdp();
		rtWedged = false;
		RLOG("IB fence %u timed out after %u ms; queue recovered without a GPU reset",
		     fence, waitMs);
	} else {
		vmOpTrace("rtWedged SET by an IB wait timeout (recovery failed)", c->vmid, c->pipe, c->queue);
		rtWedged = true;
		RLOG("IB fence %u timed out after %u ms; queue recovery failed; runtime stays wedged",
		     fence, waitMs);
	}
	return kIOReturnTimeout;
}

/* ---- W12k: a client's own graphics IB on the kernel's gfx ring --------------------------------------------------------------
 * Design and the comparison with amdgpu's wrapping of a user gfx IB: docs/w12k-gfx-submit.md, "Decisions".  The short form:
 *  - ring packets per submission: CONTEXT_CONTROL, INDIRECT_BUFFER (client's VMID, no VALID/PRIV/CHAIN), RELEASE_MEM to a per-client
 *    fence dword (VMID0 MC address); 15 dwords.  No ring-side VM flush / pipeline sync / HDP flush / COND_EXEC: see the doc.
 *  - the kernel's own gfx work (stageGfxRing/stageGfxDraw/gfxPark) runs on the bring-up thread without rtLock while bringupRunning is
 *    set; client submissions hold rtLock and refuse while it is set, so the ring has one user at a time.
 *  - a client IB that does not finish in its wait's time is ended: its address space's waves are reset and the ring carries on
 *    (gfxRingRelease, since 2026-10-07). Only if that does not bring the client's fence is the ring wedged as before: PFP/ME are halted
 *    and gfx submissions refused until the next bring-up; compute queues, the display and the other runtime selectors are unaffected. */

IOReturn RDNA4Compute::gfxClientReady() const {
	if (!gfxMode)
		return kIOReturnUnsupported;                 // rdna4-gfx=2 is not set, or the ring bring-up failed
	if (bringupRunning || shutdownQuiesced || powerSleeping || sleepAbortWanted())
		return kIOReturnNotReady;                    // the kernel still owns the ring (bring-up draws), or hardware is going away
	if (gfxParked)
		return kIOReturnNotReady;                    // probe boots halt PFP/ME after their draws
	if (gfxWedged)
		return kIOReturnNotResponding;
	return kIOReturnSuccess;
}

void RDNA4Compute::gfxClientRetire(RtClient &c) {
	if (!c.gfxFenceCpu || !c.gfxOutstanding)
		return;
	const uint32_t current = *c.gfxFenceCpu;
	uint32_t retired = 0;
	while (retired < c.gfxOutstanding && fenceReached(current, c.gfxFences[retired]))
		retired++;
	if (!retired)
		return;
	for (uint32_t i = retired; i < c.gfxOutstanding; i++)
		c.gfxFences[i - retired] = c.gfxFences[i];
	c.gfxOutstanding -= retired;
	gfxClientPending = gfxClientPending >= retired ? gfxClientPending - retired : 0;
	if (c.gfxOnQ1)
		gfxQ1Pending = gfxQ1Pending >= retired ? gfxQ1Pending - retired : 0;
}

void RDNA4Compute::gfxClientReset() {
	// Called from stageGfxRing on the bring-up thread (no rtLock held): take it, clients open and close concurrently.
	if (rtLock)
		IOLockLock(rtLock);
	gfxWedged = false;
	gfxParked = false;
	gfxClientPending = 0;
	gfxQ1Pending = 0;
	__atomic_store_n(&gfxHeldCount, 0u, __ATOMIC_RELEASE);
	gfxHeldHead = 0;
	mesUp = false;        // (debug.rdna4_mes: a bring-up leaves MES halted, as the boot does)
	timeline.loseAll();   // what was in the ring before never writes its stamps
	for (uint32_t i = 0; i < activeClientHighWater; i++) {
		RtClient &c = clients[i];
		c.gfxOutstanding = 0;
		if (c.gfxFenceCpu)
			*reinterpret_cast<volatile uint64_t *>(c.gfxFenceCpu) = 0;
		c.gfxFence = 0;
		c.gfxTimeline = 0;
		if (c.timelineCpu)
			memset((void *)c.timelineCpu, 0, RDNA4_TIMELINE_SLOTS * 64);
		memset(c.timelineValues, 0, sizeof(c.timelineValues));
		if (c.sdmaFenceCpu)
			*c.sdmaFenceCpu = 0;
		c.sdmaFence = 0;
	}
	if (rtLock)
		IOLockUnlock(rtLock);
	if (!gTimelineCompute) {   // the first bring-up: debug.rdna4_gputimeline from now on
		uint32_t on = 0;
		gTimelineCompute = this;
		registerTimelineSysctl();
		if (PE_parse_boot_argn("rdna4-gputimeline", &on, sizeof(on)) && on)
			RLOG("gputimeline: rdna4-gputimeline=%u: %s", on, timelineSet(true) ? "NOT on (no memory)" : "on from the boot");
	}
}

// The valid waves of every shader array by program counter, three times 1 ms apart: a PC that stays is where a hung shader stands. Read
// through SQ_IND without halting them (registers of gc_12_0_0: STATUS.VALID [16], HW_ID2 ME [9:8], PIPE [5:4], VM_ID [27:24]).
void RDNA4Compute::gfxLogWaves(const char *why) {
	enum : uint32_t { kStatus = 0x102, kStatePriv = 0x104, kExcpPriv = 0x111, kHwId2 = 0x118, kPcLo = 0x140, kPcHi = 0x141, kExecLo = 0x27e, kKinds = 12 };
	struct Kind { uint64_t pc; uint32_t count, status, state, excp, hw2, exec, at; };   // at: the first wave's GRBM_GFX_INDEX << 5 | wave
	const uint32_t index = rdGc(GrbmGfxIndex);
	auto sq = [&](uint32_t wave, uint32_t reg) {
		wr(IpDiscovery::HwGc, SqIndIndex, wave | reg << 16);
		return rdGc(SqIndData);
	};
	for (uint32_t pass = 0; pass < 3; pass++) {
		Kind kinds[kKinds] {};
		uint32_t valid = 0, used = 0;
		for (uint32_t se = 0; se < 4; se++)
			for (uint32_t sa = 0; sa < 2; sa++)
				for (uint32_t instance = 0; instance < 16; instance++) {
					wr(IpDiscovery::HwGc, GrbmGfxIndex, instance | sa << 8 | se << 16);
					for (uint32_t wave = 0; wave < 32; wave++) {
						const uint32_t status = sq(wave, kStatus);
						if (status == ~0u || !(status >> 16 & 1))
							continue;
						valid++;
						const uint64_t pc = sq(wave, kPcLo) | static_cast<uint64_t>(sq(wave, kPcHi)) << 32;
						uint32_t k = 0;
						while (k < used && kinds[k].pc != pc)
							k++;
						if (k == used && used < kKinds)
							kinds[used++] = { pc, 0, status, sq(wave, kStatePriv), sq(wave, kExcpPriv), sq(wave, kHwId2), sq(wave, kExecLo),
							                  (instance | sa << 8 | se << 16) << 5 | wave };
						if (k < used)
							kinds[k].count++;
					}
				}
		wr(IpDiscovery::HwGc, GrbmGfxIndex, index);
		RLOG("gfx: %s: waves, pass %u: %u valid at %u program counters", why, pass, valid, used);
		for (uint32_t k = 0; k < used; k++) {
			const uint32_t vmid = kinds[k].hw2 >> 24 & 0xf;
			const uint32_t pasid = vmid ? rd(IpDiscovery::HwOsssys, Reg { 0, vmid }) : 0;   // IH_VMID_n_LUT: the client this VMID is bound to
			const int slot = vmClientSlotByPasid(pasid);
			RLOG("gfx: %s: wave pc 0x%llx x%u: status 0x%08x state 0x%08x excp 0x%08x exec 0x%08x, ME %u pipe %u VMID %u = PASID %u, client slot %d, pid %d (%s)",
			     why, kinds[k].pc, kinds[k].count, kinds[k].status, kinds[k].state, kinds[k].excp, kinds[k].exec, kinds[k].hw2 >> 8 & 3,
			     kinds[k].hw2 >> 4 & 3, vmid, pasid, slot, slot < 0 ? -1 : clients[slot].pid, slot < 0 ? "?" : clients[slot].proc);
		}
		if (pass == 2 && used) {   // the most common PC of the last pass: one of its waves' registers and the code around it
			uint32_t top = 0;
			for (uint32_t k = 1; k < used; k++)
				top = kinds[k].count > kinds[top].count ? k : top;
			dumpWave(why, kinds[top].pc, kinds[top].at, kinds[top].hw2 >> 24 & 0xf);
		}
		IODelay(1000);
	}
}

// One stuck wave as a disassembler and a reader need it (issue 23: which load went to a wild address, and where that address came
// from): its SGPRs, lane 0's first VGPRs (SQ_IND indices 0x200 and 0x400 as amdgpu's gfx_v12_0 wave_read_regs, auto-increment bit 11,
// lane in bits 10:5 of gc_12_0_0_sh_mask.h), and 64 dwords of code from 0x80 bytes before its PC, read through the client's buffers.
void RDNA4Compute::dumpWave(const char *why, uint64_t pc, uint32_t at, uint32_t vmid) {
	enum : uint32_t { kSgprs = 0x200, kVgprs = 0x400, kAutoIncr = 1u << 11, kSgprCount = 104, kVgprCount = 64, kCodeDwords = 64 };
	const uint32_t index = rdGc(GrbmGfxIndex), wave = at & 0x1f;
	uint32_t r[kSgprCount];
	auto read = [&](uint32_t reg, uint32_t n) {
		wr(IpDiscovery::HwGc, SqIndIndex, wave | kAutoIncr | reg << 16);   // lane 0
		for (uint32_t i = 0; i < n; i++)
			r[i] = rdGc(SqIndData);
	};
	auto put = [&](const char *what, uint32_t n) {
		for (uint32_t i = 0; i < n; i += 8)
			RLOG("gfx: %s: wave %s%u-%u: %08x %08x %08x %08x %08x %08x %08x %08x", why, what, i, i + 7, r[i], r[i + 1], r[i + 2], r[i + 3],
			     r[i + 4], r[i + 5], r[i + 6], r[i + 7]);
	};
	wr(IpDiscovery::HwGc, GrbmGfxIndex, at >> 5);
	read(kSgprs, kSgprCount);
	put("s", kSgprCount);
	read(kVgprs, kVgprCount);
	put("v", kVgprCount);
	wr(IpDiscovery::HwGc, GrbmGfxIndex, index);

	const uint32_t pasid = vmid ? rd(IpDiscovery::HwOsssys, Reg { 0, vmid }) : 0;
	const uint64_t from = (pc & ~3ull) - 0x80;
	if (!clientRead(vmClientSlotByPasid(pasid), from, r, kCodeDwords * 4)) {
		RLOG("gfx: %s: the code at 0x%llx is in no buffer of the client's that can be read", why, from);
		return;
	}
	for (uint32_t i = 0; i < kCodeDwords; i += 8)
		RLOG("gfx: %s: code 0x%llx: %08x %08x %08x %08x %08x %08x %08x %08x", why, from + i * 4, r[i], r[i + 1], r[i + 2], r[i + 3],
		     r[i + 4], r[i + 5], r[i + 6], r[i + 7]);
}

// `bytes` of client `slot`'s memory at its GPU VA, from the one buffer that holds them all: a host buffer through its descriptor, the
// CPU-visible pool through its mapping, other VRAM by the copy engine into the end of the bounce buffer. Caller holds rtLock.
bool RDNA4Compute::clientRead(int slot, uint64_t va, void *out, uint32_t bytes) {
	if (slot < 0 || !bytes)
		return false;
	for (const RtBuffer &b : buffers) {
		if (b.owner != clients[slot].owner || !b.va || va < b.va || va - b.va > b.bytes || bytes > b.bytes - (va - b.va))
			continue;
		const uint64_t off = va - b.va;
		if (b.host)
			return b.hostMemory && b.hostMemory->readBytes(off, out, bytes) == bytes;
		if (b.foreign || !b.mc)
			return false;
		if (pool.valid && poolCpu && b.mc >= pool.mcAddress && b.mc + off + bytes <= pool.mcAddress + pool.size) {
			memcpy(out, poolCpu + (b.mc - pool.mcAddress) + off, bytes);
			return true;
		}
		const uint32_t at = kBounceBytes - 4096;
		if (!dmaReady || !bounce || bytes > 4096 || !bounceCopy(b.mc + off, at, bytes, false))
			return false;
		return bounce->readBytes(at, out, bytes) == bytes;
	}
	return false;
}

/* A client's work on the graphics ring does not finish: remove what hangs and keep the ring for everybody else. True if
 * the client's fence then came through, false if the ring has to be given up (gfxClientWedge).
 * Card, 2026-10-07 (vkprobe's "fault", two boots): a shader that writes to an address nothing is mapped at leaves waves
 * that do not end (GRBM_STATUS SPI busy), and the ring behind them stands. CP_VMID_RESET with the address space's bit and
 * no queue removes them: the lost work's own fence came through within 200 ms, SPI busy went, and the next program and
 * the runtime's graphics clients ran. The bit reads back set until it is written 0 again. As recoverSharedQueue does for
 * a compute queue, the queue is left alone: amdgpu (mes_v12_0_reset_queue_mmio) sets the queue's bit too, which takes
 * the queue down for the MES to map again, and there is no MES here (docs/vm-client-rootcause.md section 20). A second
 * try in case one is not enough, as it sometimes is not on the compute queues.
 * It does NOT help when a draw hangs (same day, rdna4-run trifault: the colour triangle with its attribute ring unmapped):
 * GRBM_STATUS 0xaa61382c, the geometry engine and the primitive assembler busy besides the SPI, unchanged by both attempts,
 * and the ring was given up as before. Two more things were tried for that and are not here (kext A5F496FD, the day's
 * last run): amdgpu's own queue reset (CP_VMID_RESET with the queue's bit as well) left CP_GFX_HQD_ACTIVE and CP_RB_ACTIVE
 * at 1 and the pipeline as busy as before, and the ring's registers written again as at bring-up gave a ring that ran
 * nothing (CP_STAT 0x80078000, the test packet not written). The hang is in the pipeline, not in the ring; on this chip
 * amdgpu has only the MES or a reset of the whole GPU for it.
 * ponytail: every client in that address space loses its waves; with rdna4-vmshared=2, where address spaces are lent
 * per job, the caller has none to name and the ring is given up as before. */
bool RDNA4Compute::gfxRingRelease(uint32_t vmid, const volatile uint32_t *fenceWord, uint32_t fence, const char *why) {
	if (vmid < 1 || vmid > 15)
		return false;
	RLOG("gfx: %s: work in address space %u did not finish (fence %u of %u): hub fault 0x%08x at 0x%llx, GRBM 0x%08x, CP_STAT 0x%08x; "
	     "the CP in the IB at 0x%08x%08x (%u dwords, %u left, offset 0x%x)", why, vmid, *fenceWord, fence, rdGc(GcL2FaultStatusLo), gcFaultVa(),
	     rdGc(GrbmStatus), rdGc(CpStat), rdGc(CpIb1BaseHi), rdGc(CpIb1BaseLo), rdGc(CpIb1CmdBufsz), rdGc(CpIb1Bufsz), rdGc(CpIb1Offset));
	gfxLogWaves(why);

	// The status keeps the first fault until it is cleared, and the CP's read of VA 0 since the bring-up (gfxFaultMark) holds it: cleared
	// and read again a moment later, it shows what the hung work retries now, if it waits on a fault.
	for (uint32_t i = 0; i < 3; i++) {
		gcFaultClear();
		IODelay(2000);

		const uint32_t st = rdGc(GcL2FaultStatusLo);

		RLOG("gfx: %s: fault status 2 ms after a clear (%u): 0x%08x (VMID %u, CID 0x%x, %s) at 0x%llx", why, i, st, (st >> 20) & 0xf,
		     (st >> 9) & 0x1ff, (st >> 18) & 1 ? "write" : "read", gcFaultVa());
	}

	bool back = false;
	for (uint32_t attempt = 1; attempt <= 2 && !back; attempt++) {
		const uint32_t index = rdGc(GrbmGfxIndex);
		wr(IpDiscovery::HwGc, GrbmGfxIndex, 1u << 31);       // all shader engines, as amdgpu writes it
		wr(IpDiscovery::HwGc, CpVmidReset, 1u << vmid);
		wr(IpDiscovery::HwGc, GrbmGfxIndex, index);
		for (uint32_t ms = 0; ms < 200 && !(back = fenceReached(*fenceWord, fence)); ms++)
			IOSleep(1);
		wr(IpDiscovery::HwGc, CpVmidReset, 0);
		RLOG("gfx: %s: CP_VMID_RESET 0x%08x, attempt %u: the lost work's fence %s; GRBM 0x%08x, CP_STAT 0x%08x", why, 1u << vmid, attempt,
		     back ? "came through" : "did not come", rdGc(GrbmStatus), rdGc(CpStat));
	}
	const uint32_t faultVmid = (rdGc(GcL2FaultStatusLo) >> 20) & 0xf;

	// An entry of this client's would end the next compute job in this address space (vmJobFaulted). One of address
	// space 0's (the ring tests leave one of the CPG's) belongs to no client: as the hub latches the first fault only, it
	// would hide the next hang's.
	if (faultVmid == vmid || !faultVmid)
		gcFaultClear();

	if (back)
		RLOG("gfx: %s: the client's work is ended; the graphics ring is back and stays in service", why);
	return back;
}

void RDNA4Compute::gfxClientWedge(const char *why) {
	gfxWedged = true;
	RLOG("gfx: %s: a client gfx IB did not finish. The gfx ring has no per-queue reset here (amdgpu's goes through MES): PFP/ME are halted so "
	     "the CP fetches nothing more, and gfx submissions are refused until the next bring-up; compute queues and the display are not affected "
	     "(a wave that is stuck in a shader may keep the GC busy: power-cycle if it does)", why);
	wr(IpDiscovery::HwGc, CpMeCntl, rdGc(CpMeCntl) | kCpMePfpHalt | kCpMeMeHalt);
	for (uint32_t i = 0; i < activeClientHighWater; i++)
		clients[i].gfxOutstanding = 0;
	gfxClientPending = 0;
	gfxQ1Pending = 0;
	__atomic_store_n(&gfxHeldCount, 0u, __ATOMIC_RELEASE);
	gfxHeldHead = 0;
	timeline.loseAll();
}

/* debug.rdna4_gputimeline (docs/gpu-parallel-plan.md). The records are allocated the first time it is turned on and kept. */
int RDNA4Compute::timelineSet(bool on) {
	constexpr size_t kBytes = sizeof(GpuTimeline::Record) * kTimelineRecords;

	if (!rtLock || !poolCpu)
		return ENODEV;

	if (on && !timelineRecords) {
		auto *records = static_cast<GpuTimeline::Record *>(IOMalloc(kBytes));
		if (!records)
			return ENOMEM;
		bzero(records, kBytes);
		IOLockLock(rtLock);
		if (!timelineRecords) {
			timelineRecords = records;
			records = nullptr;
			timeline.init(timelineRecords, kTimelineRecords, reinterpret_cast<volatile uint64_t *>(poolCpu + kGfxTimelineOffset));
		}
		IOLockUnlock(rtLock);
		if (records)
			IOFree(records, kBytes);
	}

	IOLockLock(rtLock);
	timelineOn = on && timelineRecords;
	IOLockUnlock(rtLock);
	RLOG("gputimeline: %s (%u records, gfx submissions in the ring at most %u)", timelineOn ? "on" : "off", kTimelineRecords, gfxPendingCap());

	return 0;
}

size_t RDNA4Compute::timelineRead(GpuTimeline::Record *out, size_t max, uint64_t &dropped) {
	dropped = 0;

	if (!rtLock)
		return 0;

	IOLockLock(rtLock);
	const size_t n = timelineRecords ? timeline.drain(out, max, dropped) : 0;
	IOLockUnlock(rtLock);

	return n;
}

void RDNA4Compute::timelineLock(int line, uint64_t asked, uint64_t got, uint64_t released, uint64_t paused) {
	uint64_t waited = 0, held = 0;

	const uint64_t span = released - got;
	absolutetime_to_nanoseconds(got - asked, &waited);
	absolutetime_to_nanoseconds(span - (paused < span ? paused : span), &held);   // (the hold less the scope's pauses)

	if (waited < 50000 && held < 50000)
		return;

	GpuTimeline::Record *r = timeline.beginLock();

	if (!r)
		return;

	uint64_t pausedNs = 0;
	absolutetime_to_nanoseconds(paused, &pausedNs);
	r->entered = asked;
	r->locked = got;
	r->kicked = released;
	r->pid = static_cast<uint32_t>(proc_selfpid());
	proc_selfname(r->name, sizeof(r->name));
	r->fence = static_cast<uint32_t>(line);
	r->dwords = static_cast<uint32_t>(pausedNs / 1000);   // (a lock record: microseconds the scope let the lock go in between)
}

/* Append IB + fence for `c`: the caller has checked the state (gfxClientReady, or the bring-up self-test) and the IB's ownership/range.
 * Packets: CONTEXT_CONTROL (amdgpu #10), INDIRECT_BUFFER in the client's VMID (#11), RELEASE_MEM to the client's fence dword (#12/#13). */
IOReturn RDNA4Compute::gfxClientEmit(RtClient &c, uint64_t ibVa, uint32_t dwords, uint32_t &fence, uint32_t afterSdma) {
	(void)gcEnsureAwake(0xfffffff2u);   // GFXOFF: the wake rebuilds the gfx ring, so before anything is written to it
	if (!c.gfxFenceCpu || !c.gfxFenceMc)
		return kIOReturnNoResources;
	gfxPump();
	for (uint32_t i = 0; i < activeClientHighWater; i++)
		if (clients[i].active)
			gfxClientRetire(clients[i]);
	if (c.gfxOutstanding >= kMaxGfxIbOutstanding || gfxClientPending >= gfxPendingCap())
		return kIOReturnBusy;
	// debug.rdna4_gfxq1: every client but WindowServer and the kext on gfx queue 1 while it is up, so their IBs need not wait in ring 0 behind
	// WindowServer's. Chosen once a client; all of a client's outstanding IBs are on one queue (it changes only when queue 1 goes, with them).
	if (!c.gfxQueueChosen) {
		if (c.pid >= 0) {
			classifyClientGfx(c, c.proc);
		} else {
			char name[32] = {};
			proc_selfname(name, sizeof(name));
			classifyClientGfx(c, name);
		}
	}
	// M4b (debug.rdna4_mes=5/6): a gfx queue of its own on MES, taken once nothing of it is outstanding elsewhere (its IBs stay in order)
	if (mesClients && c.mesSlot < 0 && !c.gfxOutstanding && !c.gfxIsKernel && (c.gfxQueue == 1 || mesClients == 2) && c.shared) {
		/* No more processes on MES than it has VMIDs: past that MES shares a VMID between processes, and whether it flushes the TLB
		 * when it does is not known here (a stale entry reaches another process's memory). The rest stay on ring 0. */
		uint32_t onMes = 0;
		for (uint32_t slot = 1; slot < kMesUqSlots; slot++)
			onMes += mesSlotOwner[slot] != nullptr;
		// one kept for a Vulkan session while debug.rdna4_n48nmes is on and none has one yet
		const uint32_t cap = static_cast<uint32_t>(__builtin_popcount(mesVmidMask)) - (n48nMes && !n48nAnyOnMes() ? 1 : 0);
		for (uint32_t slot = 1; slot < kMesUqSlots && onMes < cap; slot++)   // (slot 0: M4a's test)
			if (!mesSlotOwner[slot]) {
				(void)mesQueueAddLocked(c, slot);
				break;
			}
	}
	const bool onMes = c.mesSlot >= 0;
	const bool onQ1 = !onMes && gfxQ1Up && c.gfxQueue == 1 && (c.gfxOnQ1 || !c.gfxOutstanding);
	if (onQ1 && gfxQ1Pending >= kGfxQ1MaxPending)
		return kIOReturnBusy;
	// L1-C: monotonic 64-bit gfx timeline (its low 32 bits remain the L1-A fence word).
	uint64_t value64 = c.gfxTimeline + 1;
	if (!static_cast<uint32_t>(value64))
		value64++;
	const uint32_t value = static_cast<uint32_t>(value64);

	const bool hold = !onQ1 && !onMes ? gfxHolding() && (gfxHeldCount || gfxRing0Depth() >= gfxQ0Depth)   // debug.rdna4_gfxq0depth
	                                  : mesHolding(c) && (gfxHeldCount || c.gfxOutstanding >= mesDepth);  // debug.rdna4_mesdepth
	if (hold) {   // held, fed in by gfxPump
		GfxHeld &h = gfxHeld[(gfxHeldHead + gfxHeldCount) % kMaxGfxOutstanding];
		const uint64_t now = mach_absolute_time();
		h = { c.owner, ibVa, tlAsked ? tlAsked : now, tlGot ? tlGot : now, static_cast<uint32_t>(&c - clients), dwords, value,
		      static_cast<uint32_t>(proc_selfpid()), afterSdma, {} };
		h.value64 = value64;
		proc_selfname(h.name, sizeof(h.name));
		__atomic_store_n(&gfxHeldCount, gfxHeldCount + 1, __ATOMIC_RELEASE);
		gfxPumpArm();
	} else {
		const IOReturn r = gfxEmitNow(c, ibVa, dwords, value, onQ1, nullptr, afterSdma, value64);
		if (r != kIOReturnSuccess)
			return r;
	}

	tlAsked = tlGot = 0;
	c.gfxTimeline = value64;
	c.gfxFence = value;
	c.gfxOnQ1 = onQ1;
	c.gfxFences[c.gfxOutstanding++] = value;
	gfxClientPending++;
	fence = value;
	return kIOReturnSuccess;
}

/* (rtLock held) `c`'s IB into ring 0 or queue 1 now with fence `value`: from gfxClientEmit, or from gfxPump for one it held (`held`: who
 * submitted it, for the timeline). The caller does the client's bookkeeping. */
IOReturn RDNA4Compute::gfxEmitNow(RtClient &c, uint64_t ibVa, uint32_t dwords, uint32_t value, bool onQ1, const GfxHeld *held, uint32_t afterSdmaArg, uint64_t value64) {
	/* M4b: on the client's own MES queue every address is a VA of the client's (the queue runs in the VMID MES gave its process), the
	 * IB's VMID field is not used, and there is no pool VMID to take. */
	const bool onMes = c.mesSlot >= 0;
	Pm4::Queue &ring = onMes ? mesRing[c.mesSlot] : onQ1 ? gfxRing1 : gfxRing;
	/* The VMID's shader memory state, as the compute path and gfx_v12_0_init_compute_vmid set it (boot already does it for VMIDs 8-15).
	 * rdna4-vmshared=2: the VMID comes from the pool, bound to this client's tables for this job. */
	const uint32_t ibVmid = onMes ? 0 : vmidForSubmit(c);
	if (!onMes && !ibVmid)
		return kIOReturnBusy;
	const bool pooled = !onMes && c.shared && vmShared == 2;
	/* An MES queue's VMID never passes the pool's grab, where a client's removed PTEs are flushed (tlb_seq): flushed here instead before its
	 * next IB, whatever path removed them. Without, a VA freed and given again could reach the old page through a stale TLB entry: a
	 * pmap_page_protect panic in another process while OpenMW ran on its MES queue (2026-12-02), most likely that. */
	if (onMes && c.mesTlbSeq != c.tlbSeq) {
		mesTlbFlushLocked();
		c.mesTlbSeq = c.tlbSeq;
	}
	if (!onMes && !(c.shared && sharedInit)) {
		grbmSelect(0, 0, 0, ibVmid);
		wr(IpDiscovery::HwGc, ShMemConfig, kShMemConfigDefault);
		wr(IpDiscovery::HwGc, ShMemBases, kShMemBasesDefault);
		grbmSelect(0, 0, 0, 0);
	}
	uint32_t pkt[8];
	// The timeline (debug.rdna4_gputimeline): the GPU clock when the CP reaches this submission and once its work is done, into its slot
	uint32_t slot = 0;
	const uint32_t ahead = gfxClientPending - (held ? gfxHeldCount + 1 : 0);
	GpuTimeline::Record *rec = timelineOn ? timeline.beginSubmit(slot) : nullptr;
	const uint64_t stamps = onMes ? c.mesVa + kMesUqMqd + slot * GpuTimeline::kSlotBytes
	                              : poolMc(kGfxTimelineOffset + slot * GpuTimeline::kSlotBytes);
	const uint64_t fenceAddr = onMes ? c.fenceVa + kGfxFenceSlot : c.gfxFenceMc;
	uint32_t ib[4];
	(void)Pm4::indirectBufferGfx(ib, ibVa, dwords, ibVmid);
	if (onMes)
		ib[3] |= 1u << 22;   // INHERIT_VMID (pfp's INDIRECT_BUFFER, cp_pm4_table_data_gfx12.json): the queue's VMID, else VMID 0 fetches it (kitty, 2026-12-02)
	const uint32_t afterSdma = held ? held->afterSdma : afterSdmaArg;
	const bool waitSdma = afterSdma && c.sdmaFenceMc && c.sdmaFenceCpu && !fenceReached(*c.sdmaFenceCpu, afterSdma);
	if ((rec && !ring.emit(pkt, Pm4::copyDataTimestamp(pkt, stamps))) ||
	    (waitSdma && !ring.emit(pkt, Pm4::waitRegMemAtLeast(pkt, onMes ? c.fenceVa + kSdmaFenceSlot : c.sdmaFenceMc, afterSdma))) ||
	    !ring.emit(pkt, Pm4::contextControl(pkt, 0x80000000u, 0x80000000u)) ||
	    !ring.emit(ib, 4) ||
	    !ring.emit(pkt, Pm4::releaseMem64(pkt, fenceAddr, value64))) {
		timeline.abandon(rec);
		return kIOReturnNoResources;
	}
	if (pooled) {
		/* The pool must know this VMID has work in flight on the gfx ring: a ring-level fence (the ring's own, kGfxFenceOffset, in order) after
		 * the client's: the VMID is not rebound for another client until it is reached. Queue 1 has a fence and a pool domain of its own. */
		const uint32_t domainSeq = onQ1 ? ++gfxQ1PoolSeq : ++gfxFence;
		if (!ring.emit(pkt, Pm4::releaseMem(pkt, poolMc(onQ1 ? kGfxQ1PoolFenceOffset : kGfxFenceOffset), domainSeq))) {
			timeline.abandon(rec);
			return kIOReturnNoResources;
		}
		vmPool.noteSubmit(ibVmid, onQ1 ? kGfxQ1Domain : kGfxDomain, domainSeq);
	}
	if (rec && !ring.emit(pkt, Pm4::releaseMemTimestamp(pkt, stamps + 8)))
		timeline.abandon(rec);
	if (onMes) {
		mesQueueKickLocked(c);
	} else if (onQ1) {
		gfxQ1Pending++;
		gfxQueue1Kick(ring.wptr());
	} else {
		gfxKick(ring.wptr());   // its HDP flush makes the ring's packets visible to the CP too (amdgpu #9, done from the CPU side)
	}
	if (rec) {
		const uint64_t now = mach_absolute_time();
		rec->kicked = now;
		if (held) {   // submitted earlier, by its process: the time it was held shows as locked -> kicked
			rec->entered = held->asked;
			rec->locked = held->got;
			rec->pid = held->pid;
			memcpy(rec->name, held->name, sizeof(rec->name));
		} else {
			rec->entered = tlAsked ? tlAsked : now;
			rec->locked = tlGot ? tlGot : now;
			rec->pid = static_cast<uint32_t>(proc_selfpid());
			proc_selfname(rec->name, sizeof(rec->name));
		}
		rec->fence = value;
		rec->dwords = dwords;
		rec->ahead = static_cast<uint16_t>(ahead);
		rec->vmid = static_cast<uint8_t>(ibVmid);
		rec->flags |= (pooled ? GpuTimeline::kPooled : 0) | (onQ1 ? GpuTimeline::kQueue1 : 0) | (onMes ? GpuTimeline::kMes : 0);
	}
	if (value <= 64 || !(value % 4096))   // the paravirtual host submits one a draw: a line each was hundreds a second
		RLOG("vmid %u: submitted unprivileged gfx IB VA 0x%llx, %u dwords, gfx fence %u", ibVmid, ibVa, dwords, value);
	return kIOReturnSuccess;
}

/* (rtLock held) The held IBs into ring 0 while it has fewer than debug.rdna4_gfxq0depth in it, in the order they came: all of them once the
 * holding is off. One that cannot go now (no VMID free) waits at the head; one of a client closed since is dropped. */
void RDNA4Compute::gfxPump() {
	if (gfxWedged || powerSleeping)
		return;
	const bool n48nLeft = n48nPump();
	if (!gfxHeldCount) {
		if (n48nLeft)
			gfxPumpArm();
		return;
	}

	(void)gcEnsureAwake(0xfffffff2u);
	for (uint32_t i = 0; i < activeClientHighWater; i++)
		if (clients[i].active)
			gfxClientRetire(clients[i]);

	while (gfxHeldCount) {
		GfxHeld &h = gfxHeld[gfxHeldHead];
		RtClient &c = clients[h.slot];
		const bool closed = c.owner != h.owner;   // (nothing waits for its fence; it was counted outstanding)

		// ring 0 kept to debug.rdna4_gfxq0depth, or (all held IBs are that client's) WindowServer's MES queue to debug.rdna4_mesdepth
		if (!closed && (gfxHolding() ? gfxRing0Depth() >= gfxQ0Depth : mesHolding(c) && c.gfxOutstanding - gfxHeldCount >= mesDepth))
			break;

		if (!closed && gfxEmitNow(c, h.ibVa, h.dwords, h.fence, false, &h, 0, h.value64) != kIOReturnSuccess)
			break;

		if (closed)
			gfxClientPending = gfxClientPending ? gfxClientPending - 1 : 0;

		gfxHeldHead = (gfxHeldHead + 1) % kMaxGfxOutstanding;
		__atomic_store_n(&gfxHeldCount, gfxHeldCount - 1, __ATOMIC_RELEASE);
	}

	if (gfxHeldCount || n48nLeft)
		gfxPumpArm();
}

void RDNA4Compute::gfxPumpArm() {
	uint64_t deadline = 0;

	if (gfxPumpArmed || !gfxPumpCall)
		return;

	clock_interval_to_deadline(100, kMicrosecondScale, &deadline);
	gfxPumpArmed = true;
	thread_call_enter_delayed(gfxPumpCall, deadline);
}

void RDNA4Compute::gfxPumpTick(thread_call_param_t self, thread_call_param_t) {
	auto *c = static_cast<RDNA4Compute *>(self);

	IOLockLock(c->rtLock);
	c->gfxPumpArmed = false;
	c->gfxPump();
	IOLockUnlock(c->rtLock);
}

int RDNA4Compute::gfxQ0DepthSet(int depth) {
	if (!rtLock || depth < 0 || depth > 16)
		return EINVAL;

	IOLockLock(rtLock);
	if (!gfxPumpCall)
		gfxPumpCall = thread_call_allocate_with_priority(gfxPumpTick, this, THREAD_CALL_PRIORITY_HIGH);
	gfxQ0Depth = static_cast<uint32_t>(depth);
	gfxPump();   // (off, or deeper: what waits goes in)
	IOLockUnlock(rtLock);
	RLOG("gfx: ring 0 kept to %d IBs while queue 1 is up (debug.rdna4_gfxq0depth; 0 = not kept)", depth);
	return 0;
}

/* rdna4-mes=<mode> (debug.rdna4_mes's modes; 6 puts every client on an MES gfx queue of its own) and rdna4-mesdepth=<n> (debug.rdna4_mesdepth),
 * built-in defaults 6 and 1 (rdna4-mes=0 = off):
 * started 10 s after the runtime is up, at boot and after each wake, off the bring-up thread (mesStart refuses while bring-up runs). */
void RDNA4Compute::mesBootArm() {
	uint32_t mode = 0;
	if (!Trial::bootArg("rdna4-mes", mode) || !mode || mode > 6)
		return;
	if (!mesBootCall)
		mesBootCall = thread_call_allocate(mesBootTick, this);
	uint64_t deadline = 0;
	clock_interval_to_deadline(10, kSecondScale, &deadline);
	if (mesBootCall)
		thread_call_enter_delayed(mesBootCall, deadline);
}

void RDNA4Compute::mesBootTick(thread_call_param_t self, thread_call_param_t) {
	auto *me = static_cast<RDNA4Compute *>(self);
	uint32_t mode = 0, depth = 0;
	(void)Trial::bootArg("rdna4-mes", mode);
	(void)Trial::bootArg("rdna4-mesdepth", depth);
	const int r = me->mesStart(static_cast<int>(mode));
	if (!r && depth)
		(void)me->mesDepthSet(static_cast<uint8_t>(depth > 64 ? 64 : depth));
	// rdna4-n48ndepth (debug.rdna4_n48ndepth): a Vulkan client's submissions on ring 0 at once, so WindowServer's MES queue gets the pipe
	// between them; 0 = not kept
	uint32_t n48n = 0;
	if (!r && Trial::bootArg("rdna4-n48ndepth", n48n))
		me->n48nDepth = static_cast<uint8_t>(n48n > 16 ? 16 : n48n);
	if (!r && Trial::bootArg("rdna4-n48nmes", n48n))   // (M5a, opt-in)
		me->n48nMes = static_cast<uint8_t>(n48n > 2 ? 2 : n48n);
	RLOG("mes: rdna4-mes=%u at runtime start: %s (rc %d), WindowServer's queue kept to %u IBs, a Vulkan client's ring 0 work to %u", mode,
	     r ? "NOT started" : "started", r, depth, static_cast<unsigned>(me->n48nDepth));
}

int RDNA4Compute::mesDepthSet(uint8_t depth) {
	if (!rtLock)
		return EINVAL;

	IOLockLock(rtLock);
	if (!gfxPumpCall)
		gfxPumpCall = thread_call_allocate_with_priority(gfxPumpTick, this, THREAD_CALL_PRIORITY_HIGH);
	mesDepth = depth;
	gfxPump();   // (off, or deeper: what waits goes in)
	IOLockUnlock(rtLock);
	RLOG("gfx: WindowServer's MES queue kept to %u IBs (debug.rdna4_mesdepth; 0 = not kept)", depth);
	return 0;
}

/* Poll `c`'s gfx fence dword; on a timeout the ring is wedged (see above). rtLock is held for the wait, like rtWaitFence's. */
/* A millisecond of a long wait without rtLock, so other clients, the displays' flips and power management are not held up by it. False
 * when the waiting client was closed meanwhile (its slot is free or another owner's: what the caller held of it is stale), or when the
 * hardware went to sleep in it (waitAborted set, as a requested sleep ends a wait). */
bool RDNA4Compute::pauseUnlocked(const RtClient &c, const void *owner) {
	const uint64_t from = mach_absolute_time();
	IOLockUnlock(rtLock);
	IOSleep(1);
	IOLockLock(rtLock);
	rtLockPaused += mach_absolute_time() - from;

	const bool sleeping = __atomic_load_n(&powerSleeping, __ATOMIC_ACQUIRE);
	if (sleeping)
		waitAborted = true;

	return c.owner == owner && !sleeping;
}

/* `pause`: the caller holds rtLock and nothing of the client's but the client itself; the lock is let go between the polls after the first
 * 2 ms (pauseUnlocked). */
bool RDNA4Compute::gfxClientWait(RtClient &c, uint32_t fence, uint32_t timeoutMs, uint64_t &ns, const char *why, bool pause, uint32_t firstPoll) {
	// Slow is not hung: past the timeout the wait goes on while the CP still moves (another IB, less of it left, or fences coming), up to
	// kMovingMs in all, and ends only once nothing moved for kStillMs. Copies of 4K targets from the guest's memory took longer than the
	// host's 50 ms in a batch, and the ring was ended under them (2026-11-07). A Vulkan client's unfinished work counts as moving too: its
	// one long IB ends with its fence alone, and the CP, already in this client's IB, waits on it without moving. coopprobe's 0.3 s rounds
	// had address space 2's work taken for hung and reset five times (2026-12-08); a real hang is still ended at kMovingMs.
	static constexpr uint32_t kMovingMs = 2000, kStillMs = 30;
	const void *owner = c.owner;
	volatile uint32_t * const fenceCpu = c.gfxFenceCpu;
	const uint64_t t0 = mach_absolute_time();
	uint64_t span = 0, moving = 0, still = 0, movedAt = 0, where = 0;
	uint32_t seen = *fenceCpu;
	nanoseconds_to_absolutetime(static_cast<uint64_t>(timeoutMs) * 1000000, &span);
	nanoseconds_to_absolutetime(static_cast<uint64_t>(kMovingMs) * 1000000, &moving);
	nanoseconds_to_absolutetime(static_cast<uint64_t>(kStillMs) * 1000000, &still);
	bool done = false;
	for (uint32_t polls = firstPoll;; polls++) {
		gfxPump();   // (debug.rdna4_gfxq0depth: the IB waited for may still be held)
		done = fenceReached(*fenceCpu, fence);
		const uint64_t now = mach_absolute_time();

		if (done || now - t0 > moving)
			break;

		if (now - t0 > span) {
			const uint64_t at = static_cast<uint64_t>(rdGc(CpIb1BaseLo)) << 32 | rdGc(CpIb1Bufsz);

			if (at != where || *fenceCpu != seen || !movedAt || n48nRingBusy()) {
				where = at;
				seen = *fenceCpu;
				movedAt = now;
			} else if (now - movedAt > still) {
				break;
			}
		}
		if (sleepAbortWanted()) {              // P7: a sleep was requested: end the wait WITHOUT wedging the ring (a timeout would halt PFP/ME)
			waitAborted = true;
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			RLOG("vmid %u: gfx fence %u wait aborted: a sleep was requested (%s)", c.vmid, fence, why);
			return false;
		}
		if (polls < 200) {
			IODelay(10);
		} else if (!pause) {
			IOSleep(1);
		} else if (__atomic_load_n(&gfxHeldCount, __ATOMIC_RELAXED) != 0) {
			if (!pauseUnlocked(c, owner)) {
				absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
				return false;   // closed or asleep while it waited: nothing to recover
			}
		} else {
			const uint64_t from = mach_absolute_time();
			IOLockUnlock(rtLock);
			for (;;) {
				IOSleep(1);
				done = fenceReached(*fenceCpu, fence);
				const uint64_t t = mach_absolute_time();
				if (done || t - t0 > span || t - t0 > moving ||
				    __atomic_load_n(&gfxHeldCount, __ATOMIC_RELAXED) != 0 ||
				    sleepAbortWanted() ||
				    __atomic_load_n(&powerSleeping, __ATOMIC_ACQUIRE))
					break;
			}
			IOLockLock(rtLock);
			rtLockPaused += mach_absolute_time() - from;
			const bool sleeping = __atomic_load_n(&powerSleeping, __ATOMIC_ACQUIRE);
			if (sleeping)
				waitAborted = true;
			if (c.owner != owner || sleeping) {
				absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
				return false;   // closed or asleep while it waited: nothing to recover
			}
		}
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	if (done) {
		gfxClientRetire(c);
		return true;
	}
	RLOG("vmid %u: gfx fence %u not reached after %u ms, the CP still for %u ms (%s)", c.vmid, fence, static_cast<uint32_t>(ns / 1000000),
	     kStillMs, why);
	/* The wait is over for the caller either way. Everything of this client's on the ring is ended with it: its newest fence coming
	 * through is what says the ring runs again. */
	if (c.mesSlot >= 0) {
		/* M4b: its own MES queue, not the ring: MES takes the queue off (preempting what runs on it); what was on it is given up */
		mesQueueRemoveLocked(c, why);
		gfxClientPending = gfxClientPending >= c.gfxOutstanding ? gfxClientPending - c.gfxOutstanding : 0;
		c.gfxOutstanding = 0;
		return false;
	}
	const uint32_t newest = c.gfxOutstanding ? c.gfxFences[c.gfxOutstanding - 1] : fence;
	if (gfxRingRelease(c.vmid, c.gfxFenceCpu, newest, why))
		gfxClientRetire(c);
	else
		gfxClientWedge(why);
	return false;
}

/* Before a client's buffers go away (free, close) its outstanding gfx IBs must be done: they may still read or write them. */
void RDNA4Compute::gfxClientDrain(RtClient &c, const char *why) {
	gfxClientRetire(c);
	if (!c.gfxOutstanding)
		return;
	uint64_t ns = 0;
	(void)gfxClientWait(c, c.gfxFences[c.gfxOutstanding - 1], 2000, ns, why);
}

IOReturn RDNA4Compute::rtSubmitGfxIb(const void *owner, uint64_t ibVa, uint64_t dwords, uint64_t flags, uint64_t &fence) {
	Locked g(rtLock);
	tlAsked = g.asked;   // (the timeline's record of it: gfxClientEmit)
	tlGot = g.got;
	IdleUse idle(this, "submit-gfx");          // P2: a synchronous client operation (no-op unless rdna4-gfxidle=1)
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (!vmEnabled)
		return kIOReturnUnsupported;                 // a gfx IB needs the client's own VMID: no GPUVM, no client gfx
	RtClient *c = vmClientFor(owner);
	if (!c)
		return kIOReturnNoResources;
	const IOReturn ready = gfxClientReady();
	if (ready != kIOReturnSuccess)
		return ready;
	/* IB_SIZE is 20 bits; flags are reserved except the low 32-bit RDNA4_GFX_IB_WAIT_SDMA (with its after-SDMA fence in the high 32 bits).
	 * The IB must lie inside one buffer this client owns (the same rule as rtSubmitIb). */
	const uint32_t low = static_cast<uint32_t>(flags);
	if (low & ~static_cast<uint32_t>(RDNA4_GFX_IB_WAIT_SDMA))
		return kIOReturnBadArgument;
	if (!ibVa || (ibVa & 3) || !dwords || dwords > 0xfffffu)
		return kIOReturnBadArgument;
	uint32_t afterSdma = 0;
	if (low & RDNA4_GFX_IB_WAIT_SDMA) {
		afterSdma = static_cast<uint32_t>(flags >> 32);
		if (!afterSdma || !sdma1Up || !c->sdmaFenceMc || !c->sdmaFenceCpu || static_cast<int32_t>(afterSdma - c->sdmaFence) > 0)
			return kIOReturnBadArgument;
	}
	const uint64_t ibBytes = dwords * 4;
	if (!findClientIbBuffer(*c, owner, ibVa, ibBytes))
		return kIOReturnBadArgument;
	gfxClientRetire(*c);
	uint32_t value = 0;
	const IOReturn r = gfxClientEmit(*c, ibVa, static_cast<uint32_t>(dwords), value, afterSdma);
	if (r == kIOReturnSuccess)
		fence = value;
	return r;
}

bool RDNA4Compute::rtGfxFenceDone(const void *owner, uint32_t fence) {
	Locked g(rtLock);
	RtClient *c = ownerStateLocked(owner) == kIOReturnSuccess ? vmClientFor(owner) : nullptr;

	if (!c || !c->gfxFenceCpu)
		return false;

	gfxPump();
	return fenceReached(*c->gfxFenceCpu, fence);
}

bool RDNA4Compute::rtFenceDone(const void *owner, uint32_t fence) {
	Locked g(rtLock);
	RtClient *c = ownerStateLocked(owner) == kIOReturnSuccess ? vmClientFor(owner) : nullptr;

	return c && c->fenceCpu && fenceReached(*c->fenceCpu, fence);
}

IOReturn RDNA4Compute::rtWaitGfxFence(const void *owner, uint32_t fence, uint32_t timeoutMs, uint64_t &ns) {
	// The first 2 ms polled without the lock: held, it kept every other client from submitting meanwhile (WindowServer's frames waited
	// behind the paravirtual host's waits and the other way round, the cursor and the VBL events late, 2026-11-20). The caller's own fence
	// page stays while its call runs (a client is closed after its calls).
	volatile uint32_t *own = nullptr;
	{
		Locked g(rtLock);
		RtClient *c = ownerStateLocked(owner) == kIOReturnSuccess && vmEnabled ? vmClientFor(owner) : nullptr;
		own = c && gfxMode && !gfxWedged && timeoutMs <= RDNA4_MAX_TIMEOUT_MS && static_cast<int32_t>(fence - c->gfxFence) <= 0 ? c->gfxFenceCpu
		                                                                                                                      : nullptr;
	}
	const uint64_t t0 = mach_absolute_time();
	uint32_t polls = 0;
	for (; own && polls < 200; polls++) {
		if (fenceReached(*own, fence)) {
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			return kIOReturnSuccess;
		}
		IODelay(10);
	}
	Locked g(rtLock);
	IdleUse idle(this, "wait-gfx");          // P2: a synchronous client operation (no-op unless rdna4-gfxidle=1)
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (!vmEnabled)
		return kIOReturnUnsupported;
	RtClient *c = vmClientFor(owner);
	if (!c || !c->gfxFenceCpu)
		return kIOReturnNoResources;
	if (!gfxMode)
		return kIOReturnUnsupported;
	if (timeoutMs > RDNA4_MAX_TIMEOUT_MS || static_cast<int32_t>(fence - c->gfxFence) > 0)
		return kIOReturnBadArgument;
	if (gfxWedged)
		return kIOReturnNotResponding;
	waitAborted = false;
	if (gfxClientWait(*c, fence, timeoutMs ? timeoutMs : 1000, ns, "IB wait", true, own ? polls : 0))
		return kIOReturnSuccess;
	if (c->owner != owner)
		return kIOReturnNotOpen;
	if (waitAborted) {                               // P7
		waitAborted = false;
		return kIOReturnAborted;
	}
	return kIOReturnTimeout;
}

// L1-B: batched VRAM->VRAM copies on the SDMA1 copy engine (physical MC addresses resolved from the caller's own linear buffers,
// VMID0 as rtPresentCopy). Host, foreign and DCC buffers are refused (kIOReturnUnsupported) so the caller falls back to CP_DMA.
IOReturn RDNA4Compute::rtSubmitSdmaCopy(const void *owner, const RDNA4SdmaCopyBatch &batch, uint64_t &fence) {
	Locked g(rtLock);
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (!vmEnabled)
		return kIOReturnUnsupported;
	RtClient *c = vmClientFor(owner);
	if (!c || !c->sdmaFenceCpu || !c->sdmaFenceMc || !sdma1Up)
		return kIOReturnUnsupported;
	if (!batch.count || batch.count > RDNA4_SDMA_MAX_OPS)
		return kIOReturnBadArgument;
	static constexpr uint64_t kChunk = 4ull << 20;   // sdma_v7_0's copy_max_bytes
	uint64_t srcMc[RDNA4_SDMA_MAX_OPS], dstMc[RDNA4_SDMA_MAX_OPS], bytes[RDNA4_SDMA_MAX_OPS];
	const uint32_t cap = bufferCap();
	uint64_t need = 4 * (Sdma::kPollDwords + Sdma::kFenceDwords);
	for (uint32_t i = 0; i < batch.count; i++) {
		const RDNA4SdmaCopyOp &op = batch.ops[i];
		if (!op.bytes || (op.bytes & 3) || op.bytes > (256ull << 20) || (op.src_va & 3) || (op.dst_va & 3))
			return kIOReturnBadArgument;
		auto resolve = [&](uint64_t va, uint64_t len, uint64_t &mc) -> bool {
			if (va < len)
				return false;
			for (uint32_t s = 0; s < cap; s++) {
				const RtBuffer &b = buffers[s];
				if (b.owner != owner || b.host || b.foreign || b.dcc || !b.va || !b.mc)
					continue;
				if (va >= b.va && va - b.va <= b.bytes && len <= b.bytes - (va - b.va)) {
					mc = b.mc + (va - b.va);
					return true;
				}
			}
			return false;
		};
		if (!resolve(op.src_va, op.bytes, srcMc[i]) || !resolve(op.dst_va, op.bytes, dstMc[i]))
			return kIOReturnUnsupported;
		bytes[i] = op.bytes;
		need += 4 * Sdma::kCopyDwords * ((op.bytes + kChunk - 1) / kChunk);
	}
	const uint64_t done = *poolDw(kSdma1RptrOffset) | static_cast<uint64_t>(*poolDw(kSdma1RptrOffset + 4)) << 32;
	if (sdma1Ring.wptr() - done + need > sdma1Ring.sizeBytes() / 2)
		return kIOReturnBusy;
	(void)gcEnsureAwake(0xfffffff4u);
	const uint32_t value = nextFence(c->sdmaFence);
	uint32_t pkt[8];
	bool ok = true;
	if (batch.after_gfx_fence && c->gfxFenceMc)
		ok = sdma1Ring.emit(pkt, Sdma::pollMemAtLeast(pkt, c->gfxFenceMc, batch.after_gfx_fence));
	for (uint32_t i = 0; ok && i < batch.count; i++)
		for (uint64_t at = 0; ok && at < bytes[i]; at += kChunk)
			ok = sdma1Ring.emit(pkt, Sdma::copyLinear(pkt, srcMc[i] + at, dstMc[i] + at,
			                                         static_cast<uint32_t>(bytes[i] - at < kChunk ? bytes[i] - at : kChunk)));
	ok = ok && sdma1Ring.emit(pkt, Sdma::fence(pkt, c->sdmaFenceMc, value));
	if (!ok)
		return kIOReturnNoResources;
	c->sdmaFence = value;
	sdma1Kick(sdma1Ring.wptr());
	fence = value;
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtWaitSdmaFence(const void *owner, uint32_t fence, uint32_t timeoutMs, uint64_t &ns) {
	ns = 0;
	volatile uint32_t *own = nullptr;
	{
		Locked g(rtLock);
		RtClient *c = ownerStateLocked(owner) == kIOReturnSuccess ? vmClientFor(owner) : nullptr;
		if (!c || !c->sdmaFenceCpu)
			return kIOReturnNoResources;
		if (timeoutMs > RDNA4_MAX_TIMEOUT_MS || static_cast<int32_t>(fence - c->sdmaFence) > 0)
			return kIOReturnBadArgument;
		own = c->sdmaFenceCpu;
	}
	const uint64_t t0 = mach_absolute_time();
	for (uint32_t polls = 0; own && polls < 200; polls++) {
		if (fenceReached(*own, fence)) {
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			return kIOReturnSuccess;
		}
		IODelay(10);
	}
	const uint32_t waitMs = timeoutMs ? timeoutMs : 1000;
	uint64_t span = 0;
	nanoseconds_to_absolutetime(static_cast<uint64_t>(waitMs) * 1000000, &span);
	const uint64_t t1 = mach_absolute_time();
	for (;;) {
		if (own && fenceReached(*own, fence)) {
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			return kIOReturnSuccess;
		}
		if (sleepAbortWanted())
			return kIOReturnAborted;
		if (mach_absolute_time() - t1 > span)
			break;
		IOSleep(1);
	}
	return kIOReturnTimeout;
}

// L1-C: a 64-bit monotonic timeline slot in this client's fence page (read-only to its processes at RDNA4_TIMELINE_BASE + slot*64):
// the caller signals it with TimelineSignal and waits for it with TimelineWait (zero-syscall via the mapped page) or by polling.
IOReturn RDNA4Compute::rtTimelineSignal(const void *owner, uint32_t slot, uint64_t value) {
	Locked g(rtLock);
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	if (slot >= RDNA4_TIMELINE_SLOTS || !value)
		return kIOReturnBadArgument;
	RtClient *c = vmClientFor(owner);
	if (!c || !c->timelineCpu)
		return kIOReturnNoResources;
	if (value > c->timelineValues[slot]) {
		c->timelineValues[slot] = value;
		*(volatile uint64_t *)((volatile uint8_t *)c->timelineCpu + slot * 64) = value;
		flushHdp();
	}
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtTimelineWait(const void *owner, uint32_t slot, uint64_t value, uint32_t timeoutMs, uint64_t &ns) {
	ns = 0;
	if (slot >= RDNA4_TIMELINE_SLOTS)
		return kIOReturnBadArgument;
	volatile uint64_t *own = nullptr;
	{
		Locked g(rtLock);
		RtClient *c = ownerStateLocked(owner) == kIOReturnSuccess ? vmClientFor(owner) : nullptr;
		if (!c || !c->timelineCpu)
			return kIOReturnNoResources;
		if (timeoutMs > RDNA4_MAX_TIMEOUT_MS)
			return kIOReturnBadArgument;
		own = reinterpret_cast<volatile uint64_t *>((volatile uint8_t *)c->timelineCpu + slot * 64);
	}
	const uint64_t t0 = mach_absolute_time();
	for (uint32_t polls = 0; own && polls < 200; polls++) {
		if (*own >= value) {
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			return kIOReturnSuccess;
		}
		IODelay(10);
	}
	const uint32_t waitMs = timeoutMs ? timeoutMs : 1000;
	uint64_t span = 0;
	nanoseconds_to_absolutetime(static_cast<uint64_t>(waitMs) * 1000000, &span);
	const uint64_t t1 = mach_absolute_time();
	for (;;) {
		if (own && *own >= value) {
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			return kIOReturnSuccess;
		}
		if (sleepAbortWanted())
			return kIOReturnAborted;
		if (mach_absolute_time() - t1 > span)
			break;
		IOSleep(1);
	}
	return kIOReturnTimeout;
}

IOReturn RDNA4Compute::rtFenceMemory(const void *owner, IOOptionBits *options, IOMemoryDescriptor **memory) {
	if (!memory)
		return kIOReturnBadArgument;
	*memory = nullptr;
	Locked g(rtLock);
	if (ownerStateLocked(owner) != kIOReturnSuccess || !rtReady || powerSleeping || !vmEnabled || !gfxMode)
		return kIOReturnNotReady;
	RtClient *c = vmClientFor(owner);
	if (!c || !c->gfxFenceCpu || !poolCpu || !pool.size)
		return kIOReturnNotReady;
	const uintptr_t rel = reinterpret_cast<uintptr_t>(c->gfxFenceCpu) - reinterpret_cast<uintptr_t>(poolCpu);
	if ((rel & 0xfffu) != RDNA4_GFX_FENCE_SLOT || (rel & ~uintptr_t(0xfffu)) + 0x1000 > pool.size)
		return kIOReturnInternalError;
	IODeviceMemory *mem = IODeviceMemory::withRange(sv.bar0Phys + pool.offset + (rel & ~uintptr_t(0xfffu)), 0x1000);
	if (!mem)
		return kIOReturnNoMemory;
	if (options)
		*options = kIOMapReadOnly;
	*memory = mem;
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtSyncClientGfx(const void *clientOwner, uint32_t timeoutMs, uint64_t &ns) {
	ns = 0;
	uint32_t targetFence = 0, seen = 0;
	volatile uint32_t *fenceCpu = nullptr;
	bool held = false;
	const RtClient *orig = nullptr;
	{
		Locked g(rtLock);
		if (!clientOwner || !vmEnabled || !gfxMode || gfxWedged || powerSleeping)
			return kIOReturnSuccess;
		RtClient *c = vmClientFor(clientOwner);
		if (!c || !c->gfxFenceCpu)
			return kIOReturnSuccess;
		if (c->mesSlot < 0 && !c->gfxOnQ1)
			return kIOReturnSuccess;
		gfxPump();
		gfxClientRetire(*c);
		if (!c->gfxOutstanding)
			return kIOReturnSuccess;
		targetFence = c->gfxFence;
		fenceCpu = c->gfxFenceCpu;
		seen = *fenceCpu;
		held = gfxHeldCount > 0;
		orig = c;
	}

	const uint64_t t0 = mach_absolute_time();
	for (uint32_t polls = 0; polls < 200; polls++) {
		const uint32_t cur = *fenceCpu;
		if (fenceReached(cur, targetFence)) {
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			return kIOReturnSuccess;
		}
		if (held && cur != seen) {
			Locked g(rtLock);
			RtClient *cc = vmClientFor(clientOwner);
			if (!cc || cc != orig || !cc->gfxFenceCpu || (cc->mesSlot < 0 && !cc->gfxOnQ1)) {
				absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
				return kIOReturnSuccess;
			}
			gfxPump();
			gfxClientRetire(*cc);
			held = gfxHeldCount > 0;
			seen = *cc->gfxFenceCpu;
			if (!cc->gfxOutstanding || fenceReached(seen, targetFence)) {
				absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
				return kIOReturnSuccess;
			}
		}
		IODelay(10);
	}

	Locked g(rtLock);
	if (!vmEnabled || !gfxMode || gfxWedged || powerSleeping)
		return kIOReturnSuccess;
	RtClient *c = vmClientFor(clientOwner);
	if (!c || c != orig || !c->gfxFenceCpu || (c->mesSlot < 0 && !c->gfxOnQ1))
		return kIOReturnSuccess;
	gfxPump();
	gfxClientRetire(*c);
	if (!c->gfxOutstanding || fenceReached(*c->gfxFenceCpu, targetFence)) {
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		return kIOReturnSuccess;
	}
	waitAborted = false;
	if (gfxClientWait(*c, targetFence, timeoutMs ? timeoutMs : 50, ns, "present sync", true, 200))
		return kIOReturnSuccess;
	if (c->owner != clientOwner)
		return kIOReturnSuccess;
	if (waitAborted) {
		waitAborted = false;
		return kIOReturnAborted;
	}
	return kIOReturnTimeout;
}

/* rdna4-gfxclient=1, on the bring-up thread after the G3 baseline passed: a synthetic client (internal owner token, its own VMID and page
 * tables), a gfx IB built from two WRITE_DATA packets to a data page mapped in that VMID, two submissions with their per-client fences. It
 * proves the ring path (CONTEXT_CONTROL + IB in a client VMID + fence) with memory the IB reaches only through the client's tables. The
 * regular gates do not apply here: this IS the kernel using its ring, before gfxPark and before clients can submit. */
bool RDNA4Compute::gfxClientSelfTest() {
	static char token;
	const void *owner = &token;
	if (!vmEnabled || !gfxMode) {
		RLOG("gfx client self-test skipped: needs rdna4-vm=1 and rdna4-gfx=2");
		publishResult("gfx-client", "SKIPPED needs rdna4-vm=1 and rdna4-gfx=2");
		return false;
	}
	if (rtOpen(owner) != kIOReturnSuccess) {
		publishResult("gfx-client", "FAIL client open");
		return false;
	}
	bool pass = false;
	char result[128];
	snprintf(result, sizeof(result), "FAIL setup");
	{
		Locked g(rtLock);
		RtClient *c = clientFor(owner);
		const uint32_t ibOff = kGfxOffset + 0x30000, dataOff = kGfxOffset + 0x31000;   // free pool pages between the G3 slots and the target
		if (c && hasTables(*c) && c->gfxFenceCpu) {
			const uint64_t ibVa = c->nextVa, dataVa = c->nextVa + 0x1000;
			c->nextVa += 0x2000;
			if (vmMap(*c, ibVa, poolMc(ibOff), 0x1000, true) && vmMap(*c, dataVa, poolMc(dataOff), 0x1000, false)) {
				uint32_t ib[16], n = 0;
				n += Pm4::writeData(ib + n, dataVa, 0x600DF00Du);
				n += Pm4::writeData(ib + n, dataVa + 4, 0x57EE1E57u);
				for (uint32_t i = 0; i < n; i++)
					*poolDw(ibOff + 4 * i) = ib[i];
				*poolDw(dataOff) = 0;
				*poolDw(dataOff + 4) = 0;
				*c->gfxFenceCpu = 0;
				c->gfxFence = 0;
				flushHdp();
				uint32_t f1 = 0, f2 = 0;
				uint64_t ns1 = 0, ns2 = 0;
				const IOReturn e1 = gfxClientEmit(*c, ibVa, n, f1);
				const bool w1 = e1 == kIOReturnSuccess && gfxClientWait(*c, f1, 2000, ns1, "self-test");
				const bool d1 = *poolDw(dataOff) == 0x600DF00Du && *poolDw(dataOff + 4) == 0x57EE1E57u;
				*poolDw(dataOff) = 0;                                   // the second submission must write again: its own fence, its own effect
				flushHdp();
				const IOReturn e2 = w1 ? gfxClientEmit(*c, ibVa, n, f2) : kIOReturnNotReady;
				const bool w2 = e2 == kIOReturnSuccess && gfxClientWait(*c, f2, 2000, ns2, "self-test");
				const bool d2 = *poolDw(dataOff) == 0x600DF00Du;
				pass = w1 && d1 && w2 && d2 && f2 == nextFence(f1) && !c->gfxOutstanding && !gfxClientPending;
				RLOG("gfx client self-test: vmid %u, IB at VA 0x%llx (%u dwords), data at VA 0x%llx: submit %d fence %u %s data %s, "
				     "submit %d fence %u %s data %s, pending %u/%u: %s", c->vmid, ibVa, n, dataVa, e1, f1, w1 ? "done" : "NOT done",
				     d1 ? "ok" : "WRONG", e2, f2, w2 ? "done" : "NOT done", d2 ? "ok" : "WRONG", c->gfxOutstanding, gfxClientPending,
				     pass ? "PASS" : "FAIL");
				snprintf(result, sizeof(result), "%s client gfx IB in VMID %u: WRITE_DATA through the client's tables, two per-client fences (%llu / %llu us)",
				         pass ? "PASS" : "FAIL", c->vmid, ns1 / 1000, ns2 / 1000);
				logClientFault(*c, "gfx client self-test");
			}
		}
	}
	rtRelease(owner);
	publishResult("gfx-client", result);
	return pass;
}

IOReturn RDNA4Compute::rtPresent(const void *owner, uint64_t handle, uint64_t offset,
                                 uint64_t &geometry, uint64_t &pitch) {
	if (!featureAllowed("flip"))
		return kIOReturnUnsupported;
	Locked g(rtLock);
	checkPresentationTimeoutLocked();
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;

	Flip::Surface surface {};
	if (!handle) {
		if (!Flip::findPipe(*this, surface))
			return kIOReturnNotReady;
		geometry = (static_cast<uint64_t>(surface.width) & 0xffffu) |
		           ((static_cast<uint64_t>(surface.height) & 0xffffu) << 16);
		pitch = surface.pitch;
		return kIOReturnSuccess;
	}
	if (presentOwner && presentOwner != owner)
		return kIOReturnBusy;
	dropPendingPresentsLocked(kIOReturnAborted);
	RtBuffer *b = bufferFor(owner, handle);
	if (!b || !b->device || (offset & 255u))
		return kIOReturnBadArgument;
	if (presentActive) {
		surface = presentSurface;
	} else if (!Flip::findPipe(*this, surface)) {
		return kIOReturnNotReady;
	}
	const uint64_t bytes = Flip::surfaceBytes(surface.pitch, surface.height);
	if (!bytes || offset > b->bytes || bytes > b->bytes - offset || offset > ~0ull - b->mc)
		return kIOReturnBadArgument;
	const uint64_t target = b->mc + offset;
	// Keep a rollback target armed before the first address write.  flipTo
	// can fail after the user address has latched, in which case the desktop
	// must be restored immediately and remain eligible for auto-restore.
	presentActive = true;
	presentOwner = owner;
	presentHandle = handle;
	presentOffset = offset;
	presentStarted = mach_absolute_time();
	presentSurface = surface;
	if (!Flip::flipTo(*this, surface, target, "present")) {
		(void)restorePresentationLocked("present failure");
		return kIOReturnNotResponding;
	}
	geometry = (static_cast<uint64_t>(surface.width) & 0xffffu) |
	           ((static_cast<uint64_t>(surface.height) & 0xffffu) << 16);
	pitch = surface.pitch;
	RLOG("present: buffer 0x%llx +0x%llx, %ux%u pitch %u", handle, offset,
	     surface.width, surface.height, surface.pitch);
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtPresentAsync(const void *owner, uint64_t handle, uint64_t offset,
                                      uint64_t &presentId) {
	if (!featureAllowed("flip"))
		return kIOReturnUnsupported;
	Locked g(rtLock);
	checkPresentationTimeoutLocked();
	if (!rtReady)
		return kIOReturnNotReady;
	if (!presentTimer)
		return kIOReturnNotReady;
	if (presentOwner && presentOwner != owner)
		return kIOReturnBusy;
	if (presentPending >= 2)
		return kIOReturnBusy;
	RtBuffer *b = bufferFor(owner, handle);
	if (!b || !b->device || (offset & 255u))
		return kIOReturnBadArgument;

	Flip::Surface surface = presentSurface;
	if (!presentOwner && !Flip::findPipe(*this, surface))
		return kIOReturnNotReady;
	const uint64_t bytes = Flip::surfaceBytes(surface.pitch, surface.height);
	if (!bytes || offset > b->bytes || bytes > b->bytes - offset || offset > ~0ull - b->mc)
		return kIOReturnBadArgument;
	PresentSlot *slot = nullptr;
	for (PresentSlot &candidate : presentSlots)
		if (!candidate.state) {
			slot = &candidate;
			break;
		}
	if (!slot)
		return kIOReturnBusy;
	if (!presentOwner) {
		presentOwner = owner;
		presentSurface = surface;
	}
	presentId = nextPresentId++;
	if (!presentId)
		presentId = nextPresentId++;
	*slot = PresentSlot { owner, handle, offset, presentId, 0, kIOReturnSuccess, 1 };
	presentPending++;
	schedulePresentationTimer();
	if (detailedFlipTrace())
		RLOG("present async: queued id %llu buffer 0x%llx +0x%llx (%u/%u pending), timer armed 1 ms",
		     presentId, handle, offset, presentPending, 2u);
	return kIOReturnSuccess;
}

IOReturn RDNA4Compute::rtWaitPresent(const void *owner, uint64_t presentId, uint32_t timeoutMs,
                                     uint64_t &frame) {
	if (!featureAllowed("flip"))
		return kIOReturnUnsupported;
	if (!presentId || timeoutMs > RDNA4_MAX_TIMEOUT_MS)
		return kIOReturnBadArgument;
	if (!timeoutMs)
		timeoutMs = 1000;
	uint64_t span = 0;
	nanoseconds_to_absolutetime(static_cast<uint64_t>(timeoutMs) * 1000000ull, &span);
	const uint64_t start = mach_absolute_time();
	for (;;) {
		{
			Locked g(rtLock);
			checkPresentationTimeoutLocked();
			PresentSlot *slot = presentSlot(presentId, owner);
			if (!slot)
				return kIOReturnBadArgument;
			if (slot->state == 2) {
				const IOReturn result = slot->result;
				frame = slot->frame;
				*slot = PresentSlot {};
				return result;
			}
		}
		if (mach_absolute_time() - start >= span)
			return kIOReturnTimeout;
		IOSleep(1);
	}
}

IOReturn RDNA4Compute::rtRestore(const void *owner) {
	Locked g(rtLock);
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	checkPresentationTimeoutLocked();
	if (!presentOwner)
		return kIOReturnSuccess;
	if (presentOwner != owner)
		return kIOReturnBusy;
	return restorePresentationLocked("restore");
}

void RDNA4Compute::rtRelease(const void *owner) {
	if (!rtLock || !owner)
		return;
	rdna4Step("rtRelease: taking rtLock");
	Locked g(rtLock);
	rdna4Step("rtRelease: rtLock taken");
	checkPresentationTimeoutLocked();
	RtClient *early = clientFor(owner);
	// A dispatch of its may wait with rtLock let go (launch): its job runs on the card until it ends, so the client stays until then. One
	// that outlasts its own timeout's reach is quarantined: its job may still write the client's memory.
	for (uint32_t ms = 0; early && early->dispatching && ms < RDNA4_MAX_TIMEOUT_MS + 1000; ms++) {
		IOLockUnlock(rtLock);
		IOSleep(1);
		IOLockLock(rtLock);
		early = clientFor(owner);
	}
	if (early && early->dispatching) {
		RLOG("client close: its dispatch is still waiting; the client is quarantined");
		quarantineLocked(owner, *early);
		return;
	}
	if (powerSleeping || (early && early->aborted)) {
		// Hardware is off or has already been rebuilt. The resume cleanup owns
		// the old allocations (and dropped the pending presents); never touch
		// a dead HQD from clientClose(). Only forget this owner's slots.
		for (PresentSlot &slot : presentSlots)
			if (slot.owner == owner)
				slot = PresentSlot {};
		if (early)
			releaseClientSlot(*early);
		return;
	}
	// Pending async presents count too: restore drops them even when nothing
	// has been flipped yet.
	if (presentOwner == owner)
		(void)restorePresentationLocked("client close");
	for (PresentSlot &slot : presentSlots)
		if (slot.owner == owner)
			slot = PresentSlot {};
	RtClient *c = clientFor(owner);
	rdna4Step("rtRelease: draining gfx work, unmapping buffers");
	const bool gfxBusy = c && c->gfxOutstanding;

	if (gfxBusy)
		gfxClientDrain(*c, "client close");   // W12k: before its buffers and page tables go away
	if (c)
		mesQueueRemoveLocked(*c, "client close");   // M4b: its MES queue, before its page tables go

	// The jobs on a shared compute queue too, before the buffers they use go (they were waited for after it, and a job still running
	// wrote memory given to the next owner)
	bool computeDone = true;

	if (c && vmEnabled && c->shared && c->ibOutstanding) {
		const uint32_t want = c->fence;

		for (uint32_t ms = 0; ms < 500 && !fenceReached(*c->fenceCpu, want); ms++)
			IOSleep(1);
		computeDone = fenceReached(*c->fenceCpu, want) || recoverSharedQueue(c->sq, c->vmid, "client close");
	}

	// Work that could not be ended may still read and write the client's memory: it is left allocated (and its VMID taken) rather than
	// handed to someone else. A wedged gfx ring halted the CP, but a wave stuck in a shader still runs.
	if (c && ((gfxBusy && gfxWedged) || !computeDone)) {
		quarantineLocked(owner, *c);
		return;
	}

	const bool batch = c && c->sp;
	uint32_t nb = 0, np = 0, hosts = 0;
	for (const RtBuffer &b : buffers) {
		if (b.owner != owner)
			continue;
		if (c)
			vmUnmap(*c, b.va, b.bytes, batch);
		nb++;
		if (b.host)
			hosts++;
	}
	for (const RtProgram &p : programs) {
		if (p.owner != owner)
			continue;
		if (c)
			vmUnmap(*c, p.va, heap.lengthOf(p.offset), batch);
		np++;
	}
	// GPU work is drained and rtLock excludes all submits. Publish the final
	// shadow of each changed sparse PT page before releasing any backing.
	if (batch && (nb || np) && !sparseSync(*c)) {
		RLOG("client close: sparse unmap sync failed; keeping client resources");
		quarantineLocked(owner, *c);
		return;
	}
	const bool needsInvalidate = batch ? (nb || np) : hosts != 0;
	const bool forgotten = !c || !needsInvalidate || vmInvalidateOwned(*c, "client close unmap");
	if (!forgotten) {
		if (batch) {
			RLOG("client close: sparse unmap invalidation failed; keeping client resources");
			quarantineLocked(owner, *c);
			return;
		}
		RLOG("vmid %u: host buffer cleanup invalidation timed out: their pages are kept, not reused", c->vmid);
	}
	const uint32_t cap = bufferCap();
	for (uint32_t i = 0; i < cap; i++) {
		RtBuffer &b = buffers[i];
		if (b.owner != owner)
			continue;
		if (b.host) {
			const uint64_t rounded = b.mapped || b.hostImported ? 0 : (b.bytes + GpuVm::kPageBytes - 1) &
			                                                          ~(GpuVm::kPageBytes - 1);
			if (c && c->hostBytes >= rounded)
				c->hostBytes -= rounded;
			if (hostBytesTotal >= rounded)
				hostBytesTotal -= rounded;
			if (forgotten)
				releaseHost(b);
			else
				leakHost(b);
		} else if (b.foreign) {
			// only a mapping of VRAM that is not this client's: nothing of a heap to give back (offset 0 would be the heap's first block)
		} else if (vramMappedByOthersLocked(b.mc, b.bytes, owner)) {
			b.owner = &kOrphanOwner;   // another client still maps it: kept until that mapping goes
			orphanCount++;
			continue;
		} else {
			(b.device ? devHeap : heap).free(b.offset);
		}
		b.owner = nullptr;
		if (i < bufferNextHint)
			bufferNextHint = i;
	}
	reapOrphansLocked();
	for (RtProgram &p : programs) {
		if (p.owner == owner) {
			heap.free(p.offset);
			p.owner = nullptr;
		}
	}
	if (nb || np)
		RLOG("client closed: freed %u buffer(s), %u program(s)", nb, np);
	if (c && vmEnabled) {
		if (c->shared) {
			/* No HQD to dequeue. Jobs still in flight on the shared queue must finish before the tables go: wait (bounded) for
			 * the client's fence, and recover the queue (kill this VMID's waves) if they do not. */
			vmOpTrace("release (shared)", c->vmid, c->pipe, c->queue);   // its jobs were waited for before its buffers went
			rdna4Step("rtRelease: shared client, VM context off");
			if (vmShared == 2)
				vmReleaseVmids(*c);    // every VMID the client owns: context off, IH LUT cleared, flushed, back to the pool
			else
				wr(IpDiscovery::HwGc, Reg { 0, GcCtx1Cntl.dword + c->vmid - 1 }, 0);   // the context goes off before its tables do
		} else {
		/* Dequeue is deliberately polled: W1's interrupt path is not required. */
		vmOpTrace("release before dequeue", c->vmid, c->pipe, c->queue);
		grbmSelect(1, c->pipe, c->queue, c->vmid);
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 1);
		bool inactive = false;
		for (uint32_t us = 0; us < 100000; us += 10) {
			if (!(rdGc(CpHqdActive) & 1)) { inactive = true; break; }
			IODelay(10);
		}
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 0);
		if (!inactive)
			RLOG("vmid %u: queue MEC1 pipe %u queue %u dequeue timeout (ACTIVE 0x%08x)",
			     c->vmid, c->pipe, c->queue, rdGc(CpHqdActive));
		grbmSelect(0, 0, 0, 0);
		vmOpTrace(inactive ? "release after dequeue" : "release after dequeue TIMEOUT", c->vmid, c->pipe, c->queue);
		}
		if (c->sp) {
			/* Sparse tables: zero every backed page in VRAM, then give the chunks and the wired shadow pages back. */
			sparseTeardown(*c, true);
			RLOG("client slot %d (PASID %u) closed: page tables freed (%u shadow pages still wired in all)",
			     static_cast<int>(c - clients), c->pasid, sparseShadowPages);
			releaseClientSlot(*c);
			return;
		}
		/* The table allocation is reused by the next client.  Unmapping each
		 * live object leaves untouched PDEs/PTEs behind, so clear the complete
		 * image before releasing the VMID or its backing VRAM. */
		rdna4Step("rtRelease: clearing the page table in VRAM (vmTableSync)");
		bzero(c->tableShadow, kVmTableBytes);
		if (!vmTableSync(*c, 0, kVmTableBytes))
			RLOG("vmid %u: page-table teardown clear failed", c->vmid);
		rdna4Step("rtRelease: TLB invalidate");
		vmInvalidate(c->vmid, "client close");
		rdna4Step("rtRelease: done");
		vmidUsed[c->vmid] = false;
		if (!c->shared)
			queueUsed[c->pipe][c->queue] = false;
		IOFree(c->tableShadow, kVmTableBytes);
		if (c->tableCpu)
			heap.free(c->tableOffset);
		else
			devHeap.free(c->tableOffset);
		if (c->shared)
			RLOG("vmid %u: shared-queue client closed, freed its page tables", c->vmid);
		else
			RLOG("vmid %u: client closed, freed MEC1 pipe %u queue %u and page tables",
			     c->vmid, c->pipe, c->queue);
		releaseClientSlot(*c);
	} else if (c) {
		releaseClientSlot(*c);
	}
}

/* A closing client whose GPU work could not be ended: its buffers and programs kept allocated under a sentinel owner no client has, its slot
 * and VMID kept taken, so nothing of it is handed out again while the work may still touch it. Leaked until the next bring-up. */
void RDNA4Compute::quarantineLocked(const void *owner, RtClient &c) {
	static const char kQuarantined = 0;
	uint32_t nb = 0, np = 0;

	for (RtBuffer &b : buffers) {
		if (b.owner == owner) {
			b.owner = &kQuarantined;
			nb++;
		}
	}

	for (RtProgram &p : programs) {
		if (p.owner == owner) {
			p.owner = &kQuarantined;
			np++;
		}
	}

	c.owner = &kQuarantined;
	c.bufferCount = 0;
	c.programCount = 0;
	RLOG("vmid %u: client closed with GPU work that did not end: %u buffer(s), %u program(s) and the VMID kept, not reused", c.vmid, nb, np);
}

void RDNA4Compute::powerWillSleep() {
	if (!rtLock)
		return;
	Locked g(rtLock);
	if (powerSleeping)
		return;
	rtReady = false;
	__atomic_store_n(&powerSleeping, true, __ATOMIC_RELEASE);
	__atomic_store_n(&resumePending, false, __ATOMIC_RELEASE);
	if (mesUp)
		mesHaltLocked("system sleep");
	mesRan = false;                 // (the wake loads MES's firmware again and resets its queues)
	mesWptr[0] = mesWptr[1] = 0;
	RLOG("power: quiesce begin (runtime not ready)");
	gcWake(0xfffffffdu);        // P7: lift GFXOFF explicitly first (every GC access below would wake it anyway); a clean log and no sleeping GC under the drain
	// Calls serialize on rtLock, so no dispatch or SDMA fence can still be
	// executing here. Drain every HQD with the same bounded poll used by W6.
	auto drainQueue = [this](uint32_t pipe, uint32_t queue, uint32_t vmid,
	                     const Launch *recovery) {
		grbmSelect(1, pipe, queue, vmid);
		if (!(rdGc(CpHqdActive) & 1)) {
			grbmSelect(0, 0, 0, 0);
			return true;
		}
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 1);
		bool inactive = false;
		for (uint32_t us = 0; us < 100000; us += 10) {
			if (!(rdGc(CpHqdActive) & 1)) { inactive = true; break; }
			IODelay(10);
		}
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 0);
		if (!inactive && recovery) {
			RLOG("power: HQD %u/%u VMID %u timed out; invoking W6 recovery", pipe, queue, vmid);
			inactive = recoverComputeQueue("sleep", recovery);
		}
		if (!inactive)
			RLOG("power: HQD %u/%u VMID %u did not drain within the bound", pipe, queue, vmid);
		grbmSelect(0, 0, 0, 0);
		return inactive;
	};
	(void)drainQueue(0, 0, 0, nullptr);
	/* rdna4-vmshared: the shared queues are the only HQDs the clients use; they are re-created at the next open after the wake. */
	if (vmShared && sharedInit)
		sharedStopAll("system sleep");
	for (RtClient &c : clients) {
		if (!c.active || !c.vmid || c.shared)
			continue;
		Launch recovery {};
		recovery.queue = &c.pm4;
		recovery.queueCpu = c.queueCpu;
		recovery.queueAddress = c.queueVa;
		recovery.vmid = c.vmid;
		recovery.pipe = c.pipe;
		recovery.queueId = c.queue;
		recovery.doorbell = c.doorbell;
		recovery.recoveryMqd = c.mqdMc;
		recovery.recoveryEop = c.eopVa;
		recovery.recoveryRptr = c.rptrVa;
		recovery.recoveryWpoll = c.wpollVa;
		recovery.recoveryProofAddress = c.fenceVa;
		recovery.recoveryProofCpu = c.fenceCpu;
		(void)drainQueue(c.pipe, c.queue, c.vmid, &recovery);
	}
	if (ihActive)
		ihStop();
	// The flip implementation has no independent timer in this worktree;
	// IH DCN teardown is the hook that stops its vblank/pflip activity.
	RLOG("power: IH disabled, flip timer hook stopped");
	gfxSleepDrain();            // P7: give client gfx IBs 100 ms, then drop them (no wedge), BEFORE PFP/ME are halted
	wr(IpDiscovery::HwGc, CpMeCntl, rdGc(CpMeCntl) | kCpMePfpHalt | kCpMeMeHalt);
	wr(IpDiscovery::HwGc, CpMecRs64Cntl, rdGc(CpMecRs64Cntl) | kRs64Halt);
	sleepKept = sleepSaveLocked();   // while the copy engine still runs
	dmaTeardown("system sleep", true);
	RLOG("power: quiesce complete; compute engines halted");
}

void RDNA4Compute::resetRuntimeForResume() {
	if (!rtLock)
		return;
	Locked g(rtLock);
	if (!sleepKept) {
		discardRuntimeLocked();
		return;
	}
	// The clients kept (sleepSaveLocked): their buffers, programs, page tables (shadows in host memory, pages in the saved VRAM)
	// and VA stay; what ran on the card is gone. Nothing in flight comes back: publishRuntime marks their fences reached.
	for (uint32_t i = 0; i < activeClientHighWater; i++) {
		RtClient &c = clients[i];
		if (!c.active)
			continue;
		c.vmid = 0;          // pooled: bound again at the next job
		c.ibOutstanding = 0;
		c.gfxOutstanding = 0;
	}
	if (gfxRings) {        // the wake's gfx stage makes the GE rings anew
		devHeap.free(gfxRings);
		gfxRings = 0;
	}
	bzero(vmidUsed, sizeof(vmidUsed));
	bzero(queueUsed, sizeof(queueUsed));
	for (SharedQueue &q : sharedQ)
		q.up = q.wedged = false;
	sharedInit = false;
	vmPool.unbindAll();         // the Vulkan (N48N) sessions too: they get their address spaces back in sleepRestoreLocked
	dropPendingPresentsLocked(kIOReturnAborted);
	presentActive = false;
	presentOwner = nullptr;
	rtWedged = false;
	rtReady = false;
	rtGeneration++;
	RLOG("power: clients, buffers, programs and page tables kept across the sleep; their memory goes back when the runtime is up");
}

void RDNA4Compute::discardRuntimeLocked() {
	for (RtBuffer &b : buffers) {
		if (!b.owner)
			continue;
		if (b.host)
			releaseHost(b);
		else if (b.foreign)
			;   // a mapping of VRAM that is not the buffer's own: no heap block (offset 0 is the heap's first)
		else if (b.device)
			devHeap.free(b.offset);
		else
			heap.free(b.offset);
		b = RtBuffer {};
	}
	for (RtProgram &p : programs) {
		if (p.owner) {
			heap.free(p.offset);
			p = RtProgram {};
		}
	}
	bufferNextHint = 0;
	orphanCount = 0;
	for (uint32_t i = 0; i < activeClientHighWater; i++) {
		RtClient &c = clients[i];
		if (!c.active)
			continue;
		if (c.tableShadow) {
			IOFree(c.tableShadow, kVmTableBytes);
			c.tableShadow = nullptr;
		}
		if (c.sp)
			sparseTeardown(c, false);   // the VRAM is gone after the sleep; only the host memory goes back
		if (vmShared == 2)
			c.vmid = 0;        // pooled clients hold no VMID; the other modes keep what they had
		c.aborted = true;
		c.bufferCount = 0;
		c.programCount = 0;
		c.tableOffset = c.rootMc = c.rootPhys = 0;
		c.queueCpu = nullptr;
		c.kernargCpu = c.fenceCpu = nullptr;
		c.gfxFenceCpu = nullptr;                 // W12k: the ring is re-initialised by the wake's stageGfxRing; nothing of this client is pending
		c.gfxFenceMc = 0;
		c.sdmaFenceCpu = nullptr;
		c.sdmaFenceMc = 0;
		c.sdmaFence = 0;
		c.timelineCpu = nullptr;
		c.gfxTimeline = 0;
		memset(c.timelineValues, 0, sizeof(c.timelineValues));
		c.gfxOutstanding = 0;
	}
	bzero(vmidUsed, sizeof(vmidUsed));
	bzero(queueUsed, sizeof(queueUsed));
	for (SharedQueue &q : sharedQ)
		q.up = q.wedged = false;
	sharedInit = false;
	vmPool.unbindAll();         // every context is gone: the next job of each client rebinds
	n48nDiscard();              // the Vulkan client's buffers and table went the same way
	if (devHeapMap) {
		IOFree(devHeapMap, devHeapMapBytes);
		devHeapMap = nullptr;
		devHeapMapBytes = 0;
	}
	heap = GpuHeap::Heap {};
	devHeap = GpuHeap::Heap {};
	hostBytesTotal = 0;
	// Queued async presents point at buffers that are gone: fail them now, or
	// the present timer would flip the rebuilt display to a stale address.
	dropPendingPresentsLocked(kIOReturnAborted);
	presentActive = false;
	presentOwner = nullptr;
	rtWedged = false;
	rtReady = false;
	rtGeneration++;
	RLOG("power: old runtime buffers, heaps and VM contexts discarded; client objects retained as aborted");
}

// One saved range through the bounce buffer, 16 MiB at a time (the cache flushes as dmaCopy's). rtLock held, dmaReady.
bool RDNA4Compute::sleepCopyRun(const SleepRun &r, bool toGpu) {
	for (uint64_t done = 0; done < r.bytes;) {
		const uint64_t at = r.at + done, room = kSleepChunk - at % kSleepChunk;
		uint64_t left = r.bytes - done;
		left = left < room ? left : room;
		const uint32_t n = static_cast<uint32_t>(left < kBounceBytes ? left : kBounceBytes);
		uint8_t *copy = static_cast<uint8_t *>(sleepCopy[at / kSleepChunk]->getBytesNoCopy()) + at % kSleepChunk;
		if (toGpu) {
			memcpy(bounceVa, copy, n);
			bounce->performOperation(kIOMemoryIncoherentIOFlush, 0, n);
			if (!bounceCopy(r.mc + done, 0, n, true))
				return false;
		} else {
			bounce->performOperation(kIOMemoryIncoherentIOFlush, 0, n);
			if (!bounceCopy(r.mc + done, 0, n, false))
				return false;
			bounce->performOperation(kIOMemoryIncoherentIOFlush, 0, n);
			memcpy(copy, bounceVa, n);
		}
		done += n;
	}
	return true;
}

void RDNA4Compute::sleepDropSave() {
	for (IOBufferMemoryDescriptor *&c : sleepCopy)
		OSSafeReleaseNULL(c);
	if (sleepRuns)
		IOFree(sleepRuns, sleepRunCount * sizeof(SleepRun));
	sleepRuns = nullptr;
	sleepRunCount = 0;
}

// powerWillSleep, rtLock held, the engines drained, SDMA still running: what both heaps hold, copied to host memory. False
// (nothing kept: the wake discards as before) without a pooled client, without the copy engine, or without the memory.
bool RDNA4Compute::sleepSaveLocked() {
	uint32_t keep = 1;
	(void)PE_parse_boot_argn("rdna4-sleepkeep", &keep, sizeof(keep));
	uint32_t live = 0;
	for (uint32_t i = 0; i < activeClientHighWater; i++)
		live += clients[i].active && !clients[i].aborted;
	for (const N48nState *n : n48n)
		live += n != nullptr;
	if (!keep || !live || !vmEnabled || vmShared != 2 || !dmaReady || !bounce) {
		RLOG("power: sleep: clients not kept (%s)", !keep ? "rdna4-sleepkeep=0" : !live ? "none open" : !dmaReady ? "no copy engine"
		     : "needs rdna4-vmshared=2");
		return false;
	}
	sleepDropSave();
	const uint64_t from = mach_absolute_time();
	GpuHeap::Heap *const heaps[2] = { &heap, &devHeap };
	uint64_t total = 0, cursor, offset, bytes;
	uint32_t runs = 0;
	for (const GpuHeap::Heap *h : heaps)
		for (cursor = 0; h->nextUsed(cursor, offset, bytes); runs++)
			total += bytes;
	if (runs)
		sleepRuns = static_cast<SleepRun *>(IOMalloc(runs * sizeof(SleepRun)));
	sleepRunCount = runs;
	const uint32_t chunks = static_cast<uint32_t>((total + kSleepChunk - 1) / kSleepChunk);
	bool have = chunks <= kSleepChunks;
	for (uint32_t c = 0; have && c < chunks; c++) {
		const uint64_t bytes = c + 1 < chunks ? kSleepChunk : total - c * kSleepChunk;
		sleepCopy[c] = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryPageable, bytes, page_size);
		have = sleepCopy[c] && sleepCopy[c]->getBytesNoCopy();
	}
	if (!runs || !sleepRuns || !have) {
		RLOG("power: sleep: clients not kept: no host memory for %llu MiB in %u range(s)", total >> 20, runs);
		sleepDropSave();
		return false;
	}
	uint64_t at = 0;
	uint32_t i = 0;
	for (const GpuHeap::Heap *h : heaps)
		for (cursor = 0; i < runs && h->nextUsed(cursor, offset, bytes); i++) {
			sleepRuns[i] = SleepRun { h == &heap ? poolMc(offset) : vramMc(offset), bytes, at };
			at += bytes;
			if (!sleepCopyRun(sleepRuns[i], false)) {
				RLOG("power: sleep: clients not kept: the copy of range %u (MC 0x%llx, %llu KiB) failed", i, sleepRuns[i].mc, bytes >> 10);
				sleepDropSave();
				return false;
			}
		}
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
	RLOG("power: sleep: %u client(s) kept: %llu MiB of VRAM in %u range(s) saved to host memory in %llu ms", live, total >> 20, runs,
	     ns / 1000000);
	return true;
}

// publishRuntime, rtLock held, the wake's bring-up done (DMA, shared queues' VMIDs): the saved memory back at its addresses, the
// shared queues up, every kept client's fences at the last value handed out (what ran at the sleep is not run again).
bool RDNA4Compute::sleepRestoreLocked() {
	sleepKept = false;
	bool ok = dmaReady && bounce && sleepCopy[0];
	const uint64_t from = mach_absolute_time();
	for (uint32_t i = 0; ok && i < sleepRunCount; i++)
		ok = sleepCopyRun(sleepRuns[i], true);
	ok = ok && vmSharedEnsure();
	uint32_t kept = 0;
	for (uint32_t i = 0; i < activeClientHighWater; i++) {
		RtClient &c = clients[i];
		if (!ok || !c.active || !c.shared)
			continue;
		c.pipe = sharedQ[c.sq].pipe;
		c.queue = sharedQ[c.sq].queue;
		c.doorbell = sharedQ[c.sq].doorbell;
		if (c.fenceCpu)
			*c.fenceCpu = c.fence;
		if (c.gfxFenceCpu)
			*reinterpret_cast<volatile uint64_t *>(c.gfxFenceCpu) = c.gfxTimeline;
		if (c.sdmaFenceCpu)
			*c.sdmaFenceCpu = c.sdmaFence;
		if (c.timelineCpu) {
			for (uint32_t s = 0; s < RDNA4_TIMELINE_SLOTS; s++)
				*(volatile uint64_t *)((volatile uint8_t *)c.timelineCpu + s * 64) = c.timelineValues[s];
		}
		kept++;
	}
	if (ok)
		n48nResume();
	flushHdp();
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
	sleepDropSave();
	if (!ok) {
		RLOG("power: wake: the kept clients' memory could not go back (%s): discarded, the clients aborted",
		     !dmaReady ? "no copy engine" : "copy or shared queues failed");
		discardRuntimeLocked();
		return false;
	}
	RLOG("power: wake: %u kept client(s) back, their memory restored in %llu ms", kept, ns / 1000000);
	return true;
}

void RDNA4Compute::waitAwake() {
	if (!rtLock)
		return;
	if ((!__atomic_load_n(&powerSleeping, __ATOMIC_ACQUIRE) &&
	     !__atomic_load_n(&resumePending, __ATOMIC_ACQUIRE)) ||
	    __atomic_load_n(&shutdownQuiesced, __ATOMIC_ACQUIRE))
		return;
	uint64_t deadline = 0;
	clock_interval_to_deadline(30, kSecondScale, &deadline);   // awake time: the clock stands still while the machine sleeps
	// Until the wake's bring-up has ended (resumePending): before, its gfx ring refuses client work (gfxClientReady).
	IOLockLock(rtLock);
	while ((__atomic_load_n(&powerSleeping, __ATOMIC_ACQUIRE) ||
	        __atomic_load_n(&resumePending, __ATOMIC_ACQUIRE)) &&
	       !__atomic_load_n(&shutdownQuiesced, __ATOMIC_ACQUIRE))
		if (IOLockSleepDeadline(rtLock, &resumePending, deadline, THREAD_ABORTSAFE) != THREAD_AWAKENED)
			break;
	IOLockUnlock(rtLock);
}

// ---------------------------------------------------------------------------
// DMA: SDMA between VRAM and a pinned bounce buffer in host memory
// ---------------------------------------------------------------------------

// One packet on SDMA0 queue 0 with a FENCE after it; waits for the fence.
/* rdna4-presentasync=1: a present's copy on SDMA1 (compute.hpp). Refused (kIOReturnBusy) when the engine is so far behind that its ring has no
 * room: a stuck SDMA1 then costs the presents their copies by SDMA, which go into the gfx ring again, not anything else. */
IOReturn RDNA4Compute::rtPresentCopy(const void *owner, uint32_t after, uint64_t srcMc, uint64_t dstMc, uint64_t bytes, uint32_t &seq) {
	static constexpr uint64_t kChunk = 4ull << 20;   // sdma_v7_0's copy_max_bytes
	Locked g(rtLock);
	const IOReturn state = ownerStateLocked(owner);
	if (state != kIOReturnSuccess)
		return state;
	RtClient *c = vmEnabled ? vmClientFor(owner) : nullptr;
	if (!sdma1Up || !c || !c->gfxFenceMc)
		return kIOReturnNotReady;
	if (!srcMc || !dstMc || !bytes || (bytes & 3) || bytes > 256ull << 20)
		return kIOReturnBadArgument;

	const uint64_t need = 4 * (Sdma::kPollDwords + Sdma::kCopyDwords * ((bytes + kChunk - 1) / kChunk) + Sdma::kFenceDwords);
	const uint64_t done = *poolDw(kSdma1RptrOffset) | static_cast<uint64_t>(*poolDw(kSdma1RptrOffset + 4)) << 32;
	if (sdma1Ring.wptr() - done + need > sdma1Ring.sizeBytes() / 2)
		return kIOReturnBusy;

	(void)gcEnsureAwake(0xfffffff4u);   // GFXOFF: awake before the copy is queued
	uint32_t pkt[8];
	bool ok = sdma1Ring.emit(pkt, Sdma::pollMemAtLeast(pkt, c->gfxFenceMc, after));   // the frame's draws done and written back
	for (uint64_t at = 0; ok && at < bytes; at += kChunk)
		ok = sdma1Ring.emit(pkt, Sdma::copyLinear(pkt, srcMc + at, dstMc + at, static_cast<uint32_t>(bytes - at < kChunk ? bytes - at : kChunk)));
	const uint32_t value = nextFence(sdma1Seq);
	ok = ok && sdma1Ring.emit(pkt, Sdma::fence(pkt, poolMc(kSdma1FenceOffset), value));
	if (!ok)
		return kIOReturnNoResources;
	sdma1Seq = value;
	sdma1Kick(sdma1Ring.wptr());
	seq = value;
	return kIOReturnSuccess;
}

bool RDNA4Compute::rtPresentCopyDone(uint32_t seq) const {
	return sdma1Up && fenceReached(*poolDw(kSdma1FenceOffset), seq);
}

bool RDNA4Compute::sdmaCommitAndWait(uint32_t timeoutMs) {
	uint32_t fence[Sdma::kFenceDwords];
	uint32_t trap[Sdma::kTrapDwords];
	const uint32_t value = ++sdmaFence;
	Sdma::fence(fence, poolMc(kSdmaFenceOffset), value);
	Sdma::trap(trap);
	if (!sdmaRing.emit(fence, Sdma::kFenceDwords) ||
	    !sdmaRing.emit(trap, Sdma::kTrapDwords))
		return false;
	sdmaKick(sdmaRing.wptr());
	if (ihActive) {
		uint64_t ns = 0;
		const bool done = ihWaitFence(poolDw(kSdmaFenceOffset), value, timeoutMs, false, "dma", ns);
		if (!done)
			RLOG("dma: SDMA queue remains wedged; this gfx12 path has no source-backed no-MES queue reset");
		return done;
	}
	uint64_t t0 = mach_absolute_time(), span = 0;
	nanoseconds_to_absolutetime(static_cast<uint64_t>(timeoutMs) * 1000000, &span);
	for (uint32_t polls = 0;; polls++) {
		if (*poolDw(kSdmaFenceOffset) == value)
			return true;
		if (mach_absolute_time() - t0 > span)
			break;
		if (polls < 200)
			IODelay(10);
		else
			IOSleep(1);
	}
	RLOG("dma: SDMA fence %u never came (0x%08x)", value, *poolDw(kSdmaFenceOffset));
	// The current gfx12 amdgpu source exposes SDMA reset through MES. There is
	// no source-backed no-MES queue reset sequence for this bring-up path, so a
	// timed-out SDMA queue remains wedged rather than risking the display.
	RLOG("dma: SDMA queue remains wedged; no source-backed no-MES queue reset");
	logGcFault("dma");
	return false;
}

bool RDNA4Compute::sdmaRun(const uint32_t *pkt, uint32_t dwords, uint32_t timeoutMs) {
	(void)gcEnsureAwake(0xfffffff3u);   // GFXOFF: awake before the copy is queued
	if (!sdmaRing.emit(pkt, dwords))
		return false;
	return sdmaCommitAndWait(timeoutMs);
}

// One COPY_LINEAR between VRAM and the bounce buffer, through the AGP
// aperture (bus address b is MC agpStart + b).
bool RDNA4Compute::bounceCopy(uint64_t vram, uint32_t hostOffset, uint32_t bytes, bool toGpu) {
	if (!bytes || hostOffset > kBounceBytes || bytes > kBounceBytes - hostOffset)
		return false;
	const uint64_t host = agpStart + bounceBus + hostOffset;
	uint32_t pkt[Sdma::kCopyDwords];
	Sdma::copyLinear(pkt, toGpu ? host : vram, toGpu ? vram : host, bytes);
	return sdmaRun(pkt, Sdma::kCopyDwords, 2000);
}

// Extend the AGP aperture (and the system aperture over it, as dmaInit sets them) to reach bus address busEnd - 1, in whole GiB. amdgpu sizes it
// to the largest free hole of the MC space; here it grows on demand from the bounce buffer's end. False without DMA, or with an IOMMU in between
// (the bounce buffer's bus address then differs from its physical one, and a bus address names no fixed memory). Caller holds rtLock.
bool RDNA4Compute::agpReach(uint64_t busEnd) {
	if (!dmaReady || !busEnd || bounceBus != bounce->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone))
		return false;
	if (agpStart + busEnd - 1 <= agpEnd)
		return true;
	const uint64_t end = agpStart + ((busEnd + (1ull << 30) - 1) & ~((1ull << 30) - 1)) - 1;
	if (end >= (1ull << 48))
		return false;
	wr(IpDiscovery::HwGc, GcAgpTop, static_cast<uint32_t>(end >> 24));
	wr(IpDiscovery::HwGc, GcSysApertureHigh, static_cast<uint32_t>(end >> 18));
	gcHubFlush();
	RLOG("dma: AGP aperture extended to MC 0x%llx (bus addresses below 0x%llx)", end, end - agpStart + 1);
	agpEnd = end;
	return true;
}

// A buffer's VRAM before it goes to its owner: the last one's data must not reach the next. CONST_FILL in pieces of 64 MiB, well
// within the packet's byte count.
bool RDNA4Compute::vramZero(uint64_t mc, uint64_t bytes) {
	constexpr uint64_t kPiece = 64ull << 20;

	if (!dmaReady || (bytes & 3))
		return false;

	for (uint64_t at = 0; at < bytes; at += kPiece) {
		const uint32_t n = static_cast<uint32_t>(bytes - at < kPiece ? bytes - at : kPiece);
		uint32_t pkt[Sdma::kFillDwords];

		Sdma::constFill(pkt, mc + at, 0, n);
		if (!sdmaRun(pkt, Sdma::kFillDwords, 2000))
			return false;
	}

	return true;
}

// M2: one CONST_FILL / COPY_LINEAR on system memory by bus address (pvgpu.cpp runs the fake paravirtual GPU's blits with these).
bool RDNA4Compute::sysFill(uint64_t bus, uint32_t pattern, uint32_t bytes) {
	Locked g(rtLock);
	if (!bytes || !agpReach(bus + bytes))
		return false;
	uint32_t pkt[Sdma::kFillDwords];
	Sdma::constFill(pkt, agpStart + bus, pattern, bytes);
	return sdmaRun(pkt, Sdma::kFillDwords, 2000);
}

bool RDNA4Compute::sysCopy(uint64_t srcBus, uint64_t dstBus, uint32_t bytes) {
	Locked g(rtLock);
	if (!bytes || !agpReach((srcBus > dstBus ? srcBus : dstBus) + bytes))
		return false;
	uint32_t pkt[Sdma::kCopyDwords];
	Sdma::copyLinear(pkt, agpStart + srcBus, agpStart + dstBus, bytes);
	return sdmaRun(pkt, Sdma::kCopyDwords, 2000);
}

bool RDNA4Compute::dmaInit() {
	if (!poolCpu || !sdmaRing.sizeBytes() || !sv.fbMcTop) {
		RLOG("dma: not set up: %s", !sdmaRing.sizeBytes() ? "no SDMA queue" : "no compute pool");
		return false;
	}
	// 1-2 only when the buffer is not kept from before a sleep: a contiguous 16 MiB may not be had again at the wake
	// (with gigabytes of saved clients in host memory), and without it the kept clients cannot go back.
	if (!bounceBus) {
		// 1. Pinned (buffer memory is wired), physically contiguous, 40-bit.
		bounce = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
			kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, kBounceBytes,
			0x000000fffffff000ull);
		if (!bounce) {
			dmaTeardown("no contiguous 16 MiB bounce buffer");
			return false;
		}
		bounceVa = static_cast<uint8_t *>(bounce->getBytesNoCopy());

		// 2. The address the device uses for it: an IOMapper's, if the system
		//    has one, else the physical one. One segment, or no DMA.
		bounceDma = IODMACommand::withSpecification(kIODMACommandOutputHost64, 40, 0,
		                                            IODMACommand::kMapped, 0, 1);
		UInt64 off = 0;
		IODMACommand::Segment64 seg {};
		UInt32 nseg = 1;
		if (!bounceVa || !bounceDma || bounceDma->setMemoryDescriptor(bounce) != kIOReturnSuccess ||
		    bounceDma->gen64IOVMSegments(&off, &seg, &nseg) != kIOReturnSuccess || nseg != 1 ||
		    seg.fLength < kBounceBytes) {
			dmaTeardown("the bounce buffer has no single DMA segment");
			return false;
		}
		bounceBus = seg.fIOVMAddr;
	}

	// 3. amdgpu's AGP layout (amdgpu_gmc_agp_location, amdgpu_gmc_agp_addr,
	//    gfxhub_v12_0_init_system_aperture_regs): AGP_BASE 0, the aperture
	//    16 GiB-aligned right after the FB, bus address b at agpStart + b,
	//    and the system aperture extended over it. It reaches bus addresses
	//    up to the bounce buffer's end, not all of memory.
	agpStart = (sv.fbMcTop + (16ull << 30)) & ~((16ull << 30) - 1);
	agpEnd = agpStart + bounceBus + kBounceBytes - 1;
	wr(IpDiscovery::HwGc, GcAgpBase, 0);
	wr(IpDiscovery::HwGc, GcAgpBot, static_cast<uint32_t>(agpStart >> 24));
	wr(IpDiscovery::HwGc, GcAgpTop, static_cast<uint32_t>(agpEnd >> 24));
	wr(IpDiscovery::HwGc, GcSysApertureHigh, static_cast<uint32_t>(agpEnd >> 18));
	gcHubFlush();

	// 4. The GPU may master the bus from here on (the display never needs to).
	busMasterWas = env.pci->setBusMasterEnable(true);
	busMasterSet = true;

	// 5. Self-test, reads first: until the GPU has fetched a known pattern
	//    from the bounce buffer, a wrong mapping costs a mismatch, never a
	//    write into memory that is not ours.
	constexpr uint32_t n = 64 << 10;
	auto pat1 = [](uint32_t i) { return 0xB0A7C0DEu ^ (i * 2654435761u); };
	auto pat2 = [](uint32_t i) { return 0x5EEDF00Du + i * 7; };
	uint32_t *host = reinterpret_cast<uint32_t *>(bounceVa);
	for (uint32_t i = 0; i < 3 * n / 4; i++)
		host[i] = i < n / 4 ? pat1(i) : 0;
	bounce->performOperation(kIOMemoryIncoherentIOFlush, 0, 3 * n);
	for (uint32_t i = 0; i < 2 * n / 4; i++)
		*poolDw(kDmaTestOffset + 4 * i) = i < n / 4 ? 0 : pat2(i - n / 4);
	flushHdp();
	bool ok = bounceCopy(poolMc(kDmaTestOffset), 0, n, true);
	uint32_t bad = 0;
	for (uint32_t i = 0; ok && i < n / 4; i++)
		bad += *poolDw(kDmaTestOffset + 4 * i) != pat1(i);
	if (!ok || bad) {
		dmaTeardown(!ok ? "the host->VRAM test copy never finished"
		                : "the host->VRAM test copy delivered wrong data (read only; nothing written)");
		return false;
	}
	// 6. Then writes: VRAM into the buffer's second 64 KiB; the third must
	//    stay untouched.
	ok = bounceCopy(poolMc(kDmaTestOffset + n), n, n, false);
	bounce->performOperation(kIOMemoryIncoherentIOFlush, n, 2 * n);
	for (uint32_t i = 0; ok && i < n / 4; i++)
		bad += host[n / 4 + i] != pat2(i) || host[n / 2 + i] != 0;
	if (!ok || bad) {
		dmaTeardown(!ok ? "the VRAM->host test copy never finished"
		                : "the VRAM->host test copy delivered wrong data");
		return false;
	}

	// 6b. A uniform block, each way. Cobalt64 (the former Navi48-MacOS) reports for this chip that the engine compresses what it
	//     writes by physical address, as these copies do, and decompresses what it reads so: a block of one value is then stored
	//     as a code, which anything that does not go through the engine (the CPU through the BAR, a shader through a page table)
	//     reads instead of the bytes. Its SDMA0_DCC_CNTL read 0x0000aabe at boot and it clears the eight *_COMP_EN bits. The tests
	//     above would not see that: their patterns are not uniform. So one block of zeros and one of 0xa5a5a5a5 go through the
	//     engine and are read without it, and the other way round. Nothing is changed and nothing depends on the result yet:
	//     this is to find out whether this kext has the problem.
	constexpr uint32_t kFill = 0xA5A5A5A5u;
	auto uniform = [](uint32_t i) { return i < n / 8 ? 0u : kFill; };
	for (uint32_t i = 0; i < n / 4; i++) {
		host[i] = uniform(i);
		*poolDw(kDmaTestOffset + 4 * i) = pat2(i);          // so that a copy that did nothing is not taken for a right one
		*poolDw(kDmaTestOffset + n + 4 * i) = uniform(i);
		host[n / 4 + i] = pat1(i);
	}
	bounce->performOperation(kIOMemoryIncoherentIOFlush, 0, 2 * n);
	flushHdp();
	const bool wrote = bounceCopy(poolMc(kDmaTestOffset), 0, n, true);
	const bool read = bounceCopy(poolMc(kDmaTestOffset + n), n, n, false);
	bounce->performOperation(kIOMemoryIncoherentIOFlush, n, n);
	uint32_t wrongWritten = 0, firstWritten = 0, wrongRead = 0, firstRead = 0;
	for (uint32_t i = 0; i < n / 4; i++) {
		const uint32_t w = *poolDw(kDmaTestOffset + 4 * i), r = host[n / 4 + i];
		if (w != uniform(i) && !wrongWritten++)
			firstWritten = w;
		if (r != uniform(i) && !wrongRead++)
			firstRead = r;
	}
	// The third way, which is the one Cobalt64 names: from VRAM to VRAM, both ends reached by physical address. On the card
	// (2026-10-12) the two ways above brought the bytes written, with both registers at 0x0000aabe; one end of those copies is
	// host memory.
	for (uint32_t i = 0; i < n / 4; i++)
		*poolDw(kDmaTestOffset + 4 * i) = pat2(i);
	flushHdp();
	uint32_t move[Sdma::kCopyDwords];
	Sdma::copyLinear(move, poolMc(kDmaTestOffset + n), poolMc(kDmaTestOffset), n);
	const bool moved = sdmaRun(move, Sdma::kCopyDwords, 2000);
	uint32_t wrongMoved = 0, firstMoved = 0;
	for (uint32_t i = 0; i < n / 4; i++) {
		const uint32_t m = *poolDw(kDmaTestOffset + 4 * i);
		if (m != uniform(i) && !wrongMoved++)
			firstMoved = m;
	}
	auto verdict = [](bool finished, uint32_t wrong) {
		return !finished ? "the copy never finished" : wrong ? "NOT the bytes written" : "the bytes written";
	};
	RLOG("dma: SDMA0_DCC_CNTL 0x%08x, SDMA1_DCC_CNTL 0x%08x (compression of data reached by physical address: bits 0x%08x). "
	     "Uniform blocks of 64 KiB, read without the engine unless said: host to VRAM: %s (%u of %u dwords differ, the first "
	     "0x%08x); VRAM to host, read by the engine: %s (%u, 0x%08x); VRAM to VRAM: %s (%u, 0x%08x)",
	     rdGc(sdma(0, SdmaDccCntl)), rdGc(sdma(1, SdmaDccCntl)), kSdmaDccCompEn, verdict(wrote, wrongWritten), wrongWritten, n / 4,
	     firstWritten, verdict(read, wrongRead), wrongRead, firstRead, verdict(moved, wrongMoved), wrongMoved, firstMoved);

	// 7. Speed, for the log: the whole buffer each way, into the pool's
	//    heap area (not handed out yet).
	uint64_t t0 = mach_absolute_time(), ns1 = 0, ns2 = 0;
	ok = bounceCopy(poolMc(kHeapOffset), 0, kBounceBytes, true);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns1);
	t0 = mach_absolute_time();
	ok = ok && bounceCopy(poolMc(kHeapOffset), 0, kBounceBytes, false);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns2);
	if (!ok) {
		dmaTeardown("a 16 MiB test copy never finished");
		return false;
	}
	dmaReady = true;
	RLOG("dma: on — bounce buffer 16 MiB at bus 0x%llx, AGP aperture MC 0x%llx..0x%llx; self-test "
	     "ok; SDMA host->VRAM %llu MB/s, VRAM->host %llu MB/s", bounceBus, agpStart, agpEnd,
	     ns1 ? kBounceBytes * 1000ull / ns1 : 0, ns2 ? kBounceBytes * 1000ull / ns2 : 0);
	return true;
}

void RDNA4Compute::dmaTeardown(const char *why, bool keepBounce) {
	RLOG("dma: off — %s; transfers stay on the CPU through the BAR%s", why, keepBounce ? " (bounce buffer kept)" : "");
	dmaReady = false;
	wr(IpDiscovery::HwGc, GcAgpBase, 0);
	wr(IpDiscovery::HwGc, GcAgpBot, 0xffffff);                 // aperture closed
	wr(IpDiscovery::HwGc, GcAgpTop, 0);
	wr(IpDiscovery::HwGc, GcSysApertureHigh, static_cast<uint32_t>(sv.fbMcTop >> 18));
	if (busMasterSet) {
		env.pci->setBusMasterEnable(busMasterWas);
		busMasterSet = false;
	}
	if (keepBounce)
		return;
	if (bounceDma) {
		bounceDma->clearMemoryDescriptor();
		bounceDma->release();
		bounceDma = nullptr;
	}
	OSSafeReleaseNULL(bounce);
	bounceVa = nullptr;
	bounceBus = 0;
}

// VRAM past the BAR and the compute pool: from the pool's end up to 256 MiB
// below the DMUB mailbox the display firmware keeps near the top, in whole
// 256 MiB (the mailbox need not be the lowest of the DMUB's windows; the
// firmware's reservations, TMR and discovery, sit above it). Without the
// DMUB's address, or if that gives less, half of the card's VRAM (at most
// 8 GiB), as it was for every card before.
void RDNA4Compute::devHeapInit() {
	constexpr uint64_t kDmubGap = 256ull << 20;
	const uint64_t base = pool.offset + pool.size;
	uint64_t top = static_cast<uint64_t>(sv.vramMiB) << 19;
	if (top > (8ull << 30))
		top = 8ull << 30;
	if (dmubVram > kDmubGap && dmubVram < vramBytes()) {
		const uint64_t below = (dmubVram - kDmubGap) & ~(kDmubGap - 1);
		if (below > top)
			top = below;
	}
	if (dmubVram && dmubVram < top)
		top = dmubVram;
	top &= ~static_cast<uint64_t>(kDevHeapGranule - 1);
	if (top <= base + (64ull << 20)) {
		RLOG("dma: no VRAM past the BAR for buffers (top 0x%llx); buffers stay in the pool", top);
		return;
	}
	const uint64_t granules = (top - base) / kDevHeapGranule;
	devHeapMap = static_cast<uint8_t *>(IOMalloc(granules));
	if (!devHeapMap) {
		RLOG("dma: no memory for the device heap's map; buffers stay in the pool");
		return;
	}
	devHeapMapBytes = static_cast<uint32_t>(granules);
	devHeap.init(base, top - base, kDevHeapGranule, devHeapMap, devHeapMapBytes);
	RLOG("dma: buffers from VRAM+0x%llx..+0x%llx (%llu MiB, past the BAR)", base, top,
	     (top - base) >> 20);
}

// Write/Read through the bounce buffer, 16 MiB at a time. The buffer is
// cacheable host memory and AGP accesses do not snoop, so the CPU caches are
// flushed around each copy: before the GPU reads it, and before and after
// the GPU writes it (no dirty line may land on the data later, and none
// fetched meanwhile may be read).
IOReturn RDNA4Compute::dmaCopy(task_t task, mach_vm_address_t user, uint64_t mc, uint64_t length,
                               bool toGpu) {
	for (uint64_t done = 0; done < length;) {
		const uint32_t n = static_cast<uint32_t>(length - done < kBounceBytes ? length - done
		                                                                        : kBounceBytes);
		IOReturn r;
		if (toGpu) {
			if ((r = userCopy(task, user + done, bounceVa, n, true)) != kIOReturnSuccess)
				return r;
			bounce->performOperation(kIOMemoryIncoherentIOFlush, 0, n);
			if (!bounceCopy(mc + done, 0, n, true))
				return kIOReturnIOError;
		} else {
			bounce->performOperation(kIOMemoryIncoherentIOFlush, 0, n);
			if (!bounceCopy(mc + done, 0, n, false))
				return kIOReturnIOError;
			bounce->performOperation(kIOMemoryIncoherentIOFlush, 0, n);
			if ((r = userCopy(task, user + done, bounceVa, n, false)) != kIOReturnSuccess)
				return r;
		}
		done += n;
	}
	return kIOReturnSuccess;
}

/* E1: the D1 registers of both hubs, read-only and compact.  GC 0x15a0-0x15b3
 * (GCMC_VM_NB_*, FB_OFFSET, default page, CACHEABLE_DRAM, LOCAL_SYSMEM, APT_CNTL,
 * LOCAL_FB) and 0x1614-0x161b (FB location, AGP, system aperture, L1 TLB) against
 * MM 0x04c0-0x04d3 and 0x0554-0x055b (gc_12_0_0_offset.h, mmhub_4_1_0_offset.h);
 * the two blocks are 0x10e0 apart. */
void RDNA4Compute::vmDumpHubWindows(const char *tag) {
	if (!poolCpu)
		return;
	static const struct { uint32_t gc, mm, n; } blocks[] = { { 0x15a0, 0x04c0, 20 }, { 0x1614, 0x0554, 8 } };
	for (uint32_t b = 0; b < 2; b++) {
		uint32_t g[20], m[20], differ = 0;
		for (uint32_t i = 0; i < blocks[b].n; i++) {
			/* GCMC_VM_SHARED_VIRT_RESET_REQ (GC 0x15ab, MM 0x04cb) is reset-named:
			 * never read it. */
			if (b == 0 && i == 11) {
				g[i] = m[i] = 0;
				continue;
			}
			g[i] = rdGc(GfxReg::Reg { 0, blocks[b].gc + i });
			m[i] = rd(IpDiscovery::HwMmhub, GfxReg::Reg { 0, blocks[b].mm + i });
			if (g[i] != m[i])
				differ |= 1u << i;
		}
		for (uint32_t half = 0; half < blocks[b].n; half += 10) {
			const uint32_t n = blocks[b].n - half < 10 ? blocks[b].n - half : 10;
			char gl[128], ml[128];
			uint32_t gp = 0, mp = 0;
			for (uint32_t i = 0; i < n; i++) {
				gp += snprintf(gl + gp, sizeof(gl) - gp, " %08x", g[half + i]);
				mp += snprintf(ml + mp, sizeof(ml) - mp, " %08x", m[half + i]);
			}
			RLOG("vm: E1%s: GC[%04x+%u]%s", tag, blocks[b].gc + half, half, gl);
			RLOG("vm: E1%s: MM[%04x+%u]%s", tag, blocks[b].mm + half, half, ml);
		}
		RLOG("vm: E1%s: block %04x differs at index mask 0x%05x (bit i = dword base+i)", tag,
		     blocks[b].gc, differ);
	}
}
