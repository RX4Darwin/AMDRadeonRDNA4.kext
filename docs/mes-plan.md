# MES on the RX 9070 XT: what it would take

Started 2026-12-02 on `devel/gpu-timeline`, after `docs/gpu-parallel-plan.md` showed what is left of one process's wait behind another's
in the gfx ring: the IB already running when its doorbell rings (run 5: 718 ms of kitty's 15 s). Only preemption takes that, and on GC 12
preemption, priorities and time quanta between gfx queues are MES's: without it the CP does not switch gfx queues at IB boundaries (run 4).
MES also resets one hung queue (`mes_v12_0_reset_hw_queue`, `CP_VMID_RESET` with the queue's bits), which hung draws need
(`vulkan-shader-fault` notes: a hung DRAW is never ended today).

amdgpu's code read for this: `mes_v12_0.c`, `gfx_v12_0.c`, `gc_12_0_0_offset.h` / `_sh_mask.h`, `v12_structs.h` (upstream master, through
`gh api`; the session's scratchpad, not in the repo).

## What is there already

- **The firmware is loaded at every boot.** `amdfw.cpp` puts `gc_12_0_1_uni_mes.bin` into the PSP's list for both MES pipes (`CP_MES`,
  `CP_MES_DATA`, `CP_MES1`, `CP_MES1_DATA`), and the boot log shows all four `LOAD_IP_FW ... (0x0)`.
- **MES is held halted**: `CP_MES_CNTL` reads `0x40000000` (`MES_HALT`); Linux runs `0x0c000000` (`MES_PIPE0_ACTIVE | MES_PIPE1_ACTIVE`).
- **The gfx pipe's queues can be driven by MMIO** (`debug.rdna4_gfxq1`, run 4), and ring 0 is an active queue (queue 0).
- The kext's own KIQ path (compute HQD mode 2, off by default) writes `RLC_CP_SCHEDULERS`; MES's KIQ pipe would take that register.

## amdgpu's order (PSP-loaded, unified MES)

1. `mes_v12_0_kiq_setting`: `RLC_CP_SCHEDULERS` = 0x80 | me 3 << 5 | pipe 1 << 3 (MES's KIQ is MES pipe 1).
2. `mes_v12_0_enable(true)`: for each pipe (GRBM me 3, pipe n): `CP_MES_CNTL` pipe n reset; `CP_MES_PRGRM_CNTR_START(_HI)` = the header's
   `mes_uc_start_addr` >> 2 (bytes 56/60 of the v1 header); `CP_MES_CNTL` = the active bits of pipes 0..n. 500 us.
3. `mes_v12_0_queue_init(KIQ pipe)`: a compute MQD and ring for me 3 pipe 1, written by MMIO (`mes_v12_0_queue_init_register`).
4. `SET_HW_RESOURCES` and `SET_HW_RESOURCES_1` on the KIQ pipe, then the scheduler pipe's queue (pipe 0), its `SET_HW_RESOURCES` (the gfx,
   compute and SDMA queues and the VMIDs MES may use, the GDS size, aggregated doorbells), `QUERY_SCHED_STATUS`.
5. Queues then go through MES: `MAP_LEGACY_QUEUE` for kernel queues, `ADD_QUEUE` for user queues (each with an MQD, a context save area and
   a shadow area, which preemption needs).

## Steps here, each a card gate

| step | what | gate | risk |
|---|---|---|---|
| M1 | start the loaded MES pipes (2 above), nothing else (`debug.rdna4_mes`) | both pipes' instruction pointers move, then settle; ring 0 and a compute queue still answer; halting it again works | MES on start may touch queues it does not own yet: the desktop's. Checked right after, and halted if anything stops |
| M2 | MES's KIQ: step 1 and 3, then `SET_HW_RESOURCES` giving MES only queues and VMIDs the kext does not use | the API frame's completion fence comes (`mes_v12_0_submit_pkt_and_poll_completion`) | `RLC_CP_SCHEDULERS` now MES's |
| M3 | the scheduler pipe's queue, `SET_HW_RESOURCES`, `QUERY_SCHED_STATUS` | the status answer | the MES API version must match `mes_v12_api_def.h` |
| M4 | one gfx queue added through MES (`ADD_QUEUE`, with MQD, CSA, shadow) for the clients `debug.rdna4_gfxq1` sends to queue 1 today | the timeline: kitty no longer behind WindowServer's running IB | context save and restore on the card |
| M5 | ring 0 and the compute queues mapped through MES; per-queue reset for hung draws | a hung `trifault` draw ended without a reboot | the desktop's own queue under MES: GFXOFF, sleep and wake with MES |

Every step stays behind a sysctl or boot-arg, off by default, until its gate passed on the card.

## M1 on the card (2026-12-02, kext D82A53ED, c1a9c46)

`debug.rdna4_mes=1`, half a minute after login, the desktop running: `CP_MES_CNTL` 0x40000000 -> **0x0c000000**, Linux's value; the start
address from the header 0xfffffffff0005000; both pipes' instruction pointers at **0x77d4** from the first sample (0.5 ms after
the start) to the last (8 ms): they ran from the start and wait in one place, as a scheduler with no queue would (an idle loop is the likely
reading, not proven). Ring 0 ran a register write beside it, the boot compute queue a WRITE_DATA; a 5 s glass drag beside it made 297 moves
(60 a second), both displays presented; `=0` halted it again (`CP_MES_CNTL` 0x40030000). No new fault in the log (the 0x0d3d and 0x40d5c
lines are the boot's own, as before).

**Gate met.** Next, M2: `RLC_CP_SCHEDULERS` for MES's KIQ pipe, its queue by MMIO, and `SET_HW_RESOURCES` with queues and VMIDs the kext does
not use (`mes_v12_api_def.h` for the frame layouts and the API version check).

## M2 on the card (2026-12-02, kext D52B2AC6, 9102b51)

`debug.rdna4_mes=2`: `RLC_CP_SCHEDULERS` named MES pipe 1 the KIQ, MES started as in M1 (both pipes at 0x77d4), then MES's KIQ queue came up
(`CP_HQD_ACTIVE` 1 on me 3 pipe 1) and its firmware said **version 0x1028093** (`CP_MES_GP3_LO`; 0x093 is past amdgpu's 0x8b, so the
oversubscription timer is 50 as amdgpu sets it). **`SET_HW_RESOURCES` was done 30 us after its doorbell** (fence 0x00000000_00000001), then
`SET_HW_RESOURCES_1`. Ring 0 and the boot compute queue answered beside it, a 5 s glass drag made 295 moves, both displays presented;
`=0` halted MES and put `RLC_CP_SCHEDULERS` back (0x00003000).

**Gate met.** Next, M3: the scheduler pipe's queue (pipe 0, mapped through the KIQ with `MAP_LEGACY_QUEUE` as amdgpu's unified MES does),
its `SET_HW_RESOURCES` with the gfx and compute queues and VMIDs MES may have (only ones the kext does not use: gfx queues 2 to 7, compute
queues the shared queues and the boot queue do not hold, VMIDs above the pool's), aggregated doorbells, `QUERY_SCHED_STATUS`.

## M3 on the card (2026-12-02, kext BAF46D3F, 26cd129)

`debug.rdna4_mes=3`: M2 as before (KIQ up, firmware 0x1028093, `SET_HW_RESOURCES` in 30 us, `_1`), then on the KIQ `ADD_QUEUE` with
`map_legacy_kq` for the scheduler queue (me 3 pipe 0, queue 0, doorbell 0x16, MQD and ring in the pool at 9 MiB + 64 KiB): **done**, and
pipe 0's `CP_HQD_ACTIVE` read 1 after it (MES's KIQ mapped it; its value before was not read). The scheduler pipe reports the same firmware
version. On the scheduler's own ring: **`SET_HW_RESOURCES` done in 30 us, `SET_HW_RESOURCES_1` and `QUERY_SCHEDULER_STATUS` done** (each
fence 0x00000000_00000001). MES was given only what the kext leaves free: gfx queues 2-7 (`gfx_hqd_mask[0]` 0xfc), no compute or SDMA
queue, no VMID, GDS 0; aggregated doorbells at dwords 0x400 + 2 i, their registers not written. Ring 0 and the compute queue answered beside
it, a 5 s glass drag made 295 moves, both displays presented (port 0 508 presents in 10 s); `=0` halted MES (`CP_MES_CNTL` 0x40030000) and
put `RLC_CP_SCHEDULERS` back (0x00003000).

