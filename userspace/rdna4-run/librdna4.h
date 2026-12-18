/*
 *  librdna4.h
 *  AMDRadeonRDNA4
 *
 *  A thin C API over RDNA4ComputeClient (include/rdna4compute.h) for macOS
 *  programs: open the service, allocate VRAM buffers, copy data, load an
 *  AMDGPU code object and dispatch its kernels. Needs root.
 *
 *    rdna4_t gpu;
 *    rdna4_open(&gpu);
 *    rdna4_buffer_t buf;  rdna4_alloc(&gpu, bytes, &buf);   // buf.gpu -> kernargs
 *    rdna4_write(&gpu, &buf, 0, host, bytes);
 *    rdna4_program_t k;   rdna4_load(&gpu, elf, elfBytes, "kernel", &k);
 *    rdna4_dispatch(&gpu, &k, groups, groupSize, &args, sizeof args, 1000, &us);
 *    rdna4_read(&gpu, &buf, 0, host, bytes);
 *    rdna4_close(&gpu);                                     // frees everything
 *
 *  Every call returns an IOKit status (kIOReturnSuccess = 0);
 *  rdna4_error() names it.
 */

#ifndef LibRDNA4_h
#define LibRDNA4_h

#include <stddef.h>
#include <stdint.h>

#include <IOKit/IOKitLib.h>

#include "rdna4compute.h"

typedef struct {
	io_connect_t conn;
	const volatile uint32_t *seqno_page;    /* read-only client fence page, NULL if unavailable (RDNA4_SEQNO_PAGE=0 or old kext) */
	mach_vm_size_t seqno_size;
} rdna4_t;

typedef struct {
	uint64_t abi, stage, flags;             /* flags: RDNA4_FLAG_* */
	uint64_t heapBytes, heapFree, heapBase;
	uint64_t vmid, pipe, queue;
} rdna4_info_t;

typedef struct {
	uint64_t handle;
	uint64_t gpu;                           /* GPU (MC) address, 4 KiB aligned */
	uint64_t bytes;
} rdna4_buffer_t;

typedef struct {
	uint64_t handle;
	uint64_t gpu;                           /* GPU VA of the kernel entry point */
	uint64_t kernargBytes;                  /* the kernel's kernarg segment */
	uint64_t imageBytes;
	uint64_t rsrc1, rsrc2, rsrc3, properties;
	uint64_t ldsBytes;                      /* static LDS per work-group */
} rdna4_program_t;

kern_return_t rdna4_open(rdna4_t *dev);
void          rdna4_close(rdna4_t *dev);
/* Read the client's last completed gfx fence directly from the mapped read-only page (no syscall). Returns 1 on success, 0 if unmapped. */
int           rdna4_peek_gfx_fence(const rdna4_t *dev, uint32_t *fence_out);
int           rdna4_peek_sdma_fence(const rdna4_t *dev, uint32_t *fence_out);
kern_return_t rdna4_info(rdna4_t *dev, rdna4_info_t *out);
kern_return_t rdna4_sensors(rdna4_t *dev, RDNA4Sensors *out);
kern_return_t rdna4_sensors_ex(rdna4_t *dev, RDNA4SensorsEx *out);
/* Debug-only simulated sleep: phase 1 quiesces, phase 2 re-brings up. */
kern_return_t rdna4_sleep_test(rdna4_t *dev, uint32_t phase);
/* Debug-only root quiesce through the system shutdown/restart path. */
kern_return_t rdna4_quiesce(rdna4_t *dev);

kern_return_t rdna4_alloc(rdna4_t *dev, uint64_t bytes, rdna4_buffer_t *out);
kern_return_t rdna4_alloc_flags(rdna4_t *dev, uint64_t bytes, uint64_t flags, rdna4_buffer_t *out);
/* Allocate snooped system memory, mapped into the client's GPUVM and task. */
kern_return_t rdna4_alloc_host(rdna4_t *dev, uint64_t bytes, rdna4_buffer_t *out,
                                void **cpu);
