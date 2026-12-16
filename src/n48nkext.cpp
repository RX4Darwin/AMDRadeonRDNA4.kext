//
//  n48nkext.cpp
//  AMDRadeonRDNA4
//
//  The Vulkan interface on the card (docs/vulkan-port.md, step 1): the user
//  client that carries the calls of userspace/vulkan/navi48_native_abi.h, and what
//  stands behind the client engine of n48n.cpp here, the runtime's own
//  pieces:
//
//    VRAM the CPU can reach   the runtime's pool heap, behind BAR0
//    VRAM it cannot           the device heap, past the BAR
//    system memory            wired pages, at the addresses the card reaches
//                             them by
//    the client's page table  4 KiB pages of the pool heap, written by the
//                             CPU through the BAR
//    its address space        number 8: table root, range and enable in that
//                             context's registers, a flush of its translation
//                             caches after every change of the table
//
//    its work                 the kernel's graphics ring (rdna4-gfx=2), which
//                             stays in address space 0: each command-buffer
//                             packet names the client's, and a last packet
//                             reports the submission's sequence
//
//    a display                the boot display's plane, flipped to one of
//                             the client's buffers with the runtime's flip
//                             and given back at the release or the close
//
//  Up to kN48nSessions clients, each in an address space of its own: the
//  lowest of 8 to 15 that no client of the runtime holds (rdna4-vm), or one
//  pinned from the runtime's pool (rdna4-vmshared=2). What shows that the address space
//  works before anything is drawn in it is the copy test at the end
//  (include/rdna4vulkan.h).
//
//  Not run on the card.
//

#include "compute.hpp"
#include "klog.hpp"
#include "flip.hpp"
#include "n48n.hpp"
#include "pipe.hpp"
#include "rdna4vulkan.h"
#include "userclient.hpp"
#ifdef AMDRadeonRDNA4_PVGPU
#include "pvgpu.hpp"
#include "translator.hpp"
#include "rdna4mtlc.h"
#endif

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <sys/proc.h>

using namespace GfxReg;

#define VLOG(fmt, ...)  rdna4Log("AMDRadeonRDNA4: vulkan: " fmt "\n", ## __VA_ARGS__)

namespace {

constexpr uint32_t kBuild = 1;             // what Hello and QueryInfo report as the kext's build
constexpr uint64_t kPage = GpuVm::kPageBytes;
constexpr uint32_t kBad = 0xffffffff;        // what RDNA4Compute::rd gives for a register it could not read
// The copy test's command page sits below every address a client may map at (N48N::kVaFirst).
// HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS and _HIGH (DMU segment 2), as src/flip.cpp has them.
constexpr uint32_t kHubpSurfaceAddress = 0x060a, kHubpSurfaceAddressHigh = 0x060b;
constexpr uint64_t kCopyTestVa = 0x1000;
// A Vulkan session's MES queue (debug.rdna4_n48nmes): its pages at the top of the low half of the session's address space, which N48N keeps
// out of the client's reach (kVaKextFirst); RADV puts its buffers in the high half. The fence page after them.
constexpr uint64_t kN48nMesVa = N48N::kVaKextFirst, kN48nFenceVa = kN48nMesVa + 0x100000;
static_assert(kCopyTestVa + kPage <= N48N::kVaFirst, "the copy test's page is outside the client's range");

struct Locked {
	IOLock *l;
	explicit Locked(IOLock *lock) : l(lock) { IOLockLock(l); }
	~Locked() { IOLockUnlock(l); }
};

// A buffer in system memory, and where the card finds each of its pages.
struct SystemMemory {
	IOMemoryDescriptor *memory;    // the kernel's buffer (allocSystem), or the client's own range (importSystem)
	IODMACommand       *dma;
	uint64_t           *pageBus;
	uint64_t            pages;
	bool                wired;     // prepared here: completed before it goes
};

// The kernel's own buffer of `s`, which the CPU reaches here; null for the client's pages.
void *kernelBytes(const SystemMemory *s) {
	// (by `wired`, set for imports only: OSDynamicCast's IOBufferMemoryDescriptor::metaClass import kept OpenCore from loading the kext)
	return s->memory && !s->wired ? static_cast<IOBufferMemoryDescriptor *>(s->memory)->getBytesNoCopy() : nullptr;
}

void release(SystemMemory *s) {
	if (s->dma) {
		(void)s->dma->clearMemoryDescriptor();
		s->dma->release();
	}
	if (s->pageBus)
		IOFree(s->pageBus, s->pages * sizeof(uint64_t));
	if (s->wired)
		(void)s->memory->complete();
	OSSafeReleaseNULL(s->memory);
	IOFree(s, sizeof(*s));
}

// The card's address of every page of `s->memory` (as rtAllocHost has it for its host buffers).
bool mapForCard(SystemMemory *s) {
	s->dma = IODMACommand::withSpecification(kIODMACommandOutputHost64, 48, 0, IODMACommand::kMapped, 0, kPage);
	s->pageBus = static_cast<uint64_t *>(IOMalloc(s->pages * sizeof(uint64_t)));
	const uint64_t segmentBytes = s->pages * sizeof(IODMACommand::Segment64);
	auto *segments = static_cast<IODMACommand::Segment64 *>(IOMalloc(segmentBytes));
	UInt64 offset = 0;
	UInt32 count = static_cast<UInt32>(s->pages);
	uint64_t page = 0;
	bool ok = s->dma && s->pageBus && segments && s->dma->setMemoryDescriptor(s->memory) == kIOReturnSuccess &&
	          s->dma->gen64IOVMSegments(&offset, segments, &count) == kIOReturnSuccess;
	for (UInt32 i = 0; ok && i < count; i++) {
		const uint64_t address = segments[i].fIOVMAddr, length = segments[i].fLength;
		ok = length && !((address | length) & (kPage - 1)) && length / kPage <= s->pages - page;
		for (uint64_t at = 0; ok && at < length; at += kPage)
			s->pageBus[page++] = address + at;
	}
	if (segments)
		IOFree(segments, segmentBytes);
	return ok && page == s->pages;
}

} // namespace

// What a process maps of a buffer in the pool heap (n48nMemory): a descriptor of its own, whose retain count tells whether
// a mapping still holds it. A process keeps such a mapping as long as it likes, so a freed buffer's memory stays out of the
// heap until none does: the heap also holds page tables and the next client's buffers.
struct RDNA4Compute::N48nView {
	IOMemoryDescriptor *memory;   // nullptr: a free entry
	uint64_t            offset;   // in the pool heap
	uint64_t            bytes;
	bool                freed;    // the buffer is gone; its memory waits for the mappings
};

constexpr uint32_t kViews = N48N_MAX_BOS;

struct RDNA4Compute::N48nState {
	RDNA4Compute *compute;
	const void  *owner;
	task_t       task;           // the client's process (BoImportHost's pages are in it)
	uint32_t     vmid;           // its address space: the lowest of 8 to 15 no client of the runtime holds (vmidUsed)
	uint64_t     copyTestPage;   // pool offset of the copy test's command page; 0 until the first test
	uint64_t     fencePage;      // pool offset of the dword the graphics queue reports finished work in
	uint32_t     ringDwords;     // what this client has on the graphics ring (part of n48nRingDwords), its submissions not yet finished
	uint32_t     ringSequence;   // the last sequence it put there
	struct { uint32_t sequence, dwords; bool mes; } ringUse[N48N_FENCE_SLOTS];   // those submissions (mes: on its MES queue), oldest at ringUseHead (N48N keeps at most
	uint32_t     ringUseHead, ringUseCount;                           // N48N_FENCE_SLOTS a client in flight)
	uint32_t     vcnSequence;    // the last sequence it put on the video queue (reported at fencePage + 8)
	uint32_t     jpegSequence;   // the last sequence it put on the JPEG queue (reported at fencePage + 16)
	bool         scanTaken;      // the client has the display's plane; scanSurface is what it showed before
	Flip::Surface scanSurface;
	// debug.rdna4_n48ndepth: submissions held while ring 0 has that many of this client's, fed in by gfxPump (n48nPump) as they finish
	static constexpr uint32_t kHeld = 8;
	struct Held { uint64_t asked; uint32_t sequence, count, pid; char name[16]; N48N::Ib ibs[N48N_MAX_IBS]; } held[kHeld];
	uint32_t     heldHead, heldCount;
	// debug.rdna4_n48nmes: its gfx work on an MES queue of its own (slot, -1 none); its pages at kN48nMesVa of its address space
	int8_t       mesSlot;
	uint32_t     mesDwords;      // what it has on that queue's ring, its submissions not yet finished
	N48N::Client client;         // a few hundred KiB
};

