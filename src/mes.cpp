//
//  mes.cpp
//  AMDRadeonRDNA4
//
//  MES, the GC 12 scheduler firmware the PSP loads at every boot (docs/mes-plan.md). debug.rdna4_mes (compute.cpp mesStart) starts its
//  pipes; here its two pipes' queues and the API frames they take, as amdgpu's mes_v12_0.c sets them up, and halting it again. amdgpu's
//  own structures (src/amdgpu/v12_structs.h, src/amdgpu/mes_v12_api_def.h) lay the queue descriptor and the frames out, in this file only:
//  their names are global.
//

#include "compute.hpp"
#include "klog.hpp"

#include <IOKit/IOLib.h>
#include <stddef.h>
#include <string.h>

#include "amdgpu/mes_v12_api_def.h"
#include "amdgpu/v12_structs.h"

using namespace GfxReg;

#define CLOG(fmt, ...)  rdna4Log("AMDRadeonRDNA4: compute: " fmt "\n", ## __VA_ARGS__)

static_assert(sizeof(MESAPI_SET_HW_RESOURCES) == API_FRAME_SIZE_IN_DWORDS * 4, "an API frame is 64 dwords");
static_assert(sizeof(MESAPI_SET_HW_RESOURCES_1) == API_FRAME_SIZE_IN_DWORDS * 4, "an API frame is 64 dwords");
static_assert(sizeof(MESAPI__ADD_QUEUE) == API_FRAME_SIZE_IN_DWORDS * 4, "an API frame is 64 dwords");
static_assert(sizeof(MESAPI__QUERY_MES_STATUS) == API_FRAME_SIZE_IN_DWORDS * 4, "an API frame is 64 dwords");
static_assert(sizeof(MESAPI__REMOVE_QUEUE) == API_FRAME_SIZE_IN_DWORDS * 4, "an API frame is 64 dwords");
static_assert(sizeof(MESAPI__SUSPEND) == API_FRAME_SIZE_IN_DWORDS * 4 && sizeof(MESAPI__RESUME) == API_FRAME_SIZE_IN_DWORDS * 4,
              "an API frame is 64 dwords");
static_assert(offsetof(v12_gfx_mqd, cp_gfx_hqd_active) == 130 * 4 && offsetof(v12_gfx_mqd, fence_address_lo) == 510 * 4, "the gfx MQD as its header lays it out");
static_assert(offsetof(v12_compute_mqd, reserved_184) == 184 * 4, "the MQD's fields where the header's comments put them");
static_assert(offsetof(v12_compute_mqd, cp_hqd_quantum) == 135 * 4, "the MQD's fields where the header's comments put them");

namespace {
constexpr uint32_t kMesEopBytes = 2048;   // MES_EOP_SIZE

// order_base_2 of a power of two
uint32_t log2of(uint32_t v) {
	uint32_t n = 0;
	while ((1u << n) < v)
		n++;
	return n;
}
}

// (rtLock held) MES pipe `pipe`'s queue descriptor (queue 0 of me 3) into its area, as mes_v12_0_mqd_init describes it
void RDNA4Compute::mesMqdWrite(uint32_t pipe) {
	const uint32_t area = mesArea(pipe);
	const uint64_t ring = poolMc(area + kMesRing), mqdMc = poolMc(area + kMesMqd), eop = poolMc(area + kMesEop);
	const uint64_t rptr = poolMc(area + kMesRptr), wptr = poolMc(area + kMesWptr);

	v12_compute_mqd m {};
	m.header = 0xC0310800;
	m.compute_pipelinestat_enable = 1;
	m.compute_static_thread_mgmt_se0 = m.compute_static_thread_mgmt_se1 = 0xffffffff;
	m.compute_static_thread_mgmt_se2 = m.compute_static_thread_mgmt_se3 = 0xffffffff;
	m.compute_misc_reserved = 7;
	m.cp_hqd_eop_base_addr_lo = static_cast<uint32_t>(eop >> 8);
	m.cp_hqd_eop_base_addr_hi = static_cast<uint32_t>(eop >> 40);
	m.cp_hqd_eop_control = (0x00000006u & ~0x3fu) | (log2of(kMesEopBytes / 4) - 1);   // EOP_SIZE: 2^(n+1) dwords
	m.cp_mqd_base_addr_lo = static_cast<uint32_t>(mqdMc) & 0xfffffffc;
	m.cp_mqd_base_addr_hi = static_cast<uint32_t>(mqdMc >> 32);
	m.cp_mqd_control = 0x00000100;   // VMID 0
	m.cp_hqd_pq_base_lo = static_cast<uint32_t>(ring >> 8);
	m.cp_hqd_pq_base_hi = static_cast<uint32_t>(ring >> 40);
	m.cp_hqd_pq_rptr_report_addr_lo = static_cast<uint32_t>(rptr) & 0xfffffffc;
	m.cp_hqd_pq_rptr_report_addr_hi = static_cast<uint32_t>(rptr >> 32) & 0xffff;
	m.cp_hqd_pq_wptr_poll_addr_lo = static_cast<uint32_t>(wptr) & 0xfffffff8;
	m.cp_hqd_pq_wptr_poll_addr_hi = static_cast<uint32_t>(wptr >> 32) & 0xffff;
	// PQ_CONTROL from its default: QUEUE_SIZE, RPTR_BLOCK_SIZE 0 (amdgpu's value, shifted twice, masks to 0), UNORD_DISPATCH, PRIV_STATE,
	// KMD_QUEUE, NO_UPDATE_RPTR
	m.cp_hqd_pq_control = (0x00308509u & ~0x3fu & ~0x3f00u & ~(1u << 29)) | (log2of(kMesRingSize / 4) - 1) | (1u << 27) | (1u << 28) |
	                      (1u << 30) | (1u << 31);
	m.cp_hqd_pq_doorbell_control = ((kMesDoorbellDword[pipe] << 2) & 0x0ffffffc) | (1u << 30);
	m.cp_hqd_vmid = 0;
	m.cp_hqd_active = 1;
	m.cp_hqd_persistent_state = (0x0be05501u & ~0x3ff00u) | (0x55u << 8);   // PRELOAD_SIZE 0x55
	m.cp_hqd_ib_control = 0x00300000;
	m.cp_hqd_iq_timer = 0;
	m.cp_hqd_quantum = 0;
	m.reserved_184 = 1u << 15;   // CP_HQD_GFX_CONTROL.DB_UPDATED_MSG_EN: unmapped doorbells handled
	m.cp_hqd_pq_rptr = static_cast<uint32_t>(mesWptr[pipe] % (kMesRingSize / 4));   // (where this boot's earlier start left the ring)
	m.cp_hqd_pq_wptr_lo = static_cast<uint32_t>(mesWptr[pipe]);
	m.cp_hqd_pq_wptr_hi = static_cast<uint32_t>(mesWptr[pipe] >> 32);

	const uint32_t *dw = reinterpret_cast<const uint32_t *>(&m);
	for (size_t i = 0; i < sizeof(m) / 4; i++)
		poolDw(area + kMesMqd)[i] = dw[i];
	flushHdp();
}