**Gate met.** Left for M4, which needs them: `CP_UNMAPPED_DOORBELL` (MES handling doorbells no HQD catches), the aggregated doorbell
registers (amdgpu writes them into `CP_HQD_GFX_CONTROL` of gfx queue 0, ring 0 here), and VMIDs for MES: the pool hands out 1-15 today, so
M4 must reserve some (the pool's `reservedMask`) before `SET_HW_RESOURCES` names them. Next, M4: one gfx queue through MES (`ADD_QUEUE`
with MQD, context save area and shadow) for the clients `debug.rdna4_gfxq1` routes to queue 1 today.

## M4a on the card (2026-12-02, kexts E4885D7C and 8706D175, 861ebd7 + 6e1e772)

M4 is split: **M4a** proves MES runs a gfx queue it was given; M4b moves real clients onto such queues; M4c measures what the timeline
shows (kitty behind WindowServer's running IB). M4a is `debug.rdna4_mes=4`: M3, then one gfx queue added as amdgpu adds a user queue
(`mes_userq_map` -> `mes_v12_0_add_hw_queue`, MQD as `gfx_v12_0_gfx_mqd_init` with `kernel_queue` false). Its process is a kext-owned test
client with its own page table; the ring, read/write pointers, firmware work area (484 B), register shadow (72 KiB) and a fence page are
mapped into that client's VA, the MQD and the process and gang contexts stay in the pool at 9 MiB + 128 KiB. MES gets one VMID, pinned in
the VMID pool until MES is halted, as `vmid_mask_gfxhub` of the scheduler's `SET_HW_RESOURCES`. Then a `WRITE_DATA` and a `RELEASE_MEM`
through the queue to the client's VA, and `REMOVE_QUEUE`.

- **`ADD_QUEUE` done in 59-89 us**; MES wrote the pinned VMID's page-table base itself: 0 -> exactly the value it was given (VMID 6:
  0x52f40001, VMID 5: 0x4ef70001). In the first run gfx HQD 2 (the first of its mask) held the queue with VMID 6 right after; in the
  second no HQD but ring 0's was active at that moment, and the fence still came: MES maps it on its own schedule, not at `ADD_QUEUE`.