// N48N::Backend over the runtime, for one session (the context). Every function runs under rtLock, from a call of the client.
struct N48nBackend {
	static RDNA4Compute::N48nState &me(void *context) { return *static_cast<RDNA4Compute::N48nState *>(context); }
	static RDNA4Compute &of(void *context) { return *me(context).compute; }

	// A pool offset as the GPU-physical address a table entry holds, and back.
	static uint64_t poolPhysical(const RDNA4Compute &c, uint64_t offset) {
		uint64_t physical = 0;
		(void)c.gpuPhysical(c.pool.mcAddress + offset, physical);
		return physical;
	}
	static uint8_t *poolBytes(const RDNA4Compute &c, uint64_t physical, uint64_t bytes) {
		const uint64_t offset = physical - poolPhysical(c, 0);
		return physical >= poolPhysical(c, 0) && offset >= c.heap.base() && bytes <= c.pool.size &&
		       offset <= c.pool.size - bytes ? c.poolCpu + offset : nullptr;
	}
	// ponytail: zeroed by the CPU through the uncached window, about a second for the whole pool; the copy
	// engine's fill if buffers this large turn out to be common.
	static void zero(const RDNA4Compute &c, uint64_t offset, uint64_t bytes) {
		for (uint64_t at = 0; at < bytes; at += 8)
			*reinterpret_cast<volatile uint64_t *>(c.poolCpu + offset + at) = 0;
	}

	// `align` is not looked at: the heaps align to their granule, and the GPU reaches a buffer through 4 KiB
	// table entries, to which the buffer's own alignment in VRAM means nothing.
	static bool allocVram(void *context, uint64_t bytes, uint64_t, bool highAllowed, N48N::Memory &out) {
		RDNA4Compute &c = of(context);
		uint64_t offset = 0, physical = 0;
		// The pool the CPU reaches is small: a buffer that does not need it goes past the BAR when it can. Zeroed by the
		// copy engine, as the CPU cannot reach it: it may hold what another client left.
		if (highAllowed && c.devHeap.size() && c.devHeap.alloc(bytes, offset)) {
			if (c.vramZero(c.vramMc(offset), c.devHeap.lengthOf(offset)) && c.gpuPhysical(c.vramMc(offset), physical)) {
				out = N48N::Memory { offset, physical, false, false, true, c.vramMc(offset) };
				return true;
			}
			c.devHeap.free(offset);
		}
		if (!c.heap.alloc(bytes, offset))
			return false;
		zero(c, offset, bytes);
		out = N48N::Memory { offset, poolPhysical(c, offset), false, true, false, c.pool.mcAddress + offset };
		return true;
	}