/*
 * (rtLock held, MES started with RLC_CP_SCHEDULERS naming its pipe 1) Step M2: MES's KIQ queue (me 3, pipe 1, queue 0) as
 * mes_v12_0_queue_init_register writes it, then SET_HW_RESOURCES and SET_HW_RESOURCES_1 on it.
 */
bool RDNA4Compute::mesKiqStartLocked() {
	for (uint32_t off = kMesOffset; off < mesArea(0) + kMesPipeBytes; off += 4)   // both pipes' areas and the API fence
		*poolDw(off) = 0;
	// Each ring goes on from where its queue's read pointer is: it outlives a halt (a restart that began again at 0 was never answered),
	// and it is 0 again after GFXOFF powered the GC down in between (one that went on from where the last run left was not answered
	// either; 2026-12-02). The write pointers the queues poll say the same, so the rings look empty.
	for (uint32_t pipe = 0; pipe < 2; pipe++) {
		grbmSelect(3, pipe, 0, 0);
		const uint32_t rptr = rdGc(CpHqdPqRptr);
		grbmSelect(0, 0, 0, 0);
		if (mesWptr[pipe] != rptr)
			CLOG("mes: pipe %u's queue read pointer 0x%x, ours 0x%llx: going on from its", pipe, rptr,
			     static_cast<unsigned long long>(mesWptr[pipe]));
		mesWptr[pipe] = rptr;
		*reinterpret_cast<volatile uint64_t *>(poolDw(mesArea(pipe) + kMesWptr)) = rptr;
	}
	mesMqdWrite(1);

	const volatile v12_compute_mqd &m = *reinterpret_cast<const volatile v12_compute_mqd *>(poolDw(mesArea(1) + kMesMqd));

	// mes_v12_0_queue_init_register, in its order
	grbmSelect(3, 1, 0, 0);
	wr(IpDiscovery::HwGc, CpHqdVmid, 0);
	wr(IpDiscovery::HwGc, CpHqdPqDoorbell, rdGc(CpHqdPqDoorbell) & ~(1u << 30));
	wr(IpDiscovery::HwGc, CpMqdBaseAddr, m.cp_mqd_base_addr_lo);
	wr(IpDiscovery::HwGc, CpMqdBaseAddrHi, m.cp_mqd_base_addr_hi);
	wr(IpDiscovery::HwGc, CpMqdControl, 0);
	wr(IpDiscovery::HwGc, CpHqdPqBase, m.cp_hqd_pq_base_lo);
	wr(IpDiscovery::HwGc, CpHqdPqBaseHi, m.cp_hqd_pq_base_hi);
	wr(IpDiscovery::HwGc, CpHqdPqRptrReport, m.cp_hqd_pq_rptr_report_addr_lo);
	wr(IpDiscovery::HwGc, CpHqdPqRptrReportHi, m.cp_hqd_pq_rptr_report_addr_hi);
	wr(IpDiscovery::HwGc, CpHqdPqControl, m.cp_hqd_pq_control);
	wr(IpDiscovery::HwGc, CpHqdPqWptrPoll, m.cp_hqd_pq_wptr_poll_addr_lo);
	wr(IpDiscovery::HwGc, CpHqdPqWptrPollHi, m.cp_hqd_pq_wptr_poll_addr_hi);
	wr(IpDiscovery::HwGc, CpHqdPqDoorbell, m.cp_hqd_pq_doorbell_control);
	wr(IpDiscovery::HwGc, CpHqdPersistent, m.cp_hqd_persistent_state);
	wr(IpDiscovery::HwGc, CpHqdActive, m.cp_hqd_active);
	const uint32_t active = rdGc(CpHqdActive);
	mesVersion[1] = rdGc(CpMesGp3Lo);
	grbmSelect(0, 0, 0, 0);
	mesKiqUp = (active & 1) != 0;

	CLOG("mes: KIQ queue (me 3 pipe 1): ACTIVE 0x%x, firmware version 0x%x (CP_MES_GP3_LO), ring MC 0x%llx, doorbell 0x%x", active,
	     mesVersion[1], static_cast<unsigned long long>(poolMc(mesArea(1) + kMesRing)), kMesDoorbellDword[1]);

	return mesKiqUp && mesHwResourcesLocked(1);
}

