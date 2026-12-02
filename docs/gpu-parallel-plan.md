# Parallel GPU work: where one app's frames wait behind another's

Branch `devel/gpu-timeline` (from `next` 7b78962, 2026-12-02).

## Why

Jan (PR 39, Sequoia, three 4K displays) reported that Mixxx's waveforms are not smooth, the "very detailed" mode worst of all, and get
worse while a translucent window (System Settings) is dragged; screen recordings drop frames. Two days of frame-pacing work did not find a
cause. Reading the driver, several things serialise the work of different processes:

1. **One gfx ring for every process.** Every client's IBs go into the kernel's gfx ring 0 (`gfxClientEmit`, `docs/w12k-gfx-submit.md`) in
   strict order, with no priority, no preemption and no per-queue reset: those need MES, which this driver does not run. While WindowServer's
   blur passes for a translucent 4K window are in the ring, a Mixxx frame behind them waits. The kext's own present copies go into the same
   ring.
2. **One lock for the runtime.** `rtLock` is taken by every runtime call: submits, but also host-memory imports, allocations and frees
   (about 1 ms each), the present path and power management. Jan measured a multisample resolve that the kext waits for under it 27 % of the
   time in a game. A fence wait polls 2 ms without it, then sleeps 1 ms at a time with it dropped (`rtWaitGfxFence`, `pauseUnlocked`).
3. **Polled fences.** No end-of-pipe interrupt: a wait past 2 ms wakes in 1 ms steps.
4. **Window surfaces in host memory.** Only WindowServer's render targets are held in VRAM (`RDNA4Held`); every other app draws its window
   over PCIe and WindowServer samples it from there. Mixxx's "very detailed" waveform is a 14056x1312 target (74 MB).
5. **Screen recordings encode on the CPU** (8bf9d4d: replayd's sandbox cannot map the driver bundle). That one is not GPU parallelism.

Which of 1-4 costs what is not known. Step 1 measures it.

## Step 1: the gfx timeline (done on this branch)

`debug.rdna4_gputimeline=1` (root; or the boot-arg `rdna4-gputimeline=1`) records, for every gfx IB a client submits:

| field | how |
|---|---|
| the call came in, had `rtLock`, rang the doorbell | `mach_absolute_time` in `rtSubmitGfxIb` / `gfxClientEmit` |
| the CP reached the IB (top of pipe) | `COPY_DATA` of the GPU clock (src 9, 64-bit) before the IB, RADV's `radv_write_timestamp` form |
| its work was done (bottom of pipe) | `RELEASE_MEM` of `BOTTOM_OF_PIPE_TS` with `DATA_SEL` 3 after the client's fence |
| process, pid, fence, IB length, VMID, submissions already in the ring | |

and, for every `rtLock` scope (`Locked` in runtime.cpp) that waited for the lock or held it 50 us or more, a lock record: who, the source
line, the wait, the hold (less the 1 ms sleeps a fence wait lets it go for, `pauseUnlocked`).

The stamps go to 512 slot pairs at `kGfxTimelineOffset` (pool, free space after the clear-state buffer); the records (32768, 2.25 MiB,
allocated when first turned on) are harvested in ring order. With the timeline on, a submission is 14 dwords longer, so at most 64 (not 128)
are in the ring at once: 64 x 37 dwords fit the 2816 that `n48nkext.cpp` leaves the runtime's clients.

Reading it: `sudo sysctl -b debug.rdna4_gputimeline_read > tl.bin` hands out the complete records since the last read (header + records,
`src/gputimeline.hpp`); `tools/rig/gpu-timeline.py tl.bin [--trace tl.json]` prints, per process, the lock wait, the kext's submit time,
the time queued behind work already in the ring, the IB's own GPU time and the total, then who each process waited behind (others' GPU work
while queued, others' lock holds while waiting for the lock) and the long lock holders by line. `--trace` writes a Chrome trace event file
for https://ui.perfetto.dev: per process a CPU track, a GPU track and a lock track.

A run:

```
ssh rig 'sudo sysctl debug.rdna4_gputimeline=1; sudo sysctl -b debug.rdna4_gputimeline_read >/dev/null'   # on, and the old records away
# ... the workload, at most ~20 s between reads (32768 records)
ssh rig 'sudo sysctl -b debug.rdna4_gputimeline_read' > tl.bin
tools/rig/gpu-timeline.py tl.bin --trace tl.json
```

Not recorded yet: compute submissions (`rtSubmitIb`: the resolves, index fixes), RADV's submissions through `n48nkext.cpp`, SDMA, and
`rtLock` holds taken with a bare `IOLockLock` (the presentation timer, power paths): add them when the numbers point there. The GPU clock is
placed on the CPU's by the shortest doorbell-to-CP gap in the read, so absolute GPU times can be early by a few microseconds; durations are
exact. The kext assumes the GPU clock runs at 100 MHz (gfx12).

Host-tested: `test/test-w12k-pm4.cpp` (both packets against RADV's encodings, the ring budget), `test/test-gputimeline.cpp` (harvest order,
lock records, lost and abandoned submissions, slot reuse, overwrites), `tools/rig/gpu-timeline.py --selftest` (decoding and the
attribution); all in `make test`.

## Measurements

(Card runs go here: Mixxx or kitty drawing while `~/rdna4/wmove.app --args 20 glass` drags a glass window, per process: lock, queued, gpu.)

## Next steps, in the order the numbers decide

1. **The lock**: runtime calls that do not touch the ring (imports, allocations, frees, the resolve wait) should not hold `rtLock` across
   slow work: a ring lock for emit, per-client state under its own lock.
2. **Interrupts for fences**: the gfx ring's end-of-pipe interrupt through the IH ring (`src/ih.cpp`, now behind `rdna4-ih`) wakes waiters
   instead of 1 ms polls.
3. **Work off the gfx ring**: resolves, index-fix compute jobs, present copies and write-backs on compute queues (ME1, 8 HQDs) or SDMA, where
   they run beside the draws.
4. **A scheduler in the kext**: per-client queues fed into a shallow ring, WindowServer's IBs first, so a busy app cannot push the desktop
   back by more than one IB.
5. **App window surfaces in VRAM**, as WindowServer's are.
6. **More hardware queues**: whether gfx pipe 1 or a second gfx HQD runs without MES (amdgpu's `gfx_v12_0.c`, the GC 12 headers: not
   checked yet). MES itself (per-process queues, priorities, preemption, queue reset) is a project of its own.
