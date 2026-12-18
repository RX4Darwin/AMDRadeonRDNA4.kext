/*
 *  rdna4compute.h
 *  AMDRadeonRDNA4
 *
 *  The user-space compute interface: what a program passes to the kext's
 *  RDNA4ComputeClient through IOConnectCallMethod. Shared, unchanged, by the
 *  kext (src/userclient.cpp) and user space (userspace/rdna4-run/librdna4.c), so it
 *  is plain C with fixed-width types.
 *
 *  The service appears once the bring-up reached stage 6 (rdna4-compute=6
 *  or 7): IOServiceMatching(RDNA4_COMPUTE_SERVICE). Opening it needs root —
 *  a kernel runs in VMID0 and can address all of VRAM.
 *
 *  Model (HSA-like, synchronous):
 *    Alloc      a VRAM buffer; its GPU address goes into kernel arguments.
 *    Write/Read copy between user memory and a buffer.
 *    Load       an AMDGPU code object (clang -mcpu=gfx1201, ld.lld -shared)
 *               and pick one kernel by name.
 *    Dispatch   run it over a 3-D grid with the caller's kernarg bytes, and
 *               wait for it (the timeout is the caller's). Each work-group
 *               gets the kernel's own LDS plus dynamicLdsBytes.
 *  Buffers and programs belong to the connection and are freed with it.
 *  With RDNA4_FLAG_DMA, Write/Read run on the GPU's copy engine (GB/s) and
 *  buffers come from VRAM past the BAR (gigabytes); without it, the CPU
 *  copies through the BAR and buffers share the 96 MiB CPU-visible heap.
 */

#ifndef RDNA4Compute_h
#define RDNA4Compute_h

#include <stdint.h>

#define RDNA4_COMPUTE_SERVICE   "RDNA4ComputeService"
/* The compute client through the paravirtual accelerator: IOServiceOpen of it with this type (sandboxed apps, WebKit's, may open an
 * IOAccelerator's clients, not RDNA4ComputeService's). */
#define RDNA4_NATIVE_UC_TYPE    0x52444e34u   /* 'RDN4' */
#define RDNA4_COMPUTE_ABI       4u   /* 4: per-client GPUVM and one MEC queue per client */

/* clientMemoryForType(): a 4 KiB read-only mapping of this client's fence page (BAR0 window into the compute pool).
 * RDNA4_GFX_FENCE_SLOT is the byte offset of the client's 32-bit gfx fence dword (written by the ring's RELEASE_MEM);
 * comparing it with a submitted fence value in user space avoids a syscall when the work is already done. */
#define RDNA4_MEM_SEQNO_RO_PAGE 0x80000001u
#define RDNA4_GFX_FENCE_SLOT    0x40u
#define RDNA4_SDMA_FENCE_SLOT   0x80u   /* 32-bit SDMA1 copy fence dword, own 64B cache line */
/* L1-C: 64-bit timeline slots (each 64B cache-line aligned) in the same read-only page: slot `s` lives at
 * RDNA4_TIMELINE_BASE + s * 64. The gfx fence slot itself (0x40) is written as a 64-bit timeline by RELEASE_MEM DATA_SEL=2. */
#define RDNA4_TIMELINE_BASE     0x200u
#define RDNA4_TIMELINE_SLOTS    32u

/* Largest kernarg block a dispatch carries; bytes past what the caller
 * passes, up to the kernel's own kernarg size, are zero. */
#define RDNA4_MAX_KERNARG       2048u
#define RDNA4_MAX_NAME          64u        /* kernel name, NUL included */
#define RDNA4_MAX_CODE_OBJECT   (4u << 20) /* ELF bytes accepted by Load */
#define RDNA4_MAX_TIMEOUT_MS    10000u
#define RDNA4_MAX_LDS           65536u     /* per work-group: static + dynamic */