/*
 * (rtLock held, MES's KIQ up) Step M3, mes_v12_0_hw_init's scheduler half with unified MES: the scheduler pipe's queue (me 3, pipe 0,
 * queue 0) mapped by the KIQ (ADD_QUEUE with map_legacy_kq, as mes_v12_0_map_legacy_queue keeps the scheduler queue on the KIQ pipe), its
 * firmware version, SET_HW_RESOURCES(_1) on it, QUERY_SCHEDULER_STATUS. Left out: unmapped-doorbell handling (CP_UNMAPPED_DOORBELL: a
 * doorbell no HQD catches goes to MES; nothing MES runs needs it yet) and the aggregated doorbells' registers (CP_HQD_GFX_CONTROL of queue
 * 0 is ring 0's), both for user queues (M4).
 */
bool RDNA4Compute::mesSchedStartLocked() {
	/* mes_v12_0_enable_unmapped_doorbell_handling, before the scheduler queue as mes_v12_0_hw_init: a doorbell of a queue MES has unmapped
	 * (an idle one) goes to MES, which maps it again. Without, such a client's IB was never run (Finder, 2026-12-02). PROC_LSB 0xd as
	 * amdgpu sets it. */
	mesUnmappedDoorbellBefore = rdGc(CpUnmappedDoorbell);
	mesUnmappedDoorbellTaken = true;
	wr(IpDiscovery::HwGc, CpUnmappedDoorbell, (mesUnmappedDoorbellBefore & ~0x1f00u) | (0xdu << 8) | 1u);
	mesMqdWrite(0);

	MESAPI__ADD_QUEUE q;
	memset(&q, 0, sizeof(q));
	q.header.type = MES_API_TYPE_SCHEDULER;
	q.header.opcode = MES_SCH_API_ADD_QUEUE;
	q.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	q.pipe_id = 0;
	q.queue_id = 0;
	q.doorbell_offset = kMesDoorbellDword[0];
	q.mqd_addr = poolMc(mesArea(0) + kMesMqd);
	q.wptr_addr = poolMc(mesArea(0) + kMesWptr);
	q.queue_type = MES_QUEUE_TYPE_SCHQ;
	q.map_legacy_kq = 1;

	if (!mesApiLocked(1, &q, sizeof(q), offsetof(MESAPI__ADD_QUEUE, api_status), "ADD_QUEUE (scheduler queue)"))
		return false;

	grbmSelect(3, 0, 0, 0);
	const uint32_t active = rdGc(CpHqdActive), rptr = rdGc(CpHqdPqRptr), wptr = rdGc(CpHqdPqWptrLo);
	mesVersion[0] = rdGc(CpMesGp3Lo);
	grbmSelect(0, 0, 0, 0);
	mesSchedUp = (active & 1) != 0;

	CLOG("mes: scheduler queue (me 3 pipe 0): ACTIVE 0x%x, firmware version 0x%x, ring MC 0x%llx, doorbell 0x%x, RPTR 0x%x WPTR 0x%x (ours "
	     "0x%llx)", active, mesVersion[0], static_cast<unsigned long long>(poolMc(mesArea(0) + kMesRing)), kMesDoorbellDword[0], rptr, wptr,
	     static_cast<unsigned long long>(mesWptr[0]));
	if (!mesSchedUp || !mesHwResourcesLocked(0))
		return false;

	MESAPI__QUERY_MES_STATUS st;
	memset(&st, 0, sizeof(st));
	st.header.type = MES_API_TYPE_SCHEDULER;
	st.header.opcode = MES_SCH_API_QUERY_SCHEDULER_STATUS;
	st.header.dwsize = API_FRAME_SIZE_IN_DWORDS;

	return mesApiLocked(0, &st, sizeof(st), offsetof(MESAPI__QUERY_MES_STATUS, api_status), "QUERY_SCHEDULER_STATUS");
}

/*
 * (rtLock held) mes_v12_0_set_hw_resources and _1 for one pipe. The scheduler pipe (0) also gets what it may schedule on, only what the
 * kext does not use: gfx queues 2-7 (ring 0 is queue 0, debug.rdna4_gfxq1 queue 1), no compute queue (the boot queue, the self-tests' and
 * the two shared queues hold most of the MEC's 2 x 4; amdgpu's mask would be 0xc), no SDMA queue (the kext's present copies and the
 * DMA engine use both), only the VMID pinned for MES (mesVmidMask, M4; none before: the pool hands out 1-15), GDS 0 (GFX 12 has none;
 * amdgpu sets no gds_size for it). The aggregated
 * doorbells point at dwords past every kernel doorbell here, as amdgpu's do (db_start_dw_offset + 2 i); nothing programs them yet.
 */