	static bool allocSystem(void *, uint64_t bytes, N48N::Memory &out) {
		auto *s = static_cast<SystemMemory *>(IOMalloc(sizeof(SystemMemory)));
		if (!s)
			return false;
		*s = SystemMemory {};
		s->pages = bytes / kPage;
		s->memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, bytes, kPage);
		if (!s->memory || !mapForCard(s)) {
			release(s);
			return false;
		}
		bzero(kernelBytes(s), bytes);   // it goes to a process: nothing of the kernel's in it
		out = N48N::Memory { reinterpret_cast<uint64_t>(s), 0, true, true, false, 0, false };
		return true;
	}

	// BoImportHost: the client's pages wired where they are, the card writing into them directly. VideoToolbox's decoder (the VA
	// driver) wrote each 3840x2160 picture into its output surface by the CPU, over half of a frame's time: the 240 frames/s of the
	// wallpapers' videos came out at about 70 (2026-12-02). RADV advertises VK_EXT_external_memory_host from ABI 1.9 on.
	static bool importSystem(void *context, uint64_t address, uint64_t bytes, N48N::Memory &out) {
		auto *s = static_cast<SystemMemory *>(IOMalloc(sizeof(SystemMemory)));
		if (!s)
			return false;
		*s = SystemMemory {};
		s->pages = bytes / kPage;
		s->memory = IOMemoryDescriptor::withAddressRange(address, bytes, kIODirectionInOut, me(context).task);
		s->wired = s->memory && s->memory->prepare(kIODirectionInOut) == kIOReturnSuccess;
		if (!s->wired || !mapForCard(s)) {
			release(s);
			return false;
		}
		out = N48N::Memory { reinterpret_cast<uint64_t>(s), 0, true, false, false, 0, true };
		return true;
	}

	static void free(void *context, const N48N::Memory &m, uint64_t) {
		RDNA4Compute &c = of(context);
		if (m.system)
			release(reinterpret_cast<SystemMemory *>(m.token));
		else if (m.high || !c.n48nRetire(m.token))
			(m.high ? c.devHeap : c.heap).free(m.token);
	}

	static uint64_t systemPage(void *, const N48N::Memory &m, uint64_t page) {
		const auto *s = reinterpret_cast<const SystemMemory *>(m.token);
		return page < s->pages ? s->pageBus[page] : 0;
	}

	static bool tableAlloc(void *context, uint64_t &physical) {
		RDNA4Compute &c = of(context);
		uint64_t offset = 0;
		if (!c.heap.alloc(kPage, offset))
			return false;
		zero(c, offset, kPage);
		physical = poolPhysical(c, offset);
		return true;
	}
	static void tableFree(void *context, uint64_t physical) {
		RDNA4Compute &c = of(context);
		c.heap.free(physical - poolPhysical(c, 0));
	}
	// ponytail: the table is read and written in place through the uncached window (about a microsecond an
	// entry, so tens of milliseconds to map 64 MiB); a copy in host memory if mapping shows up as slow.
	static uint64_t *tableEntries(void *context, uint64_t physical) {
		return reinterpret_cast<uint64_t *>(poolBytes(of(context), physical, kPage));
	}

	// The card sees what the CPU wrote through the BAR, then forgets what it had cached of this address space.
	static void flush(void *context) {
		RDNA4Compute &c = of(context);
		c.flushHdp();
		(void)c.vmInvalidate(me(context).vmid, "vulkan client");
		if (me(context).mesSlot >= 0)
			c.mesTlbFlushLocked();   // (the VMID MES gave it is one of its three)
		if (c.vcnReady)
			(void)c.mmHubFlush(me(context).vmid);   // the video queue reads the same tables through the MM hub
	}

	static bool readRegs(void *context, uint32_t dword, uint32_t count, uint32_t *out) {
		bool ok = true;
		for (uint32_t i = 0; i < count; i++) {
			out[i] = of(context).rdGc(Reg { 0, static_cast<uint16_t>(GbAddrConfig.dword + (dword - 0x263e) + i) });
			ok &= out[i] != kBad;
		}
		return ok;
	}

	static void pools(void *context, N48N::Pools &out) {
		const RDNA4Compute &c = of(context);
		out = N48N::Pools { c.heap.size(), c.heap.freeBytes(), c.devHeap.size(), c.devHeap.freeBytes() };
	}

	// Work on the kernel's graphics ring, as the runtime puts its own clients' there (gfxClientEmit;
	// docs/w12k-gfx-submit.md has each packet against what Linux emits): the ring stays in address space 0, each
	// command-buffer packet names the client's, and a last packet reports the sequence to the fence dword.
	static uint32_t submit(void *context, uint32_t queue, const N48N::Ib *ibs, uint32_t count, uint32_t sequence) {
		RDNA4Compute &c = of(context);
		RDNA4Compute::N48nState &s = me(context);
		if (queue == N48N::kQueueVcn) {   // the video queue (src/vcn.cpp): its own fence dword in the client's page
			const uint32_t r = c.vcnSubmit(s.vmid, ibs, count, c.poolMc(static_cast<uint32_t>(s.fencePage) + 8), sequence);
			if (r == N48N::kSuccess)
				s.vcnSequence = sequence;
			return r;
		}
		if (queue == N48N::kQueueJpeg) {   // the JPEG queue (src/jpeg.cpp): one checked command buffer, its fence at fencePage + 16
			const uint32_t r = c.jpegSubmit(s.vmid, ibs[0].words, ibs[0].dwords, c.poolMc(static_cast<uint32_t>(s.fencePage) + 16), sequence);
			if (r == N48N::kSuccess)
				s.jpegSequence = sequence;
			return r;
		}
		(void)c.gcEnsureAwake(0xfffffff4u);   // GFXOFF: the wake rebuilds the gfx ring, so before this writes to it
		const IOReturn ready = c.gfxClientReady();
		if (ready != kIOReturnSuccess)   // no graphics ring this boot (rdna4-gfx=2), not up yet, or halted after lost work
			return ready == kIOReturnNotResponding ? N48N::kAborted : static_cast<uint32_t>(ready);
		// Room on the ring counted back submission by submission, as each one's fence passes. The share is what the runtime's own
		// clients leave (kMaxGfxOutstanding submissions of at most 22 dwords). Counted back only once all of a client's work had
		// finished, a client that keeps frames in flight (openmw-rtx) never got it back: every ~10 frames its submit found the share
		// used up and waited for all of its work, a frame of 32 ms in ten (2026-12-03).
		ringRetire(c, s);
		if (c.n48nMes && c.mesClients && s.mesSlot < 0 && !s.ringUseCount && !s.heldCount)   // (nothing of it outstanding: its order kept)
			(void)c.n48nMesOn(s);
		// debug.rdna4_n48ndepth: ring 0 kept to that many of this client's submissions, so the CP reaches WindowServer's MES queue
		// between them (it runs ring 0 while ring 0 has work: 83 % of WindowServer's wait behind openmw-rtx, 2026-12-10). The rest
		// is held here and the call returns: blocking it halved openmw-rtx's frame rate (its CPU no longer ran ahead).
		if (s.heldCount || (c.n48nDepth && s.ringUseCount >= c.n48nDepth)) {
			if (s.heldCount == RDNA4Compute::N48nState::kHeld)
				return N48N::kBusy;
			auto &h = s.held[(s.heldHead + s.heldCount++) % RDNA4Compute::N48nState::kHeld];
			h.asked = mach_absolute_time();
			h.pid = static_cast<uint32_t>(proc_selfpid());
			proc_selfname(h.name, sizeof(h.name));
			h.sequence = sequence;
			h.count = count;
			memcpy(h.ibs, ibs, count * sizeof(*ibs));
			c.gfxPumpArm();
			return N48N::kSuccess;
		}
		return emit(c, s, ibs, count, sequence, nullptr);
	}
	static void ringRetire(RDNA4Compute &c, RDNA4Compute::N48nState &s) {
		const uint32_t reached = *c.poolDw(static_cast<uint32_t>(s.fencePage));
		while (s.ringUseCount) {
			const auto &use = s.ringUse[s.ringUseHead];
			if (static_cast<int32_t>(reached - use.sequence) < 0)
				break;
			if (use.mes) {
				s.mesDwords -= use.dwords;
			} else {
				c.n48nRingDwords -= use.dwords;
				s.ringDwords -= use.dwords;
			}
			s.ringUseHead = (s.ringUseHead + 1) % N48N_FENCE_SLOTS;
			s.ringUseCount--;
		}
	}
	// The submission onto ring 0, or the session's MES queue, now (`held`: its holding, when it was held: who submitted it and when). kBusy
	// if the ring has no room.
	static uint32_t emit(RDNA4Compute &c, RDNA4Compute::N48nState &s, const N48N::Ib *ibs, uint32_t count, uint32_t sequence,
	                     const RDNA4Compute::N48nState::Held *held) {
		const bool onMes = s.mesSlot >= 0;
		Pm4::Queue &ring = onMes ? c.mesRing[s.mesSlot] : c.gfxRing;
		const uint32_t need = 3 + 4 * count + 8 + 6 + 8;   // (+ the timeline's two stamps, debug.rdna4_gputimeline)
		if (s.ringUseCount == N48N_FENCE_SLOTS ||
		    (onMes ? s.mesDwords + need > RDNA4Compute::kMesUqRingSize / 4 - 64
		           : c.n48nRingDwords + need > c.gfxRing.sizeDwords() - RDNA4Compute::kMaxGfxOutstanding * 22))
			return N48N::kBusy;
		if (!onMes) {   // (MES's VMIDs got the kext's shader memory setup when it started)
			c.grbmSelect(0, 0, 0, s.vmid);     // the address space's shader memory setup, as gfx_v12_0_init_compute_vmid has it
			c.wr(IpDiscovery::HwGc, ShMemConfig, kShMemConfigDefault);
			c.wr(IpDiscovery::HwGc, ShMemBases, kShMemBasesDefault);
			c.grbmSelect(0, 0, 0, 0);
		}
		uint32_t pkt[8];
		// The timeline (debug.rdna4_gputimeline): its GPU start and end, as gfxEmitNow stamps the runtime's clients'. On the MES queue every
		// address is one of the session's (kN48nMesVa).
		uint32_t slot = 0, dwords = 0;
		GpuTimeline::Record *rec = c.timelineOn ? c.timeline.beginSubmit(slot) : nullptr;
		const uint64_t stamps = onMes ? kN48nMesVa + RDNA4Compute::kMesUqMqd + slot * GpuTimeline::kSlotBytes
		                              : c.poolMc(RDNA4Compute::kGfxTimelineOffset + slot * GpuTimeline::kSlotBytes);
		const uint64_t fence = onMes ? kN48nFenceVa : c.poolMc(static_cast<uint32_t>(s.fencePage));
		bool ok = !rec || ring.emit(pkt, Pm4::copyDataTimestamp(pkt, stamps));
		// Load enable alone and no shadow word: what Navi48-MacOS puts on its ring for this driver, and Linux's
		// third dword (Linux adds load bits for a context switch, 0x81018003; the driver's own command buffers
		// start with their own CONTEXT_CONTROL).
		ok = ok && ring.emit(pkt, Pm4::contextControl(pkt, 0x80000000u, 0));
		for (uint32_t i = 0; i < count; i++) {
			const uint32_t n = Pm4::indirectBufferGfx(pkt, ibs[i].va, ibs[i].dwords, onMes ? 0 : s.vmid);
			if (onMes)   // INHERIT_VMID: the queue's VMID (as gfxEmitNow's MES path); PRE_ENA with the register shadow (n48nmes=2): may be preempted
				pkt[3] |= 1u << 22 | (c.n48nMes >= 2 ? 1u << 21 : 0);
			ok = ok && ring.emit(pkt, n);
			dwords += ibs[i].dwords;
		}
		ok = ok && ring.emit(pkt, Pm4::releaseMem(pkt, fence, sequence));
		ok = ok && (!rec || ring.emit(pkt, Pm4::releaseMemTimestamp(pkt, stamps + 8)));
		if (!ok) {
			c.timeline.abandon(rec);
			return N48N::kNoResources;
		}
		if (rec) {
			rec->kicked = mach_absolute_time();
			rec->entered = rec->locked = held ? held->asked : rec->kicked;
			rec->pid = held ? held->pid : static_cast<uint32_t>(proc_selfpid());
			if (held)
				memcpy(rec->name, held->name, sizeof(rec->name));
			else
				proc_selfname(rec->name, sizeof(rec->name));
			rec->fence = sequence;
			rec->dwords = dwords;
			rec->vmid = static_cast<uint8_t>(s.vmid);
			rec->flags |= GpuTimeline::kN48n | (onMes ? GpuTimeline::kMes : 0);
		}
		c.flushHdp();                      // what the CPU wrote through the BAR, command buffers included
		if (onMes) {
			c.mesQueueKickSlotLocked(static_cast<uint32_t>(s.mesSlot));   // (its own HDP flush, then the doorbell)
			s.mesDwords += need;
		} else {
			c.gfxKick(c.gfxRing.wptr());
			s.ringDwords += need;
			c.n48nRingDwords += need;
		}
		s.ringSequence = sequence;
		s.ringUse[(s.ringUseHead + s.ringUseCount++) % N48N_FENCE_SLOTS] = { sequence, need, onMes };
		return N48N::kSuccess;
	}
	static uint32_t finished(void *context, uint32_t queue) {
		const uint32_t f = *of(context).poolDw(static_cast<uint32_t>(me(context).fencePage) + 8 * queue);   // (gfx +0, video +8, JPEG +16)
		// JPEG: the client's last job counts once the kext's own fence after it is in too (jpegIdle: the queue's one slot is free).
		if (queue == N48N::kQueueJpeg && f == me(context).jpegSequence && !of(context).jpegIdle())
			return f - 1;
		return f;
	}
	static bool jpeg(void *context) { return of(context).jpegReady; }
	static bool load(void *context, const N48N::Memory &m, uint64_t offset, void *out, uint64_t bytes) {
		if (m.system) {
			const void *p = kernelBytes(reinterpret_cast<SystemMemory *>(m.token));
			if (!p)
				return false;
			memcpy(out, static_cast<const uint8_t *>(p) + offset, bytes);
			return true;
		}
		if (!m.cpuVisible)
			return false;
		for (uint64_t i = 0; i < bytes; i += 4)   // (uncached BAR reads, a dword at a time)
			*reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(out) + i) = *of(context).poolDw(static_cast<uint32_t>(m.token + offset + i));
		return true;
	}
	static bool video(void *context, uint32_t &firmware, uint32_t &ipVersion) {
		const RDNA4Compute &c = of(context);
		firmware = c.vcnFirmware;
		ipVersion = c.vcnIpVersion;
		return c.vcnReady;
	}
	/* The client's work made no progress for ten seconds. The client is finished (n48n.cpp); the ring is kept for
	 * everybody else if its hung waves can be removed (gfxRingRelease, runtime.cpp: verified with this client).
	 * ponytail: the fault is not noticed before the ten seconds, during which the ring serves nobody. The hub
	 * records only the first fault after a clear, every submission's own stray entry comes first, and a hung wave
	 * here does not fault again when that is cleared (tried: no entry for the address space in 10 s of looking).
	 * Noticing sooner needs the stray entry gone or the hub's fault interrupt. */
	static void lost(void *context, uint32_t queue) {
		RDNA4Compute &c = of(context);
		RDNA4Compute::N48nState &s = me(context);
		// ponytail: a hung video job is only logged; the queue is left as it is (amdgpu stops and starts VCN,
		// vcn_v5_0_0_ring_reset) until one is seen.
		if (queue == N48N::kQueueVcn) {
			VLOG("video work of address space %u did not finish (fence %u of %u)", s.vmid,
			     *c.poolDw(static_cast<uint32_t>(s.fencePage) + 8), s.vcnSequence);
			return;
		}
		if (queue == N48N::kQueueJpeg) {   // the block stopped and started again (jpeg_v5_0_0_ring_reset): the queue is everyone's again
			VLOG("JPEG work of address space %u did not finish (fence %u of %u)", s.vmid,
			     *c.poolDw(static_cast<uint32_t>(s.fencePage) + 16), s.jpegSequence);
			if (!c.jpegIdle())   // (else a reset already took the job away; another client's picture may be decoding now)
				c.jpegReset("a job did not finish");
			return;
		}
		if (s.mesSlot >= 0) {   // its own MES queue: taken off (REMOVE_QUEUE, else the reset amdgpu does for a user queue); ring 0 is not involved
			c.mesQueueRemoveSlotLocked(static_cast<uint32_t>(s.mesSlot), c.n48nPasid(s), s.ringUseCount, "vulkan client: work did not finish");
			s.mesSlot = -1;
			s.mesDwords = 0;
			return;
		}
		if (!c.gfxRingRelease(s.vmid, c.poolDw(static_cast<uint32_t>(s.fencePage)), s.ringSequence, "vulkan client"))
			c.gfxClientWedge("vulkan client");
	}
	static uint64_t now(void *) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		return ns;
	}
	// The waits that can last (WAITSEQ, a closing client's work) sleep with rtLock released (n48nCall, n48nClose); this one is left
	// for a submission waiting for a free fence slot and a buffer's release or unmap (quiesce), with rtLock held. ponytail: a slot frees within a job's time, unless the job is
	// lost (up to N48N's 10 s): release it there too if that shows.
	static void pause(void *context) {   // 100 us: a fence wait's granularity (IOSleep(1) left the ring idle up to 1 ms behind a capped client)
		// The held submissions fed in here too: the waits run with rtLock held, which keeps gfxPump's thread call out (a buffer's release
		// waits for all of the client's work: held work never went in and was declared lost, 2026-12-10)
		(void)of(context).n48nPump();
		(void)assert_wait_timeout(reinterpret_cast<event_t>(&pause), THREAD_UNINT, 100, NSEC_PER_USEC);
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
	static void store(void *context, const N48N::Memory &m, uint64_t offset, uint64_t value) {
		if (m.system) {
			if (void *p = kernelBytes(reinterpret_cast<SystemMemory *>(m.token)))
				memcpy(static_cast<uint8_t *>(p) + offset, &value, sizeof(value));
		} else if (m.cpuVisible) {
			*reinterpret_cast<volatile uint64_t *>(of(context).poolCpu + m.token + offset) = value;
		}
	}

	// The display a client may take: the lowest-numbered pipe that is running, which is the boot display. Its
	// plane is flipped with the runtime's own flip (src/flip.cpp): the address written under the pipe's update
	// lock, the latch and the next frame waited for. macOS goes on drawing its desktop into the console's
	// memory, unseen, and gets the plane back at the release.
	static uint32_t otgReg(const RDNA4Compute &c, const Flip::Surface &s, uint32_t dword) {
		return c.rd(IpDiscovery::HwDmu, Reg { 2, dword + s.otg * Pipe::Reg::kOtgStride });
	}
	static bool scanQuery(void *context, n48n_scan_query &q) {
		RDNA4Compute &c = of(context);
		Flip::Surface s {};
		if (!Flip::findPipe(c, s, false))
			return false;
		const uint32_t hTotal = otgReg(c, s, Pipe::Reg::kOtgHTotal), vTotal = otgReg(c, s, Pipe::Reg::kOtgVTotal);
		const uint32_t hBlank = otgReg(c, s, Pipe::Reg::kOtgHBlank), vBlank = otgReg(c, s, Pipe::Reg::kOtgVBlank);
		q = n48n_scan_query {};
		q.h_total = hTotal == kBad ? 0 : (hTotal & 0x7fff) + 1;
		q.v_total = vTotal == kBad ? 0 : (vTotal & 0x7fff) + 1;
		// Blank START [14:0] is where the active picture ends, END [30:16] where it begins.
		q.h_active = hBlank == kBad ? s.width : (hBlank & 0x7fff) - ((hBlank >> 16) & 0x7fff);
		q.v_active = vBlank == kBad ? s.height : (vBlank & 0x7fff) - ((vBlank >> 16) & 0x7fff);
		q.pitch_px = s.pitch;
		// The format is not read: every plane the plugin or the firmware sets up is linear 8:8:8:8 without DCC.
		q.hubp_format = N48N_SCAN_FMT_ARGB8888;
		q.otg = s.otg;
		q.flags = N48N_SCANQ_LIT | N48N_SCANQ_GEOM_OK;    // the refresh rate is left 0: not derived here
		q.frame_count = otgReg(c, s, Pipe::Reg::kOtgFrameCount) & 0xffffff;
		const RDNA4Compute::N48nState *taker = holder(c);
		q.console_mc = taker ? taker->scanSurface.desktop : s.desktop;
		q.plane_mc = q.earliest_mc = s.desktop;           // a flip is waited for, so the two are the same between calls
		q.plane_w = s.width;
		q.plane_h = s.height;
		return true;
	}
	// The session that has the display's plane, if one has.
	static const RDNA4Compute::N48nState *holder(const RDNA4Compute &c) {
		for (const RDNA4Compute::N48nState *n : c.n48n)
			if (n && n->scanTaken)
				return n;
		return nullptr;
	}
	static uint32_t scanAcquire(void *context) {
		RDNA4Compute &c = of(context);
		RDNA4Compute::N48nState &n = me(context);
		if (c.presentActive || (holder(c) && holder(c) != &n))   // the runtime's own Present, or another client, has the plane
			return N48N::kBusy;
		if (!Flip::findPipe(c, n.scanSurface))
			return N48N::kNotReady;
		n.scanTaken = true;
		VLOG("display taken: OTG%u HUBP%u, %ux%u pitch %u, the desktop at 0x%llx", n.scanSurface.otg, n.scanSurface.hubp,
		     n.scanSurface.width, n.scanSurface.height, n.scanSurface.pitch, n.scanSurface.desktop);
		return N48N::kSuccess;
	}
	static uint32_t scanShow(void *context, uint64_t address, uint32_t width, uint32_t height, uint32_t pitchBytes,
	                         uint64_t &frame) {
		RDNA4Compute &c = of(context);
		const RDNA4Compute::N48nState &n = me(context);
		Flip::Surface s {};
		// The plane has to be what it was when the client took it: macOS may have changed the mode since.
		if (!n.scanTaken || !Flip::findPipe(c, s, false) || s.otg != n.scanSurface.otg || s.hubp != n.scanSurface.hubp ||
		    s.width != width || s.height != height || s.pitch * 4 != pitchBytes)
			return N48N::kNotReady;
		if (!Flip::flipTo(c, s, address, "vulkan present", nullptr, true))
			return N48N::kNotResponding;
		frame = otgReg(c, s, Pipe::Reg::kOtgFrameCount) & 0xffffff;
		return N48N::kSuccess;
	}
	static bool scanRelease(void *context) {
		RDNA4Compute &c = of(context);
		RDNA4Compute::N48nState &n = me(context);
		if (!n.scanTaken)
			return true;
		n.scanTaken = false;
		Flip::Surface s {};
		if (!Flip::findPipe(c, s, false))
			return false;
		// The plane goes back to the desktop's memory (it is there already if nothing was ever shown).
		bool back = s.desktop == n.scanSurface.desktop || Flip::flipTo(c, s, n.scanSurface.desktop, "vulkan release");
		if (!back) {
			// The desktop must not stay hidden behind a flip that would not confirm: the address alone, without
			// the lock and the checks, which the pipe takes at its next frame unless something holds its lock.
			const uint32_t hubp = s.hubp * Pipe::Reg::kHubpStride;
			c.wr(IpDiscovery::HwDmu, Reg { 2, kHubpSurfaceAddressHigh + hubp }, static_cast<uint32_t>(n.scanSurface.desktop >> 32));
			c.wr(IpDiscovery::HwDmu, Reg { 2, kHubpSurfaceAddress + hubp }, static_cast<uint32_t>(n.scanSurface.desktop));
			IOSleep(50);
			Flip::Surface now {};
			back = Flip::findPipe(c, now, false) && now.desktop == n.scanSurface.desktop;
		}
		VLOG("display given back: the plane shows 0x%llx%s", n.scanSurface.desktop, back ? "" : " NOT: the register did not take it");
		return back;
	}

	static N48N::Backend make(RDNA4Compute::N48nState *c) {
		N48N::Backend b {};
		b.context = c;
		b.allocVram = allocVram;
		b.allocSystem = allocSystem;
		b.importSystem = importSystem;
		b.free = free;
		b.systemPage = systemPage;
		b.tables = VmTree::Pages { c, tableAlloc, tableFree, tableEntries };
		b.flush = flush;
		b.readRegs = readRegs;
		b.pools = pools;
		b.submit = submit;
		b.finished = finished;
		b.lost = lost;
		b.video = video;
		b.jpeg = jpeg;
		b.load = load;
		b.now = now;
		b.pause = pause;
		b.store = store;
		b.scanQuery = scanQuery;
		b.scanAcquire = scanAcquire;
		b.scanShow = scanShow;
		b.scanRelease = scanRelease;
		return b;
	}

	static bool readEntry(void *context, uint64_t address, uint64_t &entry) {
		const uint8_t *p = poolBytes(of(context), address, sizeof(entry));
		if (p)
			entry = *reinterpret_cast<const volatile uint64_t *>(p);
		return p != nullptr;
	}
};

