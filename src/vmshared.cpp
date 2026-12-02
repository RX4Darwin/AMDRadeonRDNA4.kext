//
//  vmshared.cpp
//  AMDRadeonRDNA4
//
//  W13 S7-lite (docs/w13-vmid.md, sections 4-5): with the boot-arg rdna4-vmshared=1 a client owns no MEC queue. Two kernel-owned queues, one
//  per MEC pipe, run every client job. They are configured as amdgpu's kernel compute rings are (gfx_v12_0_compute_mqd_init): CP_HQD_VMID 0,
//  CP_MQD_CONTROL.VMID 0, PRIV_STATE | KMD_QUEUE, every address an MC address in the compute pool. A job is
//  INDIRECT_BUFFER(vmid = the client's VMID, VA of the IB in the client's VM) followed by a ring-level RELEASE_MEM to the client's fence word,
//  the VMID coming from the IB packet (gfx_v12_0_ring_emit_ib_compute). Assumption U1 of the design: proven on this card for amdgpu's own compute
//  ring by tools/linux/linux-replay/replay-compute.cpp (2026-10-01); the kext's own queues like this are what this mode tests.
//
//  Why: on the real card every client HQD with a non-zero VMID is never serviced (docs/w13-vmid.md s.1.1, docs/vm-client-rootcause.md), and
//  amdgpu has no gfx12 precedent for MMIO-loaded HQDs with a non-zero VMID (KFD needs MES). VMID-0 kernel queues + the IB's VMID is the model
//  amdgpu uses without MES.
//
//  Clients keep a static VMID 8-15 taken at open (the VmidPool of vmid.hpp can replace that later). A client is pinned to one shared queue so its
//  fences stay in order. Default off; the per-client-HQD path is untouched when off.
//
#include "compute.hpp"
#include "klog.hpp"

#include <IOKit/IOLib.h>

#define SLOG(fmt, ...) rdna4Log("AMDRadeonRDNA4: vmshared: " fmt "\n", ## __VA_ARGS__)

using namespace GfxReg;

static bool fenceAtLeast(uint32_t current, uint32_t wanted) {
	return static_cast<int32_t>(current - wanted) >= 0;
}

// The pool asks whether a fence domain (a shared queue) has reached a sequence number.
bool RDNA4Compute::poolFenceReached(void *context, uint32_t domain, uint32_t seq) {
	RDNA4Compute *self = static_cast<RDNA4Compute *>(context);
	if (domain == kGfxDomain)
		return !self->poolCpu || fenceAtLeast(*self->poolDw(kGfxFenceOffset), seq);   // the gfx ring's own fence dword (in order)
	if (domain == kGfxQ1Domain)
		return !self->poolCpu || fenceAtLeast(*self->poolDw(kGfxQ1PoolFenceOffset), seq);   // gfx queue 1's (debug.rdna4_gfxq1)
	return self->sharedFenceReached(domain, seq);
}