bool RDNA4Compute::mesHwResourcesLocked(uint32_t pipe) {
	IpDiscovery::IpEntry gc {}, mmhub {}, osssys {};
	(void)env.disc->findIp(IpDiscovery::HwGc, 0, gc);
	(void)env.disc->findIp(IpDiscovery::HwMmhub, 0, mmhub);
	(void)env.disc->findIp(IpDiscovery::HwOsssys, 0, osssys);
	const uint32_t version = mesVersion[pipe] & 0xfff;   // AMDGPU_MES_VERSION_MASK
	const uint32_t area = mesArea(pipe);

	MESAPI_SET_HW_RESOURCES r;
	memset(&r, 0, sizeof(r));
	r.header.type = MES_API_TYPE_SCHEDULER;
	r.header.opcode = MES_SCH_API_SET_HW_RSRC;
	r.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	if (pipe == 0) {
		r.gfx_hqd_mask[0] = 0xfc;
		r.vmid_mask_gfxhub = mesVmidMask;
		for (uint32_t i = 0; i < AMD_PRIORITY_NUM_LEVELS; i++)
			r.aggregated_doorbells[i] = 0x400 + 2 * i;
	}
	r.g_sch_ctx_gpu_mc_ptr = poolMc(area + kMesSchCtx);
	r.query_status_fence_gpu_mc_ptr = poolMc(area + kMesQueryFence);
	for (int i = 0; i < 5; i++) {
		r.gc_base[i] = i < gc.numBases ? gc.bases[i] : 0;
		r.mmhub_base[i] = i < mmhub.numBases ? mmhub.bases[i] : 0;
		r.osssys_base[i] = i < osssys.numBases ? osssys.bases[i] : 0;
	}
	r.disable_reset = 1;
	r.disable_mes_log = 1;
	r.use_different_vmid_compute = 1;
	r.enable_reg_active_poll = 1;
	r.enable_level_process_quantum_check = 1;
	r.oversubscription_timer = version < 0x8b ? 0 : 50;
	r.unmapped_doorbell_handling = 2;

	if (!mesApiLocked(pipe, &r, sizeof(r), offsetof(MESAPI_SET_HW_RESOURCES, api_status), "SET_HW_RESOURCES"))
		return false;
	if (pipe == 0 && version < 0x4b)   // (the scheduler pipe takes _1 from 0x4b on; the KIQ always, as amdgpu sends it)
		return true;

	MESAPI_SET_HW_RESOURCES_1 r1;
	memset(&r1, 0, sizeof(r1));
	r1.header.type = MES_API_TYPE_SCHEDULER;
	r1.header.opcode = MES_SCH_API_SET_HW_RSRC_1;
	r1.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	r1.mes_kiq_unmap_timeout = 0xa;
	r1.cleaner_shader_fence_mc_addr = poolMc(area + kMesResource1);

	return mesApiLocked(pipe, &r1, sizeof(r1), offsetof(MESAPI_SET_HW_RESOURCES_1, api_status), "SET_HW_RESOURCES_1");
}

/*
 * (rtLock held, MES's scheduler up with mesVmidMask) A gfx queue for client `c` in slot `slot`, added through MES as amdgpu adds user
 * queues (mes_userq_mqd_create, gfx_v12_0_gfx_mqd_init, mes_userq_map -> mes_v12_0_add_hw_queue): the ring, its read and write pointers,
 * the firmware work area, a fence page, the register shadow and the timeline's stamps mapped into the client's VA, the MQD and the process
 * and gang contexts in the pool (MES and the CP read them by MC address). MES gives the queue a VMID of its mask and the client's page table.
 */
bool RDNA4Compute::mesQueueAddLocked(RtClient &c, uint32_t slot) {
	if (!mesSlotReady(slot) || !hasTables(c))
		return false;
	mesSlotClear(slot);
	const uint32_t area = mesUqArea(slot);
	const uint64_t va = vaTake(c, kMesUqVaBytes);
	if (!va || !vmMap(c, va + kMesUqRing, poolMc(area + kMesUqRing), kMesUqRingSize, true) ||
	    !vmMap(c, va + kMesUqRptr, poolMc(area + kMesUqRptr), kMesUqMqd - kMesUqRptr, false) ||   // pointers, work area, fence, shadow
	    !vmMap(c, va + kMesUqMqd, poolMc(kGfxTimelineOffset), GpuTimeline::kSlots * GpuTimeline::kSlotBytes, false)) {
		CLOG("mes: queue slot %u: mapping its pages into the client failed", slot);
		return false;
	}
	// The gfx pipe's own arbitration between its queues (amdgpu sets 1 for its high-priority gfx ring): MES's priority level alone did not
	// let a client's queue go before WindowServer's work that came later (2026-12-02). Always give WindowServer high MES + HQD priority
	// so heavy app workloads (e.g. Chrome/Skia) cannot starve desktop compositing.
	const bool windowServer = c.gfxQueue == 0 && !c.gfxIsKernel;
	MesQueueFor q { c.owner, c.pasid, c.rootPhys, va, mesShadow != 0,
	                windowServer ? static_cast<uint8_t>(AMD_PRIORITY_LEVEL_HIGH) : mesAppPriority,
	                windowServer ? true : mesAppPriority >= AMD_PRIORITY_LEVEL_HIGH, c.proc[0] ? c.proc : "?" };
	if (!mesQueueAddSlotLocked(q, slot))
		return false;
	c.mesSlot = static_cast<int8_t>(slot);
	c.mesVa = va;
	c.mesWptrDw = 0;
	c.mesTlbSeq = c.tlbSeq;
	return true;
}

// (rtLock held) Whether slot `slot` can take a queue now
bool RDNA4Compute::mesSlotReady(uint32_t slot) const {
	return slot < kMesUqSlots && !mesSlotOwner[slot] && mesVmidMask && mesSchedUp;
}

// (rtLock held) The slot's pages zeroed before a queue is made in them
void RDNA4Compute::mesSlotClear(uint32_t slot) {
	const uint32_t area = mesUqArea(slot);
	for (uint32_t off = 0; off < kMesUqStride; off += 4)
		*poolDw(area + off) = 0;
	flushHdp();
}

/* (rtLock held) The queue in slot `slot` for `q`, its pages already mapped at q.va in q's address space (mesSlotClear first): the MQD
 * and ADD_QUEUE. */
