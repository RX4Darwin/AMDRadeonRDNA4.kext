//
//  n48n.cpp
//  AMDRadeonRDNA4
//
//  See n48n.hpp.
//

#include "n48n.hpp"
#include "gpuvm.hpp"

namespace N48N {

namespace {

constexpr uint64_t kPage = GpuVm::kPageBytes;
constexpr uint64_t kVaMask = (1ull << kVaBits) - 1;
constexpr uint64_t kMaxAlign = 2ull << 20;
// AMDGPU_PTE_MTYPE_GFX12(MTYPE_UC): uncached. Everything else is NC, zero.
constexpr uint64_t kMtypeUc = 2ull << 54;

// Bits 63..47 of a GPU address all equal: it is one of the two halves of the 48-bit space.
constexpr bool canonical(uint64_t va) { return (va >> 47) == 0 || (va >> 47) == 0x1ffff; }

// What a mapping's flags and its buffer make of a page-table entry (gmc_v12_0_get_vm_pte):
// permissions as asked, uncached if either the mapping or the buffer says so, and system
// memory marked as such.
constexpr uint64_t leafFlags(uint32_t vmFlags, bool uncached, bool system) {
	return GpuVm::kValid | ((vmFlags & N48N_VM_PAGE_READABLE) ? GpuVm::kReadable : 0) |
	       ((vmFlags & N48N_VM_PAGE_WRITEABLE) ? GpuVm::kWritable : 0) |
	       ((vmFlags & N48N_VM_PAGE_EXECUTABLE) ? GpuVm::kExecutable : 0) |
	       (((vmFlags & N48N_VM_MTYPE_MASK) == N48N_VM_MTYPE_UC || uncached) ? kMtypeUc : 0) |
	       (system ? GpuVm::kSystem | GpuVm::kSnooped : 0);
}

template <typename T> T read(const void *p) {
	T v;
	__builtin_memcpy(&v, p, sizeof(v));
	return v;
}

// A JPEG command buffer the kext may run: pairs of a packet and its value, each a write (type 0, no condition) or a
// register wait (type 3, condition 3), or a no-op, as amdgpu_jpeg_dec_parse_cs allows. Its register range (0x4000..0x41c2
// outside the atomic 0x4120..0x412a) also holds the decoder's address-space and ring registers (UVD_LMI_JPEG_VMID 0x40a6,
// the IB, ring and fence addresses), with which a command buffer could reach another client's memory or physical memory;
// so only the registers Mesa's decode command writes are taken: the decoder's own 0x4000..0x405f without the fence command
// and its data (UVD_JPEG_GPCOM_CMD/DATA0/DATA1 0x404d..0x404f: command 8 writes the data to the ring's or the IB's write
// address, which are the kext's, in address space 0), the IB's wait timer and reference 0x408e..0x408f, the bitstream and
// picture addresses 0x40b2..0x40b5 (in the client's address space) and the plane bases 0x41c0..0x41c2.
bool jpegPacketsValid(const uint32_t *w, uint32_t dwords) {
	for (uint32_t i = 0; i < dwords; i += 2) {
		const uint32_t reg = w[i] & 0x3ffff, res = w[i] >> 18 & 0x3f, cond = w[i] >> 24 & 0xf, type = w[i] >> 28 & 0xf;
		const bool allowed = (reg >= 0x4000 && reg <= 0x405f && (reg < 0x404d || reg > 0x404f)) || reg == 0x408e || reg == 0x408f ||
		                     (reg >= 0x40b2 && reg <= 0x40b5) || (reg >= 0x41c0 && reg <= 0x41c2);
		if (w[i] == 0x60000000)   // type 6: a no-op
			continue;
		if (res || !allowed || !((type == 0 && cond == 0) || (type == 3 && cond == 3)))
			return false;
	}
	return true;
}

// The copy of a checked JPEG command buffer that runs. Mesa's ends a decode with register waits (the bitstream read, the
// picture written), but a wait on this block gives up when its timer runs out, without a sign: 9.6 ms at most, with
// JRBC_IB_COND_RD_TIMER 0x00ffffff, and continuous poll is not honoured (card, 2026-12-01, docs/jpeg-plan.md); Mesa's
// 0x01400200 gives up after microseconds, so the fence came before the picture. Here every timer write gets the maximum and
// each wait is repeated as often as the room allows (a wait that is met passes at once). Returns the copy's dwords.
// ponytail: Mesa's command (4 waits in some 72 dwords) gets 24 of each, some 0.23 s; a slower picture is still read early.
uint32_t jpegLengthenWaits(const uint32_t *in, uint32_t dwords, uint32_t *out) {
	constexpr uint32_t kIbCondRdTimer = 0x408e, kLongest = 0x00ffffff;
	auto isWait = [](uint32_t packet) { return (packet >> 28) == 3; };   // (type 3: the only waits jpegPacketsValid lets through)
	uint32_t waits = 0;
	for (uint32_t i = 0; i < dwords; i += 2)
		waits += isWait(in[i]);
	const uint32_t repeats = waits ? 1 + (kJpegMaxIbDwords - dwords) / 2 / waits : 1;
	uint32_t n = 0;
	for (uint32_t i = 0; i < dwords; i += 2)
		for (uint32_t k = isWait(in[i]) ? repeats : 1; k; k--)
			out[n++] = in[i], out[n++] = in[i] == kIbCondRdTimer ? kLongest : in[i + 1];
	return n;
}

} // namespace

bool Client::open(const Backend &backend, uint32_t id, uint32_t kextBuild, uint32_t gc) {
	if (opened)
		return false;
	reset();
	be = backend;
	vmid = id;
	build = kextBuild;
	gcVersion = gc;
	if (!be.tables.alloc(be.tables.context, rootPage))
		return false;
	opened = true;
	return true;
}

void Client::close() {
	if (!opened)
		return;
	(void)quiesce();
	(void)scanGiveBack();
	for (uint32_t h = 1; h < N48N_MAX_BOS; h++)
		if (buffers[h].bytes)
			be.free(be.context, buffers[h].memory, buffers[h].bytes);
	VmTree::destroy(be.tables, rootPage);
	be.flush(be.context);
	reset();
}

// In place: the tables are a few hundred KiB, more than a kernel stack holds as a temporary.
void Client::reset() { __builtin_memset(static_cast<void *>(this), 0, sizeof(*this)); }

const Buffer *Client::buffer(uint32_t handle) const {
	return handle && handle < N48N_MAX_BOS && buffers[handle].bytes ? &buffers[handle] : nullptr;
}

uint32_t Client::create(const n48n_gem_create_in &in, uint64_t *out) {
	if (in.bo_size == 0 || in.bo_size > (1ull << 40))
		return kBadArgument;
	if (in.alignment && ((in.alignment & (in.alignment - 1)) || in.alignment > kMaxAlign))
		return kBadArgument;
	const uint64_t bytes = (in.bo_size + kPage - 1) & ~(kPage - 1);
	const uint64_t align = in.alignment < kPage ? kPage : in.alignment;
	const uint64_t flags = in.domain_flags;
	if (in.domains == 0 || (in.domains & ~static_cast<uint64_t>(N48N_GEM_DOMAIN_GTT | N48N_GEM_DOMAIN_VRAM)))
		return kUnsupported;
	if (flags & (N48N_GEM_ENCRYPTED | N48N_GEM_CP_MQD_GFX9 | N48N_GEM_PREEMPTIBLE))
		return kUnsupported;

	uint32_t handle = 1;
	while (handle < N48N_MAX_BOS && buffers[handle].bytes)
		handle++;
	if (handle >= N48N_MAX_BOS)
		return kNoResources;

	Buffer b {};
	// The pool the CPU can reach first; the other only for a buffer the CPU will not touch.
	const bool highAllowed = (flags & N48N_GEM_NO_CPU_ACCESS) && !(flags & N48N_GEM_CPU_ACCESS_REQUIRED);
	const bool inVram = (in.domains & N48N_GEM_DOMAIN_VRAM) && be.allocVram(be.context, bytes, align, highAllowed, b.memory);
	// Video memory that cannot be had goes to system memory, as amdgpu_gem_object_create retries a VRAM-only buffer
	// in GTT: the pool the CPU reaches is small (a CPU-written descriptor pool of FSR 4's is 500 MiB).
	if (!inVram) {
		if (bytes > kSystemMaxBuffer || systemUsed + bytes > kSystemCap || !be.allocSystem(be.context, bytes, b.memory))
			return kNoMemory;
		systemUsed += bytes;
	}
	b.bytes = bytes;
	b.uncached = flags & N48N_GEM_UNCACHED;
	buffers[handle] = b;
	out[0] = handle;
	out[1] = bytes;
	out[2] = b.memory.system ? N48N_GEM_DOMAIN_GTT : N48N_GEM_DOMAIN_VRAM;
	out[3] = b.memory.system ? N48N_PLACED_ZEROED
	         : b.memory.high ? N48N_PLACED_HI_POOL : (N48N_PLACED_CPU_MAPPABLE | N48N_PLACED_ZEROED);
	return kSuccess;
}

void Client::unmapTable(const Map &m) { VmTree::unmap(be.tables, rootPage, m.va, m.bytes / kPage); }

uint32_t Client::release(uint32_t handle) {
	if (!buffer(handle))
		return kNotFound;
	// ponytail: work on the queue may use any buffer, so all of it is waited for; a list of each submission's
	// buffers if freeing while the queue is busy turns out to matter.
	(void)quiesce();
	// A buffer registered for the display may be the one shown: the display goes back first, all of it.
	for (const Slot &slot : slots)
		if (slot.used && slot.handle == handle) {
			(void)scanGiveBack();
			break;
		}
	// Its mappings go first, and the GPU must have forgotten them before the memory is anyone else's.
	bool mapped = false;
	for (Map &m : maps)
		if (m.bytes && m.handle == handle) {
			unmapTable(m);
			m = Map {};
			mapped = true;
		}
	if (mapped)
		be.flush(be.context);
	Buffer &b = buffers[handle];
	if (b.memory.imported)
		importedBytes -= b.bytes;
	else if (b.memory.system)
		systemUsed -= b.bytes;
	be.free(be.context, b.memory, b.bytes);
	b = Buffer {};
	return kSuccess;
}

// BoImportHost: the caller's pages at in[0] (in[1] bytes) as a buffer, mapped at in[3] with the GemVa flags in[2] if in[3] is not 0.
// A system buffer as any other to the address space; the CPU reaches it through the caller's own mapping only.
uint32_t Client::import(const uint64_t *in, uint64_t *out) {
	const uint64_t address = in[0], bytes = in[1], flags = in[2], va = in[3];

	if (!bytes || bytes > kImportMaxBuffer || ((address | bytes) & (kPage - 1)) || address + bytes < address || (!va && flags))
		return kBadArgument;

	if (!be.importSystem)
		return kUnsupported;

	if (importedBytes + bytes > kImportCap)
		return kNoMemory;

	uint32_t handle = 1;
	while (handle < N48N_MAX_BOS && buffers[handle].bytes)
		handle++;
	if (handle >= N48N_MAX_BOS)
		return kNoResources;

	Buffer b {};
	if (!be.importSystem(be.context, address, bytes, b.memory))
		return kNoMemory;

	b.bytes = bytes;
	buffers[handle] = b;
	importedBytes += bytes;

	if (va) {
		n48n_gem_va v {};
		v.handle = handle;
		v.operation = N48N_VA_OP_MAP;
		v.flags = static_cast<uint32_t>(flags);
		v.va_address = va;
		v.map_size = bytes;
		const uint32_t r = mapping(v);
		if (r != kSuccess) {
			(void)release(handle);
			return r;
		}
	}

	out[0] = handle;
	out[1] = bytes;
	out[2] = va;
	out[3] = N48N_PLACED_HOST_IMPORT;
	return kSuccess;
}

// Take [va, va + bytes) out of the mappings recorded: those inside it go, those across an end are cut back, one
// around it is split in two. Their table entries stay, for the caller to overwrite or clear. False, with nothing
// changed, if there would be no free slot left for the split and, with `room`, one more mapping.
bool Client::carve(uint64_t va, uint64_t bytes, bool room) {
	const uint64_t end = va + bytes;
	uint32_t free = 0, needed = room;
	for (const Map &m : maps) {
		if (!m.bytes || (va <= m.va && m.va + m.bytes <= end))
			free++;
		else if (m.va < va && end < m.va + m.bytes)
			needed++;
	}
	if (free < needed)
		return false;
	Map split {};
	for (Map &m : maps) {
		const uint64_t mEnd = m.va + m.bytes;
		if (!m.bytes || mEnd <= va || end <= m.va)
			continue;
		if (m.va < va && end < mEnd)
			split = Map { end, mEnd - end, m.offset + (end - m.va), m.handle, m.flags };
		if (va <= m.va && mEnd <= end) {
			m = Map {};
		} else if (m.va < va) {
			m.bytes = va - m.va;
		} else {
			m.offset += end - m.va;
			m.bytes = mEnd - end;
			m.va = end;
		}
	}
	if (split.bytes)
		for (Map &m : maps)
			if (!m.bytes) {
				m = split;
				break;
			}
	return true;
}

// Record a mapping; with `join`, joined to a neighbour that continues it (the same buffer, its next bytes, the same
// flags; any two PRT ranges): sparse binding cuts a reservation into many pieces and puts it back together. A buffer's
// own MAP is never joined, so UNMAP finds it as it was made. carve() made room.
void Client::record(const Map &n, bool join) {
	Map *left = nullptr, *right = nullptr, *slot = nullptr;
	for (Map &m : maps) {
		if (!m.bytes) {
			if (!slot)
				slot = &m;
			continue;
		}
		if (!join || m.handle != n.handle || m.flags != n.flags)
			continue;
		if (m.va + m.bytes == n.va && (!n.handle || m.offset + m.bytes == n.offset))
			left = &m;
		else if (n.va + n.bytes == m.va && (!n.handle || n.offset + n.bytes == m.offset))
			right = &m;
	}
	if (left) {
		left->bytes += n.bytes;
		if (right) {
			left->bytes += right->bytes;
			*right = Map {};
		}
	} else if (right) {
		right->bytes += n.bytes;
		right->va = n.va;
		right->offset = n.offset;
	} else {
		*slot = n;
	}
}

// Linux's GEM_VA: MAP a buffer or a PRT range where nothing is mapped, UNMAP a buffer's mapping as it was made,
// REPLACE whatever is in a range with a buffer or PRT (sparse binding), CLEAR a range. A PRT page reads as zero and
// drops writes instead of faulting (gmc_v12_0_get_vm_pte: PRT, snooped, system, not valid, no address).
uint32_t Client::mapping(const n48n_gem_va &v) {
	if (v._pad || v.vm_timeline_point || v.vm_timeline_syncobj_out || v.num_syncobj_handles ||
	    v.input_fence_syncobj_handles)
		return kBadArgument;
	const uint32_t op = v.operation;
	if (op != N48N_VA_OP_MAP && op != N48N_VA_OP_UNMAP && op != N48N_VA_OP_CLEAR && op != N48N_VA_OP_REPLACE)
		return kBadArgument;
	const bool prt = v.flags & N48N_VM_PAGE_PRT;
	const Buffer *b = nullptr;
	if (op == N48N_VA_OP_CLEAR || prt) {
		const uint32_t allowed = N48N_VM_DELAY_UPDATE | (op == N48N_VA_OP_CLEAR ? 0 : N48N_VM_PAGE_PRT);
		if (v.handle || v.offset_in_bo || (v.flags & ~allowed) || op == N48N_VA_OP_UNMAP)
			return kBadArgument;
	} else if (!(b = buffer(v.handle))) {
		return kNotFound;
	}
	if (!canonical(v.va_address) || ((v.va_address | v.offset_in_bo | v.map_size) & (kPage - 1)) || v.map_size == 0)
		return kBadArgument;
	const uint64_t va = v.va_address & kVaMask, pages = v.map_size / kPage;
	// Inside one half of the address space: never across the seam at bit 47.
	if (va < kVaFirst || v.map_size > kVaMask + 1 - va || (va >> 47) != ((va + v.map_size - 1) >> 47))
		return kBadArgument;
	if (va < (1ull << 47) && va + v.map_size > kVaKextFirst)   // the kext's own pages there
		return kBadArgument;
	if (b && (v.offset_in_bo > b->bytes || v.map_size > b->bytes - v.offset_in_bo))
		return kBadArgument;

	if (op == N48N_VA_OP_UNMAP) {
		for (Map &m : maps)
			if (m.bytes && m.handle == v.handle && m.va == va && m.bytes == v.map_size) {
				(void)quiesce();
				unmapTable(m);
				m = Map {};
				be.flush(be.context);
				return kSuccess;
			}
		return kBadArgument;
	}
	if (op == N48N_VA_OP_CLEAR) {
		if (!carve(va, v.map_size, false))
			return kNoMemory;
		VmTree::unmap(be.tables, rootPage, va, pages);
		be.flush(be.context);
		return kSuccess;
	}

	const uint32_t known = N48N_VM_DELAY_UPDATE | N48N_VM_PAGE_READABLE | N48N_VM_PAGE_WRITEABLE |
	                       N48N_VM_PAGE_EXECUTABLE | N48N_VM_MTYPE_MASK | N48N_VM_PAGE_NOALLOC;
	if (b && ((v.flags & ~known) || ((v.flags & N48N_VM_MTYPE_MASK) >> 5) > 5))
		return kBadArgument;
	if (op == N48N_VA_OP_MAP)
		for (const Map &m : maps)
			if (m.bytes && va < m.va + m.bytes && m.va < va + v.map_size)
				return kBadArgument;   // over a mapping that is there
	if (!carve(va, v.map_size, true))
		return kNoMemory;

	const Map m { va, v.map_size, v.offset_in_bo, v.handle, v.flags };
	bool ok = true;
	if (!b) {
		constexpr uint64_t leaf = GpuVm::kPrt | GpuVm::kSnooped | GpuVm::kSystem;
		for (uint64_t i = 0; ok && i < pages; i++)
			ok = VmTree::map(be.tables, rootPage, va + i * kPage, 0, 1, leaf);
	} else if (!b->memory.system) {
		ok = VmTree::map(be.tables, rootPage, va, b->memory.physical + v.offset_in_bo, pages,
		                 leafFlags(v.flags, b->uncached, false));
	} else {
		const uint64_t leaf = leafFlags(v.flags, b->uncached, true), first = v.offset_in_bo / kPage;
		for (uint64_t i = 0; ok && i < pages; i++)
			ok = VmTree::map(be.tables, rootPage, va + i * kPage, be.systemPage(be.context, b->memory, first + i), 1, leaf);
	}
	if (!ok) {
		// The range is empty now, as after a CLEAR.
		unmapTable(m);
		be.flush(be.context);
		return kNoMemory;
	}
	record(m, prt || op == N48N_VA_OP_REPLACE);
	be.flush(be.context);
	return kSuccess;
}

uint32_t Client::context(const n48n_ctx &in, n48n_ctx &out) {
	out = n48n_ctx {};
	if (in.op == N48N_CTX_OP_ALLOC) {
		uint32_t id = 1;
		while (id <= N48N_MAX_CTX && contexts[id])
			id++;
		if (id > N48N_MAX_CTX)
			return kNoResources;
		contexts[id] = true;
		out.op = id;   // the id comes back in the first dword
		return kSuccess;
	}
	if (in.op == N48N_CTX_OP_FREE) {
		if (in.ctx_id == 0 || in.ctx_id > N48N_MAX_CTX || !contexts[in.ctx_id])
			return kNotFound;
		contexts[in.ctx_id] = false;
		return kSuccess;
	}
	// Whether the GPU was reset under this context: it was not.
	return in.op == N48N_CTX_OP_QUERY_STATE2 ? kSuccess : kBadArgument;
}

void Client::info(n48n_info &out) {
	Pools pools {};
	be.pools(be.context, pools);
	retire();
	out = n48n_info {};
	out.flags = lost ? N48N_INFO_HUNG : 0;
	uint32_t vcnFirmware = 0, vcnIp = 0;
	if (be.video && be.video(be.context, vcnFirmware, vcnIp)) {
		out.flags |= N48N_INFO_VCN;
		out.reserved[3] = vcnFirmware;
		out.reserved[4] = vcnIp;
	}
	if (be.jpeg && be.jpeg(be.context))
		out.flags |= N48N_INFO_JPEG;
	out.seq_emitted = emitted;
	out.seq_retired = retired;
	out.abi_version = N48N_ABI_VERSION;
	out.kext_build = build;
	out.reserved[2] = N48N_ABI_MINOR;
	out.vmid = vmid;
	out.gc_version = gcVersion;
	out.max_ibs = N48N_MAX_IBS;
	be.readRegs(be.context, 0x263e, 1, &out.gb_addr_config);
	out.vram_vis_total = pools.visibleTotal;
	out.vram_vis_free = pools.visibleFree;
	out.vram_hi_total = pools.highTotal;
	out.vram_hi_free = pools.highFree;
	out.gtt_cap = kSystemCap;
	out.gtt_used = systemUsed;
	out.gtt_max_bo = kSystemMaxBuffer;
	out.va_low_first = kVaFirst;
	out.va_low_last = 0x7fffffffffffull;
	out.va_high_first = 0xffff800000000000ull;
	out.va_high_last = ~0ull;
	out.max_bos = N48N_MAX_BOS;
	out.fence_slots = N48N_FENCE_SLOTS;
}

// Whether [va, va + bytes) lies in mappings the client made executable, end to end: a command buffer the card
// could not read would stop the queue for everyone.
bool Client::covered(uint64_t va, uint64_t bytes) const {
	for (uint64_t at = va, end = va + bytes; at < end;) {
		const Map *in = nullptr;
		for (const Map &m : maps)
			if (m.bytes && (m.flags & N48N_VM_PAGE_EXECUTABLE) && at >= m.va && at < m.va + m.bytes) {
				in = &m;
				break;
			}
		if (!in)
			return false;
		at = in->va + in->bytes;
	}
	return true;
}

bool Client::readVa(uint64_t va, void *out, uint64_t bytes) const {
	for (const Map &m : maps)
		if (m.bytes && va >= m.va && va + bytes <= m.va + m.bytes) {
			const Buffer *b = buffer(m.handle);
			return b && b->memory.cpuVisible && be.load(be.context, b->memory, m.offset + (va - m.va), out, bytes);
		}
	return false;
}

// Take note of what the card has finished, and write the fences those submissions asked for.
void Client::retire() {
	if (retired == emitted)
		return;
	// Each queue reports 32 bits of a sequence; far fewer than 2^31 submissions are ever on a queue.
	uint32_t finished[kQueues];
	for (uint32_t q = 0; q < kQueues; q++)
		finished[q] = be.finished(be.context, q);
	uint32_t done = 0;
	for (; done < jobCount && static_cast<int32_t>(finished[jobs[done].queue] - static_cast<uint32_t>(jobs[done].sequence)) >= 0;
	     done++)
		if (const Buffer *b = buffer(jobs[done].fenceHandle))
			be.store(be.context, b->memory, jobs[done].fenceOffset, jobs[done].sequence);
	if (!done)
		return;
	retired = jobs[done - 1].sequence;
	progressAt = be.now(be.context);
	for (uint32_t i = done; i < jobCount; i++)
		jobs[i - done] = jobs[i];
	jobCount -= done;
}

// Until the card has finished `sequence` or `timeoutNs` have passed: kSuccess either way, the caller compares.
// kTimeout for the call that finds the work lost, kAborted after that.
uint32_t Client::waitFor(uint64_t sequence, uint64_t timeoutNs) {
	const uint64_t start = be.now(be.context);
	for (;;) {
		retire();
		if (retired >= sequence)
			return kSuccess;
		if (lost)
			return kAborted;
		const uint64_t now = be.now(be.context);
		if (now - progressAt >= kLostAfterNs) {
			lost = true;
			const uint32_t queue = jobCount ? jobs[0].queue : kQueueGfx;   // (the oldest job's: the one that did not finish)
			jobCount = 0;          // their fences are never written
			be.lost(be.context, queue);
			return kTimeout;
		}
		if (now - start >= timeoutNs)
			return kSuccess;
		be.pause(be.context);
	}
}

bool Client::quiesce() { return opened && waitFor(emitted, ~0ull) == kSuccess; }

uint32_t Client::settle() {
	if (!opened)
		return kSuccess;
	const uint32_t r = waitFor(emitted, 0);
	return r != kSuccess ? r : retired >= emitted ? kSuccess : kBusy;
}

uint32_t Client::submit(const void *structIn, size_t structInSize, uint64_t *out) {
	if (lost)
		return kAborted;
	if (structInSize < sizeof(n48n_cs_in))
		return kBadArgument;
	const n48n_cs_in h = read<n48n_cs_in>(structIn);
	if (h.abi != N48N_ABI_VERSION || h.num_ibs < 1 || h.num_ibs > N48N_MAX_IBS ||
	    structInSize != sizeof(h) + h.num_ibs * sizeof(n48n_cs_ib) || h.reserved || (h.flags & ~N48N_CS_HAS_FENCE))
		return kBadArgument;
	if (h.ctx_id == 0 || h.ctx_id > N48N_MAX_CTX || !contexts[h.ctx_id])
		return kNotFound;

	Ib ibs[N48N_MAX_IBS];
	uint32_t ipType = 0, queue = kQueueGfx;
	for (uint32_t i = 0; i < h.num_ibs; i++) {
		const n48n_cs_ib ib =
			read<n48n_cs_ib>(static_cast<const uint8_t *>(structIn) + sizeof(h) + i * sizeof(n48n_cs_ib));
		if (i == 0) {
			ipType = ib.ip_type;
			queue = ipType == N48N_HW_IP_VCN_ENC ? kQueueVcn : ipType == N48N_HW_IP_VCN_JPEG ? kQueueJpeg : kQueueGfx;
			uint32_t vcnFirmware = 0, vcnIp = 0;
			if (queue == kQueueVcn && (!be.video || !be.video(be.context, vcnFirmware, vcnIp)))
				return kUnsupported;
			if (queue == kQueueJpeg && (!be.jpeg || !be.load || !be.jpeg(be.context)))
				return kUnsupported;
		}
		if (ib._pad || ib.ip_type != ipType || ib.ip_instance || ib.ring ||
		    (ipType != N48N_HW_IP_GFX && ipType != N48N_HW_IP_VCN_ENC && ipType != N48N_HW_IP_VCN_JPEG))
			return kBadArgument;
		if (queue != kQueueGfx && ib.flags)
			return kBadArgument;
		if (queue == kQueueJpeg && (h.num_ibs != 1 || ib.ib_bytes > kJpegMaxIbDwords * 4 || (ib.ib_bytes & 7)))
			return kBadArgument;
		if (!ib.ib_bytes || (ib.ib_bytes & 3) || ib.ib_bytes > 0xfffffu * 4)   // the packet's length field is 20 bits of dwords
			return kBadArgument;
		if (!canonical(ib.va_start) || (ib.va_start & 3))
			return kBadArgument;
		if (ib.flags & (N48N_IB_FLAG_CE | N48N_IB_FLAG_RESET_GDS_MAX_WAVE_ID | N48N_IB_FLAG_SECURE | N48N_IB_FLAG_EMIT_MEM_SYNC))
			return kUnsupported;
		if (ib.flags & ~(N48N_IB_FLAG_PREAMBLE | N48N_IB_FLAG_PREEMPT | N48N_IB_FLAG_TC_WB_NOT_INVALIDATE))
			return kBadArgument;
		if (!covered(ib.va_start & kVaMask, ib.ib_bytes))
			return kBadArgument;
		ibs[i] = Ib { ib.va_start, ib.ib_bytes / 4, nullptr };
		if (queue == kQueueJpeg) {   // read and checked here, run from the kext's copy (amdgpu_jpeg_dec_parse_cs)
			if (!readVa(ib.va_start & kVaMask, jpegWords, ib.ib_bytes) || !jpegPacketsValid(jpegWords, ib.ib_bytes / 4))
				return kBadArgument;
			ibs[i].dwords = jpegLengthenWaits(jpegWords, ib.ib_bytes / 4, jpegRun);
			ibs[i].words = jpegRun;
		}
	}

	if (h.flags & N48N_CS_HAS_FENCE) {
		const Buffer *b = buffer(h.fence_handle);
		if (!b)
			return kNotFound;
		// The fence is written by the CPU when the card reports the work done (retire), so the CPU must reach it.
		if ((h.fence_offset & 7) || h.fence_offset + 8ull > b->bytes || !b->memory.cpuVisible)
			return kBadArgument;
	} else if (h.fence_handle || h.fence_offset) {
		return kBadArgument;
	}

	retire();
	uint32_t r = jobCount == N48N_FENCE_SLOTS ? waitFor(jobs[0].sequence, ~0ull) : kSuccess;
	if (r != kSuccess)
		return r;
	const uint32_t sequence = static_cast<uint32_t>(emitted + 1);
	r = be.submit(be.context, queue, ibs, h.num_ibs, sequence);
	// busy: room once the oldest job is done (a capped client keeps the rest of its work in flight)
	while (r == kBusy && jobCount && (r = waitFor(jobs[0].sequence, ~0ull)) == kSuccess)
		r = be.submit(be.context, queue, ibs, h.num_ibs, sequence);
	if (r != kSuccess)
		return r;
	if (retired == emitted)
		progressAt = be.now(be.context);    // the clock for "lost" starts when work goes onto an idle queue
	emitted++;
	jobs[jobCount++] = Job { emitted, (h.flags & N48N_CS_HAS_FENCE) ? h.fence_handle : 0, h.fence_offset, queue };
	out[0] = emitted;
	return kSuccess;
}

// The plane back to what it showed before the client took it, and every registration dropped. True if there was
// nothing to give back or the display confirms it.
bool Client::scanGiveBack() {
	const bool was = scanAcquired;
	scanAcquired = false;
	scanFront = N48N_SCAN_NO_SLOT;
	for (Slot &slot : slots)
		slot = Slot {};
	return !was || be.scanRelease(be.context);
}

// Selectors 9 to 14, their shapes already checked. A buffer is shown by the display's own address for it, not
// through the client's page table: it has to be VRAM, and of exactly the shape the plane had when it was taken.
uint32_t Client::scan(uint32_t selector, const uint64_t *in, const void *structIn, uint64_t *out, void *structOut) {
	n48n_scan_query q {};
	const bool live = be.scanQuery(be.context, q);
	switch (selector) {
	case N48N_SEL_SCAN_QUERY:
		if (!live)
			return kNotReady;
		q.acquired = scanAcquired;
		q.flags |= scanAcquired ? N48N_SCANQ_ACQUIRED : 0;
		if (scanAcquired)
			q.console_mc = scanConsole;
		__builtin_memcpy(structOut, &q, sizeof(q));
		return kSuccess;
	case N48N_SEL_SCAN_ACQUIRE: {
		if (in[0] != 0)
			return kBadArgument;
		if (scanAcquired)
			return kBusy;
		if (!live || !(q.flags & N48N_SCANQ_LIT) || !(q.flags & N48N_SCANQ_GEOM_OK))
			return kNotReady;
		const uint32_t r = be.scanAcquire(be.context);
		if (r != kSuccess)
			return r;
		scanAcquired = true;
		scanWidth = q.plane_w;
		scanHeight = q.plane_h;
		scanPitchBytes = q.pitch_px * 4;
		scanConsole = q.plane_mc;
		out[0] = scanConsole;
		out[1] = q.frame_count;
		return kSuccess;
	}
	case N48N_SEL_SCAN_REGISTER: {
		if (!scanAcquired)
			return kNotReady;
		const n48n_scan_reg r = read<n48n_scan_reg>(structIn);
		if (r.reserved0 || r.format != N48N_SCAN_FMT_ARGB8888 || r.width != scanWidth || r.height != scanHeight ||
		    r.pitch_bytes != scanPitchBytes)
			return kBadArgument;
		const Buffer *b = buffer(r.handle);
		if (!b)
			return kNotFound;
		const uint64_t bytes = static_cast<uint64_t>(r.pitch_bytes) * r.height;
		if (!b->memory.scanout || r.offset > b->bytes || bytes > b->bytes - r.offset)
			return kBadArgument;
		const uint64_t address = b->memory.scanout + r.offset;
		if (address & (kPage - 1))
			return kBadArgument;
		Slot *slot = nullptr;
		for (Slot &s : slots) {
			if (s.used && s.address == address)
				return kBadArgument;
			if (!s.used && !slot)
				slot = &s;
		}
		if (!slot)
			return kNoResources;
		*slot = Slot { address, 0, r.handle, 0, true };
		out[0] = static_cast<uint64_t>(slot - slots);
		out[1] = address;
		return kSuccess;
	}
	case N48N_SEL_SCAN_PRESENT: {
		if (!scanAcquired)
			return kNotReady;
		if (in[1] != 0 || in[0] >= N48N_SCAN_MAX_SLOTS || !slots[in[0]].used) {
			scanRefused++;
			return kBadArgument;
		}
		Slot &slot = slots[in[0]];
		uint64_t frame = 0;
		const uint32_t r = be.scanShow(be.context, slot.address, scanWidth, scanHeight, scanPitchBytes, frame);
		if (r != kSuccess) {
			scanRefused++;
			return r;
		}
		scanFront = static_cast<uint32_t>(in[0]);
		slot.presents++;
		slot.latchedFrame = frame;
		out[0] = ++scanPresents;
		out[1] = frame;
		out[2] = 0;       // no count of vertical-blank interrupts is kept: the call returns when the picture is up
		return kSuccess;
	}
	case N48N_SEL_SCAN_STATUS: {
		n48n_scan_status st {};
		st.acquired = scanAcquired;
		st.front_slot = scanFront;
		st.pending_slot = N48N_SCAN_NO_SLOT;      // a present is on the display when its call returns
		st.frame_count = q.frame_count;
		st.console_mc = scanAcquired ? scanConsole : q.plane_mc;
		st.plane_mc = q.plane_mc;
		st.earliest_mc = q.earliest_mc;
		st.presents = st.latched = st.latch_poll = scanPresents;
		st.refused = scanRefused;
		for (uint32_t i = 0; i < N48N_SCAN_MAX_SLOTS; i++) {
			const Slot &slot = slots[i];
			st.slot[i].mc = slot.address;
			st.slot[i].latched_frame = slot.latchedFrame;
			st.slot[i].used = slot.used;
			st.slot[i].flags = !slot.used ? 0 : i == scanFront ? N48N_SCANSLOT_INUSE : N48N_SCANSLOT_REUSABLE;
			st.slot[i].presents = st.slot[i].latches = slot.presents;
		}
		__builtin_memcpy(structOut, &st, sizeof(st));
		return kSuccess;
	}
	default: {   // N48N_SEL_SCAN_RELEASE: also when nothing is held
		out[0] = scanGiveBack();
		n48n_scan_query after {};
		out[1] = be.scanQuery(be.context, after) ? after.plane_mc : 0;
		return kSuccess;
	}
	}
}

uint32_t Client::call(uint32_t selector, const uint64_t *in, uint32_t nIn, const void *structIn, size_t structInSize,
                      uint64_t *out, uint32_t *nOut, void *structOut, size_t *structOutSize) {
	const uint32_t outRoom = nOut ? *nOut : 0;
	const size_t structRoom = structOutSize ? *structOutSize : 0;
	// Counts and sizes are checked exactly, as the contract has it.
	auto shape = [&](uint32_t scalarsIn, uint32_t scalarsOut, size_t bytesIn, size_t bytesOut) {
		return nIn == scalarsIn && outRoom == scalarsOut && structInSize == bytesIn && structRoom == bytesOut &&
		       (!scalarsIn || in) && (!scalarsOut || out) && (!bytesIn || structIn) && (!bytesOut || structOut);
	};
	if (!opened || (selector != N48N_SEL_HELLO && !greeted))
		return kNotReady;

	switch (selector) {
	case N48N_SEL_HELLO:
		if (!shape(2, 4, 0, 0) || (in[1] != 0 && in[1] != N48N_HELLO_F_MINOR))
			return kBadArgument;
		if (in[0] != N48N_ABI_VERSION)
			return kUnsupported;
		greeted = true;
		out[0] = N48N_ABI_VERSION | (in[1] ? static_cast<uint64_t>(N48N_ABI_MINOR) << 16 : 0);
		out[1] = build;
		out[2] = N48N_MAX_IBS;
		out[3] = vmid;
		return kSuccess;
	case N48N_SEL_QUERYINFO:
		if (!shape(0, 0, 0, sizeof(n48n_info)))
			return kBadArgument;
		info(*static_cast<n48n_info *>(structOut));
		return kSuccess;
	case N48N_SEL_READREGS:
		// GB_ADDR_CONFIG and its three neighbours, nothing else of the card.
		if (nIn != 3 || !in || in[1] < 1 || in[1] > 16 || in[2] != 0xffffffffull || !shape(3, 0, 0, in[1] * 4) ||
		    in[0] < 0x263e || in[0] > 0x2641 || in[1] - 1 > 0x2641 - in[0])
			return kBadArgument;
		return be.readRegs(be.context, static_cast<uint32_t>(in[0]), static_cast<uint32_t>(in[1]),
		                   static_cast<uint32_t *>(structOut)) ? kSuccess : kNotReady;
	case N48N_SEL_BOCREATE:
		if (!shape(0, 4, sizeof(n48n_gem_create_in), 0))
			return kBadArgument;
		return create(read<n48n_gem_create_in>(structIn), out);
	case N48N_SEL_BOFREE:
		return shape(1, 0, 0, 0) ? release(static_cast<uint32_t>(in[0])) : kBadArgument;
	case N48N_SEL_BO_IMPORT_HOST:
		return shape(4, 4, 0, 0) ? import(in, out) : kBadArgument;
	case N48N_SEL_GEMVA:
		return shape(0, 0, sizeof(n48n_gem_va), 0) ? mapping(read<n48n_gem_va>(structIn)) : kBadArgument;
	case N48N_SEL_CTX: {
		if (!shape(0, 0, sizeof(n48n_ctx), sizeof(n48n_ctx)))
			return kBadArgument;
		n48n_ctx reply {};
		const uint32_t r = context(read<n48n_ctx>(structIn), reply);
		if (r == kSuccess)
			__builtin_memcpy(structOut, &reply, sizeof(reply));
		return r;
	}
	case N48N_SEL_SUBMIT:
		return nIn == 0 && outRoom == 1 && out && structRoom == 0 && structIn ? submit(structIn, structInSize, out)
		                                                                    : kBadArgument;
	case N48N_SEL_WAITSEQ: {
		if (!shape(3, 3, 0, 0))
			return kBadArgument;
		const uint64_t target = in[0] == N48N_SEQ_LAST ? emitted : in[0];
		if (target > emitted)
			return kBadArgument;
		const uint32_t r = waitFor(target, in[1] < N48N_WAIT_CAP_NS ? in[1] : N48N_WAIT_CAP_NS);
		if (r != kSuccess)
			return r;
		out[0] = retired < target;   // still busy
		out[1] = retired;
		out[2] = emitted;
		return kSuccess;
	}
	case N48N_SEL_SCAN_QUERY:
		return shape(0, 0, 0, sizeof(n48n_scan_query)) ? scan(selector, in, structIn, out, structOut) : kBadArgument;
	case N48N_SEL_SCAN_ACQUIRE:
		return shape(1, 2, 0, 0) ? scan(selector, in, structIn, out, structOut) : kBadArgument;
	case N48N_SEL_SCAN_REGISTER:
		return shape(0, 2, sizeof(n48n_scan_reg), 0) ? scan(selector, in, structIn, out, structOut) : kBadArgument;
	case N48N_SEL_SCAN_PRESENT:
		return shape(2, 3, 0, 0) ? scan(selector, in, structIn, out, structOut) : kBadArgument;
	case N48N_SEL_SCAN_STATUS:
		return shape(0, 0, 0, sizeof(n48n_scan_status)) ? scan(selector, in, structIn, out, structOut) : kBadArgument;
	case N48N_SEL_SCAN_RELEASE:
		return shape(0, 2, 0, 0) ? scan(selector, in, structIn, out, structOut) : kBadArgument;
	default:
		// The rest of the interface (clock and mode experiments, importing memory) is not here.
		return kUnsupported;
	}
}

} // namespace N48N