bool RDNA4Compute::n48nRetire(uint64_t offset) {
	for (uint32_t i = 0; n48nViews && i < kViews; i++) {
		N48nView &v = n48nViews[i];

		if (v.memory && !v.freed && v.offset == offset) {
			v.freed = true;
			n48nSweep();
			return true;
		}
	}

	return false;
}

void RDNA4Compute::n48nSweep() {
	for (uint32_t i = 0; n48nViews && i < kViews; i++) {
		N48nView &v = n48nViews[i];

		if (!v.memory || !v.freed || v.memory->getRetainCount() > 1)
			continue;

		v.memory->release();
		heap.free(v.offset);
		v = N48nView {};
	}
}

// Called with the pool heap just made anew after a sleep: every buffer is gone, and memory a process still maps stays its.
void RDNA4Compute::n48nKeep() {
	for (uint32_t i = 0; n48nViews && i < kViews; i++) {
		N48nView &v = n48nViews[i];

		if (!v.memory)
			continue;

		v.freed = true;
		if (v.memory->getRetainCount() > 1 && heap.take(v.offset, v.bytes))
			continue;

		if (v.memory->getRetainCount() > 1)
			VLOG("pool memory at +0x%llx (%llu bytes) is still mapped by a process but could not be kept", v.offset, v.bytes);
		v.memory->release();
		v = N48nView {};
	}
}

