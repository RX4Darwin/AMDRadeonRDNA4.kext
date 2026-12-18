// Host-only test (no GPU) of the ring packets the kernel wraps around a client's gfx IB (W12k, src/runtime.cpp gfxClientEmit):
//   c++ -std=c++17 -Wall -Wextra -I src test/test-w12k-pm4.cpp src/pm4.cpp -o /tmp/t && /tmp/t
// Checked against docs/w12k-gfx-submit.md (amdgpu's own wrapping, captured from the card) and what the emulator's W12e accepts
// (emu/qemu/rdna4.c: INDIRECT_BUFFER refuses VALID/CHAIN/PRE_ENB, takes the VMID from bits 27:24, PRIV from bit 31).
#include <stdio.h>

#include "pm4.hpp"

static int failures;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

int main() {
	uint32_t p[8];
	// amdgpu's user IB packet on the card, VMID 5, 0xbd0 dwords: control 0x05000bd0 (docs/w12k-gfx-submit.md #11): no VALID, no PRIV.
	EXPECT(Pm4::indirectBufferGfx(p, 0x100043000ull, 0xbd0, 5) == 4);
	EXPECT(p[0] == 0xc0023f00u && p[1] == 0x00043000u && p[2] == 1u && p[3] == 0x05000bd0u);
	// every client VMID (8..15), the largest IB (20-bit size): only the size and VMID fields are set
	for (uint32_t vmid = 8; vmid <= 15; vmid++) {
		Pm4::indirectBufferGfx(p, 0x100000000ull, 0xfffff, vmid);
		EXPECT(p[3] == (0xfffffu | (vmid << 24)));
		EXPECT(!(p[3] & ((1u << 20) | (1u << 21) | (1u << 23) | (1u << 31))));   // what the emulator refuses / treats as PRIV
	}
	// CONTEXT_CONTROL: the emulator's W12e accepts exactly count 1, first dword 0x80000000, second 0 or 0x80000000
	EXPECT(Pm4::contextControl(p, 0x80000000u, 0x80000000u) == 3);
	EXPECT(p[0] == 0xc0012800u && p[1] == 0x80000000u && p[2] == 0x80000000u);
	// the per-client fence: RELEASE_MEM to a dword-aligned address, 32-bit data, no interrupt
	EXPECT(Pm4::releaseMem(p, 0x100005040ull, 7) == 8);
	EXPECT(((p[0] >> 8) & 0xff) == 0x49 && p[3] == 0x00005040u && p[4] == 1u && p[5] == 7u);
	// a submission is 3 + 4 + 8 = 15 dwords
	EXPECT(3 + 4 + 8 == 15);
	// the timeline's stamps (debug.rdna4_gputimeline), as RADV writes timestamps (radv_write_timestamp): top of pipe = COPY_DATA from the
	// GPU clock (src 9), to memory (dst 5), 64-bit count, write confirm
	EXPECT(Pm4::copyDataTimestamp(p, 0x100008010ull) == 6);
	EXPECT(p[0] == 0xc0044000u && p[1] == 0x00110509u && p[2] == 0 && p[3] == 0 && p[4] == 0x00008010u && p[5] == 1u);
	// bottom of pipe = RELEASE_MEM of BOTTOM_OF_PIPE_TS (40), event index 5, DATA_SEL 3 (the GPU clock), no cache action, no interrupt
	EXPECT(Pm4::releaseMemTimestamp(p, 0x100008018ull) == 8);
	EXPECT(p[0] == 0xc0064900u && p[1] == 0x00000528u && p[2] == 0x60000000u && p[3] == 0x00008018u && p[4] == 1u && !p[5] && !p[6] && !p[7]);
	// with the stamps a submission is 37 dwords (+ the pool's fence): 64 of them fit the 2816 dwords n48n leaves the clients
	EXPECT(64 * (6 + 3 + 4 + 8 + 8 + 8) <= 128 * 22);
	// 64-bit fence (L1-C timeline): same 8 dwords, DATA_SEL 2, addr 8-byte aligned
	EXPECT(Pm4::releaseMem64(p, 0x100005040ull, 0x0000000200000011ull) == 8);
	EXPECT(((p[0] >> 8) & 0xff) == 0x49 && p[2] == (2u << 29) && p[3] == 0x00005040u && p[4] == 1u && p[5] == 0x11u && p[6] == 2u);
	// WAIT_REG_MEM (FUNC >=, MEM_SPACE=1, PFP): 7 dwords
	EXPECT(Pm4::waitRegMemAtLeast(p, 0x100005080ull, 7) == 7);
	EXPECT(((p[0] >> 8) & 0xff) == 0x3c && p[1] == (5u | (1u << 4) | (1u << 8)) && p[2] == 0x00005080u && p[3] == 1u && p[4] == 7u && p[5] == 0xffffffffu && p[6] == 4u);
	printf(failures ? "%d FAILURES\n" : "all W12k ring packet host tests passed\n", failures);
	return failures != 0;
}