// The two shared queues' homes: one per MEC pipe, queue 2 (queue 0 of pipe 0 is the boot queue, (0,1) is the boot self-test's slot). They use the
// pool areas past the client slots (kVmQueueBase + 8 and 9 strides), so no client slot is touched.
bool RDNA4Compute::sharedStart(uint32_t k) {
	SharedQueue &s = sharedQ[k];
	s.pipe = k;
	s.queue = 2;
	/* Its own doorbell dwords: client slots use (0x0d + slot) * 2 (26-40) and the S1 probe queues (0x0d + 8 + area) * 2 (42 and up). Sharing 42 and 44
	 * with the probe queues at (0,1)/(1,1) made the emulator send the shared queues' doorbells to a dequeued probe HQD (hub-task-347); on the card it
	 * would make the routing depend on a dead queue's register state. */
	s.doorbell = (0x0d + 24 + k) * 2;
	s.area = kVmQueueBase + (8 + k) * kVmQueueStride;
	s.wedged = false;
	if (s.area + 0x7000 > pool.size)
		return false;
	rdna4Step(k ? "sharedStart 1: zeroing its pool area" : "sharedStart 0: zeroing its pool area");
	for (uint32_t off = 0; off < 0x7000; off += 4)
		*poolDw(s.area + off) = 0;
	flushHdp();
	rdna4Step(k ? "sharedStart 1: HQD init" : "sharedStart 0: HQD init");
	s.fenceCpu = poolDw(s.area + kVmFence);      // the queue's own fence word (vmshared=2), zero with the area
	s.fenceMc = poolMc(s.area + kVmFence);
	s.seq = 0;
	s.jobHead = s.jobCount = s.ringUsed = 0;
	if (!s.pm.init(poolDw(s.area + kVmPq), poolMc(s.area + kVmPq), kPqSize))
		return false;
	s.up = hqdInitFor(false, s.pipe, s.queue, 0, poolMc(s.area + kVmMqd), poolMc(s.area + kVmEop) >> 8,
	                  poolMc(s.area + kVmPq) >> 8, poolMc(s.area + kVmRptr), poolMc(s.area + kVmWptr), s.doorbell);
	queueUsed[s.pipe][s.queue] = s.up;
	SLOG("shared queue %u: MEC1 pipe %u queue %u, VMID 0, doorbell dword %u: %s", k, s.pipe, s.queue, s.doorbell,
	     s.up ? "active" : "FAILED to activate");
	return s.up;
}

// Called under rtLock when the first shared client opens (and again after a resume): SH_MEM_CONFIG/BASES for every VMID, once, like
// gfx_v12_0_constants_init, then both queues.
bool RDNA4Compute::vmSharedEnsure() {
	if (sharedInit)
		return true;
	rdna4Step("vmSharedEnsure: GC awake (gcEnsureAwake)");
	if (!poolCpu || !gcEnsureAwake(0xfffffff0u))
		return false;
	rdna4Step("vmSharedEnsure: SH_MEM_CONFIG/BASES for VMIDs 1-15");
	for (uint32_t v = 1; v <= 15; v++) {
		grbmSelect(0, 0, 0, v);
		wr(IpDiscovery::HwGc, ShMemConfig, kShMemConfigDefault);
		wr(IpDiscovery::HwGc, ShMemBases, kShMemBasesDefault);
	}
	grbmSelect(0, 0, 0, 0);
	bool ok = true;
	for (uint32_t k = 0; k < kSharedQueues; k++)
		ok = sharedStart(k) && ok;
	if (!ok) {
		sharedStopAll("start failed");
		return false;
	}
	sharedInit = true;
	if (vmShared == 2) {
		vmPool.init(poolFenceReached, this, 0);
		SLOG("rdna4-vmshared=2: client jobs run on %u shared VMID-0 queues, VMIDs 1-15 are bound per job from the pool", kSharedQueues);
	} else {
		SLOG("rdna4-vmshared=1: client jobs run on %u shared VMID-0 queues (IB VMID = the client's, static VMIDs 8-15)", kSharedQueues);
	}
	return true;
}

void RDNA4Compute::sharedStopAll(const char *why) {
	for (uint32_t k = 0; k < kSharedQueues; k++) {
		SharedQueue &s = sharedQ[k];
		if (!s.up)
			continue;
		grbmSelect(1, s.pipe, s.queue, 0);
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 1);
		bool idle = false;
		for (uint32_t us = 0; us < 100000 && !idle; us += 10) {
			idle = !(rdGc(CpHqdActive) & 1);
			if (!idle)
				IODelay(10);
		}
		wr(IpDiscovery::HwGc, CpHqdDequeueReq, 0);
		if (!idle)
			SLOG("shared queue %u (%s): dequeue timeout (ACTIVE 0x%08x)", k, why, rdGc(CpHqdActive));
		grbmSelect(0, 0, 0, 0);
		s.up = false;
		queueUsed[s.pipe][s.queue] = false;
	}
	sharedInit = false;
}