/* The same with RDNA4_HOST_* flags (EXECUTABLE: an IB or shader code). */
kern_return_t rdna4_alloc_host_flags(rdna4_t *dev, uint64_t bytes, uint64_t flags, rdna4_buffer_t *out,
                                      void **cpu);
/* Map a page-aligned range of this process's own memory (an IOSurface's) into its GPU address space; rdna4_free unmaps it. */
kern_return_t rdna4_import_host(rdna4_t *dev, void *address, uint64_t bytes, uint64_t flags, rdna4_buffer_t *out);
/* A Metal function (AIR: a metallib or bitcode) translated by the kext's translator helper into `out` (`room` bytes): a kernel's code
 * object or a shader's RGFX blob; *bytes its size, *buffers a kernel's buffer count. For callers that cannot start the translator. */
kern_return_t rdna4_translate(rdna4_t *dev, const void *air, uint64_t airBytes, const char *name, void *out, uint64_t room,
                              uint64_t *bytes, uint32_t *buffers);
kern_return_t rdna4_free(rdna4_t *dev, const rdna4_buffer_t *buf);
/* The runtime's client through the paravirtual accelerator (a sandboxed process may open an IOAccelerator's clients only). */
kern_return_t rdna4_open_accelerator(rdna4_t *dev, io_service_t accelerator);
/* IOSurface `surface`'s frames presented from VRAM buffer `buf` (laid out as the surface; NULL: from its memory again). WindowServer only. */
kern_return_t rdna4_present_source(rdna4_t *dev, uint32_t surface, const rdna4_buffer_t *buf);
/* An app's drawable kept in VRAM: IOSurface `surface`'s pixels are in `vram` (NULL: no longer) while its seed is `seed`; `import` is the
 * caller's own import of the surface (rdna4_import_host). WindowServer maps it with rdna4_map_source (a buffer of its own, freed with
 * rdna4_free) and asks rdna4_source_token whether the surface's source is still the one it mapped. */
kern_return_t rdna4_share_source(rdna4_t *dev, uint32_t surface, const rdna4_buffer_t *vram, const rdna4_buffer_t *import, uint32_t seed);
kern_return_t rdna4_map_source(rdna4_t *dev, uint32_t surface, uint32_t seed, rdna4_buffer_t *out, uint64_t *token);
uint64_t rdna4_source_token(rdna4_t *dev, uint32_t surface, uint32_t seed);
kern_return_t rdna4_write(rdna4_t *dev, const rdna4_buffer_t *buf, uint64_t offset,
                          const void *src, uint64_t bytes);
kern_return_t rdna4_read(rdna4_t *dev, const rdna4_buffer_t *buf, uint64_t offset,
                         void *dst, uint64_t bytes);

kern_return_t rdna4_load(rdna4_t *dev, const void *elf, size_t bytes, const char *kernel,
                         rdna4_program_t *out);
kern_return_t rdna4_unload(rdna4_t *dev, const rdna4_program_t *prog);

/* groups/groupSize: 3 dimensions each; kernargs may be NULL when bytes is 0.
 * timeoutMs 0 = 1000. micros may be NULL. */
kern_return_t rdna4_dispatch(rdna4_t *dev, const rdna4_program_t *prog, const uint32_t groups[3],
                             const uint32_t groupSize[3], const void *kernargs,
                             uint32_t kernargBytes, uint32_t timeoutMs, uint64_t *micros);
/* The same, with LDS per work-group beyond the kernel's static size. */
kern_return_t rdna4_dispatch_lds(rdna4_t *dev, const rdna4_program_t *prog,
                                 const uint32_t groups[3], const uint32_t groupSize[3],
                                 const void *kernargs, uint32_t kernargBytes,
                                 uint32_t dynamicLdsBytes, uint32_t timeoutMs, uint64_t *micros);

/* Record an unprivileged compute PM4 IB in `buf` and append it to this client's
 * queue. `offsetBytes` is relative to the buffer and the returned fence is
 * ordered with kernel-built Dispatch calls on the same queue. */
