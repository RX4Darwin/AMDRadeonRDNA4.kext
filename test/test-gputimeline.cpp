// Host-only test (no GPU) of the gfx submission timeline's ring (src/gputimeline.cpp, debug.rdna4_gputimeline): the GPU's stamps are
// written by hand into the slots, as the ring packets would.
//   c++ -std=c++17 -Wall -Wextra -I src test/test-gputimeline.cpp src/gputimeline.cpp -o /tmp/t && /tmp/t
#include <stdio.h>
#include <string.h>

#include "gputimeline.hpp"

using namespace GpuTimeline;

static int failures;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static uint64_t stamps[2 * kSlots];

// What the GPU does for a submission in `slot`: its start and end stamps
static void gpuDone(uint32_t slot, uint64_t start, uint64_t end) {
	stamps[2 * slot] = start;
	stamps[2 * slot + 1] = end;
}

int main() {
	static Record recs[8], out[16];
	Ring ring;
	uint64_t dropped = 0;
	uint32_t s0 = 0, s1 = 0, s2 = 0;

	EXPECT(!ring.beginSubmit(s0));   // not initialised: nothing recorded
	ring.init(recs, 8, stamps);

	// Three submissions with a lock record between: none complete until the GPU stamps them, and then only in ring order
	Record *a = ring.beginSubmit(s0);
	a->fence = 1;
	Record *l = ring.beginLock();
	l->fence = 1234;
	Record *b = ring.beginSubmit(s1);
	b->fence = 2;
	Record *c = ring.beginSubmit(s2);
	c->fence = 3;
	EXPECT(s0 == 0 && s1 == 1 && s2 == 2);
	EXPECT(ring.drain(out, 16, dropped) == 0);   // the first submission is not done: nothing after it is handed out either
	gpuDone(s1, 20, 30);                          // (cannot happen on an in-order ring: the second's stamp alone does not complete it)
	EXPECT(ring.drain(out, 16, dropped) == 0);
	gpuDone(s0, 10, 15);
	EXPECT(ring.drain(out, 16, dropped) == 3);
	EXPECT(out[0].fence == 1 && out[0].gpuStart == 10 && out[0].gpuEnd == 15 && (out[0].flags & kDone));
	EXPECT(out[1].fence == 1234 && (out[1].flags & kLock) && !out[1].gpuEnd);
	EXPECT(out[2].fence == 2 && out[2].gpuEnd == 30);
	gpuDone(s2, 31, 40);
	EXPECT(ring.drain(out, 16, dropped) == 1 && out[0].fence == 3 && out[0].gpuStart == 31 && !dropped);
	EXPECT(ring.drain(out, 16, dropped) == 0);

	// A slot is zeroed when it is handed out again: an old stamp does not complete a new submission
	for (uint32_t i = 0; i < kSlots - 3; i++) {
		uint32_t s = 0;
		ring.beginSubmit(s);
		gpuDone(s, 1, 2);
		ring.drain(out, 16, dropped);
	}
	uint32_t again = 99;
	Record *d = ring.beginSubmit(again);
	EXPECT(again == 0 && stamps[0] == 0 && stamps[1] == 0);
	d->fence = 7;
	EXPECT(ring.drain(out, 16, dropped) == 0);

	// A reset: what was in the ring is lost, and handed out as such
	ring.loseAll();
	EXPECT(ring.drain(out, 16, dropped) == 1 && out[0].fence == 7 && (out[0].flags & kLost) && !(out[0].flags & kDone));

	// An abandoned submission (the ring refused a packet) is lost, and its slot does not hold up the next
	uint32_t e = 0, f = 0;
	ring.abandon(ring.beginSubmit(e));
	Record *g = ring.beginSubmit(f);
	g->fence = 9;
	gpuDone(f, 5, 6);
	EXPECT(ring.drain(out, 16, dropped) == 2 && (out[0].flags & kLost) && out[1].fence == 9 && out[1].gpuEnd == 6);

	// More lock records than the ring holds before a read: the oldest are dropped and counted
	for (uint32_t i = 0; i < 12; i++)
		ring.beginLock()->fence = 100 + i;
	EXPECT(ring.drain(out, 16, dropped) == 8 && dropped == 4 && out[0].fence == 104 && out[7].fence == 111);

	// A drain into less room than there is: the rest at the next one
	for (uint32_t i = 0; i < 5; i++)
		ring.beginLock()->fence = 200 + i;
	EXPECT(ring.drain(out, 2, dropped) == 2 && out[1].fence == 201);
	EXPECT(ring.drain(out, 16, dropped) == 3 && out[0].fence == 202);

	printf(failures ? "%d FAILURES\n" : "all gpu timeline host tests passed\n", failures);
	return failures != 0;
}
