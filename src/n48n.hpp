//
//  n48n.hpp
//  AMDRadeonRDNA4
//
//  The kernel half of the interface the RADV Darwin port speaks
//  (userspace/vulkan/navi48_native_abi.h, "N48N"; docs/vulkan-port.md): one client's
//  buffers, its GPU address space, its contexts, its work and the display it
//  may show pictures on, behind the calls IOConnectCallMethod carries:
//  selectors 0 to 14. What a command buffer may be, when work counts as
//  lost and which buffer may be shown is decided here; the graphics queue
//  and the display's registers are the backend's.
//
//  The rules each call enforces are the ones Mesa's own stand-in for the
//  kext states (src/amd/common/darwin/ac_darwin_mock.c in the patched tree)
//  and Navi48-MacOS's kext follows (its native_s1c_pure.h, read as a
//  reference): exact argument counts and sizes, what a buffer may be, where a
//  mapping may sit, which flags mean what in a page-table entry.
//
//  Freestanding: memory and registers come through Backend, so the same code
//  runs in the kext, in test/atomdump.cpp's checks, and under the real RADV
//  driver on a host (test/n48n-host).
//

#ifndef RDNA4N48N_hpp
#define RDNA4N48N_hpp

#include <stddef.h>
#include <stdint.h>

#include "../userspace/vulkan/navi48_native_abi.h"
#include "vmtree.hpp"

namespace N48N {

// IOReturn values, as the interface's contract names them.
constexpr uint32_t kSuccess = 0, kNoMemory = 0xe00002bd, kNoResources = 0xe00002be, kBadArgument = 0xe00002c2,
                   kUnsupported = 0xe00002c7, kBusy = 0xe00002d5, kTimeout = 0xe00002d6, kNotReady = 0xe00002d8,
                   kAborted = 0xe00002eb, kNotResponding = 0xe00002ed, kNotFound = 0xe00002f0;

// Per-client limits on wired system memory (RADV's GTT heap). Their kext and Mesa's stand-in had 512 MiB and 64 MiB a
// buffer; FSR 4 asks for a 500 MiB descriptor pool, which lands here when the CPU's part of VRAM cannot hold it.
constexpr uint64_t kSystemCap = 2048ull << 20, kSystemMaxBuffer = 1024ull << 20;
// The caller's own memory (BoImportHost): a buffer at most, and all of a client's at most (apart from kSystemCap).
constexpr uint64_t kImportMaxBuffer = 64ull << 20, kImportCap = 2ull << 30;
constexpr uint32_t kMaxMaps = 4096;
constexpr uint64_t kVaFirst = 0x10000, kVaBits = 48;
constexpr uint64_t kVaKextFirst = 0x7fffff000000ull;   // [this, 2^47): the kext's (a session's MES queue pages), never the client's
// Work that makes no progress for this long is lost (amdgpu gives its graphics queue the same 10 s): the call
// that notices answers "timeout", every later submit and wait "aborted". The client is finished; whether the
// queue is, is the backend's (Backend::lost: the kext gets its ring back after a shader's fault).
constexpr uint64_t kLostAfterNs = 10000000000ull;

// One buffer's storage, as the backend placed it.
struct Memory {
	uint64_t token;        // the backend's own name for it
	uint64_t physical;     // VRAM: GPU-physical address of its first byte (it is contiguous)
	bool     system;       // system memory: its pages are wherever Backend::systemPage says
	bool     cpuVisible;   // the CPU can map it
	bool     high;         // VRAM from the pool the CPU cannot reach
	uint64_t scanout;      // the address a display reads it by; 0 = it cannot be shown
	bool     imported;     // the client's own pages (BoImportHost), wired: not the CPU's through the kext, nor a display's
};

struct Pools { uint64_t visibleTotal, visibleFree, highTotal, highFree; };

// The queues a submission goes to, by its IBs' ip_type.
constexpr uint32_t kQueueGfx = 0, kQueueVcn = 1, kQueueJpeg = 2, kQueues = 3;
// The longest command buffer the JPEG queue takes (Mesa's JPEG decode command is at most 128 dwords).
constexpr uint32_t kJpegMaxIbDwords = 256;

// One command buffer of a submission, at the client's own address. JPEG: `words`, the checked copy the kext runs instead.
struct Ib { uint64_t va; uint32_t dwords; const uint32_t *words; };

struct Backend {
	void *context;
	// `bytes` are whole pages. VRAM the CPU can reach comes zeroed, and so does system memory.
	bool     (*allocVram)(void *context, uint64_t bytes, uint64_t align, bool highAllowed, Memory &out);
	bool     (*allocSystem)(void *context, uint64_t bytes, Memory &out);
	// `bytes` (whole pages) of the client's own address space at `address`, wired for the card. May be null: no imports.
	bool     (*importSystem)(void *context, uint64_t address, uint64_t bytes, Memory &out);
	void     (*free)(void *context, const Memory &m, uint64_t bytes);
	uint64_t (*systemPage)(void *context, const Memory &m, uint64_t page);   // GPU-physical address of one page
	VmTree::Pages tables;
	void     (*flush)(void *context);        // the address space's translation caches, after its table changed
	bool     (*readRegs)(void *context, uint32_t dword, uint32_t count, uint32_t *out);
	void     (*pools)(void *context, Pools &out);

