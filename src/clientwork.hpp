#ifndef RDNA4ClientWork_hpp
#define RDNA4ClientWork_hpp

#include <stdint.h>

// One clock for each kind of accepted work. A draw must not extend the compute profile.
// Submissions on different connections can return out of order after dropping rtLock.
struct ClientWork {
	uint64_t lastCompute { 0 }, lastGraphics { 0 };

	void note(bool compute, uint64_t now) {
		auto *stamp = compute ? &lastCompute : &lastGraphics;
		uint64_t old = __atomic_load_n(stamp, __ATOMIC_RELAXED);
		while (old < now && !__atomic_compare_exchange_n(stamp, &old, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
	}

	struct Activity { bool compute, hold; };

	Activity activity(uint64_t now, uint64_t computeSpan, uint64_t gfxSpan) const {
		auto recent = [now](uint64_t last, uint64_t span) { return span && last && (last >= now || now - last < span); };
		const bool compute = recent(__atomic_load_n(&lastCompute, __ATOMIC_RELAXED), computeSpan);
		return { compute, compute || recent(__atomic_load_n(&lastGraphics, __ATOMIC_RELAXED), gfxSpan) };
	}
	Activity activity(uint64_t now, uint64_t span) const { return activity(now, span, span); }
};

#endif