/* Selectors: scalar inputs -> scalar outputs, unless a struct is named. */
enum {
	/* -> abi, stage, flags, heap bytes, heap free, heap GPU/VA base, VMID, pipe, queue */
	kRDNA4MethodInfo = 0,
	/* bytes -> handle, GPU address (4 KiB aligned) */
	kRDNA4MethodAlloc,
	/* handle */
	kRDNA4MethodFree,
	/* handle, offset, user address, length: user memory -> buffer */
	kRDNA4MethodWrite,
	/* handle, offset, user address, length: buffer -> user memory */
	kRDNA4MethodRead,
	/* user address, length of the ELF; struct in: kernel name (NUL-terminated)
	 * -> program, kernarg bytes, image bytes, RSRC1, RSRC2, RSRC3, properties,
	 *    static LDS bytes */
	kRDNA4MethodLoad,
	/* program */
	kRDNA4MethodUnload,
	/* struct in: RDNA4Dispatch -> microseconds from doorbell to fence */
	kRDNA4MethodDispatch,
	/* timeout milliseconds -> vblank count, timestamp in nanoseconds */
	kRDNA4MethodWaitVBlank,
	/* handle, byte offset (0,0 queries geometry) -> width | height<<16, pitch */
	kRDNA4MethodPresent,
	/* restore the desktop surface for this connection */
	kRDNA4MethodRestore,
	/* bytes, flags -> handle, GPU VA, user CPU address */
	kRDNA4MethodAllocHost,
	/* -> RDNA4Sensors, the current SMU metrics snapshot */
	kRDNA4MethodSensors,
	/* debug-only root sleep cycle: 1 quiesce, 2 re-bring-up */
	kRDNA4MethodSleepTest,
	/* debug-only root quiesce using the shutdown/restart path */
	kRDNA4MethodQuiesce,
	/* handle, byte offset -> present id */
	kRDNA4MethodPresentAsync,
	/* present id, timeout ms -> latched OTG frame count */
	kRDNA4MethodWaitPresent,
	/* IB GPU VA, dwords, flags -> fence value */
	kRDNA4MethodSubmitIb,
	/* fence value, timeout milliseconds -> elapsed nanoseconds */
	kRDNA4MethodWaitFence,
	/* -> RDNA4SensorsEx: one SMU metrics sample with the power-management fields */
	kRDNA4MethodSensorsEx,
	/* W12k: IB GPU VA, dwords, flags -> fence value. Appends the client's own
	 * unprivileged GRAPHICS IB (PM4 for the gfx command processor: state, draws,
	 * end-of-pipe fences; in the client's VMID, from a buffer it owns) to the
	 * kernel's gfx ring, followed by a per-client fence. Needs RDNA4_FLAG_GFX. */
	kRDNA4MethodSubmitGfxIb,
	/* gfx fence value, timeout milliseconds -> elapsed nanoseconds */
	kRDNA4MethodWaitGfxFence,
	/* page-aligned address in the caller's task, bytes, flags (RDNA4_HOST_*) -> handle, GPU VA. The caller's own memory (an
	 * IOSurface's) wired and mapped into its GPU address space; freed with Free, which unwires it. */
	kRDNA4MethodImportHost,
	/* AIR's address and bytes (a metallib or bitcode, at most RDNA4_MTLC_MAX_LIB), the function name's address (NUL-terminated, under 64
	 * bytes), the result's address and room (RDNA4_MTLC_MAX_ELF) -> the result's bytes, the kernel's buffer count. The function translated
	 * by the translator helper (include/rdna4mtlc.h): a kernel's code object or a shader's RGFX blob. For callers that cannot start the
	 * translator themselves (WindowServer's sandbox); kIOReturnUnsupported in builds without the paravirtual GPU. */
	kRDNA4MethodTranslate,
	/* IOSurface ID, handle of a VRAM buffer of the caller's (0: none) -> : the surface's frames presented from that buffer, laid out as the
	 * surface (the native Metal device keeps WindowServer's frames in VRAM). WindowServer only; kIOReturnUnsupported without the
	 * paravirtual GPU. */
	kRDNA4MethodPresentSource,
	/* IOSurface ID, handle of a VRAM buffer of the caller's (0: none), handle of the caller's own import of the surface (ImportHost),
	 * the surface's seed -> : the surface's pixels are in that buffer while its seed is that one (an app's drawable kept in VRAM), for
	 * WindowServer to read there (MapSource). Refused unless the import is the surface's own memory; another client's source of the
	 * surface stays. */
	kRDNA4MethodShareSource,
	/* IOSurface ID, its seed -> handle, GPU VA, bytes, token: another client's shared source of the surface (ShareSource) mapped into
	 * the caller's GPU address space (freed with Free; the VRAM stays while mapped). WindowServer only. */
	kRDNA4MethodMapSource,
	/* IOSurface ID, its seed -> token: the surface's shared source now (MapSource's token while it is the same one; 0: none). */
	kRDNA4MethodSourceToken,
	/* bytes, flags (RDNA4_VRAM_*) -> handle, GPU address (64 KiB aligned when DCC) */
	kRDNA4MethodAllocFlags,
	/* struct in: RDNA4SdmaCopyBatch -> fence value */
	kRDNA4MethodSubmitSdmaCopy,
	/* sdma fence value, timeout milliseconds -> elapsed nanoseconds */
	kRDNA4MethodWaitSdmaFence,
	/* slot, value -> : raise timeline slot (64-bit monotonic, read-only page) */
	kRDNA4MethodTimelineSignal,
	/* slot, value, timeout milliseconds -> elapsed nanoseconds */
	kRDNA4MethodTimelineWait,
	kRDNA4MethodCount
};