- **The fence came 23 us after the doorbell** (data 0x600df00d, fence 1, read pointer 13 dwords), both runs; **`REMOVE_QUEUE` done**.
- Ring 0 and the compute queue answered beside it, a 5 s glass drag made 295 and 288 moves; `=0` halted MES and gave the VMID back.

**Gate met** (two boots, the second on the committed kext).

Found on the way:
- **Starting MES from the bare HALT the kext leaves at bring-up failed on four boots** (all `=4`): pointers at 0/1, firmware version 0,
  the KIQ never answered. A start after the kext's halt in the same boot ran. Every start now first writes `CP_MES_CNTL` as
  `mes_v12_0_enable(false)` does (pipes reset, instruction cache invalidated, halted) and is retried once if the pipes do not run; both
  later boots ran on the first try. Not explained: mode 3's code before the start is the same, and mode 3 on the same kext passed.
  Neither the test client's open nor the VMID pin was the cause (moved after the start, the pipes were already at 0/1).
- **Restarting MES in the same boot does not work yet**: after `=0`, `=3` starts the pipes (0x77d4, version read) but the KIQ never takes
  `SET_HW_RESOURCES`; zeroing its queue's read/write pointer registers did not change that. A reboot is needed between MES runs.

Next, M4b: the clients `debug.rdna4_gfxq1` routes to queue 1 today each get an MES gfx queue of their own (their page table, a VMID MES
hands out from a pinned set, the ring and shadow in their VA), with their IBs and fences on it; needs `CP_UNMAPPED_DOORBELL` once there
are more queues than MES keeps mapped, and the restart fixed before it can be left on.