bool RDNA4Compute::mesQueueAddSlotLocked(const MesQueueFor &q, uint32_t slot) {
	constexpr uint32_t kShadowBytes = 73728;   // MQD_SHADOW_BASE_SIZE
	static_assert(kMesUqMqd - kMesUqShadow >= kShadowBytes, "the register shadow fits its slot");
	if (!mesSlotReady(slot))
		return false;
	const uint32_t area = mesUqArea(slot), db = kMesUqDoorbellDword + 2 * slot;
	const uint64_t va = q.va;
	const uint64_t ringVa = va, rptrVa = va + kMesUqRptr, wptrVa = rptrVa + 0x40, csaVa = va + kMesUqCsa, fenceVa = va + kMesUqFence;
	const uint64_t shadowVa = va + kMesUqShadow;

	// gfx_v12_0_gfx_mqd_init for a user queue (kernel_queue false: RB_NON_PRIV, no KMD_QUEUE)
	const uint64_t mqdMc = poolMc(area + kMesUqMqd);
	uint32_t bufsz = 0;
	while ((4u << (bufsz + 1)) < kMesUqRingSize)
		bufsz++;

	v12_gfx_mqd m {};
	m.cp_mqd_base_addr = static_cast<uint32_t>(mqdMc) & 0xfffffffc;
	m.cp_mqd_base_addr_hi = static_cast<uint32_t>(mqdMc >> 32);
	m.cp_gfx_mqd_control = 0x100;          // PRIV_STATE 1, VMID 0, CACHE_POLICY 0
	m.cp_gfx_hqd_vmid = 0;
	m.cp_gfx_hqd_queue_priority = q.hqdHigh ? 1 : 0;
	m.cp_gfx_hqd_quantum = mesQuantum ? (static_cast<uint32_t>(mesQuantum) << 8) | 1u : 0;   // QUANTUM_EN, DURATION (10 the default)
	m.cp_gfx_hqd_base = static_cast<uint32_t>(ringVa >> 8);
	m.cp_gfx_hqd_base_hi = static_cast<uint32_t>(ringVa >> 40);
	m.cp_gfx_hqd_rptr_addr = static_cast<uint32_t>(rptrVa) & 0xfffffffc;
	m.cp_gfx_hqd_rptr_addr_hi = static_cast<uint32_t>(rptrVa >> 32) & 0xffff;
	m.cp_rb_wptr_poll_addr_lo = static_cast<uint32_t>(wptrVa) & 0xfffffffc;
	m.cp_rb_wptr_poll_addr_hi = static_cast<uint32_t>(wptrVa >> 32) & 0xffff;
	m.cp_gfx_hqd_cntl = 0x00f00000u | bufsz | ((bufsz - 2) << 8) | (1u << 15);   // default, RB_BUFSZ, RB_BLKSZ, RB_NON_PRIV
	m.cp_rb_doorbell_control = ((db << 2) & 0x0ffffffc) | kCpRbDoorbellEn;
	m.cp_gfx_hqd_rptr = 0;
	m.cp_gfx_hqd_active = 1;
	// The register shadow (debug.rdna4_messhadow): what the CP saves a preempted queue's registers to and loads them from. Off by default:
	// the queue then runs on the state the pipe holds, as amdgpu's kernel gfx queues do and as the clients' IBs do on ring 0. Its first run
	// on the card hung Finder's first IB, but without INHERIT_VMID, which alone faulted kitty's (2026-12-02).
	if (q.shadow) {
		m.shadow_base_lo = static_cast<uint32_t>(shadowVa);
		m.shadow_base_hi = static_cast<uint32_t>(shadowVa >> 32);
	}
	m.fw_work_area_base_lo = static_cast<uint32_t>(csaVa);
	m.fw_work_area_base_hi = static_cast<uint32_t>(csaVa >> 32);
	m.fence_address_lo = static_cast<uint32_t>(fenceVa + 0x100);
	m.fence_address_hi = static_cast<uint32_t>((fenceVa + 0x100) >> 32);

	const uint32_t *dw = reinterpret_cast<const uint32_t *>(&m);
	for (size_t i = 0; i < sizeof(m) / 4; i++)
		poolDw(area + kMesUqMqd)[i] = dw[i];
	flushHdp();

	// mes_userq_map -> mes_v12_0_add_hw_queue
	MESAPI__ADD_QUEUE a;
	memset(&a, 0, sizeof(a));
	a.header.type = MES_API_TYPE_SCHEDULER;
	a.header.opcode = MES_SCH_API_ADD_QUEUE;
	a.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	a.process_id = q.pasid;
	a.page_table_base_addr = GpuVm::encodePde(q.rootPhys, GpuVm::kValid, 0);
	a.process_va_start = 0;
	a.process_va_end = (GpuVm::kVaEnd >> 12) - 1;
	a.process_quantum = 100000;   // 10 ms, as amdgpu
	a.process_context_addr = poolMc(area + kMesUqProcCtx);
	a.gang_quantum = 10000;       // 1 ms
	a.gang_context_addr = poolMc(area + kMesUqGangCtx);
	a.inprocess_gang_priority = static_cast<MES_AMD_PRIORITY_LEVEL>(q.priority);
	a.gang_global_priority_level = static_cast<MES_AMD_PRIORITY_LEVEL>(q.priority);
	a.doorbell_offset = db;
	a.mqd_addr = mqdMc;
	a.wptr_addr = poolMc(area + kMesUqRptr + 0x40);   // the write pointer's MC address (MES API 2 on)
	a.queue_type = MES_QUEUE_TYPE_GFX;
	a.vm_context_cntl = vmContextCntl();
	a.gds_size = kMesUqRingSize >> 2;                 // (the queue size, which amdgpu passes here)

	if (!mesApiLocked(0, &a, sizeof(a), offsetof(MESAPI__ADD_QUEUE, api_status), "ADD_QUEUE (gfx queue)"))
		return false;

	mesSlotOwner[slot] = q.owner;
	mesRing[slot].init(poolDw(area + kMesUqRing), ringVa, kMesUqRingSize);
	mesTlbFlushLocked();   // (what another process left in MES's VMIDs' TLBs: gone before this one's first IB)
	CLOG("mes: gfx queue slot %u for PASID %u (%s): doorbell 0x%x, its VA 0x%llx, priority %u%s%s", slot, q.pasid, q.name, db,
	     static_cast<unsigned long long>(va), static_cast<unsigned>(q.priority), q.hqdHigh ? ", high-HQD" : "",
	     q.shadow ? ", register shadow" : "");
	return true;
}

