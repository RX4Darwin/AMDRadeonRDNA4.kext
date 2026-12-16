//
//  vmtree.hpp
//  AMDRadeonRDNA4
//
//  A process's GPU page table for the Vulkan interface (n48n.hpp): four
//  levels, 48 bits, pages mapped wherever the caller asks. Unlike the
//  runtime's own table (gpuvmtable.hpp: a fixed layout over a few GiB from
//  kVaStart), nothing about the layout is decided here: directory and table
//  pages are taken one at a time, as the mappings need them, from whoever
//  owns the memory. Entries are GpuVm's.
//
//  Freestanding and not thread-safe: the caller holds its lock. Shared by
//  the kext and the host test (test/atomdump.cpp).
//

#ifndef RDNA4VmTree_hpp
#define RDNA4VmTree_hpp

#include <stdint.h>

#include "gpuvm.hpp"

namespace VmTree {

// Where the tree's 4 KiB pages live. `physical` is what a directory entry
// holds: the page's GPU-physical address.
struct Pages {
	void *context;
	bool      (*alloc)(void *context, uint64_t &physical);     // one page, zeroed
	void      (*free)(void *context, uint64_t physical);
	uint64_t *(*entries)(void *context, uint64_t physical);    // its 512 entries, for the CPU
};

// Map `pages` 4 KiB pages at `va` (48-bit, page aligned) to `physical`
// onwards, each leaf carrying `leafFlags` (GpuVm::kValid and so on; the
// leaf bit is added). False if a table page could not be had: what was
// mapped of the range stays, for the caller to unmap.
bool map(const Pages &p, uint64_t root, uint64_t va, uint64_t physical, uint64_t pages, uint64_t leafFlags);

// The last-level table of `va`, made on the way if `make`; null if it is not there or could not be made.
uint64_t *leafTable(const Pages &p, uint64_t root, uint64_t va, bool make);

// As map, page i at physicalOf(i). The tree is walked once a 2 MiB, not once a page: through the uncached window each walk read three
// directory entries, about 3 us, and a 4K video session's 420 MB took most of a second to map (2026-12-02).
template <typename PhysicalOf>
bool mapWith(const Pages &p, uint64_t root, uint64_t va, uint64_t pages, uint64_t leafFlags, PhysicalOf physicalOf) {
	uint64_t *table = nullptr;

	for (uint64_t i = 0; i < pages; i++, va += GpuVm::kPageBytes) {
		const uint32_t at = GpuVm::index(va, GpuVm::kLevels - 1);

		if ((!i || !at) && !(table = leafTable(p, root, va, true)))
			return false;

		// Not GpuVm::encodePte: that one drops the memory type, which a caller of this interface chooses.
		table[at] = (physicalOf(i) & GpuVm::kPhysicalMask) | (leafFlags & ~GpuVm::kPhysicalMask) | GpuVm::kIsPte;
	}

	return true;
}

// Clear the leaves of a range. Directory and table pages are kept.
// ponytail: they are only given back with the whole tree (destroy); count
// and release empty ones here if a client's address space churns enough to
// matter.
void unmap(const Pages &p, uint64_t root, uint64_t va, uint64_t pages);

// Give back every page of the tree, the root included.
void destroy(const Pages &p, uint64_t root);

} // namespace VmTree

#endif /* RDNA4VmTree_hpp */