// A shared queue after a job that did not finish, as amdgpu resets a compute queue over MMIO on this chip (mes_v12_0_reset_queue_mmio, its
// AMDGPU_RING_TYPE_COMPUTE branch, which needs no firmware scheduler): inside RLC safe mode, the queue selected, CP_HQD_DEQUEUE_REQUEST = 2
// and SPI_COMPUTE_QUEUE_RESET = 1, then wait for the queue to go inactive. Then the same HQD registers again (VMID 0, the same ring) and a
// fenced WRITE_DATA proof. Until 2026-10-07 this killed the guilty VMID's waves with SQ_CMD instead of the SPI reset; on the card the queue
// then dequeued and came up again, and its first packet never ran (docs/vm-client-rootcause.md sections 12 to 16). Other clients' jobs queued
// behind the dead one are lost with the ring; their waits time out and recover in turn.
bool RDNA4Compute::recoverSharedQueue(uint32_t k, uint32_t guiltyVmid, const char *tag) {
	SharedQueue &s = sharedQ[k];
	// On unless rdna4-hang=0 says otherwise: this recovery is verified on the card. The other queues' (recoverComputeQueue) stays opt-in.
	uint32_t hang = 1;
	PE_parse_boot_argn("rdna4-hang", &hang, sizeof(hang));
	if (!hang) {
		SLOG("%s: shared queue %u recovery disabled (rdna4-hang=0): the queue stays wedged", tag, k);
		s.wedged = true;
		return false;
	}
	sharedWedgeSnapshot(k, tag);
	SLOG("%s: recovering shared queue %u (guilty VMID %u) without a GPU reset", tag, k, guiltyVmid);
	logComputeQueueState(tag, s.pipe, s.queue, 0);
	// One packet through the queue as it stands: true if it ran. As a fence (RELEASE_MEM) it is written when the pipeline reports it,
	// behind every fence emitted before it; as WRITE_DATA, when the command processor reads it.
	auto proves = [&](bool asFence) {
		volatile uint32_t *word = poolDw(s.area + kVmKernarg);
		*word = 0;
		flushHdp();
		uint32_t pkt[8];
		if (!s.pm.emit(pkt, asFence ? Pm4::releaseMem(pkt, poolMc(s.area + kVmKernarg), 0x600DF00D)
		                            : Pm4::writeData(pkt, poolMc(s.area + kVmKernarg), 0x600DF00D)))
			return false;
		pm4Kick(s.pm, s.doorbell, s.pm.wptr());
		for (uint32_t ms = 0; ms < 200 && *word != 0x600DF00D; ms++)
			IOSleep(1);
		return *word == 0x600DF00D;
	};
	/* Only the hung waves are reset; the queue is left as it is. When recovery starts the queue itself is in order (read pointer at the
	 * write pointer, doorbell enabled); what hangs is the faulted shader's waves. VERIFIED on the card 2026-10-07 (eighth and ninth run): a packet
	 * runs within 1.1 ms on both queues and every later job runs. amdgpu's own reset (mes_v12_0_reset_queue_mmio: this write with a
	 * dequeue request, then the queue made again) was tried in the sixth and seventh run and is not here: without an MES to map the
	 * queue afterwards the remade queue never ran (docs/vm-client-rootcause.md sections 17 to 19).
	 * ponytail: a hang that is not the waves' (a command buffer the CP cannot fetch) is not recovered, the queue stays out of service
	 * and new clients go to the other one; that needs the MES or a GPU reset. */
	/* One reset is not always enough. 2026-10-07, with a Vulkan program presenting beside the self-test: after the reset the proof packet
	 * ran, but no fence came through any more (GRBM_STATUS still SPI busy), and the next job's wait ran out; the reset that wait's
	 * recovery then did was enough. Why the first was not is not known (waves launched after it, perhaps). A fence (RELEASE_MEM) is
	 * written when the pipeline reports it, so a fence of our own coming through is what says the waves are gone, and the reset is
	 * repeated until one does. VERIFIED on the card the same day: "waves reset 2 time(s) ...: it runs, its fences are through", and
	 * every test after it passed. */
	bool safe = true, proof = false, fences = false;
	uint32_t resets = 0;
	while (resets < 4 && !fences) {
		safe = rlcSafeMode(true) && safe;
		grbmSelect(1, s.pipe, s.queue, 0);
		wr(IpDiscovery::HwGc, SpiComputeQueueReset, 1);
		grbmSelect(0, 0, 0, 0);
		rlcSafeMode(false);
		resets++;
		proof = proves(false);
		if (!proof)
			break;
		fences = proves(true);
	}
	/* The hung waves fault again as soon as the hub's entry is cleared (the state dump above clears it), until they are reset. What they
	 * left there would end this address space's next job at its first look (2026-10-07: three SubmitIb tests "faulted" after 8 us). */
	if (((rdGc(GcL2FaultStatusLo) >> 20) & 0xf) == guiltyVmid)
		gcFaultClear();
	SLOG("%s: shared queue %u: waves reset %u time(s), the queue left as it was (RLC safe mode %s): %s%s", tag, k, resets,
	     safe ? "acknowledged" : "NOT acknowledged", proof ? "it runs" : "it does not run",
	     !proof ? "" : fences ? ", its fences are through" : ", but no fence comes through");
	if (!fences)
		logComputeQueueState(tag, s.pipe, s.queue, 0);
	s.wedged = !fences;
	/* The proof and the fence ran behind everything that was in the ring, so the jobs that were in it are over. Their queue-fence numbers count as
	 * reached so the VMIDs they held are idle again (a job that did not run to completion never signals its client's own fence, and
	 * that wait times out), and the ring is empty. */
	*s.fenceCpu = s.seq;
	s.jobHead = s.jobCount = s.ringUsed = 0;
	flushHdp();
	SLOG("%s: shared queue %u %s", tag, k, fences ? "recovered (a packet and a fence went through)" : "NOT recovered: wedged");
	return fences;
}