/* Alloc flags. DCC: VRAM mapped with AMDGPU_PTE_DCC (gfx12 inline compression; 64 KiB-aligned VA/bytes). */
#define RDNA4_VRAM_DCC (1u << 0)

/* AllocHost flags.  Host memory is non-executable unless this bit is set. */
#define RDNA4_HOST_EXECUTABLE (1u << 0)
/* ImportHost: memory the caller may only read (another process's, shared read-only: Core Animation's in WindowServer), mapped for the GPU
 * to read only (no PTE WRITEABLE): its updates seen, never written through. */
#define RDNA4_HOST_READ_ONLY  (1u << 1)

#define RDNA4_FLAG_READY   (1u << 0)   /* bring-up reached a dispatching stage */
#define RDNA4_FLAG_WEDGED  (1u << 1)   /* a dispatch timed out: no more work */
#define RDNA4_FLAG_DMA     (1u << 2)   /* Write/Read by SDMA; buffers from all of VRAM */
#define RDNA4_FLAG_VM      (1u << 3)   /* this client has a private GPU VM and queue */
#define RDNA4_FLAG_RESUMED (1u << 4)   /* runtime was re-published after system sleep */
#define RDNA4_FLAG_GFX     (1u << 5)   /* W12k: SubmitGfxIb can run now: the gfx ring is up, bring-up has finished with it,
                                        * it is not parked (probe boots) and no client gfx IB has timed out. Additive: the ABI
                                        * version stays 4 (new selectors at the end, this flag). */
#define RDNA4_FLAG_SCRATCH (1u << 6)   /* kernels that need scratch memory (a private segment) can run: its size follows the card's shader
                                        * engines (COMPUTE_TMPRING_SIZE.WAVES is per engine). A kext without it faults on the first one and
                                        * the compute queues stay dead until a restart (2026-12-05), so the translator refuses them without. */
/* The Metal driver's held-surface settings (the boot-args rdna4-appheld and rdna4-nativeheld; both on unless a boot-arg says 0), for an app
 * that cannot read kern.bootargs: a sandboxed one (an Electron app's GPU process). HELD: this kext reports them in the next two bits; a
 * kext without it leaves all three clear, and the caller reads the boot-args itself. Additive, as RDNA4_FLAG_GFX: the ABI stays 4. */
#define RDNA4_FLAG_HELD       (1u << 7)
#define RDNA4_FLAG_APPHELD    (1u << 8)   /* apps keep their window frames (CAMetalLayer drawables) in VRAM */
#define RDNA4_FLAG_NATIVEHELD (1u << 9)   /* WindowServer's frames are held in VRAM, so it reads the apps' VRAM copies */

/* SubmitGfxIb accepts a compute workload hint only when advertised. Older clients pass zero. */
#define RDNA4_FLAG_GFX_WORKLOAD (1u << 10)
#define RDNA4_GFX_IB_COMPUTE    (1ull << 0)   /* batch contains a compute dispatch */
/* L1-C: bit 1 in the low 32 bits requests the gfx ring to WAIT_REG_MEM on this client's SDMA fence dword >= (flags >> 32)
 * before running the IB (hardware GFX<->SDMA1 dependency, no CPU wait). */
#define RDNA4_GFX_IB_WAIT_SDMA  (1ull << 1)

/* L1-B: SubmitSdmaCopy/WaitSdmaFence can run now (the SDMA1 queue 0 is up and this client has a fence page). Additive. */
#define RDNA4_FLAG_SDMA_ASYNC (1u << 11)
/* L1-C: 64-bit timeline slots and hardware gfx-waits-sdma (SubmitGfxIb WAIT_SDMA flag). Additive. */
#define RDNA4_FLAG_TIMELINE   (1u << 12)