## Restart in one boot (2026-12-02, 1f67749)

Restarting MES after `=0` left its KIQ silent. Three things, each found on the card:
- **The queues' read pointers outlive a halt** (the KIQ's read 0xc0 after a run) and go back to 0 after GFXOFF powered the GC down in
  between (60 s idle). A ring that starts again at 0 behind a read pointer of 0xc0, or goes on at 0x180 where the hardware says 0, is
  never answered. Each start now reads both pipes' `CP_HQD_PQ_RPTR` and goes on from there: in the rings, the write pointers the
  queues poll, and the scheduler queue's MQD (`cp_hqd_pq_rptr`, `cp_hqd_pq_wptr`), which MES maps it from.
- **MES's firmware is loaded again through the PSP** (`LOAD_IP_FW` of `CP_MES`, `CP_MES_DATA`, `CP_MES1`, `CP_MES1_DATA`) before any
  start after the first, as amdgpu does on resume; alone it did not help, kept because it is amdgpu's way.
- A system sleep halts MES first.

Card: 4, halt, 3, halt in a row, and 4, halt, 60 s idle, 3: all answered.

## M4b on the card (2026-12-02, kext 62472A25, 1f67749)

`debug.rdna4_mes=5`: every client but WindowServer and the kext gets a gfx queue of its own on MES at its next IB with nothing of it
outstanding elsewhere; `=6`: WindowServer too. Seven queue slots (16 KiB ring each; slot 0 is M4a's test) in the pool's 9-10 MiB window;
three VMIDs pinned for MES, with the kext's `SH_MEM_CONFIG`/`BASES`, flushed when such a client removes PTEs. On an MES queue every
address in the ring is the client's VA (fence, timeline stamps mapped there). Two things the card showed:
- **`INHERIT_VMID` in the IB packet** (pfp `INDIRECT_BUFFER` dword 3 bit 22, `cp_pm4_table_data_gfx12.json`; Mesa sets it on user
  queues): without it the CP fetched kitty's IB with VMID 0 (fault 0x9b2 at the IB's own VA).
- **No register shadow**: with `shadow_base` set, the queue's registers start from the zeroed shadow (Mesa sends a preamble IB of the
  base state on a new user queue) and Finder's first IB hung half way; MES could not take the queue off (`REMOVE_QUEUE` error
  0x81000301) nor `RESET` it (0x81000800), and the hung queue held the whole gfx pipe, ring 0 too (reboot). Without a shadow the queues
  run on the state the pipe holds, as amdgpu's kernel gfx queues do and as the clients' IBs do on ring 0.

With both: WindowServer, Finder and kitty on their own MES queues, kitty's queue coming and going as it opened and closed, every one
removed at the halt; drags 895-896 moves in 15 s in every phase; the desktop drawn right (screenshot). **No gain with equal priorities**:
MES runs the queues one at a time (in mode 6 no kitty IB overlapped a WindowServer IB on the GPU; on ring 0 1354 of 4751 did, the ring's
own pipelining), and kitty's queueing stayed at 0.52 ms a submission (base 0.54).

Open: a hung client IB on an MES queue cannot be ended yet (amdgpu resets the whole gfx pipe for those: `amdgpu_gfx_reset_mes_gfx`).

## M4c: priorities and quanta (2026-12-02)

