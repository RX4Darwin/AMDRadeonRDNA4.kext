//
//  gputimeline.cpp
//  AMDRadeonRDNA4
//
//  See gputimeline.hpp.
//

#include "gputimeline.hpp"

#include <string.h>

namespace GpuTimeline {

void Ring::init(Record *records, uint32_t capacity, volatile uint64_t *slots) {
	recs = records;
	cap = capacity;
	stamps = slots;
	next = done = read = slotNext = slotDone = dropped = 0;
}

void Ring::retireOldest() {
	Record &r = at(done);

	if (!(r.flags & kLock)) {
		r.flags |= kLost;
		slotDone++;
	}

	done++;
}

Record *Ring::make() {
	harvest();

	// The ring of records full of incomplete ones (cannot happen while the gfx ring holds fewer submissions than records): the oldest given up
	while (next - done >= cap)
		retireOldest();

	if (next - read >= cap) {   // the oldest unread record is overwritten
		read++;
		dropped++;
	}

	Record *r = &at(next++);
	memset(r, 0, sizeof(*r));

	return r;
}

Record *Ring::beginSubmit(uint32_t &slot) {
	if (!ready())
		return nullptr;

	harvest();

	while (slotNext - slotDone >= kSlots && done < next)   // (more submissions in flight than slots: cannot happen, kMaxGfxOutstanding < kSlots)
		retireOldest();

	Record *r = make();
	slot = static_cast<uint32_t>(slotNext++ % kSlots);
	stamps[2 * slot] = 0;
	stamps[2 * slot + 1] = 0;

	return r;
}

Record *Ring::beginLock() {
	if (!ready())
		return nullptr;

	Record *r = make();
	r->flags = kLock | kDone;

	return r;
}

void Ring::abandon(Record *r) {
	if (r)
		r->flags |= kLost;
}

void Ring::harvest() {
	for (; done < next; done++) {
		Record &r = at(done);

		if (r.flags & kLock)
			continue;

		if (!(r.flags & kLost)) {
			const uint32_t s = static_cast<uint32_t>(slotDone % kSlots);
			const uint64_t end = stamps[2 * s + 1];

			if (!end)
				return;   // the ring is in order: nothing after it is done either

			r.gpuStart = stamps[2 * s];
			r.gpuEnd = end;
			r.flags |= kDone;
		}

		slotDone++;
	}
}

void Ring::loseAll() {
	while (done < next)
		retireOldest();
}

size_t Ring::drain(Record *out, size_t max, uint64_t &lost) {
	harvest();

	size_t n = 0;

	for (; read < done && n < max; read++)
		out[n++] = at(read);

	lost = dropped;
	dropped = 0;

	return n;
}

} // namespace GpuTimeline