// (rtLock held, from gfxPump) Held Vulkan submissions onto ring 0 while their client has fewer than debug.rdna4_n48ndepth there; true if
// any are left.
bool RDNA4Compute::n48nPump() {
	bool any = false;
	for (N48nState *s : n48n)
		any |= s && s->heldCount;
	if (!any)
		return false;
	(void)gcEnsureAwake(0xfffffff4u);   // GFXOFF: the wake rebuilds the gfx ring, so before this writes to it
	if (gfxClientReady() != kIOReturnSuccess)
		return true;
	bool left = false;
	for (N48nState *s : n48n)
		left |= s && n48nPumpOne(*s);
	return left;
}

// (rtLock held, GFX awake, the ring ready) One session's held submissions in; true if any are left
bool RDNA4Compute::n48nPumpOne(N48nState &s) {
	if (!s.heldCount)
		return false;
	N48nBackend::ringRetire(*this, s);
	while (s.heldCount && !(n48nDepth && s.ringUseCount >= n48nDepth)) {
		const N48nState::Held &h = s.held[s.heldHead];
		if (N48nBackend::emit(*this, s, h.ibs, h.count, h.sequence, &h) != N48N::kSuccess)
			break;
		s.heldHead = (s.heldHead + 1) % N48nState::kHeld;
		s.heldCount--;
	}
	return s.heldCount != 0;
}

bool RDNA4Compute::n48nAnyOnMes() const {
	for (const N48nState *s : n48n)
		if (s && s->mesSlot >= 0)
			return true;
	return false;
}

// A Vulkan session's PASID for MES: apart from the runtime's clients' (their slot + 1)
uint32_t RDNA4Compute::n48nPasid(const N48nState &s) const {
	for (uint32_t i = 0; i < kN48nSessions; i++)
		if (n48n[i] == &s)
			return 0x200 + i;
	return 0x2ff;   // (a closing session, out of the table)
}

/* (rtLock held, nothing of the session outstanding) Step M5a: the session's gfx work onto an MES queue of its own, as M4b's runtime clients:
 * the queue's pages and its fence page mapped at kN48nMesVa of its address space, then the queue added (low priority, so WindowServer's goes
 * first; a register shadow with debug.rdna4_n48nmes=2, which RADV's own preamble fills on each submission). False: it stays on ring 0. */