// (rtLock held) The client's gfx queue taken off MES (mes_userq_unmap -> mes_v12_0_remove_hw_queue): its IBs were drained by the caller
void RDNA4Compute::mesQueueRemoveLocked(RtClient &c, const char *why) {
	if (c.mesSlot < 0)
		return;
	mesQueueRemoveSlotLocked(static_cast<uint32_t>(c.mesSlot), c.pasid, c.gfxOutstanding, why);
	c.mesSlot = -1;
}

// (rtLock held) The queue in slot `slot` (PASID `pasid`, `outstanding` IBs not finished: for the log) taken off MES
void RDNA4Compute::mesQueueRemoveSlotLocked(uint32_t slot, uint32_t pasid, uint32_t outstanding, const char *why) {
	const uint32_t area = mesUqArea(slot);
	bool removed = false;

	auto remove = [&](bool afterReset) {
		MESAPI__REMOVE_QUEUE r;
		memset(&r, 0, sizeof(r));
		r.header.type = MES_API_TYPE_SCHEDULER;
		r.header.opcode = MES_SCH_API_REMOVE_QUEUE;
		r.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
		r.doorbell_offset = kMesUqDoorbellDword + 2 * slot;
		r.gang_context_addr = poolMc(area + kMesUqGangCtx);
		r.queue_type = MES_QUEUE_TYPE_GFX;
		r.remove_queue_after_reset = afterReset && (mesVersion[0] & 0xfff) >= 0x5a;
		return mesApiLocked(0, &r, sizeof(r), offsetof(MESAPI__REMOVE_QUEUE, api_status), "REMOVE_QUEUE (gfx queue)");
	};
	if (mesSchedUp)
		removed = remove(false);
	if (mesSchedUp && !removed) {
		/* A queue MES cannot take off (its work hangs, so it does not preempt) is reset first, as amdgpu_gfx_reset_mes_gfx does for a user
		 * queue: MES's gangs suspended, the queue's HQD reset by MMIO (mes_v12_0_reset_queue_mmio; MES's RESET API answered an error here),
		 * MES resumed, then REMOVE_QUEUE. A hung queue holds the whole gfx pipe, ring 0 too (2026-12-02). */
		auto gangs = [&](bool suspend) {
			if (suspend) {
				MESAPI__SUSPEND f;
				memset(&f, 0, sizeof(f));
				f.header.type = MES_API_TYPE_SCHEDULER;
				f.header.opcode = MES_SCH_API_SUSPEND;
				f.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
				f.suspend_all_gangs = 1;
				return mesApiLocked(0, &f, sizeof(f), offsetof(MESAPI__SUSPEND, api_status), "SUSPEND (all gangs)");
			}
			MESAPI__RESUME f;
			memset(&f, 0, sizeof(f));
			f.header.type = MES_API_TYPE_SCHEDULER;
			f.header.opcode = MES_SCH_API_RESUME;
			f.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
			f.resume_all_gangs = 1;
			return mesApiLocked(0, &f, sizeof(f), offsetof(MESAPI__RESUME, api_status), "RESUME (all gangs)");
		};
		const bool suspended = gangs(true);
		const bool reset = mesQueueResetMmioLocked(kMesUqDoorbellDword + 2 * slot);
		const bool resumed = gangs(false);
		CLOG("mes: gfx queue slot %u hung: gangs %s, queue %s, gangs %s", slot, suspended ? "suspended" : "NOT suspended",
		     reset ? "reset" : "NOT reset", resumed ? "resumed" : "NOT resumed");
		if (reset)
			removed = remove(true);
	}
	CLOG("mes: gfx queue slot %u of PASID %u off MES (%s): %s, %u IB(s) still outstanding", slot, pasid, why,
	     removed ? "removed" : "NOT removed", outstanding);

	mesSlotOwner[slot] = nullptr;
}

/*
 * (rtLock held, MES's gangs suspended) The gfx HQD whose doorbell is `db` reset by MMIO, as mes_v12_0_reset_queue_mmio does for a user
 * queue: found by its doorbell (gfx_v12_0_detect_hung_queue), then with the RLC in safe mode and the CP's GRBM_GFX_INDEX mutex held,
 * CP_VMID_RESET names its VMID and the queue itself (PIPE0_QUEUES; the VMID alone ended hung compute shaders on ring 0 but never a hung
 * draw), and the HQD goes inactive. True when it did, or no HQD holds the queue (nothing to reset).
 */