Mode 6, the timeline's "both" phase (glass drag + kitty scrolling), kitty's queueing a submission and how it splits (behind WindowServer
work already running at kitty's doorbell / behind WindowServer work that started later, ms in 15 s):

| run | kitty queued | running / started later |
|---|---|---|
| ring 0 (base) | 0.537 ms | 743 / 1423 |
| mode 6, all normal | 0.518 ms | 774 / 1341 |
| apps' MES priority 2, 3 (`debug.rdna4_mesprio`) | 0.556, 0.548 ms | 809 / 1444, 802 / 1487 |
| and the apps' HQD priority 1 (as amdgpu's high-priority gfx ring) | 0.556, 0.532 ms | 809 / 1444, 788 / 1377 |
| quantum duration 1 instead of 10 (`debug.rdna4_mesquantum`), priority 1 / 3 | 0.522, 0.517 ms | 778 / 1376, 756 / 1350 |

None of them lets kitty go before WindowServer's work that came after it: without a register shadow the pipe does not preempt a queue
(nothing to save its registers to), so it runs them in turn whatever their priority.

**The register shadow breaks rendering** (`debug.rdna4_messhadow=1`, with `INHERIT_VMID`, 2026-12-02): drags fell from 895 to ~250 moves
in 15 s, WindowServer's presents waited on SDMA1 copies whose gfx fences never came, and the ring wedged (reboot). A queue with a shadow
starts from it, zeroed: whatever the clients' streams do not set themselves (the kext sets some state once at bring-up, by MMIO and in
ring 0's CSB) is gone. Making it work means a preamble on each new queue (Mesa sends its base state, `userq_submit_cs_preamble_ib_once`)
or a shadow filled with the live state: M5's research, as preemption needs it.

**What does help: WindowServer's MES queue kept shallow** (`debug.rdna4_mesdepth`, the MES form of run 5's `debug.rdna4_gfxq0depth`: the
IBs past the depth wait in the kext's FIFO and `gfxPump` feeds them in as its queue drains, so another client's queue gets the pipe
between WindowServer's IBs). Mode 6, the "both" phase:

| WindowServer's queue kept to | kitty queued | running / started later | WindowServer submit + queued + GPU |
|---|---|---|---|
| (not kept) | 0.592 ms | 776 / 1688 | 1.275 ms |
| **1 IB** | **0.307 ms** | 765 / **300** | 1.351 ms (+6 %) |
| 2 IBs | 0.402 ms | 804 / 744 | 1.270 ms |

Drags 895-897 moves in every case. Depth 1 is run 5's result (0.286 ms) with every client on a queue of its own. What is left of kitty's
wait (~765 ms in 15 s) is behind WindowServer's IB already running at its doorbell: preemption.

**`CP_UNMAPPED_DOORBELL` is needed**: without it a client whose idle queue MES had unmapped rang a doorbell nobody caught, and its IB was
never run (Finder, three runs: `IB wait` timeouts, the queue taken off with an IB outstanding). With it (enabled at the scheduler's start
as `mes_v12_0_hw_init` does, restored at the halt) no timeout in the next runs.

## From boot (2026-12-02, kext D7748D0B)

`rdna4-mes=<mode>` (debug.rdna4_mes's modes) and `rdna4-mesdepth=<n>`: MES started 10 s after the runtime is up, at boot and after each
wake (a sleep halts it), off the bring-up thread. Card, `rdna4-mes=6 rdna4-mesdepth=1`: started at boot; the timeline's phases (drags
895-896 moves, kitty queued 0.279 ms a submission); TextEdit, Calculator, System Settings, Safari, Notes, Photo Booth and Maps opened, a
drag (290 moves in 5 s), the desktop and Maps' Metal map drawn right, the apps quit: 16 queues added and removed, no IB-wait timeout,
nothing wedged. (On by default since 2026-12-03: built-in `rdna4-mes=6 rdna4-mesdepth=1`, `rdna4-mes=0` = off.) Then opt-in: a client IB that hangs on an MES queue cannot be ended yet (no queue or pipe reset), and sleep/wake with MES has
not been run.

## A hung draw on an MES queue (2026-12-02, kext D059899A)

