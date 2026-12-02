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
	mesWptr[0] = mesWptr[1] = 0;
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
	const uint32_t active = rdGc(CpHqdActive);
	mesVersion[0] = rdGc(CpMesGp3Lo);
	grbmSelect(0, 0, 0, 0);
	mesSchedUp = (active & 1) != 0;

	CLOG("mes: scheduler queue (me 3 pipe 0): ACTIVE 0x%x, firmware version 0x%x, ring MC 0x%llx, doorbell 0x%x", active, mesVersion[0],
	     static_cast<unsigned long long>(poolMc(mesArea(0) + kMesRing)), kMesDoorbellDword[0]);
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
 * (rtLock held, MES's scheduler up with mesVmidMask) Step M4a: one gfx queue added through MES for the kext-owned test client `owner`, as
 * amdgpu's user queues are (mes_userq_mqd_create, gfx_v12_0_gfx_mqd_init, mes_userq_map -> mes_v12_0_add_hw_queue): the ring, its read
 * and write pointers, the firmware work area, the register shadow and a fence page mapped into the client's VA, the MQD and the process
 * and gang contexts in the pool (MES and the CP read them by MC address). Then a WRITE_DATA and a RELEASE_MEM through it, to the client's
 * VA, and REMOVE_QUEUE. The gate: the fence comes, so MES mapped the queue on a gfx HQD, gave it the VMID and the page table it was told.
 */
bool RDNA4Compute::mesUserQueueTestLocked(const void *owner) {
	RtClient *c = clientFor(owner);
	if (!c || !hasTables(*c) || !mesVmidMask)
		return false;

	constexpr uint32_t kRingBytes = 0x1000, kShadowBytes = 73728, kTestValue = 0x600df00d;   // (MQD_SHADOW_BASE_SIZE)
	static_assert(kMesUqMqd - kMesUqShadow >= kShadowBytes && kMesUqShadow - kMesUqRing == 0x4000, "the test queue's pages as laid out");
	const uint32_t vmid = static_cast<uint32_t>(__builtin_ctz(mesVmidMask)), db = kMesUqDoorbellDword;

	for (uint32_t off = kMesUq; off < kMesUqEnd; off += 4)
		*poolDw(off) = 0;
	flushHdp();

	const uint64_t va = c->nextVa, ringVa = va, rptrVa = va + 0x1000, wptrVa = rptrVa + 0x40, csaVa = va + 0x2000, fenceVa = va + 0x3000;
	const uint64_t shadowVa = va + 0x4000;
	c->nextVa += kMesUqMqd - kMesUq;
	if (!vmMap(*c, ringVa, poolMc(kMesUqRing), kRingBytes, true) ||
	    !vmMap(*c, rptrVa, poolMc(kMesUqRptr), kMesUqMqd - kMesUqRptr, false)) {   // pointers, work area, fence, shadow
		CLOG("mes: user queue: mapping its pages into the test client failed");
		return false;
	}

	// gfx_v12_0_gfx_mqd_init for a user queue (kernel_queue false: RB_NON_PRIV, no KMD_QUEUE)
	const uint64_t mqdMc = poolMc(kMesUqMqd);
	uint32_t bufsz = 0;
	while ((4u << (bufsz + 1)) < kRingBytes)
		bufsz++;

	v12_gfx_mqd m {};
	m.cp_mqd_base_addr = static_cast<uint32_t>(mqdMc) & 0xfffffffc;
	m.cp_mqd_base_addr_hi = static_cast<uint32_t>(mqdMc >> 32);
	m.cp_gfx_mqd_control = 0x100;          // PRIV_STATE 1, VMID 0, CACHE_POLICY 0
	m.cp_gfx_hqd_vmid = 0;
	m.cp_gfx_hqd_queue_priority = 0;
	m.cp_gfx_hqd_quantum = 0x0a01;         // the default: QUANTUM_EN, duration 10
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
	m.shadow_base_lo = static_cast<uint32_t>(shadowVa);
	m.shadow_base_hi = static_cast<uint32_t>(shadowVa >> 32);
	m.fw_work_area_base_lo = static_cast<uint32_t>(csaVa);
	m.fw_work_area_base_hi = static_cast<uint32_t>(csaVa >> 32);
	m.fence_address_lo = static_cast<uint32_t>(fenceVa + 0x100);
	m.fence_address_hi = static_cast<uint32_t>((fenceVa + 0x100) >> 32);

	const uint32_t *dw = reinterpret_cast<const uint32_t *>(&m);
	for (size_t i = 0; i < sizeof(m) / 4; i++)
		poolDw(kMesUqMqd)[i] = dw[i];
	flushHdp();

	const uint32_t ctx = vmid - 1;
	const uint32_t baseBefore = rdGc(Reg { 0, GcCtx1PtBaseLo.dword + 2 * ctx });

	// mes_userq_map -> mes_v12_0_add_hw_queue
	MESAPI__ADD_QUEUE q;
	memset(&q, 0, sizeof(q));
	q.header.type = MES_API_TYPE_SCHEDULER;
	q.header.opcode = MES_SCH_API_ADD_QUEUE;
	q.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	q.process_id = c->pasid;
	q.page_table_base_addr = GpuVm::encodePde(c->rootPhys, GpuVm::kValid, 0);
	q.process_va_start = 0;
	q.process_va_end = (GpuVm::kVaEnd >> 12) - 1;
	q.process_quantum = 100000;   // 10 ms, as amdgpu
	q.process_context_addr = poolMc(kMesUqProcCtx);
	q.gang_quantum = 10000;       // 1 ms
	q.gang_context_addr = poolMc(kMesUqGangCtx);
	q.inprocess_gang_priority = AMD_PRIORITY_LEVEL_NORMAL;
	q.gang_global_priority_level = AMD_PRIORITY_LEVEL_NORMAL;
	q.doorbell_offset = db;
	q.mqd_addr = mqdMc;
	q.wptr_addr = poolMc(kMesUqRptr + 0x40);   // the write pointer's MC address (MES API 2 on)
	q.queue_type = MES_QUEUE_TYPE_GFX;
	q.vm_context_cntl = vmContextCntl();
	q.gds_size = kRingBytes >> 2;              // (the queue size, which amdgpu passes here)

	if (!mesApiLocked(0, &q, sizeof(q), offsetof(MESAPI__ADD_QUEUE, api_status), "ADD_QUEUE (gfx user queue)"))
		return false;

	char hqds[96] = {};
	size_t at = 0;
	for (uint32_t hq = 0; hq < 8; hq++) {
		grbmSelect(0, 0, hq, 0);
		const uint32_t active = rdGc(CpGfxHqdActive);
		if (active & 1)
			at += static_cast<size_t>(snprintf(hqds + at, sizeof(hqds) - at, " q%u(vmid %u, base 0x%x)", hq, rdGc(CpGfxHqdVmid) & 0xf,
			                                   rdGc(CpGfxHqdBase)));
		if (at >= sizeof(hqds))
			break;
	}
	grbmSelect(0, 0, 0, 0);
	CLOG("mes: user queue: VMID %u page table base 0x%08x -> 0x%08x (asked 0x%08x), active gfx HQDs:%s", vmid, baseBefore,
	     rdGc(Reg { 0, GcCtx1PtBaseLo.dword + 2 * ctx }), static_cast<uint32_t>(q.page_table_base_addr), hqds);

	// WRITE_DATA and RELEASE_MEM to the client's fence page, through its VA
	uint32_t pkt[16];
	uint32_t n = Pm4::writeData(pkt, fenceVa, kTestValue);
	n += Pm4::releaseMem(pkt + n, fenceVa + 8, 1);
	for (uint32_t i = 0; i < n; i++)
		*poolDw(kMesUqRing + i * 4) = pkt[i];
	*poolDw(kMesUqRptr + 0x40) = n;
	*poolDw(kMesUqRptr + 0x44) = 0;
	flushHdp();
	{ GcAccess g(*this, 0xdb000000u | db); if (g.ok) doorbells[db / 2] = n; }

	const uint64_t t0 = mach_absolute_time();
	uint64_t ns = 0;
	while (*poolDw(kMesUqFence + 8) != 1 && ns < 200000000ull) {
		IODelay(20);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	}
	const bool ran = *poolDw(kMesUqFence + 8) == 1 && *poolDw(kMesUqFence) == kTestValue;
	CLOG("mes: user queue: WRITE_DATA + RELEASE_MEM %s after %llu us (data 0x%08x, fence %u, rptr report 0x%x)", ran ? "DONE" : "NOT done",
	     ns / 1000, *poolDw(kMesUqFence), *poolDw(kMesUqFence + 8), *poolDw(kMesUqRptr));
	if (!ran)
		logGcFault("mes: user queue");

	// mes_userq_unmap -> mes_v12_0_remove_hw_queue
	MESAPI__REMOVE_QUEUE r;
	memset(&r, 0, sizeof(r));
	r.header.type = MES_API_TYPE_SCHEDULER;
	r.header.opcode = MES_SCH_API_REMOVE_QUEUE;
	r.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	r.doorbell_offset = db;
	r.gang_context_addr = poolMc(kMesUqGangCtx);
	r.queue_type = MES_QUEUE_TYPE_GFX;

	const bool removed = mesApiLocked(0, &r, sizeof(r), offsetof(MESAPI__REMOVE_QUEUE, api_status), "REMOVE_QUEUE (gfx user queue)");
	return ran && removed;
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
	if (mesVmidMask) {   // the VMID back to the pool, whose next grant of it rewrites its context and flushes it
		uint32_t vmid = 0;
		(void)vmPool.forget(reinterpret_cast<uintptr_t>(&mesVmidMask), true, vmid);
		mesVmidMask = 0;
	}
	if (mesSchedulersTaken) {
		wr(IpDiscovery::HwGc, RlcCpSchedulers, mesSchedulersBefore);
		mesSchedulersTaken = false;
	}

	mesUp = false;
	CLOG("mes: halted (%s): CP_MES_CNTL 0x%08x, RLC_CP_SCHEDULERS 0x%08x", why, rdGc(CpMesCntl), rdGc(RlcCpSchedulers));
}