bool RDNA4Compute::mesQueueResetMmioLocked(uint32_t db) {
	int hq = -1;
	for (uint32_t q = 0; q < 8 && hq < 0; q++) {
		grbmSelect(0, 0, q, 0);
		const uint32_t dbc = rdGc(CpRbDoorbellControl);
		if ((dbc & kCpRbDoorbellEn) && ((dbc & 0x0ffffffc) >> 2) == db)
			hq = static_cast<int>(q);
	}
	grbmSelect(0, 0, 0, 0);
	if (hq < 0) {
		CLOG("mes: queue reset: no gfx HQD holds doorbell 0x%x", db);
		return true;
	}

	const bool safe = rlcSafeMode(true);
	bool mutex = false;
	for (uint32_t us = 0; us < 10000 && !mutex; us++) {
		wr(IpDiscovery::HwGc, CpGfxIndexMutex, 1u | (4u << 1));   // REQUEST, CLIENTID 4 (as amdgpu)
		mutex = rdGc(CpGfxIndexMutex) == (1u | (4u << 1));
		if (!mutex)
			IODelay(1);
	}
	grbmSelect(0, 0, static_cast<uint32_t>(hq), 0);
	const uint32_t vmid = rdGc(CpGfxHqdVmid) & 0xf, index = rdGc(GrbmGfxIndex);
	wr(IpDiscovery::HwGc, GrbmGfxIndex, 1u << 31);   // SE_BROADCAST_WRITES
	wr(IpDiscovery::HwGc, CpVmidReset, (1u << vmid) | (1u << (16 + hq)));
	wr(IpDiscovery::HwGc, GrbmGfxIndex, index);
	grbmSelect(0, 0, 0, 0);
	wr(IpDiscovery::HwGc, CpGfxIndexMutex, 4u << 1);   // released

	grbmSelect(0, 0, static_cast<uint32_t>(hq), 0);
	uint32_t us = 0;
	for (; us < 100000 && (rdGc(CpGfxHqdActive) & 1); us += 10)
		IODelay(10);
	const uint32_t active = rdGc(CpGfxHqdActive), vr = rdGc(CpVmidReset);
	grbmSelect(0, 0, 0, 0);
	if (safe)
		(void)rlcSafeMode(false);

	CLOG("mes: queue reset: gfx HQD %d (VMID %u, doorbell 0x%x)%s%s: ACTIVE 0x%x after %u us, CP_VMID_RESET 0x%08x", hq, vmid, db,
	     safe ? "" : ", RLC NOT in safe mode", mutex ? "" : ", index mutex NOT held", active, us, vr);
	return !(active & 1);
}

// (rtLock held) The client's queue's new write pointer to where the CP polls it, then its doorbell
void RDNA4Compute::mesQueueKickLocked(RtClient &c) { mesQueueKickSlotLocked(static_cast<uint32_t>(c.mesSlot)); }

void RDNA4Compute::mesQueueKickSlotLocked(uint32_t slot) {
	const uint32_t area = mesUqArea(slot), db = kMesUqDoorbellDword + 2 * slot;
	const uint64_t wptr = mesRing[slot].wptr();

	*poolDw(area + kMesUqRptr + 0x40) = static_cast<uint32_t>(wptr);
	*poolDw(area + kMesUqRptr + 0x44) = static_cast<uint32_t>(wptr >> 32);
	flushHdp();
	{ GcAccess g(*this, 0xdb000000u | db); if (g.ok) doorbells[db / 2] = wptr; }
}

// (rtLock held) The VMIDs MES may give processes: their TLBs flushed after a client on an MES queue removed PTEs (MES's VMIDs never pass
// the pool's grab, where the others' flushes happen)
void RDNA4Compute::mesTlbFlushLocked() {
	for (uint32_t v = 1; v < 16; v++)
		if (mesVmidMask & (1u << v))
			(void)vmInvalidate(v, "mes: PTEs removed");
}

/*
 * (rtLock held, MES's scheduler up with mesVmidMask) Step M4a: slot 0's queue for the kext-owned test client `owner`, a WRITE_DATA and a
 * RELEASE_MEM through it to the client's VA, then REMOVE_QUEUE. The gate: the fence comes, so MES mapped the queue on a gfx HQD, gave it a
 * VMID and the page table it was told.
 */
bool RDNA4Compute::mesUserQueueTestLocked(const void *owner) {
	RtClient *c = clientFor(owner);
	constexpr uint32_t kTestValue = 0x600df00d;

	if (!c || !mesQueueAddLocked(*c, 0))
		return false;

	const uint32_t area = mesUqArea(0);
	const uint64_t fenceVa = c->mesVa + kMesUqFence;
	char hqds[96] = {};
	size_t at = 0;
	for (uint32_t hq = 0; hq < 8; hq++) {
		grbmSelect(0, 0, hq, 0);
		if (rdGc(CpGfxHqdActive) & 1)
			at += static_cast<size_t>(snprintf(hqds + at, sizeof(hqds) - at, " q%u(vmid %u)", hq, rdGc(CpGfxHqdVmid) & 0xf));
		if (at >= sizeof(hqds))
			break;
	}
	grbmSelect(0, 0, 0, 0);
	CLOG("mes: test queue added: active gfx HQDs:%s", hqds);

	uint32_t pkt[16];
	uint32_t n = Pm4::writeData(pkt, fenceVa, kTestValue);
	n += Pm4::releaseMem(pkt + n, fenceVa + 8, 1);
	(void)mesRing[0].emit(pkt, n);
	mesQueueKickLocked(*c);

	const uint64_t t0 = mach_absolute_time();
	uint64_t ns = 0;
	while (*poolDw(area + kMesUqFence + 8) != 1 && ns < 200000000ull) {
		IODelay(20);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	}
	const bool ran = *poolDw(area + kMesUqFence + 8) == 1 && *poolDw(area + kMesUqFence) == kTestValue;
	CLOG("mes: test queue: WRITE_DATA + RELEASE_MEM %s after %llu us (data 0x%08x, fence %u, rptr report 0x%x)", ran ? "DONE" : "NOT done",
	     ns / 1000, *poolDw(area + kMesUqFence), *poolDw(area + kMesUqFence + 8), *poolDw(area + kMesUqRptr));
	if (!ran)
		logGcFault("mes: test queue");

	mesQueueRemoveLocked(*c, "test done");
	return ran;
}

/*
 * (rtLock held) One API frame into MES pipe `pipe`'s ring with its completion fence (mes_v12_0_submit_pkt_and_poll_completion without the
 * trailing QUERY_SCHEDULER_STATUS: the frame's own fence says it), the doorbell rung, the fence polled for 2.1 s. The fence's low half is
 * 1 when MES did it, 0 with the reason in the high half when it did not.
 */