	// Work, on one of the queues (kQueueGfx, kQueueVcn, kQueueJpeg). The command buffers run in the client's address space, in
	// order; when the card is through with them it reports `sequence` for that queue. kSuccess; kBusy if the queue
	// has no room until what is on it has finished; or why the queue cannot take work at all.
	uint32_t (*submit)(void *context, uint32_t queue, const Ib *ibs, uint32_t count, uint32_t sequence);
	uint32_t (*finished)(void *context, uint32_t queue);     // the last sequence the card reported on the queue
	void     (*lost)(void *context, uint32_t queue);         // work did not finish: the backend gets the queue back, or shuts it
	// Whether the video queue takes work, and its firmware and IP versions (n48n_info). May be null: no video queue.
	bool     (*video)(void *context, uint32_t &firmware, uint32_t &ipVersion);
	// Whether the JPEG queue takes work, and `bytes` of a buffer the CPU reaches (a JPEG command buffer to check). May be null.
	bool     (*jpeg)(void *context);
	bool     (*load)(void *context, const Memory &m, uint64_t offset, void *out, uint64_t bytes);
	uint64_t (*now)(void *context);          // nanoseconds, monotonic
	void     (*pause)(void *context);        // a short sleep between two looks at `finished`
	// Eight bytes into a buffer the CPU reaches (the fence a submission asked for).
	void     (*store)(void *context, const Memory &m, uint64_t offset, uint64_t value);

	// One display for the client's pictures. scanQuery: what it shows now, as the interface has it (the
	// "acquired" fields are the caller's). scanAcquire: its plane is the client's from here on, kBusy if it is not
	// to be had. scanShow: the buffer at `address`, of this shape, shown from the next vertical blank, which is
	// waited for; the frame it appeared in. scanRelease: what the plane showed before is shown again (true if
	// the display confirms it).
	bool     (*scanQuery)(void *context, n48n_scan_query &q);
	uint32_t (*scanAcquire)(void *context);
	uint32_t (*scanShow)(void *context, uint64_t address, uint32_t width, uint32_t height, uint32_t pitchBytes,
	                     uint64_t &frame);
	bool     (*scanRelease)(void *context);
};

struct Buffer {
	Memory   memory;
	uint64_t bytes;        // 0 = the handle is free
	bool     uncached;
};

class Client {
public:
	// A fresh, empty address space. `vmid` and `build` are only reported back.
	bool open(const Backend &backend, uint32_t vmid, uint32_t build, uint32_t gcVersion);
	// Waits for the client's work on the queue (until it finished or counts as lost). False if it is lost.
	bool quiesce();
	// One look at the client's work, for a caller that waits with its own lock released between looks: kSuccess when all of it
	// has finished, kBusy while some is still running, kTimeout or kAborted once it counts as lost.
	uint32_t settle();
	// Everything the client still holds goes back: mappings, buffers, the table. Quiesces first.
	void close();

