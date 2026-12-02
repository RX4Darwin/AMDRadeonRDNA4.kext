//
//  vmtree.cpp
//  AMDRadeonRDNA4
//
//  See vmtree.hpp.
//

#include "vmtree.hpp"
#include "gpuvm.hpp"

namespace VmTree {

uint64_t *leafTable(const Pages &p, uint64_t root, uint64_t va, bool make) {
	uint64_t *table = p.entries(p.context, root);
	for (uint32_t level = 0; table && level + 1 < GpuVm::kLevels; level++) {
		uint64_t &entry = table[GpuVm::index(va, level)];
		if (!(entry & GpuVm::kValid)) {
			uint64_t page = 0;
			if (!make || !p.alloc(p.context, page))
				return nullptr;
			entry = GpuVm::encodePde(page, GpuVm::kValid, level);
		}
		table = p.entries(p.context, GpuVm::entryPhysical(entry));
	}
	return table;
}

namespace {

void destroyLevel(const Pages &p, uint64_t page, uint32_t level) {
	if (level + 1 < GpuVm::kLevels)
		if (const uint64_t *table = p.entries(p.context, page))
			for (uint32_t i = 0; i < GpuVm::kEntries; i++)
				if (table[i] & GpuVm::kValid)
					destroyLevel(p, GpuVm::entryPhysical(table[i]), level + 1);
	p.free(p.context, page);
}

} // namespace

bool map(const Pages &p, uint64_t root, uint64_t va, uint64_t physical, uint64_t pages, uint64_t leafFlags) {
	return mapWith(p, root, va, pages, leafFlags, [physical](uint64_t i) { return physical + i * GpuVm::kPageBytes; });
}

void unmap(const Pages &p, uint64_t root, uint64_t va, uint64_t pages) {
	uint64_t *table = nullptr;

	for (uint64_t i = 0; i < pages; i++, va += GpuVm::kPageBytes) {
		const uint32_t at = GpuVm::index(va, GpuVm::kLevels - 1);

		if (!i || !at)   // (a leaf table a 2 MiB: walked again only past one)
			table = leafTable(p, root, va, false);

		if (table)
			table[at] = 0;
	}
}

void destroy(const Pages &p, uint64_t root) { destroyLevel(p, root, 0); }

} // namespace VmTree
