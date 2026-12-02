//
//  mes.cpp
//  AMDRadeonRDNA4
//
//  MES, the GC 12 scheduler firmware the PSP loads at every boot (docs/mes-plan.md). debug.rdna4_mes (compute.cpp mesStart) starts its
//  pipes; here its KIQ pipe's queue and the API frames it takes, as amdgpu's mes_v12_0.c sets them up, and halting it again. amdgpu's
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

/*
 * (rtLock held, MES started with RLC_CP_SCHEDULERS naming its pipe 1) Step M2: MES's KIQ queue (me 3, pipe 1, queue 0) as
 * mes_v12_0_mqd_init describes it and mes_v12_0_queue_init_register writes it, then SET_HW_RESOURCES and SET_HW_RESOURCES_1 on it as
 * mes_v12_0_set_hw_resources(_1) build them for the KIQ pipe: no queue or VMID masks (those are the scheduler pipe's, M3), the scheduler
 * context and query fence MES keeps, the GC / MMHUB / OSSSYS register bases.
 */
bool RDNA4Compute::mesKiqStartLocked() {
	const uint64_t ring = poolMc(kMesKiqRing), mqdMc = poolMc(kMesKiqMqd), eop = poolMc(kMesKiqEop);
	const uint64_t rptr = poolMc(kMesKiqRptr), wptr = poolMc(kMesKiqWptr);

	for (uint32_t off = kMesOffset; off < kMesResource1 + 0x2000; off += 4)   // ring, MQD, EOP, pointers, fences, scheduler context, resource 1
		*poolDw(off) = 0;

	// mes_v12_0_mqd_init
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
	m.cp_hqd_pq_control = (0x00308509u & ~0x3fu & ~0x3f00u & ~(1u << 29)) | (log2of(kMesKiqRingSize / 4) - 1) | (1u << 27) | (1u << 28) |
	                      (1u << 30) | (1u << 31);
	m.cp_hqd_pq_doorbell_control = ((kMesKiqDoorbellDword << 2) & 0x0ffffffc) | (1u << 30);
	m.cp_hqd_vmid = 0;
	m.cp_hqd_active = 1;
	m.cp_hqd_persistent_state = (0x0be05501u & ~0x3ff00u) | (0x55u << 8);   // PRELOAD_SIZE 0x55
	m.cp_hqd_ib_control = 0x00300000;
	m.cp_hqd_iq_timer = 0;
	m.cp_hqd_quantum = 0;
	m.reserved_184 = 1u << 15;   // CP_HQD_GFX_CONTROL.DB_UPDATED_MSG_EN: unmapped doorbells handled

	const uint32_t *dw = reinterpret_cast<const uint32_t *>(&m);
	for (size_t i = 0; i < sizeof(m) / 4; i++)
		poolDw(kMesKiqMqd)[i] = dw[i];
	flushHdp();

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
	mesKiqVersion = rdGc(CpMesGp3Lo);
	grbmSelect(0, 0, 0, 0);
	mesKiqWptr = 0;
	mesKiqUp = (active & 1) != 0;

	CLOG("mes: KIQ queue (me 3 pipe 1): ACTIVE 0x%x, firmware version 0x%x (CP_MES_GP3_LO), ring MC 0x%llx, doorbell 0x%x", active,
	     mesKiqVersion, static_cast<unsigned long long>(ring), kMesKiqDoorbellDword);
	if (!mesKiqUp)
		return false;

	// mes_v12_0_set_hw_resources for the KIQ pipe
	IpDiscovery::IpEntry gc {}, mmhub {}, osssys {};
	(void)env.disc->findIp(IpDiscovery::HwGc, 0, gc);
	(void)env.disc->findIp(IpDiscovery::HwMmhub, 0, mmhub);
	(void)env.disc->findIp(IpDiscovery::HwOsssys, 0, osssys);

	MESAPI_SET_HW_RESOURCES r;
	memset(&r, 0, sizeof(r));
	r.header.type = MES_API_TYPE_SCHEDULER;
	r.header.opcode = MES_SCH_API_SET_HW_RSRC;
	r.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	r.g_sch_ctx_gpu_mc_ptr = poolMc(kMesSchCtx);
	r.query_status_fence_gpu_mc_ptr = poolMc(kMesQueryFence);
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
	r.oversubscription_timer = (mesKiqVersion & 0xfff) < 0x8b ? 0 : 50;   // (AMDGPU_MES_VERSION_MASK 0x00000fff)
	r.unmapped_doorbell_handling = 2;

	if (!mesApiLocked(&r, sizeof(r), offsetof(MESAPI_SET_HW_RESOURCES, api_status), "SET_HW_RESOURCES"))
		return false;

	// mes_v12_0_set_hw_resources_1
	MESAPI_SET_HW_RESOURCES_1 r1;
	memset(&r1, 0, sizeof(r1));
	r1.header.type = MES_API_TYPE_SCHEDULER;
	r1.header.opcode = MES_SCH_API_SET_HW_RSRC_1;
	r1.header.dwsize = API_FRAME_SIZE_IN_DWORDS;
	r1.mes_kiq_unmap_timeout = 0xa;
	r1.cleaner_shader_fence_mc_addr = poolMc(kMesResource1);

	return mesApiLocked(&r1, sizeof(r1), offsetof(MESAPI_SET_HW_RESOURCES_1, api_status), "SET_HW_RESOURCES_1");
}