`rdna4-run trifault` (a draw whose attribute ring is freed: GE/PA hang) on its own MES queue, mode 6 from boot. The queue's IB wait times
out; `REMOVE_QUEUE` fails (0x81000301: MES cannot preempt it), so the kext does what `amdgpu_gfx_reset_mes_gfx` does for a user queue:
`SUSPEND` all gangs (done), the queue's HQD found by its doorbell (gfx HQD 3, VMID 4) and reset by MMIO as
`mes_v12_0_reset_queue_mmio` (RLC safe mode, the CP's GRBM index mutex, `CP_VMID_RESET` = the VMID's bit and the queue's `PIPE0_QUEUES`
bit), `RESUME` (done). **The CP never takes the reset**: `CP_VMID_RESET` still reads 0x00080010 and the HQD stays active after 100 ms.
The hung queue holds the pipe, WindowServer's queue and the kext's own ring-0 work time out behind it, ring 0 is wedged as before
(reboot). amdgpu's next step would be a gfx pipe reset, which upstream leaves off for GC 12.0.x ("verify CP warm-reset support before
enabling PER_PIPE"); per the earlier notes no further register sequences for hung draws without asking. The reset path stays in (it
fails without harm and may end hangs the CP can release).

## GFXOFF with MES running (2026-12-09, devel/mes-gfxoff)

GFXOFF used to be held off whenever MES was up (`mesUp`). It now re-arms as without MES; `debug.rdna4_mesgfxoff=0` (root) holds it off
again. Four things stood in the way, each found on the card:
- **CP_STAT reads 0x80000000 at a still desktop while MES runs**: its top bit alone, with every unit's bit, CP_BUSY_STAT, CPC, CPF and
  GRBM's CP bit clear. The idle check (`gfxOffIdle`) and ring 0's idle wait (`gfxRingResume`, 100 ms each wake) mask it off with MES up.
- **With MES named in RLC_CP_SCHEDULERS the power-up restores every active compute queue itself**, taking the write pointer from the
  memory the queue polls. The kext's shared queues' kicks never wrote it, so they came back at write pointer 0 behind their read pointer
  and ran their rings' old packets again (GFX 100 % busy at 3.3 GHz). `hqdWptrToPoll` writes each active queue's write pointer there
  before the Allow, as `gfx_v12_0_ring_set_wptr_compute` does before every doorbell. (Copying it into the MQD did nothing: the restore
  does not read the pointers from there.)
- **Ring 0 comes back active at read and write pointer 0** and is set up again after each wake as without MES.
- **The SMU metrics read woke GFX** (a GcAccess around TransferTableSmu2Dram, added 2026-12-08): Activity Monitor's statistics ended
  GFXOFF once a second. The SMU copies its table without GFX, so the guard is gone.

Card (rig, both displays, MES mode 6, kext a1b3bc4e): socket power with the displays asleep 47-50 W without, 44-47 W with (GFXCLK 0,
no register wakes); at a still desktop roughly 49 W against 45-50 W, GFX off about half the time. The suite (Metal probes, vkQuake,
vkQuake2, MetalQuake, Quake 2 Metal, OpenMW, OpenMW RTX, Daggerfall Unity, Safari) matches 0.5.3 with no hangs; OpenMW RTX the same with
it on or off; a system sleep with 2 GiB held comes back intact, GFXOFF re-arming after it.

## A Vulkan client's ring 0 work kept short (2026-12-10)

What was left of OpenMW RTX's stutter with its window visible (1% low ~27 fps): WindowServer's compositing waiting behind the game. The
timeline over one bench (`capbench.sh`-style: `debug.rdna4_gputimeline` read once a second): WindowServer queued 11.4 s behind
openmw-rtxtool, of that 2.0 s behind the job already running at its doorbell and **9.5 s behind RADV work queued in ring 0 that started
later**. RADV (n48nkext) puts its submissions straight onto ring 0, as deep as its fence slots allow, and the CP keeps running ring 0
while it has work, so WindowServer's MES queue got the pipe only when ring 0 drained.

