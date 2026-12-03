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

### Run 1: Tahoe 26.6.2, 2026-12-02, kext E488FB49 (fc7caf6)

The rig: Samsung 4K (DP, boot display, 2560x1440 "looks like") and Lenovo 1080p (HDMI), native desktop on our accelerator. Four phases read
one after the other (`tools/rig/gpu-timeline-run.sh`, records in `~/rdna4/gputimeline/` on the rig): the desktop idle 5 s; a glass
window dragged 15 s (`wmove.app --args 15 glass`, 896 moves); kitty scrolling without end (`sh -c 'while :; do ls -la /usr/bin; done'`)
10 s; kitty scrolling while the window is dragged 15 s (895 moves). No record was dropped or lost.

Per submission, ms on average (`gpu %`: the process's own GPU time over the span):

| phase | process | submissions | lock | submit | queued | gpu | total | worst | gpu % |
|---|---|---|---|---|---|---|---|---|---|
| idle | WindowServer | 394 | 0.000 | 0.050 | 0.220 | 0.301 | 0.573 | 4.4 | 2.4 |
| drag | WindowServer | 9182 | 0.000 | 0.023 | 0.516 | 0.575 | 1.120 | 5.2 | 34.8 |
| drag | kext (present copies) | 978 | 0.000 | 0.010 | 0.132 | 0.367 | 0.511 | 0.7 | 2.4 |
| kitty | WindowServer | 3520 | 0.000 | 0.022 | 0.135 | 0.313 | 0.471 | 4.5 | 11.0 |
| kitty | kitty | 3898 | 0.000 | 0.014 | 0.118 | 0.138 | 0.270 | 2.9 | 5.4 |
| both | WindowServer | 11781 | 0.000 | 0.018 | 0.581 | 0.583 | 1.187 | 5.3 | 45.3 |
| both | kitty | 4833 | 0.000 | 0.012 | **0.531** | 0.140 | 0.685 | 3.7 | 4.4 |
| both | kext (present copies) | 1303 | 0.000 | 0.010 | 0.134 | 0.367 | 0.537 | 0.9 | 3.2 |

What kitty's submissions waited behind on the ring while the window was dragged, in 15 s: WindowServer's GPU work 1952 ms, the kext's
present copies 294 ms, its own earlier work 123 ms. For the lock, in the same 15 s: 0.1 ms.

What this says, for this machine:

- **The ring, not the lock.** No submission waited for `rtLock` measurably (0.000 ms on average in every phase). kitty's IBs waited 4.5 times
  longer in the ring with the drag on (0.531 ms against 0.118 ms) for 0.140 ms of their own work, almost all of it behind WindowServer's
  composition passes. The GPU was busy about half the time (WindowServer 45 %, kitty 4 %, the present copies 3 %): the waits are an
  in-order queue, not a full GPU. A second gfx queue, or a scheduler that lets a short IB go ahead, attacks exactly this (steps 4 and 6).
- **The present copies** (kernel_task: the kext's copies of WindowServer's frames to the scanout) are 0.37 ms of GPU each on the gfx ring
  and cost kitty 294 ms of waiting in 15 s: moving them to SDMA (step 3) is the cheapest ring fix.
- **The lock's long holders** are allocation and import paths and the sensors: WindowServer's `rtAlloc` (646 holds in 15 s, up to 2.1
  ms), `rtFree` (786, up to 5.6 ms), `rtImportHost` (up to 4.9 ms), and `statisticsSample` from AMD Power Gadget and RDNA4Gadget (up to 3.3
  ms a sample). Here they delayed only the kext's own frame-done checks (`rtGfxFenceDone`, 42 ms of waiting in 15 s, which delays
  flips) and WindowServer itself; with more GPU clients they are what step 1 of the list below would remove.

Not measured yet: Mixxx (no audio device on the rig), Sequoia, three 4K displays (Jan's machine: WindowServer's share will be far higher),
compute submissions (resolves).

### Run 2: the present copies on SDMA1 (rdna4-presentasync=1), 2026-12-02, kext E1620B6E (a2d3dd3)