/*
 * (rtLock held) One API frame into MES's KIQ ring with its completion fence (mes_v12_0_submit_pkt_and_poll_completion without the
 * trailing QUERY_SCHEDULER_STATUS: the frame's own fence says it), the doorbell rung, the fence polled for 2.1 s. The fence's low half is
 * 1 when MES did it, 0 with the reason in the high half when it did not.
 */
bool RDNA4Compute::mesApiLocked(void *frame, size_t bytes, size_t statusAt, const char *what) {
	auto *status = reinterpret_cast<MES_API_STATUS *>(static_cast<uint8_t *>(frame) + statusAt);
	volatile uint64_t *fence = reinterpret_cast<volatile uint64_t *>(poolDw(kMesApiFence));
	const uint32_t ringDwords = kMesKiqRingSize / 4, n = static_cast<uint32_t>(bytes / 4);
	const uint32_t *dw = static_cast<const uint32_t *>(frame);

	status->api_completion_fence_addr = poolMc(kMesApiFence);
	status->api_completion_fence_value = 1;
	*fence = 0;

	for (uint32_t i = 0; i < n; i++)
		*poolDw(kMesKiqRing + static_cast<uint32_t>((mesKiqWptr + i) % ringDwords) * 4) = dw[i];
	mesKiqWptr += n;

	*reinterpret_cast<volatile uint64_t *>(poolDw(kMesKiqWptr)) = mesKiqWptr;
	flushHdp();
	{ GcAccess g(*this, 0xdb000000u | kMesKiqDoorbellDword); if (g.ok) doorbells[kMesKiqDoorbellDword / 2] = mesKiqWptr; }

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
	CLOG("mes: KIQ %s: %s after %llu us (fence 0x%08x_%08x, wptr 0x%llx, rptr report 0x%x)", what, ok ? "done" : "NOT done", ns / 1000,
	     static_cast<uint32_t>(got >> 32), static_cast<uint32_t>(got), static_cast<unsigned long long>(mesKiqWptr), *poolDw(kMesKiqRptr));
	return ok;
}

// (rtLock held) MES halted as mes_v12_0_enable(false) does; its KIQ queue let go and RLC_CP_SCHEDULERS back to what it was before it
void RDNA4Compute::mesHaltLocked(const char *why) {
	constexpr uint32_t kInvalidateIcache = 1u << 4, kPipeReset0 = 1u << 16, kPipeActive0 = 1u << 26, kHalt = 1u << 30;

	wr(IpDiscovery::HwGc, CpMesCntl,
	   (rdGc(CpMesCntl) & ~(kPipeActive0 | kPipeActive0 << 1)) | kInvalidateIcache | kPipeReset0 | kPipeReset0 << 1 | kHalt);

	if (mesKiqUp) {
		grbmSelect(3, 1, 0, 0);
		wr(IpDiscovery::HwGc, CpHqdActive, 0);
		grbmSelect(0, 0, 0, 0);
		mesKiqUp = false;
	}
	if (mesSchedulersTaken) {
		wr(IpDiscovery::HwGc, RlcCpSchedulers, mesSchedulersBefore);
		mesSchedulersTaken = false;
	}

	mesUp = false;
	CLOG("mes: halted (%s): CP_MES_CNTL 0x%08x, RLC_CP_SCHEDULERS 0x%08x", why, rdGc(CpMesCntl), rdGc(RlcCpSchedulers));
}