/* ---- rdna4-vmshared=2: VMIDs from the pool ---------------------------------------------------------------------- */

bool RDNA4Compute::sharedFenceReached(uint32_t domain, uint32_t seq) {
	if (domain >= kSharedQueues || !sharedQ[domain].fenceCpu)
		return true;
	return fenceAtLeast(*sharedQ[domain].fenceCpu, seq);
}

// Room in the 4 KiB ring of shared queue k for a job of about `dwords`: retire the jobs whose queue fence was reached, then wait (bounded) for
// more if the ring is too full. The ring carries the jobs of every client on the queue, so the producer must not run past the consumer.
bool RDNA4Compute::sharedReserve(uint32_t k, uint32_t dwords) {
	SharedQueue &s = sharedQ[k];
	const uint32_t capacity = s.pm.sizeDwords() - 16;
	for (uint32_t ms = 0; ms < 2000; ms++) {
		while (s.jobCount && fenceAtLeast(*s.fenceCpu, s.jobs[s.jobHead].seq)) {
			s.ringUsed -= s.jobs[s.jobHead].dwords;
			s.jobHead = (s.jobHead + 1) % 64;
			s.jobCount--;
		}
		if (s.ringUsed + dwords <= capacity && s.jobCount < 64)
			return true;
		IOSleep(1);
	}
	SLOG("shared queue %u: no ring space for %u dwords after 2 s (%u dwords in flight, %u jobs)", k, dwords, s.ringUsed, s.jobCount);
	return false;
}

void RDNA4Compute::sharedCommit(uint32_t k, uint32_t seq, uint32_t dwords) {
	SharedQueue &s = sharedQ[k];
	if (s.jobCount >= 64)
		return;
	const uint32_t tail = (s.jobHead + s.jobCount) % 64;
	s.jobs[tail] = SharedQueue::Job { seq, dwords };
	s.jobCount++;
	s.ringUsed += dwords;
}

