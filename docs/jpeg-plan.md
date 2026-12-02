# Hardware JPEG decode, plan

Status, 2026-12-01: step 1 is done on the card and installed on the rig. The kext starts the JPEG block, and the N48N
JPEG queue runs client decodes with long, repeated waits in the kext's copy of each command buffer, so a job's fence means its
picture is written (below). The VideoToolbox front end is in the tree: `RDNA4VTDecoder.mm`'s `JPEG` codec, with
`RDNA4JPEG.cpp` parsing and `RDNA4JpegDecoder.mm` submitting. The Metal driver registers it (`RDNA4VA.mm`). Run staged through
vtdecode, every test still, a 30-frame and a 300-frame motion-JPEG movie, and two processes at once came out within ±1 of
ffmpeg. The driver bundle with it is installed on the rig. Step 2 (whether ImageIO can reach the card) is read; findings below.

The card has a JPEG decoder (JPEG 5.0.0) beside its video engine (VCN 5.0.0, `docs/vcn-plan.md`). It decodes baseline JPEG
(one scan, 8 bits, Huffman coding) to NV12, YUYV, three planes or one; progressive, lossless and arithmetic-coded images are
not its (Mesa's `ac_video.c` lists what VCN 5.0.0's decoder does: no cropping, no RGB output, 64x64 to 16384x16384).

## Step 1: the decoder on the card, for VideoToolbox's motion JPEG

- **Kext** (`src/jpeg.cpp`): started at the end of `stageVcn` once its tests passed, with Linux's static start
  (`jpeg_v5_0_0_start` without `AMD_PG_SUPPORT_JPEG_DPG`, which Linux's own ring reset uses on these chips): SMU
  `PowerUpJpeg`, the ONO1 island on, clocks on, the tiling config, the JPEG memory interface (JMI) out of soft reset, its ring
  (4 KiB in the pool, beside VCN's memory) on doorbell `(VCN0_1 << 1) + 1`. Linux's IB test (an IB that writes the pitch
  register, then a fence, the register read back) runs at boot. Each job on the ring is what `amdgpu_ib_schedule` puts there
  with `jpeg_v4_0_3`'s packets: insert_start (MMHUB 4.1.0's deep-sleep value), the IB, the client's fence, the kext's own fence,
  insert_end, padded to 16 dwords. The registry says `Compute,JPEG` = "IB test passed".
  - Linux's default on these chips, dynamic power gating with the register writes handed to the PSP as
    `GFX_FW_TYPE_JPEG_RAM`, ran the ring (fences came back) but the decoder wrote nothing: under it the block's registers read
    0xdeadbeef while idle and the JMI is never taken out of reset (card, 2026-11-29).
  - **No conditional wait in a command buffer blocks on this block** (PACKETJ type 3: a wait that is never met passes at once,
    with any timer value and either the IB's or the ring's timer and reference registers; card, 2026-11-29; waits on the ring
    itself not tried). So a job's fence lands as
    soon as its IB has been read, while the picture is still being written (a 4K picture needs some 20 ms more), and Mesa's
    end-of-decode waits do nothing. The kext therefore counts a JPEG job finished only when its fence is in and the CPU reads
    `UVD_JPEG_TIER_STATUS.DECODE_DONE` (0 while decoding, set when done: seen on the card), runs one decode at a time (`jpegIdle`). The engine's start, in the IB before its fence, clears DECODE_DONE (its soft reset
    does not), so a fence never meets the last picture's flag.
  - A job that does not finish: the client's work is lost after N48N's 10 s, and the kext stops and starts the block as
    `jpeg_v5_0_0_ring_reset` does (`jpegReset`); a picture still not done 3 s after its job went on is reset at the next submit
    even if nobody waits for it. (Until this work a lost job of any queue was reported to the backend as the graphics queue's:
    `N48N::Client::waitFor` zeroed the job count before reading the queue, since 2a5d559; fixed, host-tested.)
- **Interface** (N48N ABI 1.11, `userspace/vulkan/navi48_native_abi.h`): a submission of one IB of ip_type
  `N48N_HW_IP_VCN_JPEG` goes to the JPEG queue; `n48n_info.flags` has `N48N_INFO_JPEG`. As Linux's JPEG ring has
  `parse_cs`, the kext reads the IB (it must lie in one mapping of a buffer the CPU reaches), refuses anything but writes and
  waits and no-ops (`amdgpu_jpeg_dec_parse_cs`), and of the registers only those Mesa's decode command uses (0x4000..0x405f,
  0x408e..0x408f, 0x40b2..0x40b5, 0x41c0..0x41c2): Linux's range also takes `UVD_LMI_JPEG_VMID` and the ring's IB and fence
  addresses, with which a command buffer could make the decoder read and write another address space or physical memory;
  and runs its own copy: the ring fetches it in address space 0, and only the decoder's reads and writes go through the
  client's (`UVD_LMI_JPEG_VMID`). One job at a time (above); a submit while another client's picture is decoding answers
  busy, which the plug-in retries. Host test: `test/atomdump.cpp` "the JPEG queue" and the lost-work check.
- **Decode command** (`tools/metal/native/RDNA4JpegDecoder.mm`): Mesa's `vcn_jpeg_build_decode_cmd` for
  `RDECODE_JPEG_VER_3`, without crop or colour conversion (VCN 5.0.0 has neither), linear output. The image goes in rewritten
  (below), padded to 128 bytes; the picture comes back in system memory and is copied into the session's IOSurface. Mesa's
  register numbers are right for JPEG 5.0.0 (internal = 0x4000 + MMIO dword - 0x5c0 for all but the plane bases 0x41c0..2,
  which the MMIO header does not name; checked against `vcn_5_0_0_offset.h`).