bool RDNA4Compute::mesApiLocked(uint32_t pipe, void *frame, size_t bytes, size_t statusAt, const char *what) {
	auto *status = reinterpret_cast<MES_API_STATUS *>(static_cast<uint8_t *>(frame) + statusAt);
	volatile uint64_t *fence = reinterpret_cast<volatile uint64_t *>(poolDw(kMesApiFence));
	const uint32_t ringDwords = kMesRingSize / 4, n = static_cast<uint32_t>(bytes / 4), area = mesArea(pipe), db = kMesDoorbellDword[pipe];
	const uint32_t *dw = static_cast<const uint32_t *>(frame);
	uint64_t &wp = mesWptr[pipe];

	status->api_completion_fence_addr = poolMc(kMesApiFence);
	status->api_completion_fence_value = 1;
	*fence = 0;

	for (uint32_t i = 0; i < n; i++)
		*poolDw(area + kMesRing + static_cast<uint32_t>((wp + i) % ringDwords) * 4) = dw[i];
	wp += n;

	*reinterpret_cast<volatile uint64_t *>(poolDw(area + kMesWptr)) = wp;
	flushHdp();
	{ GcAccess g(*this, 0xdb000000u | db); if (g.ok) doorbells[db / 2] = wp; }

	const uint64_t t0 = mach_absolute_time();
	uint64_t ns = 0, got = 0;

	do {
		got = *fence;
		if (static_cast<uint32_t>(got) == 1)
			break;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		if (ns < 2000000)
			IODelay(20);
		else
			IOSleep(1);
	} while (ns < 2100000000ull);

	const bool ok = static_cast<uint32_t>(got) == 1;
	CLOG("mes: %s %s: %s after %llu us (fence 0x%08x_%08x, wptr 0x%llx, rptr report 0x%x)", pipe ? "KIQ" : "scheduler", what,
	     ok ? "done" : "NOT done", ns / 1000, static_cast<uint32_t>(got >> 32), static_cast<uint32_t>(got), static_cast<unsigned long long>(wp),
	     *poolDw(area + kMesRptr));
	return ok;
}

// (rtLock held) CP_MES_CNTL as mes_v12_0_enable(false) writes it: both pipes inactive and reset, the instruction cache invalidated, halted
void RDNA4Compute::mesCntlHaltLocked() {
	constexpr uint32_t kInvalidateIcache = 1u << 4, kPipeReset0 = 1u << 16, kPipeActive0 = 1u << 26, kHalt = 1u << 30;

	wr(IpDiscovery::HwGc, CpMesCntl,
	   (rdGc(CpMesCntl) & ~(kPipeActive0 | kPipeActive0 << 1)) | kInvalidateIcache | kPipeReset0 | kPipeReset0 << 1 | kHalt);
}

// (rtLock held) MES halted; its queues let go and RLC_CP_SCHEDULERS back to what it was before it
void RDNA4Compute::mesHaltLocked(const char *why) {
	// M4b: the clients' queues off MES first, their IBs done (a client's next IBs go to ring 0 or queue 1 again)
	mesClients = 0;
	n48nMesOff(why);
	for (RtClient &c : clients)
		if (c.active && c.mesSlot >= 0) {
			gfxClientDrain(c, "MES halt");
			mesQueueRemoveLocked(c, "MES halt");
		}
	mesCntlHaltLocked();

	for (uint32_t pipe = 0; pipe < 2; pipe++) {
		bool &up = pipe ? mesKiqUp : mesSchedUp;
		if (!up)
			continue;
		grbmSelect(3, pipe, 0, 0);
		wr(IpDiscovery::HwGc, CpHqdActive, 0);
		grbmSelect(0, 0, 0, 0);
		up = false;
	}
	// a gfx queue MES left on the pipe (a failed REMOVE_QUEUE): dequeued, as nothing schedules it any more. Queues 0 and 1 are the kext's.
	for (uint32_t hq = 2; hq < 8; hq++) {
		grbmSelect(0, 0, hq, 0);
		if (rdGc(CpGfxHqdActive) & 1) {
			wr(IpDiscovery::HwGc, CpGfxHqdDequeueRequest, 1);
			for (uint32_t us = 0; us < 10000 && (rdGc(CpGfxHqdActive) & 1); us += 10)
				IODelay(10);
			CLOG("mes: halt: gfx queue %u was still active, dequeued: ACTIVE now 0x%x", hq, rdGc(CpGfxHqdActive));
			wr(IpDiscovery::HwGc, CpGfxHqdDequeueRequest, 0);
		}
	}
	grbmSelect(0, 0, 0, 0);
	if (mesVmidMask) {   // the VMIDs back to the pool, whose next grant of one rewrites its context and flushes it
		for (uint32_t i = 0; i < 3; i++) {
			uint32_t vmid = 0;
			(void)vmPool.forget(reinterpret_cast<uintptr_t>(&mesVmidMask) + i, true, vmid);
		}
		mesVmidMask = 0;
	}
	if (mesUnmappedDoorbellTaken) {
		wr(IpDiscovery::HwGc, CpUnmappedDoorbell, mesUnmappedDoorbellBefore);
		mesUnmappedDoorbellTaken = false;
	}
	if (mesSchedulersTaken) {
		wr(IpDiscovery::HwGc, RlcCpSchedulers, mesSchedulersBefore);
		mesSchedulersTaken = false;
	}

	mesUp = false;
	CLOG("mes: halted (%s): CP_MES_CNTL 0x%08x, RLC_CP_SCHEDULERS 0x%08x", why, rdGc(CpMesCntl), rdGc(RlcCpSchedulers));
}
