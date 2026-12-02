//
//  gputimeline.hpp
//  AMDRadeonRDNA4
//
//  A timeline of the runtime's gfx submissions and of the waits and holds of its lock, for finding out where one process's frames wait
//  behind another's (docs/gpu-parallel-plan.md). Each gfx IB a client submits gets a record: when its call came in, when it had the
//  runtime's lock, when its doorbell rang, and two GPU timestamps the ring packets around it write: when the command processor reached it
//  (top of pipe) and when its work was done (bottom of pipe). A lock record says which call waited for the lock or held it long.
//
//  Freestanding and not thread-safe: the runtime holds its lock around every call (runtime.cpp); the host test drives it directly.
//  Read out by debug.rdna4_gputimeline (compute.cpp), decoded by tools/rig/gpu-timeline.py.
//

#ifndef GpuTimeline_hpp
#define GpuTimeline_hpp

#include <stddef.h>
#include <stdint.h>

namespace GpuTimeline {

enum : uint8_t {
	kDone   = 1,       // complete: a lock record from the start, a submission once its bottom-of-pipe stamp came
	kLost   = 2,       // its stamps never came (the ring was wedged or reset before), or its slot was needed again first
	kLock   = 4,       // a lock record (not a submission)
	kPooled = 8,       // a submission with a VMID from the pool (rdna4-vmshared=2)
	kQueue1 = 16,      // a submission to gfx queue 1 (debug.rdna4_gfxq1), not ring 0
	kMes = 32,         // a submission to the client's own MES gfx queue (debug.rdna4_mes=5/6)
	kN48n = 64,        // a Vulkan (RADV, N48N) submission, written into ring 0 by n48nkext.cpp
};

// The readout's record: 72 bytes, as tools/rig/gpu-timeline.py unpacks it ("<5Q3IH2B16s").
struct Record {
	uint64_t entered;    // mach_absolute_time: the call came in (a lock record: the lock was asked for)
	uint64_t locked;     // ... the runtime's lock was taken
	uint64_t kicked;     // ... the doorbell rang (a lock record: the lock was let go)
	uint64_t gpuStart;   // GPU clock: the command processor reached the IB (COPY_DATA of the timestamp before it); 0: not seen
	uint64_t gpuEnd;     // GPU clock: its work was done (bottom-of-pipe RELEASE_MEM after it); 0: not seen
	uint32_t pid;
	uint32_t fence;      // the client's gfx fence value (a lock record: the source line that took the lock)
	uint32_t dwords;     // the IB's length (a lock record: microseconds the scope let the lock go in between, a fence wait's sleeps)
	uint16_t ahead;      // submissions of every client still in the ring when it went in
	uint8_t  vmid;
	uint8_t  flags;
	char     name[16];   // the process (proc_selfname), "kernel_task" for the kext's own threads
};
static_assert(sizeof(Record) == 72, "the readout's record layout");

// The readout's header, then `count` records, oldest first.
struct Header {
	uint32_t magic;           // kMagic
	uint32_t version;         // 1
	uint32_t recordBytes;     // sizeof(Record)
	uint32_t count;
	uint64_t dropped;         // records overwritten before they were read
	uint32_t timebaseNumer;   // mach_absolute_time units to ns
	uint32_t timebaseDenom;
	uint64_t gpuHz;           // the GPU clock's rate as the kext assumes it (gfx12: 100 MHz)
	uint64_t capacity;
};
static_assert(sizeof(Header) == 48, "the readout's header layout");

constexpr uint32_t kMagic = 0x314c5452;   // "RTL1"
constexpr uint32_t kSlots = 512;          // GPU timestamp pairs: more than can be in the ring at once (kMaxGfxOutstanding)
constexpr uint32_t kSlotBytes = 16;       // start, end
constexpr uint64_t kGpuHz = 100000000;

class Ring {
public:
	// `records`: `capacity` of them; `slots`: kSlots pairs of qwords the GPU writes (start, end), CPU-readable.
	void init(Record *records, uint32_t capacity, volatile uint64_t *slots);
	bool ready() const { return recs && cap; }

	// A submission about to go into the ring: its record (filled by the caller, flags 0 or kPooled), and `slot`: the pair its packets
	// write, zeroed here. Older submissions whose stamps came are harvested first.
	Record *beginSubmit(uint32_t &slot);
	// A lock record: complete as it is made.
	Record *beginLock();
	// A submission that did not go in after all (the ring refused a packet): marked lost.
	void abandon(Record *r);
	// Submissions whose bottom-of-pipe stamp came, in ring order: copied into their records.
	void harvest();
	// Every submission still waiting for its stamps marked lost (the ring was reset or wedged: they never come).
	void loseAll();
	// The complete records since the last drain, oldest first, at most `max`; `dropped` counts those overwritten unread.
	size_t drain(Record *out, size_t max, uint64_t &dropped);

	uint64_t made() const { return next; }

private:
	Record *recs { nullptr };
	uint32_t cap { 0 };
	volatile uint64_t *stamps { nullptr };
	uint64_t next { 0 };        // records made
	uint64_t done { 0 };        // records [0, done) complete or lost
	uint64_t read { 0 };        // records [0, read) drained
	uint64_t slotNext { 0 };    // slots handed out, one a submission, in record order
	uint64_t slotDone { 0 };    // slots [0, slotDone) harvested: the harvest walks records and slots in step
	uint64_t dropped { 0 };

	Record &at(uint64_t i) const { return recs[i % cap]; }
	Record *make();
	void retireOldest();        // the oldest incomplete record (a submission) lost, its slot given up
};

} // namespace GpuTimeline

#endif /* GpuTimeline_hpp */