The same four phases, the same displays, boot-args plus `rdna4-presentasync=1`. SDMA1 came up at the boot (`sdma1: queue 0 for the presents'
copies ... WRITE_LINEAR landed`), and the Lenovo's frames went through it: its present IBs, 71 dwords of idle barrier and CP DMA in run 1, are
2-dword NOPs now (47 in the drag's 15 s), each followed by its copy on SDMA1. The present still waits for its copy before WindowServer draws
into the surface again: 0.18 to 0.22 ms a frame on the Lenovo, as before (0.19 to 0.23 ms). No copy timed out; the Lenovo's scanout read back
right (`debug.rdna4_pvshot`), menu bar, icons and wallpaper in place.

**The 4K display did not take the new path:** it runs "looks like 2560x1440", so WindowServer draws 5120x2880 frames and the kext scales them
down to 3840x2160 with `scale.cl`, dispatched in the present's gfx IB (88 dwords). Scaled frames keep their gfx IB by design, and they are
nearly all the present work on this rig (1236 of the 1282 kernel_task IBs while kitty scrolled during the drag). So the numbers barely moved:
kitty queued 0.536 ms per IB with the drag on (0.531 in run 1), 369 ms of it behind the kext's present IBs in 15 s (294 in run 1).

For the measurement the 4K display needs a mode WindowServer draws at the panel's size (3840x2160, or "looks like 1920x1080"), or the scale pass
has to leave the gfx ring too (a compute queue: it is a dispatch already).

### Run 3: scaled frames on a compute queue too (rdna4-presentasync=1), 2026-12-02, kexts 7B160971 (c45c5fa) and B49989BD (b5cfe2c)

A scaled frame now takes the same road as a copied one: a NOP IB in the gfx ring, its fence waited for on the CPU (a compute queue waiting
for it would hold up every client's compute jobs on that queue), then `scale.cl` on the host's compute queue into the flip buffer
(`presentByCompute`). `debug.rdna4_presentasync` switches between the two paths in a running boot.

| phase | kext's present IBs in the gfx ring | their GPU time each | kitty queued per IB | kitty behind the kext's IBs | kitty behind WindowServer |
|---|---|---|---|---|---|
| run 1 (all in the ring) | 1303 | 0.367 ms | 0.531 ms | 294 ms | 1952 ms |
| run 3 (rdna4-presentasync=1) | 1276 | **0.002 ms** | 0.528 ms | **none** | 2029 ms |

(the "both" phase, 15 s of kitty scrolling while a glass window is dragged; 891 moves.)

- **The present work is off the gfx ring**: the kext's IBs there are NOPs now, 0.0 % of the GPU against 3.1 %, and kitty waited behind them
  not at all (294 ms in run 1). The presents still finish before WindowServer may draw into their surfaces: 0.52 to 0.57 ms a frame on the 4K
  display (the CPU's wait for the frame's draws, then the scaling), no copy or scaling ever late.
- **kitty did not get faster**: its IBs queue 0.528 ms each as before, now behind WindowServer's own composition (2029 ms in 15 s). The
  present IBs were a small part of the ring's queue; the queue is WindowServer's. What helps kitty is a ring that lets a short IB go ahead
  of a long one, or a second one (steps 4 and 6).
- **Pictures**: the 4K display's frames, grabbed after the compute queue's scaling (`debug.rdna4_pvframe`, which now follows that path),
  have every window, the menu bar, kitty's text and the Dock; the Lenovo's (SDMA1) likewise. The 4K frames read dim (no channel above 148,
  the Lenovo's up to 255) **with either path**, the same in the same boot (`debug.rdna4_presentasync` 1, 0, 1): it is older than this work, in
  the scaled frames or in their grab, and needs a look by eye.

### What is left of kitty's waiting, and what could take it away (run 3's data)

Of kitty's 2131 ms queued in run 3's 15 s, **1400 ms were behind WindowServer IBs that had not started yet when kitty's doorbell rang**, and 731
ms behind one that was already running (the decoder splits this now). WindowServer's IBs take 0.41 ms of GPU at the median, 1.58 ms at the
90th percentile, 6.3 ms at most; when kitty's IB found 3 or more submissions in the ring it queued 1.6 to 2.5 ms.

- The part behind **work already running** (a third) only goes with preemption: mid-IB switching needs MES (and a context save area).
- The part behind **work not started yet** (two thirds) goes if a short IB from another process may go ahead of queued ones. Two ways:
  - **A scheduler in the kext**: the ring kept shallow (one or two IBs in it), the rest held per client in the kext and fed in by a timer or
    each runtime call, another process's IB ahead of WindowServer's queued ones. Costs: without end-of-pipe interrupts the feeding is polled
    (bubbles in the ring between IBs, a little GPU lost), fences are handed out before the IB is in the ring, a client's buffers must not go
    while an IB of its waits in the kext, and cross-process order changes (an IB may now run before another process's earlier one: safe for
    what WindowServer composes after it, to be checked for anything that relied on ring order).
  - **A second gfx queue**: GC 12 has one gfx pipe with 8 hardware gfx queues (`gfx_v12_0_sw_init`: `num_queue_per_pipe = 8`), each with a
    priority and a time quantum (`CP_GFX_HQD_QUEUE_PRIORITY`, `CP_GFX_HQD_QUANTUM`); the CP chooses between active queues at IB boundaries.
    amdgpu maps them without MES only through the KIQ (`gfx_v12_0_kiq_map_queues`, engine 4, a `v12_gfx_mqd`; its "async gfx ring" path),
    and then the first ring too: our ring 0 is a bare `CP_RB0` (`docs/linux-groundtruth-diff.md`), which amdgpu does not mix with mapped
    queues. No feeding, no bubbles, and WindowServer's queue could take the high priority; but it is a new bring-up of the gfx queue the whole
    desktop runs on, which earlier notes call "the full fix, not a safe bring-up tweak", and per-VMID compute HQDs did not work without MES.

### Run 4: gfx queue 1 by MMIO (debug.rdna4_gfxq1), 2026-12-02, kexts AA5CF63A, C6F7C191 (6b46af6), F51FF083 (543fd83)

Queue 1 of the gfx pipe, written directly with the values of amdgpu's MQD (`gfxQueue1Map`; no KIQ, no MES), **works**: its WRITE_DATA lands
and its fence comes in 21 to 27 us, ring 0 runs on beside it, the dequeue clears it again. With it up every client but WindowServer and the kext
submits there: all of kitty's IBs went to queue 1 (4755 of 4755 in the "both" phase), none lost, no fault, no wedge, the desktop drew on.
Ring 0 turned out to be an active queue too (queue 0: `ACTIVE 1`, priority 0, quantum 0x0a01): the queue manager sees both.

**But kitty did not get ahead of WindowServer's queued IBs**, whatever queue 1's priority or quantum (same boot, the "both" phase):

| queue 1 | kitty queued per IB | behind work running at its doorbell / started later |
|---|---|---|
| down (all in ring 0) | 0.512 ms | 805 / 1297 ms |
| low priority, quantum 10 (`=1`) | 0.525 ms | 777 / 1381 ms |
| high priority, quantum 10 (`=4`) | 0.536 ms | 789 / 1451 ms |
| high priority, quantum 1 (`=7`) | 0.506 ms | 758 / 1291 ms |

Without MES the CP does not switch gfx queues at IB boundaries for priority or quantum: it seems to take queue 1's work when ring 0 runs
empty. Switching by priority and quantum is MES's (its scheduler, with a context save area per queue).

What is left:

- **Both together**: queue 1 for the other clients, and the kext keeping ring 0 shallow (WindowServer's IBs fed into it one or two at a time):
  each time ring 0 runs empty the CP takes queue 1's waiting IB. The feeding is the scheduler's (polled without fence interrupts), the queue
  does the rest; one more card run tells whether the CP picks queue 1 up at every empty ring 0.
- **MES**: per-process queues, priorities, quanta and preemption, and per-queue reset; the real fix for this and for hung draws, and a project
  of its own (firmware loading, the scheduler rings, every queue mapped through it, `mes_v12_0.c`).

### Run 5: queue 1 with ring 0 kept shallow (debug.rdna4_gfxq0depth), 2026-12-02, kext E0373492 (0fea66d)

Queue 1 up at high priority for every client but WindowServer and the kext, and ring 0 kept to N IBs: the rest of WindowServer's (and the
kext's presents, in one order with them) wait in the kext and go in as ring 0 drains (`gfxPump`). Same boot, "both" phase (kitty scrolling
while a glass window is dragged, 15 s), per IB:

| ring 0 kept to | kitty queued | kitty total | kitty behind work running / started later | WindowServer held in the kext | WindowServer total | window moves |
|---|---|---|---|---|---|---|
| not kept (queue 1 down) | 0.546 ms | 0.707 ms | 779 / 1469 ms | 0 | 1.233 ms | 893 |
| 2 IBs | 0.373 ms | 0.533 ms | 746 / 668 ms | 0.24 ms | 1.221 ms | 896 |
| 1 IB | **0.286 ms** | **0.447 ms** | 718 / **258** ms | 0.58 ms | 1.329 ms | 893 |

- **It works**: at depth 1 kitty's time behind WindowServer IBs that had not started fell from 1469 to 258 ms in 15 s, its queueing per IB by
  half, its IB from call to done by 37 %. What is left is the IB already running at its doorbell (718 ms): only preemption takes that.
- **WindowServer pays little**: its IBs now wait in the kext instead of the ring; from call to done 1.23 -> 1.33 ms at depth 1 (+8 %), the
  same at depth 2; the drag stayed at 60 moves a second; GPU time per IB unchanged.
- Pictures right on both displays at depth 1; no fault, no lost IB, no wedge; queue 1 unmapped cleanly after.

## Next steps, in the order the numbers decide

1. **The lock**: runtime calls that do not touch the ring (imports, allocations, frees, the resolve wait) should not hold `rtLock` across
   slow work: a ring lock for emit, per-client state under its own lock.
2. **Interrupts for fences**: the gfx ring's end-of-pipe interrupt through the IH ring (`src/ih.cpp`, now behind `rdna4-ih`) wakes waiters
   instead of 1 ms polls.
3. **Work off the gfx ring**: resolves, index-fix compute jobs, present copies and write-backs on compute queues (ME1, 8 HQDs) or SDMA, where
   they run beside the draws. Present copies and scaling: done (`rdna4-presentasync`, runs 2 and 3).
4. **A scheduler in the kext**: per-client queues fed into a shallow ring, WindowServer's IBs first, so a busy app cannot push the desktop
   back by more than one IB.
5. **App window surfaces in VRAM**, as WindowServer's are.
6. **More hardware queues**: whether gfx pipe 1 or a second gfx HQD runs without MES (amdgpu's `gfx_v12_0.c`, the GC 12 headers: not
   checked yet). MES itself (per-process queues, priorities, preemption, queue reset) is a project of its own.
