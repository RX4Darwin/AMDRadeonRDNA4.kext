#include "clientwork.hpp"
#include <cassert>
#include <cstdio>

int main() {
	ClientWork work;
	auto check = [&](uint64_t now, uint64_t span, bool compute, bool hold) {
		const auto a = work.activity(now, span);
		assert(a.compute == compute && a.hold == hold);
	};
	check(10, 2000, false, false);
	work.note(false, 100);
	check(101, 2000, false, true);
	work.note(true, 150);
	work.note(true, 110);   // late completion must not shorten the window
	check(149, 2000, true, true);
	check(150, 0, false, false);
	for (unsigned t = 200; t <= 12000; t += 50) {
		if (t == 2150)
			check(2149, 2000, true, true);
		work.note(false, t);
		check(t, 2000, t < 2150, true);
	}
	work.note(false, 11000);   // late graphics completion must not shorten the window
	check(13999, 2000, false, true);
	check(14000, 2000, false, false);
	work.note(true, 15000);    // compute alone keeps hold active after graphics expires
	check(16999, 2000, true, true);
	check(17000, 2000, false, false);
	ClientWork split;
	assert(!split.activity(10, 2000, 250).hold);
	split.note(false, 100);
	assert(split.activity(99, 2000, 250).hold);
	assert(!split.activity(100, 2000, 0).hold);
	assert(split.activity(349, 0, 250).hold);
	assert(!split.activity(350, 2000, 250).hold);
	split.note(true, 400);
	assert(!split.activity(400, 0, 250).hold);
	const auto active = split.activity(2399, 2000, 0);
	assert(active.compute && active.hold);
	assert(!split.activity(2400, 2000, 250).hold);
	puts("client work: compute expires under continuous graphics, hold expires after graphics");
}