`debug.rdna4_n48ndepth` / `rdna4-n48ndepth` (built in 1): a client's submissions on ring 0 kept to that many; the rest held in the kext
(`N48nState::held`, 8 deep) and fed in by `gfxPump` (`n48nPump`, the 100 us thread call) and by the engine's own fence waits. Two
things the card showed on the way:
- **Blocking the submit instead** (kBusy, the engine waiting for the oldest job) halved the game's frame rate (122 -> 65 fps on the
  bench's own count): its CPU no longer ran ahead of the GPU. It also waited with rtLock held, keeping WindowServer's submits out.
- **The engine's waits run with rtLock held** (a buffer's release or unmap quiesces the client): held work was never fed in, the wait
  ran into kLostAfterNs, the work was declared lost (device lost in frame 2 of the bench, no waves on the card) and the ring reset.
  `N48nBackend::pause` feeds the held work in now.

Card, OpenMW RTX bench, window visible, two runs each:

| `n48ndepth` | 720 frames | frame median / p95 / p99 | 1% low | WindowServer a submission (held + queued + GPU) |
|---|---|---|---|---|
| 0 (as before) | 9.20 s | 8.2 / 34.6 / 36.7 ms | 27.3 fps | 14.1 ms |
| 1 | 8.60, 8.66 s | 11.6 / 18.6 / 31.6 ms, 11.8 / 19.3 / 24.4 ms | 31.6, 41.0 fps | 9.0, 5.5 ms |
| 2 | 8.44 s | 11.2 / 23.7 / 34.3 ms | 29.2 fps | 10.9 ms |

The median frame is slower and the slow ones are much rarer: the frames even out. Only RADV clients are affected (vkQuake and vkQuake2
run through MoltenVK on the Metal driver). What is left is behind the RADV job already running: preemption (RADV on an MES queue of its
own, with a register shadow that works).


## A Vulkan session on an MES queue of its own (M5a, 2026-12-10)

`rdna4-n48nmes=<n>` / `debug.rdna4_n48nmes` (off by default) puts a RADV session's gfx work on an MES gfx queue of its own instead of
ring 0, from its first submission with nothing outstanding:

- The queue's pages (ring, pointers, CSA, shadow) and the session's fence page are mapped at the top of the low half of the session's own
  address space (`N48N::kVaKextFirst`, 0x7fffff000000); the engine refuses client mappings there. Its IBs carry INHERIT_VMID; its PASID is
  0x200 + session.
- One of MES's three VMIDs is kept free for it while the option is on (runtime clients take at most two).
- `2` adds a register shadow on its queue and PRE_ENA (IB_CONTROL bit 21, `pkt3.json`) on its IBs; while the option is on at boot,
  WindowServer's queue gets HQD priority 1 (RADV's stays 0).
- MES halt waits up to 2 s for its work and takes the queue off; close takes it off before the page tables go; a job that never ends
  takes the queue off (no ring 0 recovery involved).