bool RDNA4Compute::n48nMesOn(N48nState &s) {
	uint32_t used = 0;
	int free = -1;
	for (uint32_t slot = 1; slot < kMesUqSlots; slot++) {   // (slot 0: M4a's test)
		used += mesSlotOwner[slot] != nullptr;
		if (free < 0 && mesSlotReady(slot))
			free = static_cast<int>(slot);
	}
	if (free < 0 || used >= static_cast<uint32_t>(__builtin_popcount(mesVmidMask))) {
		static uint32_t logged;
		if (logged++ < 4)
			VLOG("MES queue: none free (%u of %d VMIDs in use): ring 0", used, __builtin_popcount(mesVmidMask));
		return false;
	}
	const uint32_t slot = static_cast<uint32_t>(free), area = mesUqArea(slot);
	mesSlotClear(slot);
	const N48N::Backend be = N48nBackend::make(&s);
	const uint64_t root = s.client.root(), flags = GpuVm::kValid | GpuVm::kReadable | GpuVm::kWritable | GpuVm::kExecutable;
	auto map = [&](uint64_t va, uint32_t offset, uint64_t bytes) {
		return VmTree::map(be.tables, root, va, N48nBackend::poolPhysical(*this, offset), bytes / kPage, flags);
	};
	if (!map(kN48nMesVa, area, kMesUqMqd) ||   // ring, pointers, work area, fence, shadow
	    !map(kN48nMesVa + kMesUqMqd, kGfxTimelineOffset, GpuTimeline::kSlots * GpuTimeline::kSlotBytes) ||
	    !map(kN48nFenceVa, static_cast<uint32_t>(s.fencePage), kPage)) {
		VLOG("MES queue: mapping its pages failed: ring 0");
		return false;
	}
	N48nBackend::flush(&s);
	char name[16] = {};
	proc_selfname(name, sizeof(name));
	const MesQueueFor q { &s, n48nPasid(s), root, kN48nMesVa, n48nMes >= 2, 0 /* AMD_PRIORITY_LEVEL_LOW */, false, name };
	if (!mesQueueAddSlotLocked(q, slot))
		return false;
	s.mesSlot = static_cast<int8_t>(slot);
	s.mesDwords = 0;
	return true;
}

// (rtLock held, mesHaltLocked) Every Vulkan session's MES queue taken off, its work waited for first (up to 2 s): its next work goes to ring 0
void RDNA4Compute::n48nMesOff(const char *why) {
	for (N48nState *s : n48n) {
		if (!s || s->mesSlot < 0)
			continue;
		const uint32_t want = s->ringSequence;
		for (uint32_t ms = 0; ms < 2000 && static_cast<int32_t>(*poolDw(static_cast<uint32_t>(s->fencePage)) - want) < 0; ms++)
			IODelay(1000);
		N48nBackend::ringRetire(*this, *s);
		mesQueueRemoveSlotLocked(static_cast<uint32_t>(s->mesSlot), n48nPasid(*s), s->ringUseCount, why);
		s->mesSlot = -1;
	}
}

// The session's address space back: to the pool it was pinned from (rdna4-vmshared=2), else free for the runtime's clients. With rtLock.
void RDNA4Compute::n48nReleaseVmid(N48nState *s) {
	if (vmShared == 2) {
		uint32_t first = 0;
		vmPool.forget(reinterpret_cast<uintptr_t>(s), true, first);
	} else {
		vmidUsed[s->vmid] = false;
	}
}

RDNA4Compute::N48nState *RDNA4Compute::n48nOf(const void *owner) const {
	for (N48nState *s : n48n)
		if (s && s->owner == owner)
			return s;
	return nullptr;
}

// Whether a Vulkan client has work on the graphics ring that has not finished (its fence short of its last submission). rtLock held.
bool RDNA4Compute::n48nRingBusy() const {
	for (const N48nState *s : n48n)
		if (s && s->ringUseCount && static_cast<int32_t>(*poolDw(static_cast<uint32_t>(s->fencePage)) - s->ringSequence) < 0)
			return true;
	return false;
}

IOReturn RDNA4Compute::n48nOpen(const void *owner, task_t task) {
	if (!rtLock)
		return kIOReturnNotReady;
	Locked g(rtLock);
	// System memory needs the card to reach host pages, which the DMA setup established.
	if (!rtReady || powerSleeping || rtWedged || !poolCpu || !heap.size() || !dmaReady || !busMasterSet)
		return kIOReturnNotReady;
	uint32_t slot = 0;
	for (; slot < kN48nSessions && n48n[slot]; slot++) {}
	if (slot == kN48nSessions)
		return kIOReturnExclusiveAccess;
	if (!n48nViews) {
		n48nViews = static_cast<N48nView *>(IOMalloc(kViews * sizeof(N48nView)));
		if (!n48nViews)
			return kIOReturnNoMemory;
		bzero(n48nViews, kViews * sizeof(N48nView));
	}
	n48nSweep();
	auto *s = static_cast<N48nState *>(IOMalloc(sizeof(N48nState)));
	if (!s)
		return kIOReturnNoMemory;
	bzero(s, sizeof(*s));
	s->mesSlot = -1;
	s->task = task;
	uint32_t vmid = 8;
	if (vmShared == 2) {
		// The runtime hands address spaces out per job from its pool (vmPool, the default): one pinned for the session, never stolen,
		// given back at close (n48nReleaseVmid). Refused before, which left Vulkan shut on the accelerated desktop (2026-11-21).
		Vmid::Grant grant;
		if (vmPool.pin(reinterpret_cast<uintptr_t>(s), reinterpret_cast<uintptr_t>(s), 0, grant) != Vmid::Result::Ok) {
			IOFree(s, sizeof(*s));
			VLOG("open failed: no address space of the pool is free to pin");
			return kIOReturnNoResources;
		}
		vmid = grant.vmid;
	} else {
		// An address space no client of the runtime holds, picked as rtOpenShared picks: 8 when none is open.
		for (; vmid <= 15 && vmidUsed[vmid]; vmid++) {}
		if (vmid > 15) {
			IOFree(s, sizeof(*s));
			VLOG("open failed: all of the address spaces 8 to 15 are taken");
			return kIOReturnNoResources;
		}
	}
	s->compute = this;
	s->owner = owner;
	s->vmid = vmid;
	RtClient context {};
	context.vmid = vmid;
	const uint32_t gc = (static_cast<uint32_t>(sv.gcMajor) << 16) | (static_cast<uint32_t>(sv.gcMinor) << 8) | sv.gcRev;
	if (!heap.alloc(kPage, s->fencePage) || !s->client.open(N48nBackend::make(s), vmid, kBuild, gc) ||
	    !(context.rootPhys = s->client.root()) || !vmContextInit(context)) {
		VLOG("open failed: %s", s->client.root() ? "the address space's registers did not take" : "no page for the table");
		s->client.close();
		if (s->fencePage)
			heap.free(s->fencePage);
		n48nReleaseVmid(s);
		IOFree(s, sizeof(*s));
		return kIOReturnNoMemory;
	}
	N48nBackend::zero(*this, s->fencePage, kPage);
	if (vcnReady)
		(void)mmHubContextSet(vmid, s->client.root());   // the video queue's view of the same address space
	N48nBackend::flush(s);
	n48n[slot] = s;
	if (vmShared != 2)
		vmidUsed[vmid] = true;
	VLOG("client %u open: address space %u, table root at physical 0x%llx; %llu MiB of VRAM behind the BAR, %llu MiB past it",
	     slot, vmid, s->client.root(), heap.size() >> 20, devHeap.size() >> 20);
	return kIOReturnSuccess;
}

void RDNA4Compute::n48nClose(const void *owner) {
	if (!rtLock)
		return;
	Locked g(rtLock);
	N48nState *s = n48nOf(owner);
	if (!s)
		return;
	for (N48nState *&slot : n48n)
		if (slot == s)
			slot = nullptr;
	if (powerSleeping) {
		n48nDrop(s);       // the card is off: nothing to write to
		return;
	}
	// Its work first: that still needs the address space. Waited for with rtLock released between looks, as WAITSEQ is (n48nCall): a
	// job that never ends kept every other client's submission, WindowServer's too, waiting for up to N48N's 10 s (2026-11-29). The
	// session is out of the table already, so no other thread reaches it meanwhile.
	const uint32_t gen = bringupGen;
	uint32_t left;
	for (;;) {
		if (s->heldCount) {   // fed in here: out of the table, gfxPump no longer sees them
			(void)gcEnsureAwake(0xfffffff4u);
			if (gfxClientReady() == kIOReturnSuccess)
				(void)n48nPumpOne(*s);
		}
		if ((left = s->client.settle()) != N48N::kBusy || powerSleeping)
			break;
		IOLockUnlock(rtLock);
		IOSleep(1);
		IOLockLock(rtLock);
		if (bringupGen != gen)
			break;
	}
	if (powerSleeping || bringupGen != gen) {
		n48nDrop(s);       // the card went to sleep (or slept and woke, its memory made anew) meanwhile: nothing to write to
		return;
	}
	if (left != N48N::kSuccess)
		VLOG("client closes with work that did not finish");
	if (s->mesSlot >= 0)   // its MES queue off before its page table goes
		mesQueueRemoveSlotLocked(static_cast<uint32_t>(s->mesSlot), n48nPasid(*s), left == N48N::kSuccess ? 0 : 1, "vulkan client close");
	n48nRingDwords -= s->ringDwords;
	wr(IpDiscovery::HwGc, Reg { 0, static_cast<uint16_t>(GcCtx1Cntl.dword + s->vmid - 1) }, 0);   // the context goes off before its table does
	if (vcnReady)
		(void)mmHubContextSet(s->vmid, 0);
	n48nReleaseVmid(s);
	if (((rdGc(GcL2FaultStatusLo) >> 20) & 0xf) == s->vmid)
		gcFaultClear();                // a fault of this client's left in the hub would hide the next client's (vmJobFaulted)
	if (s->copyTestPage)
		heap.free(s->copyTestPage);
	s->client.close();
	heap.free(s->fencePage);
	IOFree(s, sizeof(N48nState));
	n48nSweep();
	VLOG("client closed: %llu MiB free behind the BAR, %llu MiB past it", heap.freeBytes() >> 20, devHeap.freeBytes() >> 20);
}