	// One IOConnectCallMethod: scalars in and out, a structure in and out. On entry *nOut and
	// *structOutSize are what the caller has room for, on return what was written. An IOReturn.
	uint32_t call(uint32_t selector, const uint64_t *in, uint32_t nIn, const void *structIn, size_t structInSize,
	              uint64_t *out, uint32_t *nOut, void *structOut, size_t *structOutSize);

	// For the CPU mapping of a buffer (IOConnectMapMemory64 with its handle); null if there is none.
	const Buffer *buffer(uint32_t handle) const;
	uint64_t root() const { return rootPage; }

private:
	struct Map { uint64_t va, bytes, offset; uint32_t handle, flags; };   // bytes 0 = free; va is the 48-bit one

	Backend  be {};
	bool     opened { false }, greeted { false };
	uint32_t vmid { 0 }, build { 0 }, gcVersion { 0 };
	uint64_t rootPage { 0 };
	uint64_t systemUsed { 0 };
	uint64_t importedBytes { 0 };
	Buffer   buffers[N48N_MAX_BOS] {};
	Map      maps[kMaxMaps] {};
	bool     contexts[N48N_MAX_CTX + 1] {};
	// Work: sequences count from 1; `jobs` are the submissions the card has not reported yet, oldest first.
	// fenceHandle 0 = no fence asked for. Each queue finishes its own jobs in order; a job counts as retired once its
	// queue reported it and every job before it is retired, so a wait for a sequence covers all submissions before it.
	struct Job { uint64_t sequence; uint32_t fenceHandle, fenceOffset, queue; };
	uint64_t emitted { 0 }, retired { 0 }, progressAt { 0 };
	bool     lost { false };
	Job      jobs[N48N_FENCE_SLOTS] {};
	uint32_t jobCount { 0 };
	uint32_t jpegWords[kJpegMaxIbDwords] {};   // the JPEG command buffer being submitted, as checked
	uint32_t jpegRun[kJpegMaxIbDwords] {};     // its copy that runs, with longer waits (jpegLengthenWaits)
	// The display: taken or not, the plane's shape when it was taken, and the buffers registered to be shown.
	struct Slot { uint64_t address, latchedFrame; uint32_t handle, presents; bool used; };
	bool     scanAcquired { false };
	uint32_t scanWidth { 0 }, scanHeight { 0 }, scanPitchBytes { 0 }, scanFront { N48N_SCAN_NO_SLOT };
	uint64_t scanConsole { 0 }, scanPresents { 0 }, scanRefused { 0 };
	Slot     slots[N48N_SCAN_MAX_SLOTS] {};

	uint32_t create(const n48n_gem_create_in &in, uint64_t *out);
	uint32_t release(uint32_t handle);
	uint32_t import(const uint64_t *in, uint64_t *out);
	uint32_t mapping(const n48n_gem_va &v);
	uint32_t context(const n48n_ctx &in, n48n_ctx &out);
	void     info(n48n_info &out);
	uint32_t submit(const void *structIn, size_t structInSize, uint64_t *out);
	bool     covered(uint64_t va, uint64_t bytes) const;
	bool     readVa(uint64_t va, void *out, uint64_t bytes) const;   // from one mapping of a buffer the CPU reaches
	void     retire();
	uint32_t waitFor(uint64_t sequence, uint64_t timeoutNs);
	uint32_t scan(uint32_t selector, const uint64_t *in, const void *structIn, uint64_t *out, void *structOut);
	bool     scanGiveBack();
	void     unmapTable(const Map &m);
	bool     carve(uint64_t va, uint64_t bytes, bool room);
	void     record(const Map &m, bool join);
	void     reset();
};

} // namespace N48N

#endif /* RDNA4N48N_hpp */
