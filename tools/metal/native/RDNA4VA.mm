// The VA driver half of the driver bundle (docs/vcn-plan.md route 3): AppleGVA opens this binary as the accelerator's
// IODVDBundleName and calls its AVD_CreateAVDAccelerator / AVD_DestroyAVDAccelerator, the pair AMD's and Intel's VA drivers
// export. Stage 1: the interface is being read; each call logs its arguments and what they point at (os_log, "rdna4va") and
// declines, so VideoToolbox falls back as it does without a hardware decoder.
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <os/log.h>

static os_log_t va_log() {
	static os_log_t l = os_log_create("org.rdna4.va", "avd");
	return l;
}

// 64 bytes at `p` if they can be read, without faulting on a value that is no pointer.
static void dump(const char *what, uint64_t p) {
	uint8_t b[64];
	vm_size_t got = 0;
	if (p < 0x1000 || vm_read_overwrite(mach_task_self(), p, sizeof(b), reinterpret_cast<vm_address_t>(b), &got) != KERN_SUCCESS ||
	    got != sizeof(b))
		return;
	char hex[sizeof(b) * 2 + 1];
	for (size_t i = 0; i < sizeof(b); i++)
		snprintf(hex + 2 * i, 3, "%02x", b[i]);
	os_log_error(va_log(), "rdna4va: %{public}s -> %{public}s", what, hex);
}

extern "C" __attribute__((visibility("default"))) uint64_t AVD_CreateAVDAccelerator(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                                                                   uint64_t a4, uint64_t a5) {
	os_log_error(va_log(), "rdna4va: AVD_CreateAVDAccelerator(0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx) from %{public}s",
	             a0, a1, a2, a3, a4, a5, getprogname());
	const uint64_t args[] = { a0, a1, a2, a3, a4, a5 };
	for (int i = 0; i < 6; i++) {
		char what[16];
		snprintf(what, sizeof(what), "arg %d", i);
		dump(what, args[i]);
	}
	return 0x80000001;   // declined: no accelerator
}

extern "C" __attribute__((visibility("default"))) uint64_t AVD_DestroyAVDAccelerator(uint64_t a0, uint64_t a1) {
	os_log_error(va_log(), "rdna4va: AVD_DestroyAVDAccelerator(0x%llx, 0x%llx)", a0, a1);
	return 0;
}