kern_return_t rdna4_submit_ib(rdna4_t *dev, const rdna4_buffer_t *buf, uint64_t offsetBytes,
                              uint32_t dwords, uint64_t *fence);
kern_return_t rdna4_wait_fence(rdna4_t *dev, uint64_t fence, uint32_t timeoutMs,
                               uint64_t *ns);

/* W12k: append the client's own unprivileged GRAPHICS IB (PM4 for the gfx command processor: state, draws, end-of-pipe fences; it runs in this
 * client's VMID and may only reach this client's buffers) to the kernel's gfx ring. The fence is per client and ordered with this client's
 * earlier gfx submissions; it is NOT the compute fence of rdna4_submit_ib. Needs RDNA4_FLAG_GFX in rdna4_info (rdna4-gfx=2 boot). A wait that
 * times out means the gfx ring is wedged until the next bring-up (kIOReturnTimeout, then kIOReturnNotResponding). See docs/w12k-gfx-submit.md. */
kern_return_t rdna4_submit_gfx_ib(rdna4_t *dev, const rdna4_buffer_t *buf, uint64_t offsetBytes,
                                  uint32_t dwords, uint64_t *fence);
kern_return_t rdna4_submit_gfx_ib_flags(rdna4_t *dev, const rdna4_buffer_t *buf, uint64_t offsetBytes,
                                        uint32_t dwords, uint64_t flags, uint64_t *fence);
kern_return_t rdna4_wait_gfx_fence(rdna4_t *dev, uint64_t fence, uint32_t timeoutMs, uint64_t *ns);

/* L1-B: batched VRAM->VRAM copies on the SDMA1 copy engine (RDNA4_FLAG_SDMA_ASYNC). */
kern_return_t rdna4_submit_sdma_copy(rdna4_t *dev, uint32_t after_gfx_fence, const RDNA4SdmaCopyOp *ops, uint32_t count, uint64_t *fence);
kern_return_t rdna4_wait_sdma_fence(rdna4_t *dev, uint64_t fence, uint32_t timeoutMs, uint64_t *ns);

/* L1-C: 64-bit timeline slots in the mapped fence page (RDNA4_TIMELINE_BASE + slot*64) and the gfx timeline at RDNA4_GFX_FENCE_SLOT. */
int           rdna4_peek_gfx_timeline(const rdna4_t *dev, uint64_t *val_out);
int           rdna4_peek_timeline(const rdna4_t *dev, uint32_t slot, uint64_t *val_out);
kern_return_t rdna4_timeline_signal(rdna4_t *dev, uint32_t slot, uint64_t value);
kern_return_t rdna4_timeline_wait(rdna4_t *dev, uint32_t slot, uint64_t value, uint32_t timeoutMs, uint64_t *ns);

kern_return_t rdna4_wait_vblank(rdna4_t *dev, uint32_t timeoutMs, uint64_t *count,
                                uint64_t *timeNs);
/* Present a 256-byte-aligned ARGB8888 slice of a device buffer. The returned
 * geometry is the active scanout width, height and pitch in pixels. */
kern_return_t rdna4_present(rdna4_t *dev, const rdna4_buffer_t *buf, uint64_t offset,
                            uint32_t *width, uint32_t *height, uint32_t *pitch);
kern_return_t rdna4_present_async(rdna4_t *dev, const rdna4_buffer_t *buf, uint64_t offset,
                                   uint64_t *presentId);
kern_return_t rdna4_wait_present(rdna4_t *dev, uint64_t presentId, uint32_t timeoutMs,
                                  uint64_t *frame);
kern_return_t rdna4_display_query(rdna4_t *dev, uint32_t *width, uint32_t *height,
                                  uint32_t *pitch);
kern_return_t rdna4_restore(rdna4_t *dev);

const char *rdna4_error(kern_return_t kr);

#endif /* LibRDNA4_h */