/* A compact view of the SMU 14.0.2/14.0.3 metrics table. */
typedef struct {
	uint32_t edgeTempC, hotspotTempC;
	uint32_t gfxClockMHz, memoryClockMHz;
	uint32_t socketPowerW, fanRpm;
} RDNA4Sensors;

#ifdef __cplusplus
static_assert(sizeof(RDNA4Sensors) == 6 * sizeof(uint32_t), "RDNA4Sensors layout");
#else
_Static_assert(sizeof(RDNA4Sensors) == 6 * sizeof(uint32_t), "RDNA4Sensors layout");
#endif

/* One SMU metrics sample with the fields that show why the GFX clock sits
 * where it does (SmuMetrics_t, smu14_driver_if_v14_0.h:1649-1727).  Additive:
 * the ABI version does not change. */
#define RDNA4_SENSORS_THROTTLERS 21

#define RDNA4_SENSORS_EX_LIVE  (1u << 0)   /* the SMU rewrote the table for this request */

typedef struct {
	uint32_t flags;             /* RDNA4_SENSORS_EX_* */
	uint32_t currGfxclkMHz;     /* CurrClock[PPCLK_GFXCLK] */
	uint32_t avgGfxclkPreDsMHz; /* AverageGfxclkFrequencyPreDs */
	uint32_t avgGfxclkPostDsMHz;/* AverageGfxclkFrequencyPostDs */
	uint32_t gfxActivity;       /* AverageGfxActivity, percent */
	uint32_t uclkActivity;      /* AverageUclkActivity, percent */
	uint32_t metricsCounter;    /* MetricsCounter: advances while the SMU is alive */
	uint32_t vddGfxMv;          /* AvgVoltage[SVI_PLANE_VDD_GFX] */
	uint32_t vddGfxCurrentA;    /* AvgCurrent[SVI_PLANE_VDD_GFX] */
	uint32_t socketPowerW;
	uint32_t hotspotTempC;
	uint32_t throttlingMask;    /* bit n set when throttler n reports > 0 % */
	uint8_t  throttlingPercent[24]; /* ThrottlingPercentage[21], zero padded */
} RDNA4SensorsEx;

#ifdef __cplusplus
static_assert(sizeof(RDNA4SensorsEx) == 12 * sizeof(uint32_t) + 24, "RDNA4SensorsEx layout");
#else
_Static_assert(sizeof(RDNA4SensorsEx) == 12 * sizeof(uint32_t) + 24, "RDNA4SensorsEx layout");
#endif

typedef struct {
	uint32_t program;
	uint32_t groups[3];         /* work-groups per dimension, each >= 1 */
	uint32_t groupSize[3];      /* work-items per group; product <= 1024 */
	uint32_t timeoutMs;         /* 0 = 1000, at most RDNA4_MAX_TIMEOUT_MS */
	uint32_t kernargBytes;      /* valid bytes in kernargs */
	uint32_t dynamicLdsBytes;   /* LDS beyond the kernel's static size (ABI 1: reserved, 0) */
	uint8_t  kernargs[RDNA4_MAX_KERNARG];
} RDNA4Dispatch;

#ifdef __cplusplus
static_assert(sizeof(RDNA4Dispatch) == 40 + RDNA4_MAX_KERNARG, "RDNA4Dispatch layout");
#else
_Static_assert(sizeof(RDNA4Dispatch) == 40 + RDNA4_MAX_KERNARG, "RDNA4Dispatch layout");
#endif

/* L1-B: one copy on the SDMA1 copy engine: client GPU VAs of VRAM buffers this client owns (linear, non-host, non-DCC). */
#define RDNA4_SDMA_MAX_OPS 64u
typedef struct {
	uint64_t src_va;
	uint64_t dst_va;
	uint64_t bytes;
} RDNA4SdmaCopyOp;

typedef struct {
	uint32_t after_gfx_fence;   /* 0: no wait; else SDMA1 polls this client's gfx fence >= value before copying */
	uint32_t count;
	RDNA4SdmaCopyOp ops[RDNA4_SDMA_MAX_OPS];
} RDNA4SdmaCopyBatch;

#ifdef __cplusplus
static_assert(sizeof(RDNA4SdmaCopyBatch) == 8 + 24 * RDNA4_SDMA_MAX_OPS, "RDNA4SdmaCopyBatch layout");
#else
_Static_assert(sizeof(RDNA4SdmaCopyBatch) == 8 + 24 * RDNA4_SDMA_MAX_OPS, "RDNA4SdmaCopyBatch layout");
#endif

#endif /* RDNA4Compute_h */