// Called with rtLock held, by the wake's cleanup before it makes the heaps anew: the VRAM and the table went with
// the card's power. Only the system memory is still someone's.
void RDNA4Compute::n48nDiscard() {
	for (N48nState *&s : n48n) {
		if (s)
			n48nDrop(s);
		s = nullptr;
	}
}

// sleepRestoreLocked, rtLock held, the kept heaps back (their page tables and buffers in them): each session's address space
// again. The pool forgot every pin at the wake's reset (vmPool.unbindAll), so a session may come back under another VMID; the
// client only reports it. Work on the ring at the sleep was dropped (gfxSleepDrain): its fence reads as reached.
void RDNA4Compute::n48nResume() {
	n48nRingDwords = 0;
	for (N48nState *&s : n48n) {
		if (!s)
			continue;
		s->ringDwords = 0;
		s->ringUseCount = 0;
		Vmid::Grant grant;           // only kept with rdna4-vmshared=2 (sleepSaveLocked)
		bool ok = vmPool.pin(reinterpret_cast<uintptr_t>(s), reinterpret_cast<uintptr_t>(s), 0, grant) == Vmid::Result::Ok;
		if (ok)
			s->vmid = grant.vmid;
		RtClient context {};
		context.vmid = s->vmid;
		context.rootPhys = s->client.root();
		ok = ok && vmContextInit(context);
		if (!ok) {
			VLOG("a client could not get its address space back after the sleep");
			n48nDrop(s);
			s = nullptr;
			continue;
		}
		*poolDw(static_cast<uint32_t>(s->fencePage)) = s->ringSequence;
		*poolDw(static_cast<uint32_t>(s->fencePage) + 8) = s->vcnSequence;
		*poolDw(static_cast<uint32_t>(s->fencePage) + 16) = s->jpegSequence;
		if (vcnReady)
			(void)mmHubContextSet(s->vmid, s->client.root());
		N48nBackend::flush(s);
		VLOG("client kept across the sleep: address space %u", s->vmid);
	}
}

// A session forgotten without writing to the card: its system memory freed, its address space given back.
void RDNA4Compute::n48nDrop(N48nState *s) {
	for (uint32_t h = 1; h < N48N_MAX_BOS; h++) {
		const N48N::Buffer *b = s->client.buffer(h);
		if (b && b->memory.system)
			N48nBackend::free(s, b->memory, b->bytes);
	}
	n48nRingDwords -= s->ringDwords;
	n48nReleaseVmid(s);
	IOFree(s, sizeof(N48nState));
	VLOG("client dropped: the card lost its memory; its calls answer \"not ready\" from here on");
}

IOReturn RDNA4Compute::n48nCall(const void *owner, uint32_t selector, IOExternalMethodArguments *a) {
	Locked g(rtLock);
	IOReturn r;
	N48nState *s = n48nOf(owner);
	if (!s || !rtReady || powerSleeping) {
		r = kIOReturnNotReady;
	} else if (a->structureInputDescriptor || a->structureOutputDescriptor) {
		r = kIOReturnBadArgument;          // nothing of this interface is large enough to arrive that way
	} else if (selector == RDNA4_VULKAN_SEL_COPY_TEST) {
		r = a->scalarInputCount == 3 && !a->scalarOutputCount && !a->structureInputSize && !a->structureOutputSize
			? n48nCopyTest(*s, a->scalarInput[0], a->scalarInput[1], a->scalarInput[2]) : kIOReturnBadArgument;
	} else if (selector == N48N_SEL_WAITSEQ && a->scalarInputCount == 3) {
		// Asked again and again with no time to wait, rtLock released between looks: a wait held the lock for up to its 2 s, and every
		// submission of every client, WindowServer's too, waited behind it (a JPEG job that never ended stalled the desktop, 2026-11-29).
		// Lost work is still found (N48N counts from the last progress, not from the call). The session is looked up again after each
		// sleep; once it is gone or the card is going to sleep, the last answer (busy) stands.
		const uint64_t limit = a->scalarInput[1] < N48N_WAIT_CAP_NS ? a->scalarInput[1] : N48N_WAIT_CAP_NS;
		uint64_t look[3] = { a->scalarInput[0], 0, a->scalarInput[2] };
		uint64_t start = 0, now = 0;
		absolutetime_to_nanoseconds(mach_absolute_time(), &start);
		for (;;) {
			uint32_t scalars = a->scalarOutputCount;
			size_t bytes = a->structureOutputSize;
			r = static_cast<IOReturn>(s->client.call(selector, look, 3, a->structureInput, a->structureInputSize, a->scalarOutput,
			                                         &scalars, a->structureOutput, &bytes));
			absolutetime_to_nanoseconds(mach_absolute_time(), &now);
			if (r != kIOReturnSuccess || scalars < 1 || !a->scalarOutput[0] || now - start >= limit)
				break;
			if (look[0] == N48N_SEQ_LAST && scalars >= 3)
				look[0] = a->scalarOutput[2];   // "the last emitted at entry", not work another thread submits meanwhile
			// The first 2 ms looked at every 25 us: the video engine's work and the copies of a picture take a millisecond or two each,
			// and a millisecond's sleep for each of a frame's waits held 4K HEVC at 80 frames/s (2026-12-02).
			const uint32_t gen = bringupGen;
			IOLockUnlock(rtLock);
			if (now - start < 2000000)
				IODelay(25);
			else
				IOSleep(1);
			IOLockLock(rtLock);
			if (n48nOf(owner) != s || !rtReady || powerSleeping || bringupGen != gen)
				break;
		}
		if (n48nOf(owner) == s)
			n48nSweep();
	} else {
		uint32_t scalars = a->scalarOutputCount;
		size_t bytes = a->structureOutputSize;
		r = static_cast<IOReturn>(s->client.call(selector, a->scalarInput, a->scalarInputCount, a->structureInput, a->structureInputSize,
		                                         a->scalarOutput, &scalars, a->structureOutput, &bytes));
		n48nSweep();
	}
	if (r != kIOReturnSuccess)
		a->scalarOutputCount = a->structureOutputSize = 0;
	return r;
}

// What IOConnectMapMemory64 maps for a buffer's handle. A process keeps such a mapping for as long as it likes, also
// after it freed the buffer: VRAM is mapped through a view (N48nView), whose memory goes back to the heap only once no
// mapping holds it. System memory stays wired while a mapping holds its descriptor, and the card no longer reaches it.
IOReturn RDNA4Compute::n48nMemory(const void *owner, uint32_t handle, IOMemoryDescriptor **memory) {
	Locked g(rtLock);
	const N48nState *s = n48nOf(owner);
	if (!s || !rtReady || powerSleeping)
		return kIOReturnNotReady;
	const N48N::Buffer *b = s->client.buffer(handle);
	if (!b)
		return kIOReturnNotFound;
	if (!b->memory.cpuVisible)
		return kIOReturnNotPermitted;
	if (b->memory.system) {
		*memory = reinterpret_cast<SystemMemory *>(b->memory.token)->memory;
		(*memory)->retain();
		return kIOReturnSuccess;
	}
	N48nView *view = nullptr;

	for (uint32_t i = 0; i < kViews && !view; i++)
		if (n48nViews[i].memory && !n48nViews[i].freed && n48nViews[i].offset == b->memory.token)
			view = &n48nViews[i];

	for (uint32_t i = 0; i < kViews && !view; i++) {
		if (n48nViews[i].memory)
			continue;

		// A range of its own, not a subrange of BAR0: a subrange's mappings are made of BAR0 and leave its count alone.
		IODeviceMemory *range = IODeviceMemory::withRange(sv.bar0Phys + pool.offset + b->memory.token, b->bytes);

		if (!range)
			return kIOReturnNoMemory;

		view = &n48nViews[i];
		*view = N48nView { range, b->memory.token, b->bytes, false };
	}

	if (!view)
		return kIOReturnNoResources;

	*memory = view->memory;
	(*memory)->retain();

	return kIOReturnSuccess;
}