// The VMID for the client's next job. The pool decides (reuse the VMID the client still owns, else the least recently used IDLE one, never one with
// work in flight, else wait); this binds it: if it is new to the client, write its page directory into the VMID's context over MMIO, set the IH
// LUT so a fault names the client, and invalidate; if only a flush is owed (the client removed PTEs), invalidate. Safe because the pool only hands
// out a VMID none of whose jobs is still queued or running (B-V1 of docs/w13-vmid.md).
uint32_t RDNA4Compute::vmAcquire(RtClient &c) {
	Vmid::Grant g;
	Vmid::Result r = Vmid::Result::Busy;
	for (uint32_t ms = 0; ms < 5000; ms++) {
		r = vmPool.grab(reinterpret_cast<uintptr_t>(&c), c.rootPhys, c.tlbSeq, g);
		if (r != Vmid::Result::Busy)
			break;
		IOSleep(1);          // every VMID has a job in flight: the pool named the fence; jobs finish without this lock
	}
	if (r != Vmid::Result::Ok) {
		SLOG("no VMID available for client slot %d (%s)", static_cast<int>(&c - clients), r == Vmid::Result::Busy ? "all 15 busy for 5 s" : "none usable");
		return 0;
	}
	if (g.rebind) {
		/* A fault latched while the VMID was the previous owner's is the previous owner's: say so, and clear it before the VMID is re-targeted. */
		const uint32_t st = rdGc(GcL2FaultStatusLo);
		if (st && ((st >> 20) & 0xf) == g.vmid) {
			const RtClient *prev = reinterpret_cast<const RtClient *>(g.prevOwner);
			SLOG("VMID %u: fault status 0x%08x latched before its rebind belongs to its previous owner (client slot %d), cleared", g.vmid, st,
			     prev >= clients && prev < clients + kClientSlots ? static_cast<int>(prev - clients) : -1);
			gcFaultClear();
		}
		c.vmid = g.vmid;
		if (!vmContextInit(c)) {
			SLOG("VMID %u: context programming for client slot %d failed; quarantining until GPU reset", g.vmid, static_cast<int>(&c - clients));
			wr(IpDiscovery::HwGc, Reg { 0, GcCtx1Cntl.dword + g.vmid - 1 }, 0);
			wr(IpDiscovery::HwOsssys, Reg { 0, g.vmid }, 0);
			vmPool.quarantine(reinterpret_cast<uintptr_t>(&c), g.vmid);
			c.vmid = 0;
			return 0;
		}
		wr(IpDiscovery::HwOsssys, Reg { 0, g.vmid }, c.pasid);      // IH_VMID_n_LUT = PASID: a fault vector from this VMID names the client
	} else {
		c.vmid = g.vmid;
	}
	/* Do not let the pool forget a flush until the GPU has acknowledged it. On timeout the binding
	 * remains owned and flush-pending, so the next grab retries instead of submitting with stale TLBs. */
	if (g.flush) {
		if (!vmInvalidate(g.vmid, g.rebind ? "vmpool rebind" : "vmpool flush") ||
		    !vmPool.flushComplete(reinterpret_cast<uintptr_t>(&c), g.vmid, g.flushSeq)) {
			SLOG("VMID %u: client slot %d submission refused; TLB invalidation remains pending", g.vmid,
			     static_cast<int>(&c - clients));
			return 0;
		}
	}
	if (g.stolen)
		SLOG("VMID %u: rebound from client slot %d to slot %d (PASID %u)", g.vmid,
		     reinterpret_cast<const RtClient *>(g.prevOwner) >= clients ? static_cast<int>(reinterpret_cast<const RtClient *>(g.prevOwner) - clients) : -1,
		     static_cast<int>(&c - clients), c.pasid);
	return g.vmid;
}