- **Parser** (`tools/metal/native/RDNA4JPEG.cpp`, the driver's own, from ITU-T T.81): reads the markers, keeps the tables and
  headers, and writes the image again in the one layout the decoder is given (as Mesa's VA-API front end gives it): SOI, one
  DQT, one DHT (Annex K's tables where the image has none, as motion JPEG from AVI files often has), DRI, SOF0, SOS, data,
  EOI. APPn and COM segments are dropped. Sampling: 4:2:0 ('420f' out), 4:2:2 (H 2:1, 'yuvf' out, the decoder's YUYV as it is),
  4:4:4 ('444f'), greyscale ('420f' with neutral chroma); 4:4:0, ffmpeg's 4:2:2 (H 2:1 in 16x16 blocks, factors 0x221212,
  which stopped the decoder on its first picture every time) and other factors are declined. Host test:
  `test/jpeg-test.sh` (cjpeg, ffmpeg): each rewritten image decodes on the CPU to the same pixels as the original, and
  progressive and arithmetic-coded ones are declined.
- **Front end** (`frontend.patch`, to `tools/metal/native/RDNA4VTDecoder.mm`): a 'jpeg' (motion JPEG, Photo-JPEG) decoder beside H.264, VP9 and
  AV1, registered the same ways: `RDNA4RegisterVideoDecoders` in a test process, and the Metal driver's registration in each
  process that makes its device (`RDNA4VA.mm`, 'jpeg' added beside 'avc1' and 'av01'). It needs no RADV: it opens its own
  N48N connection, one of the kext's three, held while a JPEG session lives in the process; with none free, or no JPEG queue,
  the session is declined and VideoToolbox uses its own decoder. Sizes under 64x64 are declined the same way. An image in the
  stream the card cannot decode (progressive, say) fails that frame. Registered by the Metal driver it would be the
  hardware motion-JPEG decoder of every process that makes the driver's Metal device, each decoding process holding one of
  the kext's three N48N connections; ImageIO's still images do not go through it (step 2).

Test: `userspace/video/vtdecode.m` reads a `.jpg` as one motion-JPEG sample and, with `native`, keeps the decoder's pixel
format; `test/jpeg-compare.py` compares its output with ffmpeg's CPU decode (default IDCT and the IJG integer one).

Results on the card (2026-11-29, Tahoe 26.6.2, six boots):

- Boot 09:36 (static start, DECODE_DONE polled, Mesa's IB unchanged): 11 still images (4:2:0 from cjpeg and ffmpeg, 4K,
  restart markers, 334x198, greyscale, 4:2:2, 4:4:4, noise images 256x64) all within ±1 of ffmpeg's integer-IDCT decode
  (under 0.2 % of samples differ, by 1); a 30-frame 4:2:0 movie stopped at frame 17, and ffmpeg's 4:2:2 stopped the decoder on
  its first picture.
- Boot 10:06, the kext also writing the engine's stop after DECODE_DONE: every job of a 300-frame 1080p movie and of two
  processes at once completed (about 360 frames/s), and the 4K still was right, but smaller pictures came back blank.
- Boot 10:17, that write removed again (otherwise as 09:36 plus the lost-job and reset fixes): mixed, some stills right,
  others blank, movies losing frames.
- Boot 10:17 also stalled the desktop: N48N's waits sleep with the kext's runtime lock held (`N48nBackend::pause`; true for
  every queue, unnoticed while work finishes in milliseconds), so each wait for a picture the kext never saw finish held
  WindowServer's calls back for up to 2 s, and a closing client's for up to 10 s (others waited 40-50 s in all). The parked
  decoder now polls with timeout 0 and sleeps itself; no JPEG test runs on the rig until that and a reliable completion
  are in, and only with the session family's OK. The same boot's shared-queue wedge came after two JPEG resets
  (`jpegReset`); whether they are related is not known.
- What the variation points at: the job's fence lands before the picture is written, and DECODE_DONE is not a flag the CPU
  can trust to belong to the job just submitted. Read further on 2026-12-01 (next section).

### When a JPEG job is finished: what Linux and Mesa do (read 2026-12-01, host only)

Sources: Linux `jpeg_v5_0_0.c` and `jpeg_v4_0_3.c` (whose ring packets 5.0.0 uses), `amdgpu_jpeg.c`; Mesa
`ac_vcn_dec.c` (`vcn_jpeg_build_decode_cmd`, `RDECODE_JPEG_VER_3`); register fields from `vcn_5_0_0_sh_mask.h`.

- **Neither has a completion the decoder writes to memory.** The decoder writes the picture and nothing else. The only word
  written to memory per job is the ring's fence: `GPCOM_DATA0/1` = the sequence number, `LMI_JRBC_RB_MEM_WR_64BIT_BAR` = the
  fence address, `GPCOM_CMD` = 8. Then come a type-4 packet on `GPCOM_CMD`, two no-ops and a TYPE7 trap. Ours is the same.
- **The interrupt is no better than the fence; ruled out.** The ring's TYPE7 trap comes right after the fence. With
  `JPEG_SYS_INT_EN.DJRBC0` (the only JPEG interrupt Linux enables; the kext sets it too), it reaches the IH as
  `VCN_5_0__SRCID__JPEG_DECODE`. `jpeg_v5_0_0_process_interrupt` only calls `amdgpu_fence_process`, which reads the fence
  word from memory. Linux uses the interrupt to look at the fence sooner, not as a second signal.
- **So Linux's completion is three conditional waits** (PACKETJ type 3, condition 3: wait until
  `(register & mask) == (reference & mask)`, with the reference and retry timer in `JRBC_IB_REF_DATA`/`JRBC_IB_COND_RD_TIMER`
  inside an IB and `JRBC_RB_REF_DATA`/`JRBC_RB_COND_RD_TIMER` on the ring; timer 0x01400200 is continuous poll, interval 0x40,
  512 retries):
  1. at the end of Mesa's IB, `JPEG_RB_RPTR` == the bitstream's dwords (the bitstream is fetched);
  2. then `JPEG_OUTBUF_WPTR` bit 0 set (output idle), then `JPEG_CNTL` = 4 (engine stopped);
  3. on the ring, right after TYPE2 starts the IB: `JRBC_STATUS.IB_JOB_DONE` (bit 1) set. Only then the fence.

  A fence before the picture means one of these did not hold on the card.
- **Which one: the ring's wait (3), I thought from our own logs. The probe boot showed otherwise (below).** TYPE2 hands the IB to its own fetcher (the
  block has separate `JRBC_RB_BUF_STATUS` and `JRBC_IB_BUF_STATUS`, and `JRBC_IB_SIZE_UPDATE.REMAIN_IB_SIZE`). The ring
  goes on, and its wait (3) is what holds it back until the IB is done. Before every client job on 2026-11-29 the kext logged
  `JRBC_STATUS` 0x00000403 (RB_JOB_DONE, IB_JOB_DONE, RB_TRAP_STATUS): **IB_JOB_DONE from the previous IB was still set**.
  If the ring reads it before the new IB's fetcher clears it, the ring writes the fence at once, while the IB is still
  working through waits 1 and 2. That fits every result of 2026-11-29:
  - The never-met wait "passed" with any timer and either register set: the IB was really waiting, but in the background.
  - Mesa's waits and an added DECODE_DONE wait in the IB "did nothing" to when the fence landed.
  - Boots varied: a race between the ring's read and the IB fetcher starting.

  Nothing measured an IB still running after its fence, so this stays a hypothesis until the boot test below.
- Mesa's `OUTBUF_WPTR` wait uses the register Mesa names `vcnipUVD_JPEG_OUTBUF_WPTR_1` (0x4041). On 5.0.0 that is
  `UVD_JPEG_OUTBUF_WPTR` itself (MMIO 0x601), not a second core's: the `_1` names only matter on 4.0.3's eight cores.

### The kext's completion: design (not built)

1. **One boot test in `stageJpeg`, kext only.** No client, no N48N call, so rtLock is never held. It still needs a rig
   boot, so it needs the family's OK. The IB:
   - a wait that is never met, with a finite timer (continuous poll off, `0x00ffffff`);
   - then a write of a marker to `JPEG_PITCH`.

   Right after the ring's fence and again 100 ms later, the kext logs `JRBC_IB_SIZE_UPDATE`, `JRBC_IB_BUF_STATUS`,
   `JRBC_STATUS` and the pitch. If the IB is still running at the fence (remaining size above 0, no marker yet) and done
   later (marker, `IB_COND_REG_RD_TIMEOUT` set), the hypothesis holds. If it is done by the fence, the waits themselves do
   not hold (go to 3). The same boot also tries 2's two forms with plain IBs: whether a fence written from inside an IB
   reaches memory, and whether `REMAIN_IB_SIZE` reads above 0 between `JRBC_IB_SIZE` and the end of the IB. Afterwards
   `jpegReset`, so the boot's client queue starts clean.
2. **If it holds: a fence the IB itself writes, after Mesa's waits.** The kext already copies the client's IB (parse_cs),
   so it appends after the client's last packet: `GPCOM_DATA0/1` = the sequence number,
   `LMI_JRBC_IB_MEM_WR_64BIT_BAR` (0x40b8/9, outside what clients may write) = the job's fence address, `GPCOM_CMD` = 8.
   An IB runs its packets in order, so this fence lands only after Mesa's waits and the engine stop, that is, after the
   picture is written. The ring's fence stays as it is and the N48N fence moves into the IB. No Linux driver writes a
   fence from an IB, so the boot test checks first that `GPCOM_CMD` 8 inside an IB writes to the IB's write address, as the
   register's name says. The other form keeps the fence on the ring: replace wait (3) with a ring wait on
   `JRBC_IB_SIZE_UPDATE.REMAIN_IB_SIZE` == 0 (mask 0x007ffff0). Writing `JRBC_IB_SIZE` loads that value before TYPE2, so a
   stale value cannot pass the wait the way IB_JOB_DONE does; this too is checked by the boot test. Either way `jpegIdle`
   becomes "the fence is in", and the DECODE_DONE poll goes. One decode at a time and the 3 s reset stay.
3. **If the waits do not hold at all: the CPU reads Mesa's own end-of-decode condition, made per job.** One decode runs at
   a time, so before ringing the doorbell the kext writes `JPEG_OUTBUF_WPTR` = 0 from the CPU. A job is done when its fence
   is in and `OUTBUF_WPTR` bit 0 is set again. The boot test also checks that the register can be written (0 written,
   0 read back). This keeps a CPU poll, like today's DECODE_DONE, but on a flag cleared for each job.

Built (2026-12-01; not yet run on the card): test 1 is `jpegProbe` in `src/jpeg.cpp`, run by `stageJpeg` after the IB
test only with the boot-arg `rdna4-jpegprobe=1`, so normal boots don't run it. It logs `jpeg: probe A`, `B` and `C`, and
says which case of 1 it saw. Then it resets the block (`jpeg: reset (probe done)`), and the boot's JPEG queue starts clean.
Probe A waits at most about 4 s at boot. To read it after the boot:
`grep "jpeg: probe\|jpeg: reset" /var/log/rdna4/<boot log>`. One boot with the boot-arg added, then remove it again.
Writing that probe showed a hole: client command buffers could write `GPCOM_CMD` (0x404d) and its data
(0x404e..0x404f), which makes the block write a word to the ring's or the IB's write address, both in the kext's own
memory. Mesa's command never writes them, so `jpegPacketsValid` refuses them now (host test: `test/atomdump.cpp`).

**Probe boot, 2026-12-01 09:53** (kext `v0.5.0-test3-71-g9e7e0345`, `rdna4-jpegprobe=1` for that boot only; log
`boot-20261201-095310.log`):
- **A: the ring does wait for its IB; the IB's wait gives up when its timer runs out.** The plain IB test fences after
  10 us. The IB with the never-met wait (timer `0x00ffffff`: 65535 retries, interval 0xff, no continuous poll) fenced after
  **9640 us**, and the marker after the wait was already in the pitch at the fence. `IB_SIZE_UPDATE` read 0, and
  `JRBC_STATUS` stayed 0x403, with no `IB_COND_REG_RD_TIMEOUT`. So the stale-IB_JOB_DONE idea above is wrong. A wait
  that is not met ends after its retries x interval, without a sign, and the IB goes on.

  With the 2026-11-29 result (`0x01ffffff`, continuous poll on, the whole decode call in 0.02 s), `CONTINUOUS_POLL_EN`
  does not keep a wait going on this block: no wait lasts longer than its timer. Mesa's `0x01400200` (512 x 64) is 1/510
  of `0x00ffffff`, so about 19 us if it scales linearly (not measured). That is far short of a picture's ~20 ms, so Mesa's
  end-of-decode waits give up and the fence comes early. (The probe's log line said "its wait did not hold"; that wording
  was wrong and is fixed.)
- **B: `GPCOM_CMD` 8 inside an IB wrote nothing** to the IB's write address in 100 ms. The IB-fence form of 2 is out.
- **C: inconclusive.** `OUTBUF_WPTR` read 0 already, so writing 0 showed nothing. The probe now writes 1, then 0.
- The desktop came up after the probe (WindowServer running); the boot-arg was removed again afterwards.

**Revised design, built 2026-12-01 (host-tested, not run on the card):** the kext makes the IB's own waits long enough.
`jpegLengthenWaits` (`src/n48n.cpp`) makes the copy of the client's command buffer that runs. It sets every
`JRBC_IB_COND_RD_TIMER` (0x408e) write to `0x00ffffff` (9.6 ms, measured) and repeats each type-3 wait as often as the
256-dword limit allows. Mesa's decode command has 4 waits in about 72 dwords, so each wait is repeated 24 times, about
0.23 s. A wait that is met passes at once, so the repeats cost nothing once the picture is done. The kext's DECODE_DONE
poll stays behind it until a real decode shows it is not needed. Host test: `test/atomdump.cpp` "the JPEG queue"; it
fails without the repeats. Open, and to be checked with one real decode:
- whether `OUTBUF_WPTR` bit 0 is cleared by the job's own start (the logs show 1 left from the previous job), else
  repeated waits on it pass at once just as before; probe C tells whether the CPU can clear it instead;
- how long the largest pictures (up to 16384x16384) take, against 24 x 9.6 ms.

**First decode with the long waits, 2026-12-01 10:15** (kext `v0.5.0-test3-73-ga153381f`, Sunneva's OK for one real
decode; log `boot-20261201-101206.log`). `s420-4k.jpg` (3840x2160, 4:2:0) went through vtdecode with the staged plug-in,
twice: the first call's output went unchecked through a grep of mine, so it ran again. Both pictures are **within ±1 of
ffmpeg** in every plane. At each job's first look after its fence, `TIER_STATUS` was already 0x3 (DECODE_DONE). On
2026-11-29, 12 of 34 such first looks still read 0x1. The second job started with `OUTBUF_WPTR` = 1 left from the first and
still came out right. This points at the waits now holding until the picture is written, but it is not proof: the
DECODE_DONE poll was still in force, and two jobs are few. Not yet measured: the time from the doorbell to the fence (it
should now be the decode time, about 20 ms here). VideoToolbox reported "hardware decoder: no" for the session even so;
the parked plug-in may not answer that property, not checked. Next before the poll can go: log that time, and run the
other stills and a movie.

**The other stills and a movie, 2026-12-01 10:19** (same boot and kext, Sunneva's OK). All within ±1 of ffmpeg in every
plane, compared with `test/jpeg-compare.py`:
- 11 stills: `s420`, `s422` (YUYV), `s444` (three planes), `grey`, `n420`/`n422`/`n444` (256x64), `ffmpeg420`, `odd`
  (334x198), `restart` (restart markers), `mjpeg420-f0`;
- `mjpeg420.mov`: all 30 frames (1280x720, 4:2:0).
- `no-progressive.jpg` and `mjpeg422-f0.jpg` (ffmpeg's 4:2:2 layout, which hangs the decoder) were declined, as they should be.

The kext logs its first 6 "fenced" looks per boot, and all 6 (jobs 2 to 7) found DECODE_DONE already set. No resets, no
lost work; WindowServer stayed up and the Vulkan sessions opened and closed. The 300-frame 1080p movie and two processes at
once were not run: comparing that movie means fetching about 900 MB. The DECODE_DONE poll is still in force, so dropping it
needs a run without it. The fence time is still not logged.

**Without the DECODE_DONE poll, 2026-12-01 10:27** (kext `v0.5.0-test3-76-gaf04ef4f`, `rdna4-jpegdonepoll=0` for that
boot only; log `boot-20261201-102611.log`; Sunneva's OK). The kext counted a job done as soon as its fence was in. The
same 12 stills (now with the 4K one) and all 30 movie frames are **within ±1 of ffmpeg, byte for byte the same as with
the poll**. The two images that must be declined were. **The fence now comes after the picture:** the 4K job's fence was
seen 20.9 ms after its doorbell, about the decode time (the plain IB test fences in 10 us). The 720p jobs took 1.0 to
5.2 ms (each an upper bound: when the next look saw it). DECODE_DONE was set at every one of those looks. No resets, no
lost work; WindowServer up. So the long, repeated waits are what makes a job's fence mean its picture is written. The
poll can go (or stay as a cheap second check). Not run: the 1080p movie, two processes at once.

**The 1080p movie and two processes, 2026-12-01 10:31** (kext `af04ef4f`, DECODE_DONE poll on as by default; log
`boot-20261201-102611.log`; Sunneva's OK):
- `mjpeg1080.mov`: all **300 frames** (1920x1080, 4:2:0) decoded at 132.8 frames/s, every frame within ±1 of ffmpeg.
  On 2026-11-29 this movie lost frames.
- Two vtdecode processes decoding `mjpeg420.mov` at the same time: both got all 30 frames, within ±1 of ffmpeg and byte for
  byte the same as a single run.
- No resets, no lost work, no busy failures; WindowServer up throughout.

Step 1's decoder side is done on the card. The DECODE_DONE poll is gone (2026-12-01, after the run without it above): a
JPEG job is done when its fence is in, and `rdna4-jpegdonepoll` with it. The kext still logs how long the fence took for the
first six client jobs of a boot (`jpeg: job N fenced (seen ... us after its doorbell)`).

**The front end in the tree, 2026-12-01 11:00:** the parked patches went in by hand (the AV1 and encoder work had changed
`RDNA4VTDecoder.mm`, `RDNA4VA.mm` and `build.sh` since). Only AV1 joins VideoToolbox's first lookup in a process: a first JPEG
lookup that misses ours gets Apple's software decoder, which is still right. The bundle was built into a scratch product dir,
because I took the product dir's `bin/libvulkan_radeon.dylib` for a stale RADV: it is smaller and has another checksum than the
bundle's. That was wrong: `build.sh` signs what it packs, and without its signature the bundle's copy differs from `bin/`'s in
two bytes of the Mach-O header (the `__LINKEDIT` size), with the same build UUID (`F6A8D3FF-…`). So `make metal-driver` packs
the right RADV. Its plug-in, run staged through vtdecode on the rig (kext `af04ef4f`), gave output byte for byte the same as
the parked plug-in's for every test still and the 30-frame movie.

**Installed on the rig, 2026-12-01 10:45** (bundle from `next` ed38299, built in a scratch product dir with the same RADV
as the installed bundle; kext `af04ef4f`; previous bundle in `~/rdna4/bundle-pre-jpeg`). After a reboot WindowServer, the Dock and
Finder came up, and Vulkan clients opened. Every process that made a Metal device logged `rdna4va: vt: decoders registered
in <process>: H.264 0, AV1 0, JPEG 0` (0 = registered). vtdecode built from the tree, with a Metal device made first and no
plug-in loaded by hand, decoded `s420.jpg`, `s422.jpg` and `mjpeg420.mov` on the card through that registration (14 new
kext JPEG lines), byte for byte the same as the verified runs. VideoToolbox's session answers "hardware decoder: no" for
these, and for AV1 as well, which also decodes on the card.

**"hardware decoder: no", fixed 2026-12-01.** VideoToolbox never called the plug-in's `copyProperty`, though it read the
plug-in's supported-property list four times per session. `VTDecompressionSessionCopyProperty` (Tahoe 26.6.2) passes
other keys to the decoder through its base class at offset `0x2c`, and `setProperty` at `0x34`. The plug-in's `CMBaseClass`
had an extra `copyFormattingDesc` slot before `copyDebugDesc`, so `0x2c` was `copyDebugDesc`: a debug build logged that
slot being called with the key as its second argument. Its CFString pointer came back as the error code, so every session
of every codec answered "not hardware". Without that slot, staged on the rig: `s420.jpg`, `mjpeg420.mov` and `clip-av1.mp4`
all report "hardware decoder: yes". The JPEG outputs are the same byte for byte as before, and the AV1 frames the same as its
software reference. A `static_assert` now pins both offsets.

The plan's rule stands: no client JPEG test on the rig until a reliable completion is in, and then only with Sunneva's OK.

## Step 2: ImageIO (Preview, Photos, Finder, Safari): read 2026-11-29, Tahoe 26.6.2

How ImageIO decodes a JPEG on x86_64:

- `AppleJPEGReadPlugin` decodes with AppleJPEG (software) unless its `useHW` flag is set, then
  `createImageBlockSetWithHardwareDecode` hands the image to CMPhoto (`CMPhotoDecompressionSession`, loaded at run time).
  The flag (`AppleJPEGReadPlugin::initialize`): `IIO_use_hw_decoder` (environment) or a preference decides; when neither is
  set, the option `kCGImageSourceUseHardwareAcceleration` does, and without it **images of more than 1,000,000 pixels go to the
  hardware path by default**. The process may turn it off (`CGImageSourceDisableHardwareDecoding`, ImageIO's permission bit 8).
- CMPhoto's own JPEG hardware decoder (`JPEGDecompressSurface`, Apple's JPEG block on Apple silicon) is compiled as a stub on
  x86_64 (returns -16994). On Intel Macs CMPhoto goes to **AppleVPA** (`VPA_HWJPEG_DecodeSessionCreate`), the Intel-GPU video
  processing framework. On the rig a 4K JPEG through ImageIO logs `(AppleVPA) HWJPEG not available on this platform` and
  falls back to AppleJPEG.
- AppleVPA's gates, in order:
  1. A platform list: AppleVPA's own `Resources/Info.plist` (sealed volume), `System Support` by board-id, `jpeg` = true
     for Intel-iGPU Macs. The rig's MacPro7,1 (`Mac-27AD2F918AE68F61`) is not on it. The preference `disablePlatformCheck`
     in `com.apple.AppleVPA` skips the list: with `defaults write com.apple.AppleVPA disablePlatformCheck -bool YES` the
     rig's ImageIO decode got past it (tried, then removed again).
  2. An Intel iGPU in the registry at the fixed path `IOService:/AppleACPIPlatformExpert/PCI0@0/AppleACPIPCI/IGPU@2`, else
     `.../GFX0@2`. On the rig: `VPA error: Failed to find IGPU IOService plane` for both, then `HWJPEG DecodeSessionCreate
     failed`. `PCI0@0/AppleACPIPCI` exists on the rig (the AMD root complex; its device 2 is `D00F@2`, a host-bridge dummy).
  3. Under that entry, a child (IOService plane) with `IOGVACodec`, `IODVDBundleName` and `IOVARendererID`, then the VA
     bundle `<IODVDBundleName>.bundle/Contents/MacOS/<name>` from `/Library/GPUBundles/`, else `/System/Library/Extensions/`,
     and its `AVD_CreateAVDAccelerator`: **the same loader and entry points as AppleGVA's**, which the Metal driver bundle
     already serves for HEVC and VP9 (`RDNA4VA.mm`, `docs/avd-interface.md`).
  4. A "JPEG decode capability" among the functions the bundle's capabilities list (`VPA error %s: JPEG decode capability
     not found`), then AppleVPA's JPEG calls into it (not read; Intel's `AppleIntelKBLGraphicsVADriver` implements them).

So there is a hook a third-party driver can serve, as AppleGVA was for HEVC, but it needs three things outside the driver's
own code: (1) the `disablePlatformCheck` preference (per user, or in `/Library/Preferences`; whether sandboxed processes such as
Preview's or QuickLook's thumbnail service read it is not tried), or a board-id on AppleVPA's list (an SMBIOS change for the
whole system, not proposed); (2) a registry entry named `IGPU` (or `GFX0`) at location 2 under `PCI0@0/AppleACPIPCI`, which the
kext could publish as a nub with a child carrying the accelerator's `IOGVA*` keys, or OpenCore could rename `D00F` to (both
untried; other Apple code also looks for `IGPU@2` and may take the nub for an Intel GPU); (3) AppleVPA's JPEG function in the
VA bundle, read from AppleVPA's call sites and Intel's VA driver as route 3 was. Safari's web content likely stays on the CPU
anyway (WebKit turns hardware decoding off in its content processes; not checked). HEIC through ImageIO already reaches the
card: CMPhoto decodes it with VideoToolbox's HEVC decoder, which is AppleGVA's and so ours (`docs/vcn-plan.md`, route 3).

Not built towards until 2026-12-01: Sunneva's decision (2026-11-29: step 2 is investigation only).

**Spike, 2026-12-01 (Sunneva: "Start the spike")**, kext `v0.5.0-test3-85-gba438d64`, `rdna4-vpanub=1` and the per-user
`disablePlatformCheck` preference for one boot each (both removed again). Read from AppleVPA first (Tahoe 26.6.2):
- After `IGPU@2` (or `GFX0@2`) is found, AppleVPA walks its IOService children for one named `IntelAccelerator` and reads
  `IOGVACodec`, `IOVARendererID` and `IODVDBundleName` off it (searching recursively). `IOGVACodec` must be an Intel
  generation: "Gen7", "Gen75", "Gen8", "Gen9", "Gen95" or "Gen11". `IOVARendererID`, a 4-byte number, must be above a
  per-service table (0x01080001, 0x01080003, 0x01080007, 0x01080001), else "CreateIntelAccelerator: Error loading GPU
  renderer". The bundle is `/Library/GPUBundles/<name>.bundle/Contents/MacOS/<name>` (else `/System/Library/Extensions`),
  checked with `gpu_bundle_is_path_trusted`. AppleVPA resolves `AVD_CreateAVDAccelerator` and `AVD_DestroyAVDAccelerator` and
  calls Create with the same three arguments AppleGVA uses (out, parameters, a capability struct whose first word is the
  renderer ID).
- `rdna4-vpanub=1` (`publishVpaNub`, `src/rdna4accel.cpp`): the kext attaches, without registering, an `IGPU@2` under
  `AppleACPIPCI` with an `IntelAccelerator` child: "Gen9", 0x01080008, `AMDRadeonRDNA4MTLDriver`. The first boot used
  0x01080002 and stopped at the renderer table.
- **Result on the rig:** `iiodecode` on a 4K JPEG (ImageIO's hardware path, through CMPhoto) **reached our driver bundle**:
  AppleVPA called our `AVD_CreateAVDAccelerator` and then the `CreateDriver` function of the table it returns. It stopped at
  `Scheduler_JPEG::create_decode_node(): JPEG decode capability not found`. Gates 1 and 2 are passed. The desktop and the
  driver's VideoToolbox decoding (JPEG, AV1) worked with the entry present. ImageIO fell back to the CPU, so the picture was
  right.
- **Gate 3 starts here.** `create_decode_node` looks through the capability array our Create returns for an entry whose
  first word is 1 and whose kind (at +8) is `0x400`: a JPEG decode engine. Ours lists the VCN engine only. Past that it makes
  a decode node and calls three more functions through function tables (AppleVPA at `0x7ff81e152af4`, `0x15b4a0`,
  `0x165e3c`, then `0x166134` with 10). Not read yet: what those functions pass to the driver. If they are Intel command
  structures (Intel's media engine), our driver would have to translate them into the card's JPEG commands; if they are
  picture parameters, the decoder we have is most of it.
- **Second round, 2026-12-01 11:32** (Sunneva's OK; same kext, `rdna4-vpanub=1` for one boot, the preference again, a
  driver bundle with spike code; afterwards both removed and the verified bundle, d2ad92e, put back). Our Create now tells
  the callers apart by the renderer ID they pass in: AppleGVA passes 0, AppleVPA the entry's 0x01080008. For AppleVPA alone it
  lists a JPEG decoder (kind 1, sub-kind `0x400`) and, once `create_scaler_node` asked for it, a scaler (kind 2, sub-kind
  `0x800`, its lookup at AppleVPA `0x7ff81e15c661` with `0x800`). Bundle changes took effect without a reboot (new processes
  load the new bundle), so both rounds ran on one boot. With both listed, AppleVPA, in `iiodecode` on the 4K JPEG:
  1. `CreateDriver`, then `CreateContexts` for the JPEG decoder (our code opened the card's Vulkan for it) and
     `SetContextParameter` id `0xa` on it;
  2. three scaler contexts, each set with ids 3, 1 and 2 (values that look like sizes and formats);
  3. `GetContextParameter` id 8 on the JPEG decoder and id 5 on the scaler. We answer both with nothing filled in, and
     AppleVPA then deletes every context and the driver without an error message. ImageIO decodes on the CPU.

  So the next unknowns are what AppleVPA expects back for ids 8 and 5 (read at AppleVPA `+0x26762` and `+0x267b6`, the
  callers), then how it submits the picture (`ScheduleAVDCommands`) and in what form. Those calls decide gate 3's size.
  Still open: whether sandboxed processes (Preview, Quick Look) read the preference, and what else on the system reacts to
  an `IGPU@2`. The logging (`rdna4va: JPEG context parameter ...`) stays in the driver for the next round.
- **What AppleVPA expects for ids 8 and 5 (read 2026-12-01, host only, AppleVPA Tahoe 26.6.2).** Its wrapper
  (`0x7ff81e1661aa`) builds one context parameter exactly as our `ContextParam`: the function's kind, sub-kind and engine,
  the context, the id, and a pointer to the answer. It calls our table's entry 13 (`GetContextParameter`). The JPEG
  scheduler (`0x7ff81e159712` and `0x7ff81e159766`) zeroes 0x50 bytes for each answer first: id 8's at its `+0x450`, id 5's at
  `+0x4a0`. It goes on only if the call returns 0, which ours does.
  - **Id 8, the JPEG decoder's limits**, 0x50 bytes: a count (32 bits) at `+0x00`, then that many 32-bit values from `+0x04`
    (room for 16), then the largest width at `+0x44` and height at `+0x48`. AppleVPA's `get_function_param` (`0x15bad4`) hands
    them out unchanged: query (1, 2) gives the width and height as one 64-bit value, query (1, 3) the count and list. Query
    (1, 1) parses the JPEG's header and refuses a picture larger than that width or height ("JPEG resolution (%d x %d) not
    supported"). `VPA_HWJPEG_GetProperty` maps four of its property numbers onto queries (1, 2), (1, 3), (2, 0xa) and
    (2, 0xb), and number 10 onto (2, 0xd), so the list only goes out to the caller. What it lists is **not known**:
    AppleVPA never reads it, and CMPhoto, the caller, has no direct reference to AppleVPA (it reaches it at run time).
    Pixel formats or chroma samplings are likely candidates. Intel's `AppleIntelKBLGraphicsVADriver` (which has an
    `MFXJPGDecodeContext`) gave no constants for it in a first search.
  - **Id 5, the scaler's limits**: eight doubles. Input width and height at least `+0x00` and `+0x08` and at most `+0x10` and
    `+0x18`; output width and height at least `+0x20` and `+0x28` and at most `+0x30` and `+0x38` (the check at
    `0x7ff81e15b616`, against the request's sizes at `+0x0`, `+0x4`, `+0x28` and `+0x2c`). All zeros, as we answered, fails
    every size, so the scaler step refused and AppleVPA tore everything down.
  - So the next round can answer both: id 8 with 16384 x 16384 (the card's JPEG limits, Mesa's `ac_video.c`) and a list
    to guess at; id 5 with 64 to 16384 in and out. Then AppleVPA should get to `ScheduleAVDCommands`, where its command
    format, Intel's or something higher-level, decides gate 3's size.
- **Third round, 2026-12-01 11:45** (Sunneva's OK; one boot with `rdna4-vpanub=1` and the preference, spike bundles swapped in
  during it; afterwards both removed and the verified bundle, d2ad92e, back). Our driver answered id 8 with four pixel
  formats (`420f`, `420v`, `2vuy`, `BGRA`, a guess) and 16384 x 16384, and id 5 with 16 to 16384 in and out. **AppleVPA then went
  all the way**, on the 4K JPEG through `iiodecode`:
  1. `AllocateBitstreamBufferPool`: one 2 MiB `rawb` buffer;
  2. `ScheduleAVDCommands` with **one command carrying two functions**: the JPEG decoder (kind 1, `0x400`) and the scaler
     (kind 2, `0x800`, at command `+0x40`), each with its context and data pointer;
  3. `QueryAVDCommandStatus`, then teardown.

  What the command carries:
  - **The bitstream buffer holds the whole JPEG file**, `ffd8 ffe0 … JFIF`, byte for byte the same as `s420-4k.jpg`. That is
    the form our parser (`RDNA4JPEG.cpp`) and the card's decoder already take.
  - **The decoder's output is an IOSurface reached through its data `+0x0`**: 3840 x 2160, `420f`, the format our JPEG
    decoder writes. Found by scanning the data, and one level below it, for objects of IOSurface's class.
  - The decoder's data block also holds AppleVPA's own objects (three records of pointer, element size and count: 3 of 12
    bytes, 12 of 24 and 1 of 18, likely its parsed header). Nothing in it looked like hardware commands.
  - No IOSurface in the scaler's data. At full size ImageIO's 32-bit image probably comes from the decoder's `420f` surface
    (not confirmed); the scaler is likely for smaller outputs such as thumbnails.

  **So gate 3 is glue, not a new decoder:** take the JPEG file from the bitstream buffer, parse it (`jpeg::parse`), decode it on
  the card into the given `420f` IOSurface (what `RDNA4JpegDecoder.mm` does for VideoToolbox), report the command done; and
  later the scaler, a resize into a second surface. Still to find: the file's length (the buffer is 2 MiB), the scaler's
  surfaces and its use, and what the id 8 list really holds. Unchanged: AppleVPA's platform check (the preference, per user;
  sandboxed apps not checked) and the fake `IGPU@2`. On a successful command with nothing decoded ImageIO handed out an
  unwritten picture, so the driver now refuses JPEG commands until it decodes them: AppleVPA then gives up and ImageIO
  decodes on the CPU (233 ms for the 4K image; its pixels were not compared).
- **Decoding AppleVPA's commands, 2026-12-01 12:08** (Sunneva: "make the driver decode AppleVPA's JPEG commands"; one boot
  with `rdna4-vpanub=1` and the preference, both removed again, then the verified bundle d2ad92e back). The driver bundle
  now carries the JPEG front end too (`RDNA4JPEG.cpp`, `RDNA4JpegDecoder.mm` in `build.sh`'s driver line). A JPEG decoder
  context gets an `rdna4jpeg::Decoder`, on its own connection to the kext; AppleVPA's JPEG contexts no longer open the card's
  Vulkan. A command parses the bitstream buffer (`jpeg::parse` stops at EOI, so the 2 MiB buffer goes in whole). It takes
  the IOSurface at the decoder's data `+0`, checked to be one by its object's class (`isSurfaceObject`). It decodes only when
  that surface has the image's size and the format our decoder writes for it, else it refuses and ImageIO uses the CPU. The
  scaler is not run.
  - **Result, on the 4K 4:2:0 still through ImageIO (`iiodecode`, now able to write the pixels it gets):** decoded on the card
    ("JPEG command: 3840x2160 into surface 74 (3840x2160 '420f'): decoded"), and the picture is right. Against ImageIO's CPU
    decode of the same file, brightness differs by 0.05 on average and 13 at most. 89% of samples are identical and 97.8%
    within 8. The 2.2% further off (up to 226) are on sharp colour edges, 89% of them, in one band of the test image: the
    two paths upsample the half-resolution colour planes differently.
  - **Slower than the CPU here:** 10 decodes of the 4K image took 78 ms each through the card against 17 ms each on the CPU
    (ImageIO's own decoder, many cores). The first took 219 ms. Not yet broken down: the card's decode (about 20 ms, see
    above), the picture's copy from system memory into the IOSurface, the decoder's 1 ms waits, and AppleVPA's and ImageIO's
    own work. 720p stills never reached the driver (AppleVPA leaves them to the CPU).
  - Not tried: 4:2:2, 4:4:4 and greyscale through AppleVPA (which surface format it gives them), thumbnails (the scaler),
    sandboxed processes (Preview, Quick Look) and the preference.
- **Where the time goes, 2026-12-02 17:01** (Sunneva: "Continue"; one boot with `rdna4-vpanub=1` and the preference on kext
  `ba438d64`, a bundle from `next` 7b78962 with timing logs; afterwards both removed and the previous bundle back). The 4K 4:2:0
  still through ImageIO, 8 decodes each way: **83.8 ms a decode through the card, 16.7 ms on the CPU.** Our command's share,
  logged per picture (`rdna4va: jpeg: ... copy out`):

  | step | time |
  |---|---|
  | parse (`jpeg::parse`) | 1.5 to 2.0 ms |
  | the decoder's buffers and the stream's copy in | about 8 ms |
  | submit | 0.1 ms |
  | the card's decode, polled each 1 ms | 14 to 21 ms, mostly about 20 |
  | copy out into AppleVPA's IOSurface | 6.3 to 7.8 ms |
  | **the whole command** | **35 to 38 ms** |

  The other ~48 ms of each decode are AppleVPA, CMPhoto and ImageIO around it. CPU time for 20 decodes, by `/usr/bin/time`:
  through the card 0.42 s user and 0.72 s system (1.56 s wall); on the CPU 0.23 s user and 0.08 s system (0.33 s wall).
- **Conclusion: on this machine ImageIO's hardware path loses to the CPU in both time and CPU load**, and cannot win on time
  even without any overhead: the card's decode of this picture alone (about 20 ms) is longer than ImageIO's whole CPU decode
  (17 ms, many cores). What could still be cut is ours and AppleVPA's overhead: the 8 ms before submit (likely the decoder's
  buffers made again for each picture), the copy out (the card could write into the IOSurface's own memory), and the 1 ms
  polling. That would lower CPU load, but most of the 48 ms outside our code would stay. My recommendation: stop step 2 here.
  The VideoToolbox motion-JPEG path (step 1) is where the card helps, for many frames and long movies. Keep
  `rdna4-vpanub=1` and AppleVPA's JPEG commands as they are, off by default and documented, in case a slower CPU or a future
  AppleVPA changes the numbers.

Tools: `userspace/video/iiodecode.m` (an image through ImageIO, the driver's decoders registered first if asked);
AppleVPA's strings and disassembly from the Tahoe dyld cache (`Build/dsc-tahoe-26.6.2`, `ipsw dyld extract ... AppleVPA`;
x86_64 caches are read with `otool -tV`, ipsw disassembles arm64 only, and the preference names came from the cfstrings with
`ipsw dyld dump`).