// RDNA4_VULKAN_SEL_COPY_TEST. The kernel's copy queue stays in address space 0; the packet that starts a command
// buffer names the address space the buffer and its addresses are read in, which is how Linux runs a process's
// copy work (sdma_v7_0_ring_emit_ib). The command page is the kext's, mapped below the client's range.
IOReturn RDNA4Compute::n48nCopyTest(N48nState &s, uint64_t source, uint64_t destination, uint64_t bytes) {
	if (!bytes || bytes > RDNA4_VULKAN_COPY_TEST_MAX || ((source | destination | bytes) & (kPage - 1)))
		return kIOReturnBadArgument;
	// An address that is not mapped would stop the copy engine for the rest of the boot: look first.
	const uint64_t root = s.client.root(), low48 = (1ull << N48N::kVaBits) - 1;
	for (uint64_t at = 0; at < bytes; at += kPage) {
		uint64_t physical = 0, from = 0, to = 0;
		if (!GpuVm::walk(root, (source + at) & low48, N48nBackend::readEntry, &s, physical, from) ||
		    !GpuVm::walk(root, (destination + at) & low48, N48nBackend::readEntry, &s, physical, to) ||
		    !(from & GpuVm::kReadable) || !(to & GpuVm::kWritable))
			return kIOReturnBadArgument;
	}
	const N48N::Backend be = N48nBackend::make(&s);
	if (!s.copyTestPage) {
		uint64_t offset = 0;
		if (!heap.alloc(kPage, offset))
			return kIOReturnNoMemory;
		if (!VmTree::map(be.tables, root, kCopyTestVa, N48nBackend::poolPhysical(*this, offset), 1,
		                 GpuVm::kValid | GpuVm::kReadable | GpuVm::kWritable | GpuVm::kExecutable)) {
			heap.free(offset);
			return kIOReturnNoMemory;
		}
		s.copyTestPage = offset;
	}
	uint32_t copy[Sdma::kCopyDwords];
	Sdma::copyLinear(copy, source, destination, static_cast<uint32_t>(bytes));
	for (uint32_t i = 0; i < Sdma::kCopyDwords; i++)
		*poolDw(static_cast<uint32_t>(s.copyTestPage) + 4 * i) = copy[i];
	N48nBackend::flush(&s);

	uint32_t ring[7 + Sdma::kIndirectDwords] {};
	uint32_t n = Sdma::indirectPad(sdmaRing.wptr());
	n += Sdma::indirect(ring + n, kCopyTestVa, Sdma::kCopyDwords, s.vmid);
	if (!sdmaRun(ring, n, 2000)) {
		VLOG("copy test: the copy engine did not finish 0x%llx -> 0x%llx (%llu bytes) in address space %u", source,
		     destination, bytes, s.vmid);
		return kIOReturnNotResponding;
	}
	VLOG("copy test: 0x%llx -> 0x%llx, %llu bytes, in address space %u", source, destination, bytes, s.vmid);
	return kIOReturnSuccess;
}

// ---- the user client ---------------------------------------------------------------------------------------

class RDNA4VulkanClient : public IOUserClient {
	OSDeclareDefaultStructors(RDNA4VulkanClient)
public:
	RDNA4Compute *compute;
	IOReturn      opened;        // what the open came to, for newUserClient to hand to the caller
	bool          privileged;    // root: every call; else the console user (rdna4-client-policy): kLocalCalls only
	task_t        task;          // its process

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose() APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
	                        OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(RDNA4VulkanClient, IOUserClient)

bool RDNA4VulkanClient::start(IOService *provider) {
	auto *svc = OSDynamicCast(RDNA4ComputeService, provider) ?: gComputeService;   // (the accelerator: n48nClient)
	if (!svc || !svc->compute || !IOUserClient::start(provider)) {
		opened = kIOReturnNotReady;
		return false;
	}
	opened = svc->compute->n48nOpen(this, task);
	if (opened == kIOReturnSuccess)
		compute = svc->compute;
	return opened == kIOReturnSuccess;
}

// Also what IOUserClient::clientDied comes to, when the process goes without closing.
IOReturn RDNA4VulkanClient::clientClose() {
	if (compute)
		compute->n48nClose(this);
	compute = nullptr;
	terminate();
	return kIOReturnSuccess;
}

// No dispatch table: the engine checks each call's counts and sizes itself, exactly, as the interface states them.
// What the console user's client may call: its memory, its contexts and submissions in its own address space, GB_ADDR_CONFIG (all
// READREGS reads, n48n.cpp); not the display (scanout, mode trials) or the Metal nub, which stay root's.
static constexpr uint32_t kLocalCalls = 1u << N48N_SEL_HELLO | 1u << N48N_SEL_QUERYINFO | 1u << N48N_SEL_READREGS | 1u << N48N_SEL_BOCREATE |
                                        1u << N48N_SEL_BOFREE |
                                        1u << N48N_SEL_GEMVA | 1u << N48N_SEL_CTX | 1u << N48N_SEL_SUBMIT | 1u << N48N_SEL_WAITSEQ |
                                        1u << N48N_SEL_BO_IMPORT_HOST;

IOReturn RDNA4VulkanClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                           IOExternalMethodDispatch *, OSObject *, void *) {
	if (!privileged && (selector >= 32 || !(kLocalCalls >> selector & 1)))
		return kIOReturnNotPrivileged;
	if (!compute)
		return kIOReturnNotReady;
	compute->waitAwake();   // a call during a sleep waits for the wake (a refused submit's semaphore never signals: vkcube froze)
	return compute->n48nCall(this, selector, args);
}

IOReturn RDNA4VulkanClient::clientMemoryForType(UInt32 type, IOOptionBits *, IOMemoryDescriptor **memory) {
	return compute ? compute->n48nMemory(this, type, memory) : kIOReturnNotReady;
}

IOReturn RDNA4ComputeService::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                            IOUserClient **handler) {
#ifdef AMDRadeonRDNA4_PVGPU
	if (type == RDNA4_MTLC_TYPE)   // the Metal kernel translator (src/pvgpu.cpp)
		return translatorClient(this, owningTask, securityID, type, properties, handler);
#endif
	if (type != N48N_UC_TYPE)
		return IOService::newUserClient(owningTask, securityID, type, properties, handler);
	return n48nClient(this, owningTask, securityID, properties, handler);
}

// The N48N client, on the compute service or on our accelerator: a sandboxed process may open an IOAccelerator's clients only
// ((iokit-connection "IOAccelerator"); VideoToolbox's decoder service, where the VA driver runs RADV, was refused ours, 2026-11-29).
IOReturn n48nClient(IOService *provider, task_t owningTask, void *securityID, OSDictionary *properties, IOUserClient **handler) {
	// Root, or the console user as the runtime's clients (rdna4-client-policy; then only kLocalCalls, in an address space of its own):
	// Vulkan applications in windows on the accelerated desktop (docs/vulkan-port.md, "What a client may reach").
	const bool privileged = IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
	if (!privileged && !(localClientsAllowed() && IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeLocalUser) == kIOReturnSuccess))
		return kIOReturnNotPrivileged;
	auto *client = OSTypeAlloc(RDNA4VulkanClient);
	if (!client)
		return kIOReturnNoMemory;
	client->privileged = privileged;
	client->task = owningTask;
	if (!client->initWithTask(owningTask, securityID, N48N_UC_TYPE, properties) || !client->attach(provider)) {
		client->release();
		return kIOReturnNoResources;
	}
	if (!client->start(provider)) {
		const IOReturn why = client->opened;
		client->detach(provider);
		client->release();
		return why != kIOReturnSuccess ? why : kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}