// What a stopped shared queue was doing, before anything resets it (the 2026-11-29 wedges: the MEC idle inside a client's IB, no wave,
// no fault): the CP's stall reasons, the HQD's IB state, the ring around its read pointer, and the address space the IB is fetched in
// (its context as the hub has it, the table root its pool owner should have, the owner's IB page).
void RDNA4Compute::sharedWedgeSnapshot(uint32_t k, const char *tag) {
	SharedQueue &s = sharedQ[k];
	grbmSelect(1, s.pipe, s.queue, 0);
	const uint32_t hqdVmid = rdGc(CpHqdVmid), rptr = rdGc(CpHqdPqRptr);
	SLOG("%s: snapshot q%u: HQD vmid 0x%08x rptr 0x%x IB 0x%08x_%08x IB rptr 0x%x IB control 0x%08x error 0x%08x", tag, k, hqdVmid, rptr,
	     rdGc(CpHqdIbBaseHi), rdGc(CpHqdIbBase), rdGc(CpHqdIbRptr), rdGc(CpHqdIbControl), rdGc(CpHqdError));
	grbmSelect(0, 0, 0, 0);
	SLOG("%s: snapshot q%u: CPC stalled 0x%08x busy 0x%08x busy2 0x%08x, CPF stalled 0x%08x status 0x%08x busy 0x%08x, GRBM 0x%08x "
	     "GRBM2 0x%08x, GCVM L2 status 0x%08x, inv eng17 req 0x%08x ack 0x%08x", tag, k, rdGc(CpCpcStalledStat1), rdGc(CpCpcBusyStat),
	     rdGc(CpCpcBusyStat2), rdGc(CpCpfStalledStat1), rdGc(CpCpfStatus), rdGc(CpCpfBusyStat), rdGc(GrbmStatus), rdGc(GrbmStatus2),
	     rdGc(GcL2StatusReg), rdGc(Reg { 0, GcInvEng0Req.dword + kGcInvEngGart }), rdGc(Reg { 0, GcInvEng0Ack.dword + kGcInvEngGart }));
	uint32_t mec[8], me[8];
	for (uint32_t i = 0; i < 8; i++)
		mec[i] = rdGc(CpMecMe1HeaderDump), me[i] = rdGc(CpMeHeaderDump);
	SLOG("%s: snapshot q%u: MEC headers %08x %08x %08x %08x %08x %08x %08x %08x; ME headers %08x %08x %08x %08x %08x %08x %08x %08x; PQ status 0x%08x",
	     tag, k, mec[0], mec[1], mec[2], mec[3], mec[4], mec[5], mec[6], mec[7], me[0], me[1], me[2], me[3], me[4], me[5], me[6], me[7],
	     rdGc(CpPqStatus));
	// The ring from the packet before the read pointer (the INDIRECT_BUFFER being run) to the write pointer, 8 dwords a line.
	const uint64_t wp = s.pm.wptr(), size = s.pm.sizeDwords();
	uint64_t from = wp - ((wp - rptr) % size);   // the absolute position of the read pointer
	from = from >= 8 ? from - 8 : 0;
	for (uint64_t at = from; at < wp && at < from + 64; at += 8) {
		uint32_t w[8] {};
		for (uint32_t i = 0; i < 8 && at + i < wp; i++)
			w[i] = s.pm.at(at + i);
		SLOG("%s: snapshot q%u ring @%llu: %08x %08x %08x %08x %08x %08x %08x %08x", tag, k, static_cast<unsigned long long>(at % size), w[0],
		     w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
	}
	uint64_t sinceWake = 0, sinceAllow = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - gfxOffLastWake, &sinceWake);
	absolutetime_to_nanoseconds(mach_absolute_time() - gfxOffLastAllow, &sinceAllow);
	SLOG("%s: snapshot q%u: GFXOFF %u wakes, %u allows, the last wake %llu ms ago, the last Allow %llu ms ago, %u queue(s) restored with work pending",
	     tag, k, gfxOffWakes, gfxOffAllows, gfxOffLastWake ? sinceWake / 1000000 : 0ull, gfxOffLastAllow ? sinceAllow / 1000000 : 0ull,
	     gfxOffPendingRestores);
	const uint32_t v = (hqdVmid >> 8) & 0xf;   // IB_VMID
	if (v < Vmid::kFirst || v > Vmid::kLast)
		return;
	const RtClient *owner = reinterpret_cast<const RtClient *>(vmPool.ownerOf(v));
	const bool ours = owner >= clients && owner < clients + kClientSlots;
	SLOG("%s: snapshot q%u: VMID %u context 0x%08x table 0x%08x_%08x; pool owner client slot %d (PASID %u), its root 0x%llx (as a PDE 0x%llx)",
	     tag, k, v, rdGc(Reg { 0, static_cast<uint16_t>(GcCtx1Cntl.dword + v - 1) }),
	     rdGc(Reg { 0, static_cast<uint16_t>(GcCtx1PtBaseHi.dword + 2 * (v - 1)) }),
	     rdGc(Reg { 0, static_cast<uint16_t>(GcCtx1PtBaseLo.dword + 2 * (v - 1)) }), ours ? static_cast<int>(owner - clients) : -1,
	     ours ? owner->pasid : 0, ours ? static_cast<unsigned long long>(owner->rootPhys) : 0ull,
	     ours ? static_cast<unsigned long long>(GpuVm::encodePde(owner->rootPhys, GpuVm::kValid, 0)) : 0ull);
	if (!ours || !owner->shared)
		return;
	for (uint32_t at = 0; at < 32; at += 8) {
		volatile uint32_t *w = poolDw(owner->poolOff + kVmIb + 4 * at);
		SLOG("%s: snapshot q%u owner IB +%u: %08x %08x %08x %08x %08x %08x %08x %08x", tag, k, at, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
	}
}

// A shared queue's client on a queue a dead job took out of service goes on the other one: its jobs carry its VMID in their
// INDIRECT_BUFFER, so either VMID-0 queue runs them. Without this a process open when its queue wedged (WindowServer, 2026-11-29) had
// every dispatch refused until a reboot, and Liquid Glass drew white. False if neither queue runs. With rtLock.
bool RDNA4Compute::sharedQueueFor(RtClient &c) {
	if (!sharedQ[c.sq].wedged && sharedQ[c.sq].up)
		return true;
	const uint32_t other = c.sq ^ 1u;
	if (sharedQ[other].wedged || !sharedQ[other].up)
		return false;
	SLOG("client slot %d (PASID %u) moved from shared queue %u (out of service) to shared queue %u", static_cast<int>(&c - clients),
	     c.pasid, c.sq, other);
	c.sq = static_cast<uint8_t>(other);
	c.pipe = sharedQ[other].pipe;
	c.queue = sharedQ[other].queue;
	c.doorbell = sharedQ[other].doorbell;
	return true;
}

// The client closes: every VMID it owns goes back to the pool with its context switched off, its IH LUT entry cleared and its TLB flushed.
void RDNA4Compute::vmReleaseVmids(RtClient &c) {
	const uintptr_t owner = reinterpret_cast<uintptr_t>(&c);
	for (uint32_t v = Vmid::kFirst; v <= Vmid::kLast; v++) {
		if (vmPool.ownerOf(v) != owner)
			continue;
		wr(IpDiscovery::HwGc, Reg { 0, GcCtx1Cntl.dword + v - 1 }, 0);
		wr(IpDiscovery::HwOsssys, Reg { 0, v }, 0);
		if (!vmInvalidate(v, "vmpool release")) {
			/* A stale translation may still name memory the client is about to free.
			 * Keep this hardware VMID unavailable until a GPU reset clears its TLB. */
			SLOG("VMID %u: release invalidation failed; quarantining until GPU reset", v);
			vmPool.quarantine(owner, v);
		}
	}
	uint32_t first = 0;
	vmPool.forget(owner, true, first);
	c.vmid = 0;
}

int RDNA4Compute::vmClientSlotByPasid(uint32_t pasid) const {
	if (!pasid || vmShared != 2)
		return -1;
	for (uint32_t i = 0; i < kClientSlots; i++)
		if (clients[i].active && clients[i].pasid == pasid)
			return static_cast<int>(i);
	return -1;
}

/* ---- the boot proof in shared mode ------------------------------------------------------------------------------ */

// What vmBootSelfTest proves, by the route clients take in shared mode and without ever building a queue inside a client address space: a
// client like any other (its tables, its address-space context, a place on a shared VMID-0 queue), and two command buffers in its address
// space that each write two words through its tables, each followed by the client's fence. Runs on the bring-up thread before the runtime is
// published, so it opens the client's slot itself. A job that does not finish gets the shared queue's own recovery (unless rdna4-hang=0), and the
// address spaces stay off for the boot.
//
// Why not the old test in this mode: on the card every boot that built a queue in a non-zero address space, the old boot test included, left
// the GPU at full clock before any client existed, and no client queue was ever serviced afterwards (docs/vm-client-rootcause.md, S-A to S-C).
// Boots that never built one (2026-10-06, docs/vulkan-port.md) ran work in address space 8 from the graphics ring and the copy engine.
bool RDNA4Compute::vmSharedBootTest() {
	static char token;
	const void *owner = &token;
	if (!initRuntimeHeap()) {
		publishResult("vm", "FAIL runtime heap");
		return false;
	}
	char result[176];
	snprintf(result, sizeof(result), "FAIL shared-queue client setup");
	bool pass = false;
	IOLockLock(rtLock);
	uint32_t slot = 0;
	while (slot < clientCap() && clients[slot].active)
		slot++;
	RtClient *c = slot < clientCap() ? &clients[slot] : nullptr;
	const IOReturn opened = !c ? kIOReturnNoResources
	                           : vmShared == 2 ? rtOpenPooled(owner, slot, c) : rtOpenShared(owner, slot, c);
	if (opened != kIOReturnSuccess) {
		SLOG("boot test: no client (0x%x)", opened);
	} else if (c->ibVa && c->kernargCpu && c->fenceCpu) {
		volatile uint32_t *ib = poolDw(c->poolOff + kVmIb);
		const uint32_t first[2] = { 0x600DF00Du, 0x57EE1E57u }, second[2] = { 0x0DDBA11Du, 0x5EC0FFEEu };
		uint64_t us[2] = { 0, 0 };
		bool done[2] = { false, false }, data[2] = { false, false };
		IOReturn sent[2] = { kIOReturnNotReady, kIOReturnNotReady };
		uint32_t vmid = 0;
		for (uint32_t job = 0; job < 2 && (job == 0 || (done[0] && data[0])); job++) {
			const uint32_t *values = job ? second : first;
			uint32_t pkt[16], n = 0;
			n += Pm4::writeData(pkt + n, c->kernargVa, values[0]);
			n += Pm4::writeData(pkt + n, c->kernargVa + 4, values[1]);
			for (uint32_t i = 0; i < n; i++)
				ib[i] = pkt[i];
			c->kernargCpu[0] = c->kernargCpu[1] = 0;
			flushHdp();
			uint64_t fence = 0;
			sent[job] = submitIbLocked(*c, c->ibVa, n, fence);
			vmid = c->vmid;                      // mode 2 binds one at the submit
			if (sent[job] != kIOReturnSuccess)
				break;
			const uint64_t t0 = mach_absolute_time();
			for (uint32_t ms = 0; ms < 2000 && !(done[job] = fenceAtLeast(*c->fenceCpu, static_cast<uint32_t>(fence))); ms++)
				IOSleep(1);
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &us[job]);
			us[job] /= 1000;
			data[job] = c->kernargCpu[0] == values[0] && c->kernargCpu[1] == values[1];
			if (!done[job]) {
				logComputeQueueState("vm shared boot test", sharedQ[c->sq].pipe, sharedQ[c->sq].queue, 0);
				c->ibOutstanding = 0;
				(void)recoverSharedQueue(c->sq, c->vmid, "boot test");
			}
		}
		retireIbFences(*c);
		logClientFault(*c, "vm shared boot test");
		pass = done[0] && data[0] && done[1] && data[1];
		SLOG("boot test: address space %u from shared queue %u (MEC1 pipe %u queue %u, VMID 0): job 1 submit 0x%x fence %s data %s (%llu us), "
		     "job 2 submit 0x%x fence %s data %s (%llu us): %s", vmid, c->sq, sharedQ[c->sq].pipe, sharedQ[c->sq].queue, sent[0],
		     done[0] ? "reached" : "NOT reached", data[0] ? "ok" : "WRONG", us[0], sent[1], done[1] ? "reached" : "NOT reached",
		     data[1] ? "ok" : "WRONG", us[1], pass ? "PASS" : "FAIL");
		snprintf(result, sizeof(result), "%s shared queue: two command buffers in address space %u from a VMID-0 kernel queue, "
		         "written through the client's tables (%llu / %llu us)", pass ? "PASS" : "FAIL", vmid, us[0], us[1]);
	}
	IOLockUnlock(rtLock);
	if (opened == kIOReturnSuccess)
		rtRelease(owner);
	publishResult("vm", result);
	return pass;
}