Card runs, OpenMW RTX bench with the window visible, timeline on (WindowServer's wait split: behind work already running / behind later):

| setting | 720 frames | 1% low | WindowServer behind running / later |
|---|---|---|---|
| ring 0, cap 1 (the default) | 8.60-8.66 s | 31.6-41.0 | ~2.0 s / (most of the rest) |
| `n48nmes=1` | 8.74 s | 30.1 | 8113 / 2045 ms |
| `n48nmes=1` set to 2 at run time (shadow) | 8.62 s | 31.3 | 8193 / 1752 ms |
| `n48nmes=2` at boot (shadow, PRE_ENA, WindowServer HQD priority 1) | 8.82 s | 33.3 | 8174 / 1687 ms |
| same, `debug.rdna4_mesquantum=1` | 8.67 s | 39.2 | 8486 / 1265 ms |

The picture was right in every run (screenshot of the `n48nmes=2` run), no hang, no crash report, the queue added and removed cleanly.
But nothing was preempted: on its own queue a RADV job that is running when WindowServer's doorbell rings is always finished first, so
WindowServer's wait only moved from "behind later work" to "behind running work". Likely reason (not proven): OpenMW RTX's frames are
long path-tracing dispatches on the gfx pipe, and a dispatch is only interrupted with wave save/restore (CWSR: trap handler and a save
area per queue), which no queue here has. That is the next step for real preemption; until then the ring 0 cap stays the default.

## Real preemption: what Linux does on GFX 12 (2026-12-10, reading only)

Read from Linux master (`mes_userqueue.c`, `mes_v12_0.c`, `gfx_v12_0.c`, `amdgpu_device.c`, `kfd_mqd_manager_v12.c`) and Mesa's
user-queue winsys; nothing run on the card.

- **No mid-IB preemption of gfx queues on GFX 12.** `gfx_v12_0_ring_emit_ib_gfx` sets no PRE_ENB, there is no DE metadata or frame
  control, and `adev->gfx.mcbp` is off on bare metal (`amdgpu_mcbp = -1`, on only by request or SR-IOV). Mesa's user-queue IBs carry
  INHERIT_VMID and no PRE_ENA, no CONTEXT_CONTROL.
- **Wave save/restore (CWSR) is for KFD compute queues only** (`ctx_save_base_addr`, control stack, `QSWITCH_MODE` in
  `kfd_mqd_manager_v12.c`). No gfx MQD has it.
- **Priority between gfx queues** is left to MES's own band preemption at firmware defaults (Linux never sends
  SET_SCHEDULING_CONFIG); `cp_gfx_hqd_queue_priority` is 0 for every queue, quantum the register default (0xa01). Every gfx user
  queue gets a 72 KiB shadow and a 484-byte firmware work area.

So a long Vulkan job on a graphics queue is not preemptible on this hardware by any path Linux uses: the CP can switch gfx queues
only between IBs. CWSR would need the work on a compute queue, and the workload that showed the stutter (OpenMW RTX) uses one
graphics+compute queue for everything, as vkQuake does. What remains is keeping RADV's ring-0 jobs short (the cap above), which
already bounds WindowServer's wait to about one RADV job. Not pursued further.

Card check of MES's band preemption (test build, boot-arg `rdna4-meswsprio` for WindowServer's MES priority, not kept): RADV's session on
its own MES queue (`rdna4-n48nmes=1`, LOW), OpenMW RTX bench with the window visible, timeline on:

| WindowServer's priority | 720 frames | 1% low | WindowServer behind running / later |
|---|---|---|---|
| NORMAL (above) | 8.74 s | 30.1 | 8113 / 2045 ms |
| HIGH | 8.55 s | 42.4 | 8081 / 1866 ms |
| REALTIME | 8.64 s | 41.2 | 7970 / 2113 ms |

No hang, picture and the queue's add and removal as before. The wait behind running work did not move: MES does not take a running gfx
job off for a higher band. Both runs are inside the ring 0 cap's spread (1% low 31.6-41.0), so the cap stays the default.

## MES SUSPEND of a running RADV job (2026-12-10, card)

Test build (stash "messuspend-test"): `debug.rdna4_messuspend=<ms>` sent MES SUSPEND for the Vulkan session's gang (its own gang context,
a suspend fence), held it, then RESUME, timing the fence. RADV on its own queue with a register shadow and PRE_ENA
(`rdna4-n48nmes=2`), ten 20 ms suspends 0.5 s apart during the OpenMW RTX bench (a frame is about 10 ms of GPU work in 1-2 ms
dispatches):

- Suspend to fence: 0.07, 1.8, 9.4, 0.6, 9.4, 0.8, 0.9, 4.2 ms (two of the ten lines were cut from the log). Each time the CP had
  already read the job's IB (the ring's read pointer past it), so this is the time to the end of the job in flight: up to a whole
  frame, not a dispatch.
- Safe: every suspend and resume completed, the bench finished (8.66 s, 1% low 41.5), no fault or hang, the queue removed cleanly.

So MES suspends a gfx queue only between its jobs, as with priority bands: no mid-IB preemption on GFX 12 through MES either, even
with the shadow and PRE_ENA. Nothing more to try that Linux uses; the ring 0 cap stays what bounds WindowServer's wait.
