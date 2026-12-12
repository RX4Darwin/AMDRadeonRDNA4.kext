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
		work.note(false, t);
		check(t, 2000, t < 2150, true);
	}
	check(13999, 2000, false, true);
	check(14000, 2000, false, false);
	puts("client work: compute expires under continuous graphics, hold expires after graphics");
}
