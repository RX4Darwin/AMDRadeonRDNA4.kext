# Changelog

What each version adds, and what of it has run on the card (RX 9070 XT, macOS Big Sur 11.6.6 unless a line says
otherwise). The newest version is on top. How versions and branches work is in `CONTRIBUTING.md`.

## After 0.5.8 (on `next`, no number yet)

## 0.5.8 (2026-12-17)

**In short** (on the RX 9070 XT, macOS Tahoe 26.6.2, Samsung 4K144 over DSC and Lenovo 1080p144, unless a line says otherwise).
Window and screen-area recordings are no longer green (#123), Weather's wind map draws (#108), MoltenVK games that bind dynamic
vertex strides draw (#111, DYSMANTLE), and more of Metal's calls are answered (#122). Hardware video follows a size change and
adds AV1 film grain, and HEVC long-term references decode correctly. The display clock comes down again after a fast mode,
two more 2560x1440 monitors get their fast modes (#107), and an opt-in HDCP test path is in (no encryption yet).
The release build passed the suite (Metal probes, vkQuake, vkQuake2, MetalQuake, Quake 2 (Metal), OpenMW, OpenMW RTX, Daggerfall
Unity, Safari) with no hangs or crashes.

- **The display clock comes down again.** A mode faster than 650 MHz raises DISPCLK and DPPCLK (1400 MHz for
  3840x2160@144 over DSC); a switch to a slower mode now lowers them to what the lit displays need, instead of
  leaving them up until reboot.
- **Faster modes for two more 2560x1440 DisplayPort monitors (#107).** Request timings up to 180 Hz for a VLK monitor
  and 144/165 Hz for an ASUS VG32VQ1B in the boot display's table.
- **Videos that change size keep playing.** H.264, VP9 and AV1 streams whose size changes at a key frame (an IDR
  picture with a new SPS) are decoded on at the new size: the decoder makes its session again and VideoToolbox's
  surfaces follow. Before, every frame after the change was dropped, and VP9's inter frames came out garbled at the old
  size.
- **AV1 film grain.** AV1 videos that carry film grain get it again: VCN adds the grain to each shown picture,
  byte-identical to dav1d's at 8 and 10 bits. Before, the grain was left out.
- **HEVC long-term references.** HEVC streams that keep pictures as long-term references (from the slice header or
  the SPS's list) decode correctly; before, pictures predicted from them came out wrong. Checked with the HEVC
  conformance streams LTRPSPS_A, RPS_E and RPS_F: every frame as the reference decoder's. Long-term pictures named
  with POC MSB cycles follow AMD's driver but no test stream has them.

- **Dynamic vertex strides (#111).** Vertex buffers whose layout stride is `MTLBufferLayoutStrideDynamic` (macOS 14) take
  the stride given when they are bound (`setVertexBuffer:offset:attributeStride:atIndex:` and the three other calls of
  that family); each draw keeps the stride bound when it was recorded. MoltenVK binds Vulkan's dynamic vertex strides
  this way, and DYSMANTLE drew nothing without it. The patch is LuisFellp's; the rest of the family is added beside it.
- **More of Metal's calls (#122).** Indirect compute dispatches (the group counts read when the dispatch runs, after
  what wrote them), `newTextureViewWithDescriptor:`, the compute encoder's `attributeStride` calls (bound as without a
  stride: kernels here take no `[[stage_in]]`), and calls that need nothing here (fences on compute and blit encoders,
  the render encoder's barriers, `useResource:usage:`, `useHeap:`, debug groups) answered instead of logged as missing.
  Visibility results answer "visible" (boolean 1, counting the viewport's pixels) instead of leaving the buffer
  unwritten: occlusion culling draws everything rather than nothing.

- **Weather's wind map draws (#108).** It was a black square: two of its wind shaders test whether a texture is bound
  (`is_null_texture`), and MPS's Lanczos scale samples with a texel offset computed at run time. The translator took neither, so
  their draws and dispatches were left out. An unbound texture slot's T# now has a pitch no real texture has (65536 pixels),
  which `is_null_texture` tests, and a run-time offset moves the coordinates instead (by whole texels for a sampler of pixel
  coordinates, by texels over the texture's size otherwise). New `test/texture-null-offset-probe.m`.
- **Recordings of a window or part of the screen are no longer green (#123).** WindowServer crops the frame into a
  two-plane video surface; when that surface's rows were of a pitch the card cannot draw in place, what it drew stayed
  in a copy in VRAM and never reached the surface, and the encoder read untouched memory (green, or luma only). Planes
  WindowServer draws into now get a copy in host memory, written back after the draw. Full-screen recordings were
  not affected.
- **HDCP test path (opt-in, does not encrypt yet).** With `rdna4-hdcp=1` the kext loads the PSP's ASD, HDCP and DTM
  trusted applications from AMD's `psp_14_0_*_ta.bin`, reads each sink's HDCP capability, and runs the HDCP 1.4 and 2.2
  handshakes on a DisplayPort link through `sysctl debug.rdna4_hdcp`. The handshakes complete on the link, but the HDCP
  application never reports encryption; what was ruled out is in `docs/hdcp-plan.md`. Without the boot-arg nothing changes.

## 0.5.7 (2026-12-16)

**In short** (on the RX 9070 XT, macOS Tahoe 26.6.2, Samsung 4K144 over DSC and Lenovo 1080p144, unless a line says otherwise).
Idle hardware video gives its Vulkan connection back (AizawaHikaru233, #121), a 2560x1440 DisplayPort monitor gets its modes up
to 180 Hz (#107), and the README now says protected content does not play (#109). The release build passed the suite (Metal
probes, vkQuake, vkQuake2, MetalQuake, Quake 2 (Metal), OpenMW, OpenMW RTX, Daggerfall Unity, Safari) with no hangs or crashes.

- **2560x1440 DisplayPort modes up to 180 Hz** (#107, timings from LuisFellp). The boot display's mode table asks for six more
  timings (75, 100, 120, 144, 165 and 180 Hz at 2560x1440), generated by Linux's display code, so such a monitor is no longer
  held at 60 Hz. Run on the reporter's monitor with their build; here only checked that the Samsung's modes still switch.
- **Idle hardware video frees its Vulkan connection** (#121, AizawaHikaru233). The video decoder and encoder share the
  process's Vulkan device through a counted lease; when the last session closes, the device and instance are destroyed and
  the kext's N48N connection with them, so an idle VideoToolbox service no longer holds one of the three (decoding after idle
  failed with `0xe00002c5` / "no device"). QuickTime keeps its first document's decoder until it quits, so it still holds
  one while open. Card-tested: 4K HEVC decode, device closed after the session, full suite.
- **Build: `rtlib.h` regenerated only when `rtlib.c` changed.** The ray-query bitcode differs between clang builds, so a
  normal translator build no longer rewrites the committed header (#120 replaced).

## 0.5.6 (2026-12-16)

**In short** (on the RX 9070 XT, macOS Tahoe 26.6.2, Samsung 4K144 over DSC and Lenovo 1080p144, unless a line says otherwise).
Much faster Metal games and desktop drawing from AizawaHikaru233 (#118: vkQuake2 65 -> about 132 fps), Sequoia frame pacing for
GL apps, the video wallpaper and hardware video (jclsn, #45), screen recording and remote desktop without old frames (#105), the
SMU's compute profile and GFXOFF held while a client works (#110), less lock contention in the runtime (#117), Steam's SDL3 shaders
(jclsn, #119), Metal array reads and 3D sizes (#115), and a second HDMI display with a nonstandard 1080p60 lights (#113). The
release build passed the suite (Metal probes, vkQuake, vkQuake2, MetalQuake, Quake 2 (Metal), OpenMW, OpenMW RTX, Daggerfall
Unity, Safari) with no hangs or crashes.

- **Metal array reads and 3D dimensions** (AizawaHikaru233). Handle the AIR array read forms with and without a sampler.
  On RX 9070 XT with Tahoe 26.6.2, array-volume-probe loaded the `next` userspace driver by path. Its original translator
  rejected the 3D width query. With the new translator the same driver returned 17 × 11 × 5 and slice values 42, 43 and 44
  at level 0 (sampler form, zero offset). The five-argument form, signed offset and level 1 array reads and 3D queries
  were checked by translation only.
- **OpenGL front-buffer probe on HiDPI** (AizawaHikaru233). Scale the viewport and scissor rectangles to the GL surface's pixel dimensions.
  On RX 9070 XT with Tahoe 26.6.2 and a 2× display all 8 cases (7 distinct widths) passed the composited pixel check with the installed driver.
- **SMU compute profile and GFXOFF hold** (#110). Accepted compute submissions request DEFAULT|COMPUTE (0x21) for two
  seconds. Graphics submissions only keep GFXOFF from cycling, for 250 ms (`debug.rdna4_gfxoff_gfx_ms`), without
  extending COMPUTE. WindowServer is excluded. Metal dispatches on the graphics ring need the matching Metal bundle for
  the compute hint. Native Vulkan, VCN and JPEG submissions are outside this policy. On an RX 9070 XT with Tahoe 26.6.2,
  with Safari left open, GFXOFF turned on about 1040 times in 11 idle minutes and the profile did not change; the
  card drew 46 W, the same as with the hold off. The full suite passed.
- **Screen capture of video surfaces** (#105, AizawaHikaru233). When WindowServer writes an IOSurface it does not hold,
  the driver waits for the GPU before reporting the frame done; two-plane video surfaces get their seed bumped and are
  refreshed outside WindowServer. Screen recording and remote desktop no longer show old frames. On an RX 9070 XT with
  Tahoe 26.6.2 the author's ScreenCaptureKit probe went from 68-72 stale frames of 90 to none (one or two torn frames
  remain, as without it); the full suite passed.
- **Runtime locking and page-table updates** (#117, AizawaHikaru233). Sparse page-table updates are batched, VRAM keeps
  first-fit allocation, `rtLock` is released while waiting on fences, the paravirtual host indexes its present sources
  and bounds its translated shader cache, and imported host buffer map and unmap messages stop after 8 per client. On an
  RX 9070 XT with Tahoe 26.6.2 the full suite passed with the same frame rates as before.
- **Steam's SDL3 shaders** (#119, jclsn). The translator accepts older AIR's seven-operand 2D gradient sample, and a
  fragment input the vertex function never writes reads zeros (as in RADV and radeonsi) instead of failing the
  pipeline, in the Metal driver and the paravirtual host. The author saw Steam draw its window on Sequoia 15.8.2. On an
  RX 9070 XT with Tahoe 26.6.2 the full suite passed; Steam itself was not run there.
- **Metal compute translation** (AizawaHikaru233). Use constant memory for AIR constants, narrow eligible LDS
  barriers and select wave64 for low-register kernels without SIMD-group or ray-query requirements. The installed
  translator passed 17 MPSGraph convolutions, 42 other operations and 15 scratch cases on RX 9070 XT, Tahoe 26.6.2.
- **Metal texture storage and compute batches** (AizawaHikaru233). Keep eligible arrays, cubes and volumes in VRAM
  and coalesce buffer synchronizations. On RX 9070 XT, Tahoe 26.6.2, the installed driver passed 253 blit checks,
  59 MPSGraph cases and read back 8 GiB across 32 private targets without a wrong texel.
- **Metal ray queries** (AizawaHikaru233). Build triangle edges once, load nodes and edges in vectors and keep
  structures smaller than 64 KiB in shared memory. On the RX 9070 XT with Tahoe 26.6.2 the installed driver agreed
  with the CPU for 1,024 direct and 1,024 instanced rays, including a 1,024-triangle instance.
- **Metal desktop render pipeline** (AizawaHikaru233). Enable draw overlap for native Metal apps, strip redundant batch preambles, reuse batch GE ring setup, raise `kBatchSlots` to 128, and copy 2D self-read dirty rects via shader draw. On RX 9070 XT, Tahoe 26.6.2, passed 10/10 byte-exact `verify`/`verify_extra`/`verify_reg` comparisons against all-off, 3/3 `shadow`, and `check` IOSurface roundtrips (2.2x median frame-time speedup on `bench` and `compositor`).

- **Sequoia frame pacing for GL apps, the video wallpaper and hardware video** (#45, jclsn). Decoded video goes
  straight into the output surfaces and stays on the card, rows are copied by a kernel, and client page tables are
  walked once per 2 MiB: three 4K wallpaper players start at 59 fps instead of 34-38. Display links keep running
  between frames, the heads' VBL times stay current, and a GL window's swap waits until WindowServer has consumed its
  image (Mixxx no longer drops to 30 Hz). Adds `debug.rdna4_headvbl`, `debug.rdna4_gfxmin` and the `RDNA4_SURFSEQ` and
  `RDNA4_SLOWRUN` switches. The author tested it on an RX 9070 with Sequoia 15.8.2. On an RX 9070 XT with Tahoe 26.6.2,
  merged with #118, the full suite passed with no GPU hangs.

- **Second HDMI display with nonstandard 1080p60 porches** (#113). A sink whose own 1080p60 has CEA VIC 16's clock and
  total size but other porches (vfp 2 / vbp 38 instead of 4 / 36), and that does not list VIC 16, got no mode on the
  second pipe and stayed dark, with no hot-plug watch. Its timing is now replaced by VIC 16's, which the pipe lights.
  Host-tested only: no HDMI display was available for a card run.

## 0.5.5 (2026-12-12)

**In short** (on the RX 9070 XT, macOS Tahoe 26.6.2, Samsung 4K144 over DSC and Lenovo 1080p144, unless a line says otherwise).
Faster Metal and OpenCL compute from AizawaHikaru233 (#102, #103: Geekbench 7 Metal 23,285 -> 124,195 on the author's card),
the memory clock held on modes whose blank is too short to hide a switch (the thin flickering lines of #104), a Vulkan game no
longer starves the desktop of GPU time, `efi.sh` checks the EFI's free space first, and a failing texture copy no longer stops a
command buffer (rndllb, #96). This release was not run on the card as one build (the rig was unavailable); its parts were: #103
merged with #105 and #110 passed the suite (Metal probes, vkQuake, vkQuake2, MetalQuake, Quake 2 (Metal), OpenMW, OpenMW RTX,
Daggerfall Unity, Safari) with no hangs or crashes, and each other change ran on the card as its entry says.

- **Memory clock held for modes with a short vertical blank** (#104): a blank under 600 us (was 450) cannot hide a memory clock
  switch, and such a mode now holds the memory clock at its top level instead of leaving it free with switches refused. 2560x1440 at
  59.951 Hz (a 462 us blank) flickered thin lines across the screen during video with the memory clock free, and ran clean held.
  Costs idle power on those modes (most high-refresh modes); `rdna4-uclk=<MHz>` still overrides.
- **Metal compute speed and fixes** (AizawaHikaru233, #103): Managed, Private and heap buffers and textures of every process but
  WindowServer live in VRAM (`RDNA4_VRAM_MANAGED=0` turns that off), synced on the card with CP DMA, and read back to the CPU only
  after the GPU wrote them; a VRAM pool and a ring code cache, chained and packed compute dispatches, command buffers finished
  asynchronously outside WindowServer; in the translator `acos`/`asin`/`pow` edge cases, read-only/no-alias and fast-math attributes,
  and `-O3` for the driver. Geekbench 7 Metal 23,285 -> 124,195 on the author's card (Path Tracer now passes validation). On an
  RX 9070 XT: vkQuake2 draws right at 64-65.6 fps (60.2 with VRAM off), vkQuake 83-86 fps, the rest of the suite unchanged.
- **OpenCL compute fixes and speed-ups** (AizawaHikaru233, #102): `__local` and threadgroup memory laid out from a table, scratch for
  private arrays, ring chaining, an import cache and `-O3` code for compute kernels in the translator; OpenCL processes keep their
  Managed buffers in VRAM (#103 then extended this to every process but WindowServer). On an RX 9070 XT: OpenCL work-groups up
  to 256 compute right; vkQuake2 draws right by default; the rest of the suite unchanged.
- **`efi.sh install` and `remove` check the EFI's free space first**: on a full EFI they stop before writing anything and say what
  usually takes the room (OpenCore's `opencore-*.txt` logs, the old kexts kept in `rdna4-backups`). A full EFI had stopped an install
  halfway (issue 77, lico88888). A kext copy that fails anyway is cleaned up, and the config is left as it was. Tested on 4 MB and
  24 MB FAT volumes and in `test/test-efi.sh`.
- **The desktop waits less behind a Vulkan game's GPU work**: a RADV client keeps at most one submission on the graphics ring
  at a time (`rdna4-n48ndepth=1`, built in; `sysctl debug.rdna4_n48ndepth` changes it live, 0 = no limit). The rest wait in
  the kext, which feeds them in as the ring drains, so the app's submit still returns at once. The command processor runs the
  ring while it has work, and 83 % of WindowServer's wait behind OpenMW RTX was behind the game's work queued there, not
  behind the job already running. OpenMW RTX with its window visible: 720 frames in 8.6 s instead of 9.2 s, frame p95 35 ->
  19 ms, 1% low 27 -> 32-41 fps; WindowServer's time a submission 14 -> 5.5-9 ms. A Vulkan client's fence waits now look
  every 100 us instead of every 1 ms. What is left of the wait is behind the job already running: preemption.
- **Vulkan windows stall less while on screen** (Mesa patch 0017): a RADV window's frame now takes its Metal drawable in the
  present thread, after the frame's GPU work, instead of at acquire, so the layer no longer runs out of drawables. OpenMW RTX
  with its window visible: 720 frames in 8.4 s instead of 9.05 s, the present time's p95 24 -> 16 ms; covered, unchanged
  (7.9 s). Its 1% low stays about 27 fps while visible: WindowServer's compositing then waits behind the game's GPU work
  (23 ms from commit to done on average, up to 98 ms), which needs gfx preemption. The suite's OpenMW RTX numbers were never
  a regression: the steady runs (about 92 fps, 1% low near 60) were the ones where Safari's window happened to cover the
  game.
- **A whole-image texture copy that fails when it runs is left out**, and the command buffer goes on. The slice-and-level form (and
  `copyFromTexture:toTexture:` where it goes through it) already left out an image it could not copy; a copy that failed later still
  stopped the command buffer, which the iOS Simulator takes as fatal. No real copy is known to fail this way. (rndllb). On an RX 9070 XT,
  macOS Tahoe 26.7.3, with the failure put in by `test/blit-failed-copy-probe.mm`: 3 of 7 cases fail without the change, 0 with it;
  `test/blit-view-probe.mm` passes 230 of 230.

## 0.5.4 (2026-12-10)

**In short** (on the RX 9070 XT, macOS Tahoe 26.6.2, Samsung 4K144 over DSC and Lenovo 1080p144). One fix: GFXOFF works again
while MES runs, so an idle desktop draws less power. Ran on the card installed: the suite (Metal probes, vkQuake, vkQuake2,
MetalQuake, Quake 2 (Metal), OpenMW, OpenMW RTX, Daggerfall Unity, Safari) with no hangs or crashes, a system sleep and wake,
and two idle soaks of about 4 hours each, one with GFXOFF and one without, with no freeze.

- **GFXOFF with MES running**: GFX powers down when idle on the default desktop again (MES had held it off since 0.5.0): about 3 W
  less with the displays asleep. The compute queues' write pointers go where the power-up restore reads them, CP_STAT's top bit (set
  while MES runs) no longer counts as busy, and reading the SMU's metrics no longer wakes GFX. `debug.rdna4_mesgfxoff=0` turns it off.
  The rig froze once while idle with this change in (no panic, cause unknown); the two idle soaks after it did not reproduce
  the freeze, with or without GFXOFF.

## 0.5.3 (2026-12-09)

**In short** (on the RX 9070 XT, macOS Tahoe 26.6.2, Samsung 4K144 over DSC and Lenovo 1080p144, unless a line says otherwise; the
entries below and the commits have the details). Every change ran on the card installed, in batches against the build before it:
Metal probes, vkQuake, vkQuake2, MetalQuake, Quake 2 (Metal), OpenMW, OpenMW RTX, Daggerfall Unity and Safari, with no hangs or
crashes.
- **Video memory** (mostly rndllb): a 16 GB card hands out about 15 GiB, not 8; 256 GPU client slots instead of 64; page table lookups stay
  fast in large clients; a buffer refused or not mapped is logged with the program and the size. Clients kept across a system sleep
  come back when gigabytes were saved (a sleep still keeps none above about 4 GiB).
- **Shaders that hung the card or failed their pipeline** (rndllb): a load through a null pointer in a vertex or fragment shader no
  longer hangs the card, a shader too long for its slot leaves its draws out, and neither change costs vkQuake its models.
- **Metal and OpenGL fixes** (rndllb): programs without vertex attributes, signed normalized formats, `RG11B10Float` clears, buffer
  textures from newer compilers, a draw into several attachments as one draw, cheaper explicit-level sampling (shader packs), OpenGL
  views of some widths without a CPU copy, a surface handed to Core Animation drawn before it is shown, sandboxed apps following
  `rdna4-appheld=0`, and the iOS Simulator's home screen.
- **Vulkan and FSR 4**: sparse resources in RADV; AMD's FSR 4 runs on the card through RADV, in Vulkan and in D3D12 under Wine; RDNA4
  Gadget installs FSR 4 into a Wine prefix (AMD's DLL is downloaded from AMD, never shipped).
- **Display** (b4rightnow): IOSurface is found even when Lilu misses its load (a black desktop with only the cursor before), and a
  boot display the GOP lit in an unlisted mode can switch back to it; notes for passing the card through to a Proxmox VM.

- **IOSurface found without Lilu's notice**: on boots where Lilu missed IOSurface's load, every pipe transaction lacked a
  surface and the displays stayed black but for the cursor (seen on an R9700 under Sequoia 15.8.1, and on our rig on
  2026-12-06). Its functions are now solved from the kernel's kext list when first needed. `debug.rdna4_accelpipes` counts
  transactions per pipe: performed, with a surface, shown. (b4rightnow, from #46.)
- **The boot display can switch back to its boot mode** when the GOP lit it in a mode Linux's request-timing table lacks
  (3440x1440@60 on an LG ULTRAGEAR): the plane's request timing as the GOP set it is kept and written back. 3440x1440@60 ->
  1600x900 -> 3440x1440 measured 60.002 Hz on the R9700; it was refused for good before. (b4rightnow, from #46.)
- **Passing the card through to a Proxmox VM**: `docs/passthrough-proxmox.md` and `tools/vm/proxmox/rdna4-passthrough.sh`
  (the VM's settings, a small VRAM BAR, a cold card, and the host freeze on the second VM start that a cycle through the
  host's amdgpu prevents). (b4rightnow, from #46.)

  On an RX 9070 XT, macOS Tahoe 26.6.2, the three together: boot normal (Lilu reported IOSurface, so the fallback did not
  run; it cannot be made to here), every transaction on both displays with a surface and shown; the Samsung's switches
  between 4K144 DSC, 4K60 and 1080p went through the DSC path, so the boot-mode code did not run; the suite as before.

- **A buffer refused for lack of video memory is logged.** The caller only got `kIOReturnNoMemory`, with no line in the kext
  log to say why. The log now names the process, the size asked for and how much of the heap is free, rate limited like the
  other refusals. (rndllb). Builds and passes `make test`; a kext from this branch has not been booted, and the line has not
  been seen printing.
- **RDNA4 Gadget installs FSR 4 into a Wine prefix.** A new section in the Tweaks tab (above Anti-Lag; the tab now scrolls) puts Proton's
  `amdxc64.dll` (shipped in the app when `tools/build/amdxc64.sh` has built it) and AMD's `amdxcffx64.dll` 4.0.0 (downloaded from
  AMD, checked by size and SHA-256, never shipped) into the chosen prefix's `system32`, and sets `FSR4_UPGRADE=1` in its
  `HKCU\Environment`, which Wine hands to every program. Remove takes them out again. It refuses while `wineserver` runs, which
  would write the registry back. `RDNA4Gadget --fsr4 install|remove <prefix>` does the same from a terminal. On an RX 9070 XT,
  macOS Tahoe 26.6.2, Wine 11.23: install from the command line, then `fsr4probe12` with nothing set in its launcher is offered
  FSR 4.0.0 (0.94 ms a frame); after remove it gets 3.1.4 and the registry key is as before. The tab's scrolling and the new
  section were looked at on the card; the buttons themselves were not clicked.

- **AMD's FSR 4 upscaler runs on the card through RADV.** FSR 4 asks for a 500 MiB descriptor pool, which RADV puts in video
  memory the CPU can write. That part of VRAM is 96 MiB, and the kext refused a buffer that did not fit, where amdgpu tries again
  in system memory. The kext now does the same, and its per-client system memory caps rose from 512 MiB (64 MiB a buffer) to
  2 GiB (1 GiB a buffer). `userspace/vulkan/fsr4probe.cpp` (Vulkan) and `fsr4probe12.cpp` (D3D12 through vkd3d-proton) are
  Windows test programs for Wine with AMD's FidelityFX SDK 2.4.0 DLLs, which are not in this repository. On an RX 9070 XT, macOS Tahoe
  26.6.2, Wine 11.23: the SDK's Vulkan DLL offers FSR 4.1.2 and it upscales 960x540 to 1920x1080 in 0.97 ms a frame (FSR 3.1.6:
  0.41 ms). Through D3D12 as games use it (FSR 3.1's SDK 1.1.4 DLL, Proton's `amdxc64` shim, built by `tools/build/amdxc64.sh` from the new `lib/wine` submodule (ValveSoftware/wine, sparse, LGPL), and AMD's
  `amdxcffx64.dll` 4.0.0, which each user fetches from AMD) FSR 4.0.0 is offered and upscales in 0.94 ms a frame;
  `FSR4PROBE_DLL` picks the DLL. The probes' test is a moving 3D scene with exact depth and motion vectors, compared with a
  supersampled render: FSR 4 scores 26.9 dB (4.1.2) and 27.4 dB (4.0.0) against FSR 3.1's 25.7 dB and a bilinear stretch's
  22.6 dB, keeps thin wires whole that FSR 3.1 breaks up, and takes 0.55 to 0.62 ms at 1080p, 2.25 ms at 4K performance
  (FSR 3.1: 0.32 and 1.02 ms); details in docs/fsr2-fsr4-evaluation.md. The suite after the change: no hangs, no crashes,
  the game numbers as before.

- **Clients kept across a sleep come back at the wake when gigabytes were saved.** The sleep released the copy engine's 16 MiB
  physically contiguous bounce buffer, and with a few GiB of saved clients in host memory the wake could not get one again: the
  kept clients were then thrown away (`could not go back (no copy engine)`) and WindowServer crashed or vanished. The buffer is now
  kept through the sleep. Saving still stops at about 4 GiB, the most pageable kernel memory macOS gives on x86_64. On an RX 9070 XT,
  macOS Tahoe 26.6.2: 3561 MiB in 23 clients saved in 1068 ms and back in 422 ms, 2 GiB of render targets read back right, new
  clients and mtlprobe after the wake (two wakes like that, one more with nothing extra held); the first hung a gfx job about 45 s later, when a sleep request came during a
  2 GiB allocation, and that did not happen again.

- **Page table lookups stay fast in a client with more than about 4000 table pages.** `PtPages::dirHash` took 12 bits of its product
  whatever the directory's size, so with `kMaxPages` 8192 every search started in the first quarter of the 16384 slots: on the host,
  the four lookups of a 2 MiB mapping went from 14 ns to 700 ns at 6000 pages and 1.5 us at 8000. It takes as many bits as the table
  has now (14 ns throughout). The dirty-page scan also steps over eight clean pages at once (5 us to 0.8 us at 8000 pages), likely
  small next to the SDMA job each dirty page then costs. (rndllb). Timed on the host only. The change runs in a local 0.5.1 kext on
  an RX 9070 XT, macOS Tahoe 26.7.3, where no difference was measured; this branch's kext has not been booted.
- **A buffer that cannot be mapped into its program's GPU addresses is logged** (`buffer not mapped: ...`, with the program, the size,
  the address and the page table counts), for video memory buffers and mapped host memory. The caller only got `kIOReturnNoMemory`.
  Rate limited as the other refusals. (rndllb). A 0.5.1 version of this runs in a local kext on an RX 9070 XT; the line has not been
  seen printed there, and this branch's kext has not been booted.
- **A 16 GB card hands out about 15 GiB of video memory, not 8.** The kext's device heap stopped at half of VRAM and at most 8 GiB, which
  left half of an RX 9070 XT unused. It now runs from the pool's end up to 256 MiB below the DMUB mailbox, in whole 256 MiB; without the
  DMUB's address, or if that gives less, the old limit stays. A sleep still keeps no client when more video memory is in use than the kext can
  save: about 4 GiB, the most pageable kernel memory macOS gives on x86_64. (rndllb). On an RX 9070 XT, macOS Tahoe 26.7.3, with this
  change in a local 0.5.1 build (this branch's kext has not been booted): the heap is 15104 MiB (7896 by the old rule),
  `test/vram-heap-probe` held 40 render targets of 256 MiB (12247 MiB in use) and read every texel back right, with no new kext errors.
  The heap past about 12 GiB, a sleep, other cards and Vulkan have not been tried.
  Also booted on an RX 9070 XT, macOS Tahoe 26.6.2, as this branch's kext: heap 15104 MiB, the test suite as without it.
- **A load through a null pointer in a vertex or fragment shader no longer hangs the card.** A load through an address below 4 GiB (a
  null pointer or a small offset from one; Apple's GPUs read zeros there) did not come back on this card: the wave waited for ever and
  the gfx ring could not be reset before a power cycle. A vertex shader of Firefox's WebRender did that on Home Assistant's settings page:
  the registers in the hang dump show a float4x4 read through a null pointer. The translator now gives such a load zeros. Every vertex stage is guarded, fragment stages
  up to 20000 IR instructions; kernels, stores and atomics are not. `RDNA4_AIR2AMDGPU_NOGUARD=1` turns the guard off,
  `RDNA4_AIR2AMDGPU_FRAGCAP` moves the fragment limit, `RDNA4_AIR2AMDGPU_GUARDLOG=1` says what was done.
- **A shader too long for its slot leaves its pipeline's draws out instead of failing the pipeline**, which Core Animation answers by
  aborting WindowServer: with the guard on every stage its Xgc fragment shader grew from 489944 to 546520 bytes, past the slot's 523264,
  and WindowServer died at every start. A guarded shader that comes out near its slot's size is also compiled again without the guard.
- **A guarded shader whose local array would go to scratch is compiled again without the guard** instead of failing the pipeline: the
  guard's instructions can take a loop past what LLVM unrolls, which leaves the array's indices to run time (vkQuake's MD5 vertex shader
  quit the game this way). Run on the card: `test/null-load-probe.m` without `draw` has such a shader, refused before this for 336 bytes
  of scratch, now drawing the colour the CPU computes. Offline, of 329 shaders (195 captured from Firefox) 268 come out byte for byte as
  before and 59 are refused as before; only the other 2, which failed this way, now translate. The two null-load shaders come out byte for
  byte as in the build their draws ran on. Not run: vkQuake.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3), driver loaded by path: `test/null-load-probe.m draw` passes (the vertex and fragment
  null loads finish and read zeros, valid pointers draw as before), and a vertex shader over its slot gives a pipeline whose draw is left
  out (`next`: `not a vertex shader that fits its slot`). Offline: the 167 render functions of QuartzCore's, SkyLight's and CoreDisplay's
  libraries that translate, and 29 shaders Core Animation built in an offscreen render, all fit their slots; Xgc is 489856 bytes, as on
  `next`. Not run: the null loads without the guard, Home Assistant or WindowServer on this branch.

- **Sparse resources in Vulkan.** The kext's mapping call takes PRT ranges (pages that read zero and drop writes instead of
  faulting), REPLACE and CLEAR, as amdgpu's does (ABI 1.12), and RADV turns on sparse binding and residency when the kext reports
  it (Mesa patch 0015). An empty submission with semaphores to wait for, which sparse binding sends, no longer loses the device:
  RADV waits for them on the CPU (patch 0016). Through Wine and vkd3d-proton, D3D12 now reports tiled resources tier 4 and
  feature level 12_1 (was 11_1, the level FSR 4's path stopped at). On the RX 9070 XT, Tahoe 26.6.2: `d3d12probe` copies
  through a reserved buffer with two of four tiles backed, and the backed tiles hold the data, the others read zero; coopprobe
  unchanged; the new RADV on the old kext keeps sparse off. The installed driver bundle still carries the old RADV.

- **OpenGL programs that read no vertex attribute get their uniforms and textures.** A program that takes its corners from `gl_VertexID`
  has an empty vertex descriptor, which Metal serializes to nothing. The driver then gave Apple's GL renderer no reflection for the
  program, and GL bound it no uniform and no texture: they read 0 (Minecraft's clouds, and full-screen passes written this way). Such a
  program is now reflected with one attribute that the shader does not read. (rndllb). On an RX 9070 XT, macOS Tahoe 26.7.3, the driver
  built from this change and loaded by path: `test/gl-no-attribute-probe.c` fails 4 of 5 cases without it (the fifth, a control with an
  attribute, passes) and passes 5 of 5 with it. Minecraft was not run with this change alone.
- **Signed normalized textures and render targets** (R8, RG8, RGBA8, R16, RG16, RGBA16 snorm). The driver had no row for them: an OpenGL
  framebuffer with one was incomplete (`GL_FRAMEBUFFER_UNSUPPORTED`) and the texture sampled as zero. Shader packs keep normals in such a
  buffer (Minecraft with Iris, RGBA8 snorm the size of the screen). They are now textures, colour attachments and clear targets.
  (rndllb). On an RX 9070 XT, macOS Tahoe 26.7.3, the driver built from this change and loaded by path: `test/gl-snorm-probe.c` fails
  6 of 6 formats without it and passes 6 of 6 with it (clear, draw, read back and sample). `make test` covers the clear patterns.
- **Clearing an `RG11B10Float` target gives the colour, not black.** The driver had no clear value for the format, so a clear it filled in
  itself came out zero (OpenGL's `R11F_G11F_B10F`, a shader pack's colour buffers: Minecraft with Iris cleared its fog colour to black).
  (rndllb). On an RX 9070 XT, macOS Tahoe 26.7.3, the driver built from this change and loaded by path:
  `test/gl-rg11b10-clear-probe.c` fails 7 of 16 clears without it (the 64x64 ones; the 3440x1440 ones the card draws were right) and
  passes 16 of 16 with it. `make test` covers the value.
- **Buffer textures read the right texel in kernels built by newer compilers.** `texture_buffer<...>.read(i)` in a shader compiled from
  source on macOS Tahoe 26.7 (AIR 2.8) passes a sampler before the coordinate. The translator took the sampler as the coordinate, so
  reads past the first texel came back wrong, mostly zero: float, half, uint and int buffer textures alike. (rndllb). On an RX 9070 XT, macOS Tahoe 26.7.3:
  `test/texture-buffer-probe.m` fails 9 of 9 cases with `next`'s translator and passes 9 of 9 with this one.
- **256 GPU client slots instead of 64** (`kClientSlots`, `rdna4-vmshared=2`). A process holds one from opening a Metal device until it
  exits, and after a day of desktop use all 64 were taken: every program started after that got no Metal device. 256 is what the 12 KiB
  per-client pool areas fit below the gfx region, and a `static_assert` now holds the two together; the runtime's client records grow by
  192 KiB. Run on the card (RX 9070 XT, macOS Tahoe 26.7.3) as the same change in a 0.5.1 build: `test/client-slots-probe.m 100` got the
  card 100 times of 100, 145 clients open at once, and a Metal test passed from above them. This branch's kext builds and imports the
  same symbols as that one; it has not been booted.
- **OpenGL views of some widths no longer copy every frame through the CPU.** A flushed frame goes into AppKit's front buffer, an
  IOSurface from an `NSIOSurfacePool` that names no row size, so IOSurface rounds the row to 64 bytes. The card walks rows of a
  multiple of 128 only: at widths like 2241 or 3440 pixels the driver drew a copy and wrote the whole frame back with the CPU at
  every flush. In a GL process the driver now asks the pool for rows of a multiple of 256 bytes. This hooks a private AppKit
  selector; without it nothing changes. On an RX 9070 XT, macOS Tahoe 26.7.3: `test/gl-front-buffer-probe.m` fails 6 of its 8
  widths on `next` and none with this, and the driver's counter of bytes copied to such shadows goes from gigabytes to zero. Not run
  in a game from this change.

- **Sandboxed apps follow `rdna4-appheld=0` and `rdna4-nativeheld=0`.** The Metal driver read `kern.bootargs` with `sysctlbyname` and took
  a failed read as "on". An Electron app's GPU process (the Claude app, Cursor) is not allowed that sysctl, so it kept its drawables in
  VRAM although the boot-args said not to; with `rdna4-nativeheld=0` WindowServer then read only the surface's memory, which the app writes
  back after 100 ms without a command buffer: flicker and late text. The kext now reports both settings in the info call's flags
  (`RDNA4_FLAG_HELD`, `_APPHELD`, `_NATIVEHELD`; ABI unchanged) and the driver uses them, so a sandboxed app on default settings keeps
  the held path. `rdna4-nativeheld=0` also turns apps' held drawables off. With a kext that reports nothing the driver reads the
  boot-args as before, and holds nothing if it cannot. #58 (rndllb). On an RX 9070 XT, macOS Tahoe 26.7.3, with the installed kext
  (which reports nothing): `surfstale` (from #58) under `sandbox-exec` denying `kern.bootargs` had 20 of 20 frames stale with the
  `next` 0.6.0 driver, 0 of 20 with this one; unsandboxed 0 of 20 in both. The kext's answer was a stand-in there. The maintainer has since
  booted the kext's half on default settings, in a combined build (flags `0x3ed`, RX 9070 XT, Tahoe 26.6.2); neither setting at 0,
  and no sandboxed `surfstale`, has run with the kext answering.
- **The iOS Simulator's graphics helper waits for its draws before a command buffer counts as scheduled.** `SimMetalHost` hands a frame to
  the display at that point, and another process reads it on another queue, which nothing keeps behind the draws: the home screen showed
  black. In that helper, known by its path, a command buffer now ends by waiting for its draws, held surfaces written back, before it counts
  as scheduled. No other process changes. `RDNA4_DRAWNFIRST=1` does it everywhere, `0` nowhere. (rndllb). On an RX 9070 XT, macOS Tahoe
  26.7.3, driver loaded by path: `test/scheduled-drawn-probe.m` had every frame unfinished on `next` and none with this, with held surfaces
  on and off. This branch has not run in the Simulator, which loads the installed driver. The same step, added at run time to 0.5.0 with
  other Simulator fixes, made the home screen of the iOS 26.5 Simulator draw (macOS 26.6, `rdna4-appheld=0 rdna4-nativeheld=0`).

- **An OpenGL draw into several colour attachments is one draw.** The driver drew it once for each attachment, running the shaders each time
  and waiting between them, so a shader pack's g-buffer (Minecraft with Iris, two to five attachments) cost many times a one-attachment
  draw. For OpenGL pipelines the translator now exports every attachment when attachments 0..n-1 are written and none is read (record
  `MRTS`, asked for with `RDNA4_AIR2AMDGPU_MRT`), and the driver programs CB_COLOR1..7 and their blending. A draw a target as before:
  Metal's own pipelines, layered and depth-only passes, a hole in the written attachments, targets of different sizes or sample counts,
  a draw that samples one of its targets, and a process whose shaders are translated through the kext. `RDNA4_MRT=0` turns it off.
  On an RX 9070 XT, macOS Tahoe 26.7.3, driver loaded by path: `test/gl-mrt-probe.c` passes all 64 checks. 6 fail on `next`: in five an
  attachment after the first took a later fragment at the same depth, which GL_LESS rejects; in one attachment 0 lost its alpha with
  colour and alpha blended apart under GL_LESS (a one-target draw still does: not fixed here). 1500 draws a frame into 1, 2 and 3
  attachments of 1920x1080 took 3.5, 3.9 and 4.3 ms, on `next` 3.5, 21 and 31 ms (three runs each). Not run in a game with this branch.
- **Cheaper draws for shaders that sample at explicit levels** (GLSL's `textureLod`, which shader packs use, Metal's `level()`). Such
  a draw made and zeroed a 7 KB buffer when recorded and built and copied its whole 22 KB table page when run, however few textures
  it bound. The level tables now stay in the page and are updated for the textures the draw binds, and for those an earlier draw
  left there. For every draw, the two shader RSRC2 registers are set with the others instead of searched for in the stream, and the
  spare texel's descriptor is made once. On an RX 9070 XT, macOS Tahoe 26.7.3, `test/gl-level-table-probe.c`: 4.2 to 4.6 us of CPU a
  draw with explicit levels before, 3.0 to 3.2 after; 2.5 to 2.9 without them before, 2.2 to 2.4 after. Every pixel as before, there
  and in `test/level-table-probe.m`. Not run in a game from this change.
- **A surface handed to Core Animation is drawn first.** An app may set a layer's contents to an IOSurface right after committing the
  command buffer that draws it; nothing made the window server's reads wait for those draws, and it composed the surface unfinished.
  `-[CALayer setContents:]` and `-setContentsChanged` now wait, at most 250 ms, for the committed command buffers that write that surface.
  Not in WindowServer, not in an OpenGL app. `RDNA4_HANDOVERWAIT=0`: no wait. (rndllb). On an RX 9070 XT, macOS Tahoe 26.7.3, driver loaded
  by path: `test/layer-contents-probe.m` showed unfinished frames on `next` and none with this, with held surfaces on and off. No
  application is known to be fixed by it: the flicker in an Electron app that led to it was #58 (fixed by #67), and that app's GPU process
  was not seen to block in this wait. What the wait costs an app has not been measured.

## 0.5.2 (2026-12-08)

**In short** (on the RX 9070 XT, macOS Tahoe 26.6.2, Samsung 4K144 over DSC and Lenovo 1080p144 over DisplayPort, unless a line
says otherwise; the entries below and the commits have the details). All of it ran on the card installed, kext on the EFI and the
package's bundle in `/Library/GPUBundles`, against 0.5.1: Metal probes, vkQuake, vkQuake2, MetalQuake, Quake 2 (Metal), OpenMW,
OpenMW RTX, Daggerfall Unity, Safari, Chrome, kitty, Sublime Text and a WindowServer drag, with no hangs or crashes.
- **Metal for more apps** (rndllb): Firefox's GPU process no longer crashes at launch and its OpenGL windows draw (clip space, culling,
  managed textures in VRAM); Metal Performance Shaders and MPSGraph kernels translate (Geekbench 7's GPU benchmark runs); integer
  textures, heaps, depth texture copies, buffers over 256 MiB, command buffers that give up their resources, and compute scratch sized
  per shader engine.
- **A faster desktop** (AizawaHikaru233): WindowServer no longer writes its CoreDisplay staging surfaces back after every command
  buffer (about 15 times less memory traffic in a window drag), its draws overlap, read copies and surface copies are cached, and
  the kext's runtime lock is no longer held while host memory is wired or a freed buffer waits for the GPU.
- **Chromium and Electron**: bounded VRAM caches end their GPU process crashes, and stencil views work.
- **Video**: hardware HEVC encoding with temporal layers no longer smears, and its frame statistics kernel runs.
- **Display and power**: the memory P-state force survives the cold display init (SMU hangs at 4K 240 Hz), SMU metrics reads are
  cached and no longer hold the runtime lock, MES clients' frames are finished before they are copied to the screen, ODM 2:1 flips
  update both halves at once, SDMA compression without page tables is off, and a bring-up that stops early still saves power.


- **Firefox's GPU process no longer crashes in `objc_retain` on its first OpenGL program.** `glProgram` scanned the compiler
  service's reply for objects and retained every malloc block it found there; Firefox's WebRender shaders get a reply with a plain
  heap block among its words, and the retain crashed on it. A word now counts as an object only if its isa names a registered class,
  and nothing is retained before that. On an RX 9070 XT running Tahoe 26.7.3, with an empty Firefox profile and the driver under the
  test shim: `next` 0.6.0 crashed the GPU helper 4 times in 4 s, all in `objc_retain` under `glProgram`; with this change none of the
  crashes is there. The helper still crashes, now in another place (a null `GLRTextureResource` in Apple's GL engine), not fixed here.
- **Blits into and out of a managed texture that a render pass moved to the card's memory** no longer fail the command buffer. A managed
  2D texture of 4 MiB or more moves there when a pass first draws into it and has no host memory after that; a blit recorded before the
  pass ran after it, was refused (`a blit of a texture that is not a colour texture of this device in the CPU's memory`), and a command
  buffer stops at its first refused step and drops all the steps after it. Firefox's WebRender (OpenGL) keeps its glyph and icon atlases
  (2048x2048 BGRA8 and R8) as such textures: the uploads recorded before the first pass were lost when that frame was drawn while the
  app was active, so tab titles and the URL bar lost letters and toolbar icons were missing. Such a texture is now read and written
  through the kext by buffer and texture blits, as `replaceRegion` and `getBytes` already did.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3): the new `test/blit-vram-probe.mm`, with the driver executable loaded by path, passes
  all 16 checks (8 fail without the change); `test/blit-view-probe.mm` still passes all 203 cases, and `test/mip-vram-probe.mm` still
  passes.
- **OpenGL apps get OpenGL's clip space and face culling.** Apple's OpenGL renderer (on Metal) marks its pipelines `openGLModeEnabled`,
  clips depth -w..w, hands over the middle of its depth range as the viewport's znear and the far end as zfar, and relies on the cull
  mode and the front-face winding. Every pipeline was drawn as Metal's (clip depth 0..w, no culling), so everything in the near half of
  the depth range was clipped and culling was ignored: Minecraft 26.3 (Sodium) showed sky and no terrain, and Firefox's WebRender window
  stayed blank. A draw whose pipeline has `openGLModeEnabled` now clips -w..w (`DX_CLIP_SPACE_DEF` off, the viewport's depth range
  starting as far before znear as zfar is past it) and culls as `setCullMode:` and `setFrontFacingWinding:` say. Metal's own draws are
  as before: clockwise is the front, nothing is culled.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3): the new `test/cull-clip-probe.m`, with the driver executable loaded by path, gets
  0 of 48 cases wrong (12 wrong without the change, all of them OpenGL's; the 24 Metal cases pass both ways); `test/blit-view-probe.mm`
  still passes all 203 cases and `test/mip-vram-probe.mm` still passes. On a scratch merge of this change with the glProgram retain
  fix, the managed-texture blit fix and the signed-integer texture formats fix, Firefox with an empty profile painted its welcome
  dialog and toolbar and its GPU helper stayed up; without this change its window stayed blank.
- **2D textures of every signed-integer format** (R8, R16, RG8, RG16, RGBA8, RGBA16 and RGBA32 sint; R32 and RG32 were there) are built.
  Without a row in the format table the texture failed to build, Apple's OpenGL logged `unit 0 GLD_TEXTURE_INDEX_2D is unloadable and
  bound to sampler type (SignedInteger)`, and the process died with a null dereference (address 0x48) in
  `GLRTextureResource::getGLViewResource`. Firefox's WebRender (OpenGL) keeps its primitive headers in an RGBA32 sint 2D texture, and its
  GPU process crashed on it. Each new row has the selector bits and size of the uint row of the same width and the image format after it
  (6, 12, 19, 28, 47, 56, 62), the numbers of Mesa's `GFX11_FORMAT` (`src/amd/registers/gfx11-rsrc.json`), the table Mesa uses for gfx12
  too.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3): the new `test/gl-int-texture-probe.c`, with the driver executable loaded by path, passes
  all 45 cases (15 formats, 9 of them signed, each filled 3 ways); without the change each of the 7 added formats stops the process with
  a segmentation fault (exit 139), and R32 and RG32 pass. Only that one card and system were tried.
- **Metal Performance Shaders' and MPSGraph's kernels translate.** Geekbench 7's GPU benchmark quit in its Background Blur workload: MPS runs
  its own AMD convolution kernels, and others for softmax, reductions and the like, through the driver, `air2amdgpu` refused them one
  construct after another, and MPS aborted with `unable to load function`. The translator now takes `air.quad_broadcast`; `air.is_uniform`
  when only `llvm.assume` uses it (dropped as true); a constant-address-space global the compiler did not mark constant, when the module
  only loads it (`__metal_implicit_attr_int_expr`, an attribute's value from function constants); `get_null_texture_*` (what MPS fills
  unused texture-array slots with); linked functions (a call with more arguments than the stitched function takes keeps the leading ones,
  linked functions call each other in rounds, and the ones nothing calls and the linked modules' `llvm.used` helpers are dropped, not
  compiled); and AIR's tanh, exp10, log10, tan, sinpi, cospi, sinh, cosh, asinh, acosh and atanh, built from the instructions the card
  has (a few ulp, as fast math; a half is widened to float). The driver now passes a compute pipeline descriptor's private linked functions
  to the translator (it passed none).
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3): the new `test/mps-conv-probe.m` (17 MPSGraph convolutions against the CPU, with fused
  activations), `test/mps-ops-probe.m` (21 MPSGraph operations in float and half) and `test/mps-math-probe.m` (66 cases of the math above),
  with the driver executable loaded by path, pass 17 of 17, 42 of 42 and 66 of 66. On `next` every convolution case aborts in MPS, 34 of 42
  operation cases do, and all 66 math cases fail to translate. Of 1765 functions of the system's MPS, Core Image, QuartzCore and OpenGL
  renderer metallibs that `next`'s translator translates, 1762 give the same bytes now (the other 3 give one of two outputs run to run on
  `next` as well); so do the 195 captured Firefox shaders and the 26 captured Geekbench kernels that it translates. Geekbench 7 itself was run only on a local build that has these changes and others.
- **Shaders can sample integer textures and read integer buffer textures.** `air2amdgpu` refused `texture2d<uint>` and `texture2d<int>`
  sampled with a sampler (`air.sample_texture_2d.u.v4i32` and `.s.v4i32`) and integer buffer textures read with `read()`
  (`air.read_texture_buffer_1d.u.v4i32` and `.s.v4i32`, which OpenGL's `usamplerBuffer` and `isamplerBuffer` become) with "is not supported
  yet", so the kernel or shader did not build. Geekbench 7's Path Tracer samples a uint sky and scored 0; Minecraft 26.3's cloud faces are
  read from an R8 signed-integer buffer texture. The hardware gives the stored integers as they are when filtering is off, so these are
  loaded as `read_texture_2d` of an integer texture already was: the float4 that comes back is taken as the texel's bits and cast to the
  integer type, sign-extended for the signed formats.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3): the new `test/int-texture-probe.m`, with the driver executable loaded by path, samples
  integer 2D textures in compute kernels (R8, RG16, RGBA8 with two addressing modes, R32 and RGBA32 uint; R32 and RG32 sint) and passes 8 of
  8 cases; without the change all 10 cases fail with "is not supported yet". The other two signed formats it tries (RG16, RGBA8) are skipped:
  their rows are not in the format table yet. Integer buffer textures were not run through a Metal compute kernel (this macOS's compiler gives
  `read_texture_buffer_1d` a sampler operand that the translator does not take, for float buffer textures as well); they ran through OpenGL
  only, on a local build with other changes. On that build Geekbench 7's Path Tracer went from 0 to 28341.
- **A heap's buffers are pieces of the heap's memory.** Each buffer made from an `MTLHeap` had an allocation of its own, so the heap's size
  meant nothing and `makeAliasable` did nothing. MPS and MPSGraph take their temporaries from heaps and make them aliasable while the objects
  live on, and in Geekbench 7's loop these added up to the kext's 4 GiB of host memory per process. A piece now goes back to its heap when its
  buffer is made aliasable or released; `usedSize` and `maxAvailableSizeWithAlignment:` follow, and buffers answer `heap`, `heapOffset` and
  `isAliasable`. The memory is taken with the first buffer (a heap over 256 MiB a chunk at a time) and goes with the heap and its buffers.
  A buffer the heap has no room for gets memory of its own, and so do heap textures, which `usedSize` no longer counts. In WindowServer every
  buffer still has its own; `RDNA4_HEAPS=0` does that in every process.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3): the new `test/heap-probe.m`, with the driver executable loaded by path, passes all 9
  checks (6 fail without the change). `test/blit-view-probe.mm` still passes all 203 cases and `test/mip-vram-probe.mm` still passes. On a
  scratch merge with the MPS translation fix, its 17 convolution and 42 operation cases pass. Geekbench 7 was run only on a local build that
  has this change and others.
- **Command buffers give up what they bound once they have run** (buffers, textures, pipeline states, `set*Bytes` data), after their
  completion handlers, as Metal does. It was kept until the command buffer object itself went, so a loop that keeps its command buffers
  (Geekbench 7 keeps hundreds) reached the kext's 4 GiB of host memory per process, and MPS then retried the refused allocation without
  end.
- **A command queue allows 64 uncompleted command buffers**, or the count it was made with
  (`newCommandQueueWithMaxCommandBufferCount:`, the queue descriptor): `commandBuffer` waits for one to complete. A loop that never
  waits made them faster than the card ran them. If none completes within 5 s the queue drops its limit rather than hang.
  `RDNA4_CB_LIMIT=0` turns the limit off.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3) with the new `test/command-buffer-memory-probe.mm`: `limit` and `kept` pass, `kept`
  ending at 17 to 34 MB where `next` holds 2.5 GB after 149 command buffers. `graph` and `tiles` need the MPS translation of pull request
  #70 and ran with it merged in: 50 MB and at most 743 MB, where without this change both reach 2.5 GB (after 147 and 75 runs). Only that
  one card and system were tried.
- **Depth textures are copied.** `copyFromTexture:toTexture:` between two depth textures failed the command buffer, and the slice-and-level
  range form left them out. Both now copy single-sampled `Depth32Float` and `Depth16Unorm` textures of one format (2D, arrays and cubes,
  every level), each image whole on the card. Stencil (`Stencil8`, `Depth32Float_Stencil8`) and multisampled depth textures, and the copy
  with an origin and size, are as before.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3): `test/blit-view-probe.mm`, with the driver executable loaded by path, passes all 230
  cases (16 of them fail without the change). Only that one card and system were tried.
- **Buffers over 256 MiB.** The kext makes at most 256 MiB in one buffer, so a larger `newBufferWithLength:` returned nil; Geekbench 7
  asks for a managed buffer of 573723936 bytes. The driver now builds such a buffer from memory of the process's own, imported in equal
  pieces of at most 256 MiB at GPU addresses that follow one another. A buffer may be up to 2 GiB and a process may hold 4 GiB of them,
  beside the kext's own 4 GiB, which does not count imports. Textures and acceleration structures that need that much host memory are made
  too. `newBufferWithBytesNoCopy:` over 256 MiB still returns nil, and `maxBufferLength` still answers 64 MiB.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3): the new `test/large-buffer-probe.m`, with the driver executable loaded by path,
  passes all 22 checks (on `next` it stops at the first buffer), and `test/blit-view-probe.mm` still passes all 203 cases. Geekbench 7
  was run only on a local build that has this change and others.
- **Compute scratch is sized per shader engine.** `COMPUTE_TMPRING_SIZE.WAVES` counts the waves of one shader engine (AMD's PAL, gfx12
  `ScratchRing::CalculateWaves`). The kext wrote 1024 there with a buffer for 1024 waves in all, so on a four-engine card the slots of three
  engines lay past its end: a VM fault, and the compute queues dead until a restart (2026-12-05). It now uses 256 waves in each engine, takes
  the engine count from IP discovery (no count, no scratch) and reports `RDNA4_FLAG_SCRATCH`. Metal kernels that need scratch (a local array
  not kept in registers, or spilled registers) are translated only on a kext with the flag; until now one that only spilled was translated on
  any kext. `RDNA4_SCRATCH=0` refuses them all, and so does the kext's translator helper, on any kext. This is the compute side; draws have
  their own ring.
- Run on the card (RX 9070 XT, macOS Tahoe 26.7.3): the kext built from this change has not been booted. The same sizing code ran in a local
  kext with other changes: there the new `test/compute-scratch-probe.mm`, with this change's driver and translator, passes all 15 cases.
  Other cards and engine counts are untested.
- Run on the card installed, with the rest of 0.5.2 (RX 9070 XT, macOS Tahoe 26.6.2): the kext logs `256 waves in each of 4 shader
  engines`, its info call reports `RDNA4_FLAG_SCRATCH`, and `test/compute-scratch-probe.mm` passes all 15 cases.
- **The paravirtual host's translator runs kernels that need scratch, too.** `air2amdgpu --serve`, the daemon that translates for the
  paravirtual host (the system's video services among others), was never told the kext runs them, so it refused every kernel with a
  private segment, AppleGVAHEVCEncoder's `frameStats16x16Tex` among them. The compute service now carries `Scratch` (the info call's
  test without a client), and the daemon allows them when it is true and `RDNA4_SCRATCH` is not 0; an older kext has no property.
  On the card a 20 s HEVC 1080p export translates the kernel, gets its scratch, and decodes cleanly.
- **SMU hangs at 4K 240 Hz** (AizawaHikaru233, #78): the cold display init (`dcn401_init_hw`) cleared the memory P-state force
  (`DCHUBBUB_ARB_DRAM_STATE_CNTL` bits 5:4) that the kext had set, and the kext still believed it set, so later mode switches left it
  off; with ODM 2:1 at 4K 240 Hz the SMU then stopped answering. The cold-boot path now forgets the state and sets it again, the force
  stays on while the memory clock is held at its top level, and `rdna4-dcfclk` is honoured on the ODM 2:1 path. SMU metrics reads are
  one cached table read (1 s), back off when idle, stop on a link that reads all ones, and no longer hold the runtime lock while the SMU
  works; a message that was never sent is told apart from one that timed out, so GFXOFF is not entered on an unsent message. Verified
  by the author at 4K 240 Hz over DP 2.1 UHBR13.5 (20 minutes with VRR, Metal and GFXOFF, no SMU errors).
- **Hardware HEVC encoding with temporal layers** (AizawaHikaru233, #79): AppleGVAHEVCEncoder's real-time mode references only the
  even frames; the encoder had two DPB slots and made every P-frame reference the one before, so dropped odd frames smeared the picture.
  It now tracks the encoder's reference and reconstruction surfaces. The frame statistics shader translates (`air.abs_diff`, and an
  NV12 plane viewed as a padded RGBA8 texture is allowed when its rows fit the IOSurface).
- **SDMA compression without page tables off, and power saved after a failed bring-up** (AizawaHikaru233, #80): `SDMA*_DCC_CNTL` boots
  with compression on for VMID 0 accesses (`0xaabe`), a likely cause of the stage 4 `WRITE_LINEAR` that never lands after a warm restart
  (issue #40); the kext clears it (`0xaaaa`). Stage 4 logs more when it fails and re-kicks only an unread packet. A bring-up that
  stops at stage 4 or later now applies clock gating and allows GFXOFF instead of idling at full power.
- **Chromium and Electron GPU processes** (AizawaHikaru233, #81): held VRAM copies and kept imports are bounded by count, bytes and age,
  and out of VRAM the driver gives them up and tries again; Dawn's depth and MSAA attachments failed and its error handling crashed the
  process. Stencil views and views of single levels and slices of depth textures are made; `maxBufferLength` says 256 MiB (was 64).
- **MES clients' frames finished before they are shown** (AizawaHikaru233, #82): WindowServer draws on its own MES queue while the
  copy to the screen runs on another; the kext now waits for the client's submitted work (up to 2 ms polled, then a wait) before the
  copy, which ended double images in window drags. ODM 2:1 flips write both halves' addresses under the update lock and count a buffer
  free only when neither half scans it out.
- **WindowServer compositing** (AizawaHikaru233, #83): CoreDisplay's 4K `CoreDisplay Scanout` staging surfaces are no longer written
  back after every command buffer (up to 30 GB in 5 s before), shadowed surfaces' copies and draws' read copies are cached (read copies
  with 2D dirty rectangles), and WindowServer's draws overlap with barriers kept where a draw reads its own target. On the card a window
  drag test wrote back 15 GB instead of 226 GB, with 60 moves a second and clean frames.
- **The runtime lock held for less** (AizawaHikaru233, #84): wiring host memory, setting up its DMA mapping and waiting for the GPU before
  a buffer is freed now happen without `rtLock`, which WindowServer's command submission needs; state is checked again once it is
  taken back.

## 0.5.1 (2026-12-06)

**In short** (on the RX 9070 XT, macOS Tahoe 26.6.2, Samsung 4K144 over DSC and Lenovo 1080p144 over DisplayPort, unless a line
says otherwise; the entries below and the commits have the details)
- **Displays**: DSC modes computed from any sink's EDID, up to 4K at 240 Hz with ODM 2:1; DisplayPort 2.1 UHBR as an opt-in
  (`rdna4-uhbr=1`); 180-degree panel rotation as an opt-in; HDR over DSC announced at 10 bits; the mode set before a power loss
  comes back after a cold start or system sleep with a DSC boot display.
- **Fewer stalls**: cursor images already loaded are not loaded again, sensor reads no longer wait 2 s for a busy SMU, video no
  longer waits 2.7 s on each memory clock change.
- **Metal fixes**: Safari's black and stale tiles, WindowServer running out of GPU address space with many tabs or video players,
  window flicker in Chromium apps, blits of slices and levels, mask-only fragment shaders, Preview's Core Image crash, and screenshots
  missing their top rows in third-party capture tools.

- **Metal** writes back IOSurfaces modified through fragment texture arguments. On an RX 9070 XT running Tahoe 26.7.3,
  Finder’s Clear Dark icon regained its right-hand face fill in the Dock after switching the icon style to Solid and back.
- **180-degree panel rotation (`rdna4-rot180=1`, `sysctl debug.rdna4_rot180=0/1`)**: off by default; for a panel mounted inverted,
  each flip keeps `DCSURF_SURFACE_CONFIG.ROTATION_ANGLE` at 180 degrees on the boot display's HUBP and the hardware cursor's image
  and position are mirrored with it. Tested on an RX 9070 XT under macOS Tahoe 26.6.2 (4K DisplayPort).
- **High-refresh DisplayPort DSC (up to 4K@240 Hz with ODM 2:1 + dual DSC and 1080p@480 Hz, plus VRR)**: generalizes boot-display
  DSC mode switching to compute OTG, DTO, DLG, `VTG0_CONTROL.FP2`, DSC engine, and PPS registers dynamically from any sink's
  EDID and DPCD 0x060–0x06F capabilities, and adds ODM 2:1 combine (`HUBP0+HUBP1`, `DSC0+DSC1`, 1000 MHz `DCFCLK`, dual-HUBP
  flip and hardware cursor, 1 ms VBL wrap floor) for modes exceeding the single-pipe `DISPCLK` ceiling. Verified on an RX 9070 XT
  under macOS Tahoe 26.6.2 (TCL 32X3B 4K@120/144/240 Hz and 1080p@480 Hz HDR10 + variable refresh).
- Metal now supplies the compiler used to retrieve stitchable functions’ return types and arguments.
  On an RX 9070 XT running Tahoe 26.7.3, Preview could open, zoom and reopen a PNG that previously crashed
  in Core Image’s `clamp_alpha` filter. A PNG with transparency also opened and zoomed successfully.
- **Texture-to-texture blits copy everything asked for.** The slice-and-level range form
  (`copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:sliceCount:levelCount:`) was answered by the
  catch-all and copied nothing; `copyFromTexture:toTexture:` copied level 0 of slice 0 only. Whole rows that are not a multiple of
  4 bytes (R8, RG8, small mip levels) now copy into textures only the card reaches. Depth, multisampled, 3D and block-compressed
  textures are as before, and the range form leaves out what it cannot copy instead of failing the command buffer.
- **Texture views** answer `parentRelativeLevel` and `parentRelativeSlice` (every view claimed level 0 of slice 0).
- Run on the card (RX 9070 XT, macOS Tahoe 26.6): `test/blit-view-probe.mm`, with the driver executable loaded by path, passes all 203
  cases (139 fail without the change). Installed on Tahoe 26.6.2, Safari, vkQuake and Sublime Text draw as before.
- **Safari's black, stale or misplaced tiles** (GitHub's dashboard): in an app, textures that only read an IOSurface read its memory,
  not the app's VRAM copy, which reaches that memory about once a second. They read the VRAM copy now. Six fresh loads: 4 of 6
  broken before, 0 of 6 after.
- **Page tables cover a client's whole sparse address space** (16 GiB, was 4 GiB): WindowServer ran out with about 30 Safari tabs
  (hundreds of `can't allocate memory` imports a minute) and with three 4K video players (it aborted). From #61 (jclsn); 12 loads
  with 30 tabs, no failures.
- **Video engine no longer waits 2.7 s on each memory clock change**: the change is allowed while every lit mode's vertical blank
  is at least 450 us long, else left as the firmware set it. **Scratch ring for draws** whose shaders spill (WindowServer's video
  wallpaper), refused for shaders needing more than it holds. **Out of memory**: kept imports and pooled buffers are dropped and the
  allocation tried once more. #61 (jclsn); two displays under load for two minutes with no display underflow.
- **Sensor reads give up on a busy SMU** after 5/50 ms instead of holding the driver's lock for 2 s each (whole-desktop freezes seen
  on an R9700). #48 (b4rightnow).
- **Cursor images already in the sprite are not loaded again**, and a new one clears only what the old one covered: games that set
  their cursor several times a frame made WindowServer skip frames for 40-110 ms. #55 (b4rightnow, R9700).
- **Window flicker in Chromium apps**: an app's held surface that WindowServer cannot read in VRAM is written back at the end of the
  command buffer that drew it (#49), and the table of surfaces shared in VRAM holds 2048, not 256 (#56). b4rightnow, R9700.
- **HDR over DSC** announces 10 bits a component in the VSC SDP (it said 8). #60 (AizawaHikaru233).
- **Fragment shaders that output only a sample mask or depth** (a stencil pass) are translated, with no colour export (they were
  refused). **Textures over one shadowed IOSurface** share one copy, so they no longer disagree. **Self-reading draws** copy all
  written rows outside WindowServer (the 16-row margin stays in WindowServer, where it was measured). **CPU reads of a held surface
  texture** (`getBytes`) see what the card drew. Issue #51 (rndllb's tests pass).
- **Screenshots in third-party capture tools** no longer miss a band at the top: a command buffer that drew into a held surface is
  scheduled only once that surface is written back. #64 (AizawaHikaru233); window drags measured unchanged (60 moves/s).
- **180-degree rotation with ODM 2:1**: the peer pipe is rotated too and the two halves swap. #62 (AizawaHikaru233); ODM 2:1 not run
  here (the Samsung tops out at 144 Hz).
- **DisplayPort 2.1 (128b/132b, UHBR10/13.5/20) over the HPO encoder**, opt-in with `rdna4-uhbr=1`; the default 8b/10b path is
  unchanged. #63 (AizawaHikaru233), verified by its author at 4K 240 Hz UHBR13.5; not run here (no DP 2.1 sink). With it, a cold
  start clears the DSC state it found, so the mode from before a system sleep is set again (4K144 over DSC came back on the 4K60 table
  before).

## 0.5.0 (2026-12-03)

**In short** (all on the RX 9070 XT, macOS Tahoe 26.6.2; the sections below and the commits have the details)
- **Hardware video, on by default**: VideoToolbox decodes H.264, HEVC (Main, Main 10, HEIC), VP9 and AV1 (8 and 10 bits, up to 4K)
  and motion JPEG on the card, and encodes H.264 and HEVC through its own hardware encoders; QuickTime Player, Safari and AVFoundation
  exports use it. Vulkan Video through RADV (`ffmpeg -hwaccel vulkan`). `rdna4-vcn=0` / `rdna4-gva=0` turn it off.
- **Games much faster**: apps' window frames and the textures their compute shaders write are kept in VRAM, WindowServer composites
  the frames from there, and Metal apps' kernels no longer hold the driver's lock: vkQuake 18 -> 47 fps at 5120x2880 and 29 -> 71 fps
  in a window; OpenMW about 15 -> 65 fps; openmw-rtx's Vulkan presents no longer wait for the frame (Mesa 0013/0014).
- **MES schedules the apps' graphics work**, each app on a hardware queue of its own (`rdna4-mes`, on by default).
- **Displays**: HDR, variable refresh, DisplayPort audio and the HiDPI "looks like" sizes on by default; 3840x2160 at 144 Hz over DSC;
  HDMI boot displays at their high refresh rates; HDR at 10 bits a component.
- **Upscaling and game settings**: MetalFX's spatial and temporal upscalers as AMD FSR 1 and FSR 3.1; Super Resolution and Anti-Lag in
  RDNA4Gadget; RDNA4Gadget also has fan control and update notices.
- **Power**: the memory clock scales under the displays again; GFXOFF (powered down when idle) where MES is off.
- **Sequoia 15.8.2** on the driver's own accelerator (Jan Claußen, PR 39), three 4K displays on an RX 9070.
- **RX 9060 XT (Navi 44)**: its firmware in every build; users run the accelerated desktop on it.
- Resizable BAR with OpenCore's `ResizeAppleGpuBars` at 10; settings that last (`rdna4-settings`); `tools/package/efi.sh` for the
  OpenCore side of the install; the licences of what the driver carries.


- **Hardware video on by default** (`rdna4-vcn`, `rdna4-gva`; `=0` turns either off): VideoToolbox decodes H.264, HEVC, VP9 and AV1
  and encodes H.264 and HEVC on the card, as described below.
- **Games and apps draw into VRAM**: an app's window frames (CAMetalLayer drawables) are drawn in VRAM and WindowServer composites them
  from there, and textures a game's compute shaders write (with their mip levels) live in VRAM. vkQuake's timedemo at 5120x2880
  went from 18 to 47 fps, in a 1920x1080 window from 29 to 71 fps; WindowServer's share of the card fell from a third to 7 %.
  `rdna4-appheld=0` keeps apps' frames in host memory as before.
- A Metal app's compute work no longer holds the driver's lock while the card runs it: WindowServer's presents went on beside
  vkQuake's kernels (494 -> 17 ms of waiting in 6 s).

- **Each app's graphics work on a hardware queue of its own, scheduled by the card's MES firmware**, on by default
  (`rdna4-mes`, `docs/mes-plan.md`): the kext starts MES (the PSP loads it), its scheduler takes the clients' gfx queues, and
  WindowServer's queue is kept to one command buffer (`rdna4-mesdepth=1`), so an app's frame waits behind at most one of
  WindowServer's: kitty's submissions waited 0.28 ms instead of 0.54 ms while the desktop drew glass. MES is halted for a system
  sleep and started again after it. `rdna4-mes=0` puts every app on the graphics ring as before. Not yet: preemption (no register
  shadow), and a draw that hangs on an app's queue still needs a reboot. On the rig since 2026-12-02, by default since 2026-12-03.
- **A GPU timeline** (`debug.rdna4_gputimeline=1`, `tools/rig/gpu-timeline.py`): when each graphics and Vulkan submission came
  in, got the driver's lock, started and finished on the card, and whom it waited behind, also as a Perfetto trace.
- **Vulkan windows present without waiting for the frame** (Mesa patches 0013 and 0014): RADV's presents into a Metal surface
  run on a thread of their own, and a present no longer blocks the app until the frame's GPU work is done. openmw-rtx: 64 -> 99
  fps offscreen at 1920x1080, 28 -> 33 fps in game at 4K.
- **AV1 from the first lookup**: in a process that has not made a Metal device yet, VideoToolbox's first decoder lookup loads
  the driver bundle while it runs and missed the driver's AV1 decoder (error -12906); the decoder now joins that lookup.
- **Safer register access** (PR 38): every register read and write is checked against the mapped register
  BAR without overflow, a BAR that maps badly is refused, PCI memory decoding is only turned on when the firmware left it off,
  and `rdna4-off=1` now starts nothing at all, not even the driver's log. `rdna4-pcidiag=1` logs the card's PCI state around
  the attach.
- `tools/rig/inspect-opencore.py` (PR 37) prints an OpenCore config's boot-relevant settings without its
  serial numbers, for bug reports (`docs/opencore-audit-report.md`).

- Hardware H.264 encoding through VideoToolbox (`docs/vcn-plan.md` step 3): with `rdna4-gva=1` the kext publishes AMD's
  encode keys, and VideoToolbox's own H.264 hardware encoder ("Apple H.264 (HW)") runs through AppleGVA into the VA driver,
  which encodes on the card with RADV's Vulkan Video at the QP AppleGVA's rate control picks. On the rig: 720p to 4K and odd
  sizes decode back cleanly (44-52 dB PSNR), requested bitrates and key-frame intervals are kept, and an AVFoundation export
  (`avconvert`) re-encodes through it. HEVC too, through VideoToolbox's own HEVC plug-in ("Apple HEVC (HW)"): the kext's
  accelerator also answers to AMD's Navi 21 name, and the installer links the plug-in's fixed AMD driver path
  (`/Library/GPUBundles/AMDRadeonVADriver2.bundle`) to ours; on the rig 720p to 4K decode back cleanly (44-52 dB PSNR) and
  `avconvert` exports HEVC through it. Also fixed: processes that only asked AppleGVA what the card can do (avconferenced,
  mediaanalysisd) each held one of the kext's three Vulkan sessions, so new Vulkan users were refused; and a crash in the
  decoder service when AppleGVA left an invalid slice pointer behind.

- The card's JPEG decoder (JPEG 5.0.0) starts with the video engine (`rdna4-vcn=1`, `docs/jpeg-plan.md`), and the Vulkan
  interface has a JPEG queue (ABI 1.11) whose command buffers the kext checks and runs from its own copy. The driver's
  VideoToolbox plug-in decodes motion JPEG on it, and the Metal driver registers it in every process. On the rig (run staged
  through vtdecode, the bundle not yet installed): 12 still JPEGs (4:2:0, 4:2:2, 4:4:4, greyscale, 4K, odd sizes, restart
  markers), a 30-frame 720p and a 300-frame 1080p movie, and two processes at once, all within ±1 of a CPU decode. Also fixed:
  work lost on the video queue was reported to the kext as the graphics queue's, so the graphics ring's recovery ran for it.
  ImageIO's hardware JPEG path on Intel Macs (AppleVPA) and what a driver would need to serve it are written up there.
  Command buffers on the JPEG queue may no longer write the block's fence command and its data (`GPCOM_CMD`/`DATA0`/`DATA1`),
  with which a client could have made the block write a word into the kext's memory; Mesa's decode command never writes
  them (host-tested). VideoToolbox now reports the driver's decoders as hardware decoders: its property queries had reached
  the wrong function of the plug-in, so every session said "not hardware" (on the rig: JPEG and AV1 report it, decoding
  unchanged). `rdna4-jpegprobe=1` runs a boot test for when a JPEG job is really done; on the card it showed that
  this block's register waits give up after their timer (9.6 ms at most), so the kext now runs each JPEG command buffer
  with the longest timer and every wait repeated, so a job's fence comes after its picture (the kext no longer polls the
  decoder's status for it).

- Sequoia 15.8.2 on the driver's own accelerator, on an RX 9070 with two Dell P2723QE behind passive DP++ adapters and an LG
  TV on HDMI (Jan Claußen's machine; none of it on Tahoe yet):
  - GFXOFF is left off for the boot once the SMU has answered AllowGfxOff late three times: there it took 2 to 4 s each time,
    and the desktop froze as long at the next GC access (205 times in 16 minutes).
  - Three 3840x2160 displays: each head gets an equal share of the DET buffer (7 of 21 segments, as Linux gives them), and the
    released boot plane gives its segments back. The third head used to get none.
  - `rdna4-boot4k` on macOS's own displays too: a head takes the HDMI boot display behind a DP++ adapter over at 3840x2160
    with all of its modes; the boot framebuffer stays shown to WindowServer without a display, with a hardware cursor
    nothing shows (WindowServer wants one on every framebuffer).
  - Hot-plug before Tahoe: the framebuffers without a monitor stay shown to WindowServer (`rdna4-accelbare`), and a head lit
    later gets a port. The LG TV, masked from the boot (`rdna4-hpdmask`), came up as a third accelerated display.
  - No HDR modes on a head: only the boot pipe sends the HDR metadata, and macOS had the LG TV in HDR10 while the TV showed
    its desktop as SDR, dark and dull.
  - OpenGL windows: before Tahoe a GL window's surface is WindowServer's, and the drawable had no size (kitty's window stayed
    empty). It now takes the size from the window system and draws into buffers of its own. kitty runs, resizing included.
  - A client may hold 4 GiB of host memory (1 GiB before), all of them 8 GiB: with three 4K displays WindowServer needed more
    than 1 GiB when the screen saver or the lock screen came up, MPS retried the refused allocation without end on its main
    thread, and the watchdog killed WindowServer.
  - OpenGL through Apple's renderer: a strip's and a fan's index kernel are replayed on the CPU as their own forms (as a
    list's, Mixxx's level meters came out as triangles; left on the card, every quad of Mixxx's waveforms and kitty's
    cells cost two barriers), and index memory counts as in use only until the card is done with it. A GL window's two
    buffers are one where the surface is WindowServer's (every other frame was the one before: Mixxx's waveforms jumped
    back and forth). Small buffers are pieces of 1 MiB slabs, not a kext buffer each: Mixxx behind the lock screen ran
    into the 8192 buffers a client and was aborted.
  - Smoother frames: 256 surfaces may be presented from the card's memory (32 before; with three 4K displays the rest went
    through host memory, 2.4 to 3.9 ms a frame). WindowServer no longer writes surfaces back that only it samples (3 GB/s)
    and its command buffers end beside the work queue, as a GL app's do; 512 draw slots (128 before). A GL window's buffers
    have rows the card draws in place, and small shadowed surfaces are written back by the card, not by the CPU after a
    wait. WindowServer's presents wait for its draws to be on the ring and its commits no longer do
    (`rdna4-earlypresent=0` turns that off), and the driver bundle is compiled with `-O2`. Mixxx's waveform, grabbed 149
    times in 5 s: frames shown twice 4 to 12 before, 0 to 1 now; 18 to 21 before and 0 to 12 now while System Settings is
    dragged on the display beside it (the grabs themselves load that display).
  - The boot: a head's scanout is cleared before it is lit (the card's memory kept the last session's desktop, shown after
    the boot log). The framebuffers get the same order on every boot, and the heads' monitors are known to IOFramebuffer
    before WindowServer starts: its display IDs changed from boot to boot, it started with the default arrangement and moved
    the displays at login, which ended loginwindow's transition early (a grey desktop, the windows animated in again).
    WindowServer is no longer held 15 s for display connects that never come.
  - Frame pacing: the heads' vertical blanks reach IOFramebuffer as VBL interrupts (`rdna4-headvbl=0` turns that off), so
    display links tick with the display: Mixxx, which paces its frames by one, drew 47 to 53 frames a second on a 60 Hz
    head. A frame whose copy is done no longer replaces one that still waits for its vertical blank (5 to 11 of 60 frames a
    second were never shown). The present statistics count the intervals between presents in the head's frames. Mixxx on
    a 60 Hz head, 10 s: 465 presents with 130 vertical blanks without a new frame before, 580 to 599 with 1 to 19 now.
  - OpenGL through Apple's renderer, Mixxx's high-detail waveforms (a 14056x1312 framebuffer object): a managed texture of
    4 MiB or more moves to the card's memory when a pass first draws into it (the renderer makes every texture managed,
    so it was drawn over PCIe), and a colour clear of 1 MiB or more is a draw. A command buffer from commit to done:
    20 ms before, 3 ms now. A commit that waits runs its command buffer on its own thread (`RDNA4_INPLACE=0` in the app's
    environment hands it to the work queue as before), a draw slot whose fence is known to have passed is not asked for
    in the kext again, and what AppKit asks WindowServer about a GL surface at every swap is kept for 250 ms
    (`RDNA4_SURFACEASK=0`). Not solved: the waveforms still miss one or two vertical blanks a second.

- The card's name (`model` in the I/O Registry) is published as bytes, as Apple's drivers and the firmware publish it,
  not as text: apps that read it as data got no GPU name. On the rig: `ioreg` shows `<"AMD Radeon RX 9070 XT">`, System
  Report the name as before.

- Hardware H.264, VP9 and AV1 decoding through the driver's own VideoToolbox decoder plug-in (`docs/vcn-plan.md` route
  4), in the Metal driver bundle: it parses each stream's headers itself and decodes on the card through RADV's Vulkan
  Video. Film grain is not applied; frame size changes and superres are declined. On the rig, with the plug-in registered
  in a test process: 6 H.264, 5 VP9 and 6 AV1 clips (8 and 10 bits, up to 4K) came out as the CPU decode's bytes. macOS
  loads plug-ins from `/Library/Video/Plug-Ins` only when Apple signed them, so the driver reaches macOS's players
  another way:
  - VP9 goes through AppleGVA, as HEVC does: with `rdna4-gva=1` the kext publishes `IOGVAXDecode` and the VA driver decodes
    AppleGVA's VP9 frames. On the rig, 7 clips up to 4K 10-bit came out as the CPU decode's bytes, and Safari's VP9 (WebM)
    played through it.
  - H.264 and AV1: the Metal driver registers the decoders in each process that makes its Metal device. On the rig,
    QuickTime Player played a 4K 10-bit AV1 clip through it, and Safari offers and plays AV1.
  - H.264 in QuickTime and Safari runs in VideoToolbox's decoder service, through VideoToolbox's own GVA decoder: the VA driver
    now serves it too. On the rig, 6 clips (up to 4K, four slices per picture, CAVLC, Apple's encoder) came out as the CPU
    decode's bytes, and QuickTime and Safari played H.264 on the card.

- Hardware HEVC decoding for macOS's own video (VideoToolbox), with `rdna4-vcn=1 rdna4-gva=1`, off by default
  (`docs/vcn-plan.md` route 3): the Metal driver bundle is also AppleGVA's video driver and decodes on the card through RADV's
  Vulkan Video in VideoToolbox's decoder service, H.265 Main and Main 10, scaling lists, several slices per picture, and
  HEIC images (tile decoding). On the rig: 8-bit 720p/1080p/4K clips (x265 with B-frames, custom and default scaling
  lists, four slices; Apple's encoder) and a 1080p Main 10 clip came out as the CPU decode's bytes, a 4K60 clip at 74
  frames/s, and the Wallpaper settings' HEIC previews drew. Not yet: long-term references, H.264, VP9.

- Hardware video on the card through Vulkan Video, with `rdna4-vcn=1`, off by default (`docs/vcn-plan.md` step 0): the
  video engine (VCN 5.0.0) starts on the kext's own firmware, the MM hub translates the Vulkan clients' address spaces for
  it, and RADV gets a video queue (Mesa patch 0011, built with every codec). Not yet used by macOS's own video playback. On
  the rig (Tahoe 26.6.2): `ffmpeg -hwaccel vulkan` decoded H.264, H.265, VP9 and AV1 clips to the same bytes as a CPU
  decoder, and encoded H.264 and H.265 (56-58 dB PSNR at QP 18); the displays unaffected.

- A restart or shutdown in the first two minutes after a boot no longer turns acceleration off for good: the boot guard was
  left "pending" as after a hang, so every boot after it skipped the accelerator until `debug.rdna4_accel=0` (reported in
  issue 34). On the rig: a restart 62 s after boot, and the next boot accelerated.

- An HDMI boot display gets its high refresh modes: the mode table held them to 25 % over the boot pixel clock, below the
  display clock the driver raises itself, so a 1080p monitor offered 60 Hz only. Found and fixed by the reporter of issue 34
  (Dell AW2720HF at 144 and 240 Hz on an RX 9060 XT); not run on the rig, which has no HDMI display.

- HDR in the HiDPI "looks like" sizes, and those sizes at the monitor's top refresh too (on the 4K144 mode over DSC), with
  variable refresh: "looks like 2560x1440" on the 4K Samsung at 144 Hz with HDR, drawn at 5120x2880 and scaled down, is as
  sharp as SDR, where 2560x1440 HDR (scaled up 1.5x) looked soft. Scaling up uses a bicubic filter now. On the rig: seen sharp,
  48-144 Hz (49 frames/s idle).

- HDR at 10 bits a component on the link (as Linux drives it), also without DSC (3840x2160@60): banding in PQ's gradients
  was the cost of 8. On the rig: 4K60 HDR at 10 bits and back to 8 with HDR off, both seen right.

- On by default now: variable refresh (`rdna4-vrr`), HDR (`rdna4-hdr`), audio over DisplayPort (`rdna4-audio`) and GFXOFF
  (`rdna4-gfxoff`); each turns off with `=0`. On the rig: a boot without any of them in the boot-args had all four.

- Variable refresh with HDR (`rdna4-vrr=1`, `rdna4-hdr=1`): macOS installs no variable timings on a display it counts as
  HDR-capable, so the Samsung had lost Variable altogether; the driver now lists variable copies of the top-refresh modes and
  their HDR twins itself. HDR switched on from a variable mode stays variable, and an HDR twin below 4K runs on the 4K mode
  nearest its refresh (2560x1440@144 HDR on 3840x2160@144 over DSC). On the rig: 48 frames/s idle at 2560x1440 variable,
  50 frames/s with HDR on; not yet looked at by eye.

- The hardware cursor is scaled with the frames in scaled modes: with HDR at 2560x1440 on a 4K monitor it was two thirds of
  its size (the "looks like" sizes had it too large). On the rig the Samsung's cursor came out at its size and on target.

- System sleep again with the 1 GiB BAR, HDR and audio: after the card's power loss the wake now sets the Resizable BAR
  sizes back (they came back at 256 MiB: both displays black), runs the VBIOS's asic_init, sets the display arbiter
  (watermarks, memory clock change control) back to the boot's (flickering lines on both displays), puts each display
  back into macOS's mode (a 144 Hz Lenovo relit at 60 Hz stayed black) and sets its audio up again. On the rig: both
  displays clean after the wake, with the memory clock held and free (HDR on), audio outputs back.

- Audio over DisplayPort, first steps (`rdna4-audio=1`, off by default): the boot display's audio is programmed as
  Linux does it, and the card's audio function is handed to Apple's AppleGFXHDA, which then lists the monitor as a
  sound output; each DisplayPort display gets its own, from its EDID. On the rig the Samsung Odyssey G70D and the
  Lenovo G25-10 appear in Sound settings, and Music plays through the Samsung (heard; the Lenovo not listened to).
  docs/audio-plan.md.

- HDR, first step (`rdna4-hdr=1`, off by default, needs `rdna4-vrr=1`): on a display whose EDID takes PQ the driver lists
  an HDR10 copy of every mode, which is what macOS needs to offer HDR, and switching HDR on sends the boot display (DP)
  the HDR static metadata (PQ) and, where the sink takes it, BT.2020 in a VSC SDP. The link stays 8 bits a component. On Tahoe 26.6.2 with the rig's Samsung Odyssey G70D,
  macOS reported HDR support, and the monitor's HDR Tone Mapping went active with HDR on and greyed out with it off; the
  picture looked normal. In a mode below a 4K monitor's size, HDR keeps the monitor on its 4K mode and scales the
  desktop up (as Windows does): the Samsung showed a real 2560x1440 HDR signal shrunk into its upper-left.
  The Lenovo (no HDR) got no copies. Display sleep and wake with HDR on passed; system sleep not
  run. Plan in docs/hdr-plan.md.

- Native Metal can copy a full shadowed video plane from its IOSurface to mip level zero with a compute dispatch.
  An offscreen RX 9070 XT test on Tahoe copied the 4K R16 and RG16 planes with two GPU dispatches, and every mip
  matched the CPU reference. Partial blits retained the previous path and preserved the surrounding pixels.

- Native Metal can sample large, shader-read-only Managed R16Unorm and RG16Unorm 2D textures at an implicit mip level.
  The whole chain fits in one GFX12 linear VRAM image. On an RX 9070 XT under Tahoe, a minified draw selected the expected
  levels from both planes and respected a two-level texture view. All levels of a decoded 4K frame matched the CPU reference.

- Native Metal generates mip levels directly in VRAM for large Managed R16Unorm and RG16Unorm 2D textures,
  keeping level 0 CPU-accessible. The host fallback walks rows directly. The reported working set includes
  cached host buffers, and Metal can release them and retry a refused allocation. The per-client host limit
  remains 1 GiB. The kext logs the first host allocation refusal for each client and resource immediately.
  Further refusals trigger at most one summary per second with the number of repeats since the previous report.
  The new bundle passed an on-card comparison against the CPU reference on an RX 9070 XT
  under Tahoe, including an odd-sized RG16 texture, texture views, blits and the small-texture host fallback.

- The primary DisplayPort framebuffer can offer EDID modes larger than the firmware console using a separate scanout
  surface and the boot pipe’s Linux DML table. This requires a single connected display. A second display at attach
  keeps the boot framebuffer on its console-sized surface. Host tests cover QHD and UHD plane programming and restoration of a
  stretched 1080p console. On Tahoe with an RX 9070 XT and a single Alienware AW2724DM, OpenCore supplied a 1920×1080
  console and Displays switched the desktop to 2560×1440 at 60 Hz (59.950 Hz measured). Bounding offline head mappings
  kept the 128 MiB compute pool at VRAM+128 MiB. SDMA passed its write and fill tests, and WindowServer used Metal.

- The boot framebuffer serves up to four EDID blocks over DisplayPort. On the maintainer's Samsung 4K display, macOS
  received the full 384-byte EDID, including the DisplayID extension.

- **AMD's firmware comes from a submodule**: `lib/linux-firmware` (upstream linux-firmware, pinned at the commit the firmware
  shipped so far came from, sparse: only the amdgpu files the driver embeds and AMD's licence) replaces the download in
  `tools/build/fetch-firmware.sh`, which now sets the submodule up. The Navi 48 firmware is byte for byte what it was; builds now
  also carry the Navi 44 set (RX 9060 XT) wherever that was missing.
- **amdgpu's code is no longer copied into the repository**: the GFX 12 clear-state tables are compiled from the `lib/linux`
  submodule; `tools/build/fetch-linux.sh` sets it up (sparse, one commit deep), and `make` says so when it is missing.
- **MetalFX's spatial upscaler works on the card, as AMD FSR 1**: MetalFX's own came back empty on our device, so games that ask
  for it got no upscaling. Quake II's Metal port with `r_metalfx 1` draws its view at half size and FSR brings it to full size, in 8-bit
  and in HDR colour.
- **MetalFX's temporal upscaler works on the card, as AMD FSR 3.1**: MetalFX's own ran nothing on our device. Its temporal scaler is
  now FSR 3.1's upscaler from AMD's FidelityFX SDK (v1.1.4, a submodule), its passes built into the driver bundle. Quake II's Metal port
  with `r_metalfx 2` draws at half size and gets a full-size, temporally anti-aliased picture, about 2.4 ms a frame at 3200x1800,
  in 8-bit and HDR colour; MetalQuake's MetalFX presets work too. RDNA4Gadget's Tweaks tab has a switch for it ("MetalFX upscaling:
  AMD FSR", on by default). Building it needs glslang and spirv-cross (Homebrew).
- **GFXOFF, opt-in (`rdna4-gfxoff=1`)**: the graphics block is powered down whenever it has been unused for 100 ms and
  woken for the next job; everything the power-down loses (every compute queue, the graphics ring, the gfx command
  processor's state) is set up again at each wake. About 3 W less while the screen is still or the displays sleep (15 W with
  the displays asleep on the test machine); `sysctl debug.rdna4_gfxoff` counts the cycles. A boot after a GFXOFF boot no
  longer skips the driver when the power firmware does not answer early.
- **The memory clock scales again under the displays**: the driver no longer holds it at its top level with one display or a
  4K one beside a smaller one, only while a second 4K-class display is lit. Idle power on the test machine (4K + 1080p): 47 -> about
  21 W. `rdna4-uclk=<MHz>` holds a minimum as before.
- **OpenGL games run further ahead of the card**: an OpenGL app may queue up to 32 command buffers while it holds under 3000 driver
  buffers (4 before). OpenMW at Seyda Neen: 21 -> 25 fps; a dozen cell loads in a row with no allocation failures.
- **Command buffers report GPU start and end times** (`GPUStartTime`, `GPUEndTime`), so games' own frame timings work.
- **Fan Control** in RDNA4Gadget's new Fans tab: Auto (the card's own) or a custom five-point curve, zero RPM and its stop
  temperature, within the card's limits, through the SMU's OverDrive table as Linux's amdgpu sets it. The package's root job
  `org.rdna4.fan` applies the settings at once and at every boot, without a password; each Apply is one change on the card.
- **Super Resolution (AMD FSR 1)**: games that draw below the screen's resolution are upscaled on the card with FSR 1 and sharpened,
  instead of stretched; a render scale (Ultra Quality 77 % to Performance 50 %) makes games draw fewer pixels for more frames. Off by
  default: RDNA4Gadget's Tweaks tab.
- **Anti-Lag**: keeps a game's CPU at most one frame ahead of the card (Tweaks tab). Anti-Lag 2 for Vulkan games that build it in, through
  Mesa's Anti-Lag layer, which the package now installs.
- **Faster page-table updates when apps allocate memory**: a changed page of an app's sparse page tables is staged through the
  write-combined mapping (PR 26 by cosminolaru-collab). In the PR's Quick Look test, the driver's lock was held 84 µs instead of 855 µs
  per allocation.
- **Apps no longer fail now and then at the end of a frame**: the last draw's own fence could show 2 µs after the batch's, and the command
  buffer failed with "the last stream's fence reads 0" (MetalGraphicsPlayground's MSAA sample, about one drain in a thousand).
- **Cube and array textures with mip levels, layered render passes**: every level of a cube or 2D array is kept (only level 0 was),
  drawn into a face and level at a time, sampled at an explicit LOD and counted by `get_num_mip_levels`; mipmapped depth cubes as
  attachments; a vertex shader's `[[render_target_array_index]]` draws into that layer (all six cube faces went into the first). With these
  MetalGraphicsPlayground's image-based lighting works: all twelve of its samples now draw.
- **More Metal shaders translate**: depth sampling with a sampler declared in the shader, `reverse_bits`, a cube texture's size and
  mip count, and depth reads without a sampler; RG32Float and R32Sint textures; a pipeline with no format at a colour attachment the
  pass has draws without writing it there, as Metal does (it was refused: MetalQuake's 5000 refused draws a run). Four of
  MetalGraphicsPlayground's samples that were black now draw (shadow mapping, IZB shadows, the scene graph, post-processing's lighting).
- **3D apps much faster: render targets in VRAM, clears on the card**: MetalQuake at 4K went from about 18 to about 110 fps. Private
  render targets were in host memory and drawn over PCIe; clear colours no 32-bit fill makes (16-bit float targets) were cleared by the
  CPU every frame with the card idle.
- **Apps that use multisampling no longer hang the GPU**: a view of a multisampled texture had address 0, so a shader reading
  through it faulted and its draw hung the graphics ring (Chess, within a few launches; issue 23).
- **Closing an app holds the driver's lock for less time**: its page-table changes are published once instead of once per
  buffer (PR 25 by cosminolaru-collab). In the PR's host test, 562 buffers took 18 page copies instead of 562.
- **GPU sensors where macOS tools look**: temperature, hotspot, power, fan, clocks, load and VRAM in the accelerator's
  `PerformanceStatistics` (AMD Power Gadget shows the card's temperature and power with no change to it).
- **RDNA4Gadget**: a menu bar app for the card's readings, driver updates (a notification when a release is out), install and
  removal (`make gadget`). The installer puts `RDNA4Gadget.app` in /Applications (a choice of its own, on by default).
- **Resizable BAR**: works with OpenCore's `ResizeAppleGpuBars` at 10 (a 1 GiB VRAM BAR for macOS). macOS gives a larger BAR no
  address, which left no desktop; `efi.sh` now sets 10 when it is -1 or above 10, and the driver's log says what to change.
- **Settings that last**: the `rdna4-settings` NVRAM variable (`debug.rdna4_settings`) for six options, turned off after a boot
  that does not last.
- **OpenMW about 15 -> 24 fps**: GL command buffers end off the work queue, Apple's `fixIndexBuffer` jobs run on the CPU, GL's
  flush commits no longer wait for the work queue (at most 4 behind), buffer copies run on the graphics ring.
- **Vulkan apps survive a system sleep**: RADV sessions are kept with the rest of the runtime (their page tables and buffers are
  in the saved VRAM); each gets its address space back at the wake, and its calls during the sleep wait for the wake instead of
  failing (a refused submit froze vkcube). The VRAM saved at sleep goes to host memory in 64 MiB pieces: one 542 MiB buffer
  could not be had, and the wake then dropped every client, WindowServer's included.
- **OpenMW's shader water works**: GL programs are compiled with their pipeline's stage data, as Metal's own requests are; the GL
  state sent in its place was read as an offset and crashed Metal's compiler service. Identical render pipelines are now reused:
  Apple's GL renderer asked for its blits thousands of times, until allocations failed and it aborted.
- **GL apps run their compute work on the graphics ring**: Apple's renderer runs a kernel per draw, and each was a round trip through
  the kext. OpenMW draws about twice as much (57k to 110k draws in 5 s). A dispatch on the ring waits for its kernel
  (`CS_PARTIAL_FLUSH`). `RDNA4_RINGDISPATCH=0` turns it off for a process.
- **OpenMW no longer hangs the GPU**: in about one launch in three its displays froze until a restart. A fragment shader whose wave
  had all its pixels discarded could export `done` twice, an illegal instruction that stops the wave for good. Every discard now
  comes before the shader's one final export.
- **No more black boxes in OpenMW's menus**: the pool of freed buffers is limited to 1024. Without a limit on their number it could use
  up the app's kext buffers, and new textures were refused.
- **OpenMW runs about half again as fast** (about 10 to 15 fps at one spot in Seyda Neen): a GL app's draws into one target now
  overlap on the card. Each used to wait for everything before it and flush the colour and depth caches behind it; now the end of
  the run flushes them. Apple's per-draw index job stays inside the run when its memory is none the run has used, and finding a
  draw's registers no longer walks its stream 60 times. `RDNA4_OVERLAP=0` turns the overlap off for a process.
- **No accelerator without what it needs**: a boot whose compute runtime does not come up (`rdna4-compute` below 6, a kext built without
  firmware, a failed bring-up, or the recovery boot after one that died)
  or without the Metal driver bundle (the macOS installer, Recovery) now stays on the plain framebuffers and says why in the log.
  WindowServer used to be sent to a device it could not open.
- **A GPU hang's log says who and where**: each stuck shader wave's line names its process, and each pipeline's first draw logs its
  code addresses, so a stuck program counter maps to a shader. The diagnostic boot-arg `rdna4-ih=1` also logs the address of a real GPU
  page fault. It is for diagnosis only: with it, a faulted compute job ends by timeout instead of being stopped early.
- **No more Metal aborts from precompiled archives**: Metal asserts when it loads a file-backed binary archive on a device with no target
  architecture, which crashed `iconservicesagent` and the Dock's extra on Tahoe 26.7.3. The driver now returns an error for such an
  archive and RenderBox carries on without it. From cosminolaru-collab's patch in issue 23.
- **The "looks like" sizes are back on the native desktop**: Displays offers 2048x1152 to 3360x1890 on a 4K display again. macOS draws in
  twice that size, the card scales each frame down to the display's largest mode, and the framebuffer's memory for such a mode is host
  memory (up to 97 MiB, wired from the first scaled switch to the next boot), as VRAM's CPU-visible part has no room for it. The pointer
  lands in the right place but is drawn at its unscaled size. `rdna4-pvscaled=0` turns these modes off.
- **A script for the OpenCore side of the install** (`tools/package/efi.sh`): `check`, `install` and `remove`. It backs up
  `config.plist` and the kext, adds the kext after Lilu, turns off drivers that claim the card, cleans old boot-args, lists
  `boot-args` under `NVRAM → Delete`, and `remove` restores the backup byte for byte. Tested against sample configs, not yet on a real EFI.
- **Licences**: the kext and driver bundle now carry the licence texts of what they contain (Lilu, MacKernelSDK, amdgpu, Mesa, LLVM,
  Navi48-MacOS); earlier releases carried only AMD's firmware licence. The README has the OpenCore settings in one table.

## 0.4.0 (2026-11-22)

**In short** (all on the RX 9070 XT, macOS Tahoe 26.6.2; the sections below and the commits have the details)
- **The native desktop is the default**: WindowServer composes on the driver's own Metal device, through the driver's own
  accelerator (an `IOGraphicsAccelerator2` derived at run time), its display pipes and a hardware cursor on both displays; not
  Apple's paravirtual GPU any more (`rdna4-accel=0 rdna4-pvgpu=1` brings that back). No boot-args are needed: the options the
  accelerated desktop needs are built in (`src/trial.cpp`). Updating from 0.3.3: README, "Updating from 0.3.3".
- **OpenGL on the native device** (Apple's GL-on-Metal renderer, `rdna4-accelgl`, on by default): kitty, Sublime Text, Mixxx.
- **Apps and games on the native device**: Safari and Chrome (WebGL), Maps, iTerm2/Metalterm, App Store and Finder icons, System
  Settings' Displays pane, the Dock and Liquid Glass; vkQuake through MoltenVK (argument buffers); MetalQuake and Quake II
  (BeauBender's `ref_metal`) with ray-traced shadows and effects (instance acceleration structures, ray queries in shaders, up to
  128 textures through handles); Daggerfall Unity and OpenMW (shadow maps, depth-only passes, several colour attachments, BC
  textures, depth views); plugin windows in Logic, Ableton Live 12 (Waves) and Cubase 11 (older AIR forms the translator now reads).
- **Vulkan**: RADV in windows on the accelerated desktop (`VK_EXT_metal_surface`), three RADV clients at a time.
- **One installer**: `AMDRadeonRDNA4-0.4.0.pkg` installs one driver bundle, `AMDRadeonRDNA4MTLDriver.bundle` (the Metal driver,
  `librdna4`, RADV, the shader translator and the helpers inside), its daemons and `rdna4-run`; it replaces 0.3's scripts.
- **System sleep on the native desktop**: both displays and the session come back (the runtime's clients and their VRAM kept
  across the sleep), about 30 s from Sleep to S3.
- **Navi 44 (RX 9060 XT)**: matched and given its firmware set; not run on a card.

**Navi 44 (RX 9060 XT), a first step: not run on a card**
- One kext for both chips: it carries the Navi 48 firmware set and the Navi 44 one (PSP 14.0.2, SMU 14.0.2, SDMA 7.0.0, GC 12.0.0),
  each when its files are in `firmware/amdgpu/`, and takes the set of the GC version the card's IP discovery table gives
  (`src/fwset.hpp`), as amdgpu names its files. `tools/build/fetch-firmware.sh` fetches both.
- The card is matched (`1002:7590`) and named, and a code object built for gfx1200 is taken as one built for gfx1201 is: LLVM 23
  gives every kernel in `src/shaders/` the same code for both.
- Host test (`make test`): the Navi 44 set goes through the firmware parsers (its sOS package has 9 parts, no RAS driver and no RL,
  where Navi 48's has 11; the same 19 images for the RLC autoload). The IP versions are from an RX 9060 XT 16 GB under Linux.
- On an RX 9060 XT under Linux (Gigabyte, 2026-11-21): `make test ROM=` passes on its VBIOS and IP discovery table (two DisplayPort
  paths and one HDMI); the IP register bases and `GB_ADDR_CONFIG` are the RX 9070 XT's, and 36 of the 37 GC registers of
  `src/linuxref.hpp` read the same; `tools/linux/linux-replay/run.sh` draws the kext's triangle through amdgpu, 8192 px in all
  seven variants, and the G4 colour triangle (`REPLAY_DRAW=col`) is right there too: 8192 px, every channel within 0.50 of the
  barycentric colour, centroid `0xff555654`, the RX 9070 XT's figures.
- The emulator can be an RX 9060 XT (`chip=navi44`) and can refuse a blob that is not from the chip's firmware set (`fwdir=`),
  `docs/emu-linux.md`. Emulated boots 1, 3 and 8 with that card's VBIOS give the RX 9070 XT's rows.
- The emulator draws the colour triangle (the attribute-ring path: `buffer_store_b128`, `ds_param_load`, `v_interp`) and its SMU's
  activity and power follow the model's state, so `gfx-col`, `gfx-app-tricol` and `post-idle` are no longer FAIL by construction:
  boots 3 and 8 have no FAIL row. Written from Mesa and `docs/g4-colour.md`, not from a card (`docs/emu-linux.md`).
- `tools/linux/linux-capture.sh` must not be run on an RX 9060 XT: the machine froze on its register sweep, and again when the
  same list was read one register at a time, at the read of `ODM_MEM_PWR_CTRL2` (`docs/emu-linux.md`).
- Not looked at: the display paths of a Navi 44 board driven on a card (the second display's sequences are the RX 9070 XT's), power
  management, the paravirtual GPU on two shader engines.

**Native Metal (spike, `docs/native-metal-spike.md`)**
- Apps, not only root: `rdna4-client-policy=local` lets the logged-in user open the kext's runtime client, only in a GPU address
  space of its own and only with what a graphics client needs (no display, sensors, sleep test or quiesce). Card (Tahoe 26.6.2,
  2026-11-19): the native device's compute, render and ray-query checks pass as a normal user; `rdna4-run sensors` is refused.
- Libraries from Metal source on the native device: Metal's own compiler makes them, and the device translates their AIR. Card
  (2026-11-19): `mtlprobe nativesrc` compiles a kernel from source and runs it, all right.
- On the screen: an app's window drawn by the native device through `CAMetalLayer`. The kext maps an app's own memory (its
  IOSurfaces, `newBufferWithBytesNoCopy:`) into its GPU address space (`rdna4_import_host`). Card (2026-11-19): `mtlprobe
  nativewin` draws a window at 60 frames a second, composited by WindowServer beside the rest of the desktop.
- 3D on the native device: depth buffers and the depth test, textures and samplers in shaders, indexed and instanced draws.
  Card (2026-11-19): `mtlprobe nativespin` shows nine lit, textured, depth-tested cubes in a window at 1920x1200 and 60 frames
  a second.
- A real queue on the native device: `commit` returns at once, command buffers complete in order on a work thread, draws go out
  without waiting for each other, and a blit encoder. Card (2026-11-19): four command buffers in flight complete in order and right,
  1000 draws in one command buffer at 64 us each, `nativespin` still at 60 frames a second.
- WindowServer on the native device (`rdna4-nativews=3`, Tahoe): both displays' menu bars show the app's menus; command buffers
  run in enqueue order (no more flashing or stale parts of windows); no more logouts to the login window (a texture leak and
  shaders that did not translate aborted WindowServer); about 3.5x the frames a second while windows move (draws written in
  place, a draw's own target copied on the card). Card (2026-11-20): 11 apps open, windows moved on both displays, no crash.
- Native WindowServer: no more torn frames while a window moves (a command buffer counts as scheduled once its draws are done);
  draws that read their own target copy only the rows they cover (the translator records the textures a shader uses and a
  matrix-times-attribute vertex position), and the wallpaper's video frame is no longer copied on the CPU every frame.
- Native WindowServer: a moving window's display at about 59 frames a second, not 30: IOSurface imports kept and shared between the
  textures made of them every frame, and freed host memory reused (each import, allocation and free was a kext call of about 1 ms).
- Native WindowServer: render-pass clears filled on the card in order with the draws, not by the CPU after waiting for all of them.
- Native WindowServer, `rdna4-nativeheld=1` (off by default): the displays' frames drawn in VRAM and presented from there (new runtime
  call `PresentSource`, WindowServer only); with many apps open a moving window's display 74 % -> 98 % of frames on time.
- Smoother cursor and frame pacing: a client's wait for its gfx fence no longer holds the runtime's lock while it polls, and the
  paravirtual host keeps moving the cursor and raising VBL events while it waits for the card (VBLs 2 ms or more late 15 -> 1 in 5 s).
- Native WindowServer: its main thread no longer waits for the card to finish each frame (a command buffer is scheduled once its draws
  are on the ring; 128 draw slots; the runtime takes 128 gfx submissions in flight), and its draws go onto the ring 32 at a time in one
  submit, not one kext call each.
- Native Metal for apps: `debug.rdna4_nativeapps` / `rdna4-nativeapps` name processes that get the native device besides WindowServer
  (Safari runs on it); sandboxed apps reach the runtime through the paravirtual accelerator; WebKit's GPU process gets Apple's Metal
  plug-in again (it had none since the native desktop: the plug-in name is now answered per process).
- Stencil and multisampling on the native device (ported from the paravirtual host): Depth32Float_Stencil8 and Stencil8
  attachments, front and back stencil states and references, depth and stencil clears as fills on the card, 2x and 4x colour and
  depth-stencil textures drawn with all their samples and resolved on the card (sRGB in linear light). Card (2026-11-20): `mtlprobe
  nativestencil` passes stencil, depth and resolve at 1x and 4x; Maps runs on the native device (`Safari,Maps`), its map, labels and
  pins as on Apple's paravirtual path.
- The paravirtual host opens the runtime from its tick (from a draw, IOLog ran the timer thread's stack out: a double fault).
- System sleep on the native desktop keeps the session: the runtime's clients, buffers, programs and page tables are kept, their
  VRAM copied to host memory before the card loses its power and back after the wake; calls during the sleep wait instead of
  failing. Before, WindowServer aborted at every sleep (the login window came back). `rdna4-sleepkeep=0` discards as before.
  Card (Tahoe 26.6.2, 2026-11-22): 19 clients, 325 MiB saved in 90 ms and restored in 37 ms, WindowServer and the session kept
  through two sleeps. Vulkan apps (`N48N`) still lose their session.
- System sleep on the native desktop in about 30 s, not two minutes: the framebuffers hidden from WindowServer are marked up for it
  in their IOGraphics controller, which otherwise held back the sleep's notification (WindowServer's 30 s ack, then a 90 s
  IOGraphics wait). Card (2026-11-22): S3 0.8 s after the runtime's quiesce; the 30 s left is `wifip2pd`'s own timeout.
- README: what to remove from the boot-args when updating from 0.3.3.
- The display pipes take WindowServer's frames while a display sleeps (dropped; the family answered "offline" to each, about 1.4
  failed submissions a second).
- After a sleep, a main display at another mode than the boot one (2560x1440) comes back, and so does the second one.
- `rdna4-pvgl` is off by default: OpenGL runs on the native accelerator (`rdna4-accelgl`); `rdna4-pvgl=1` for the paravirtual GPU.

## 0.3.3 (2026-11-19)

**Metal (`make PVGPU=1`)**
- Sublime Text draws (through OpenGL on Metal, `AppleMetalOpenGLRenderer`). Its window stayed black: its draws read
  their data from GL buffer textures, Metal texture buffers of 24576 RGBA32Float texels, wider than a T# holds (16384),
  and were refused. Such a row is now given as rows of 16384 texels, which the translator's texture-buffer reads index
  (x % 16384, x / 16384). Then its text came out as solid blocks: it blends subpixel text with dual-source blending
  (`Source1Color`), and the shader's second output (`[[color(0), index(1)]]`) replaced its colour. Both now go to the
  dual-source export targets, swizzled across lanes as gfx11+ wants (Mesa's), with the registers RADV sets for it
  (`SPI_SHADER_COL_FORMAT` and `CB_SHADER_MASK` for both, `DISABLE_DUAL_QUAD`, no SX blend optimisation). Without the
  second source's channels in `CB_SHADER_MASK`, every pixel at an even x was blended twice, the second time with its
  neighbour's values: subpixel text on a 1x display (the Lenovo) looked coarse, in Sublime Text and elsewhere.
  `mtlprobe dualsrc` checks every pixel of a dual-source draw. Card (Tahoe 26.6.2, 2026-11-19): Sublime Text readable,
  `mtlprobe dualsrc` and `mtlprobe all` pass.
- `debug.rdna4_pvframeport` plus 256: `debug.rdna4_pvframe` grabs the frame at full size (to look at single pixels).

## 0.3.2 (2026-11-19)

**Metal (`make PVGPU=1`)**
- RGBA8 IOSurfaces as colour attachments (only BGRA8 ones before): WindowServer renders an inactive window's material into
  one, and Safari's Downloads popover with another app in front kept an empty background, its text drawn over itself.
  Card (Tahoe 26.6.2, 2026-11-18): the popover's background stays.
- Viewports in fractions of a pixel set exactly (to 1/256 pixel), no longer rounded to whole pixels (up to half a pixel off):
  vkQuake through MoltenVK draws thousands of them. Card (2026-11-19): 7890 in a timedemo, 43.4 fps as before.
- A draw that samples a texture an earlier draw in the same batch drew into waits for it first (an idle barrier, the
  shader caches dropped): Tahoe's glass reads the display's frame around the pointer just after drawing into it, and
  read pixels from before those draws, blocks of old screen content flickering in Safari's tab bar while the pointer
  moved near it. Card (2026-11-18): the blocks are gone; about 660 draws a second take the barrier, vkQuake's timedemo
  unchanged (41.7-43.9 fps). The edges of a box around the pointer that were left went with the hardware cursor
  (below).

**Cursor**
- A hardware cursor for the paravirtual displays (on in `PVGPU=1` builds, `rdna4-pvcursor=0` turns it off): WindowServer's pointer
  image goes onto each display's cursor plane, and WindowServer stops redrawing the rectangle around the pointer as it
  moves (the lines along a box around the pointer over Tahoe's glass in Safari). HiDPI displays too: the host announces
  a 128-pixel cursor and crops each image to what it covers, as DCN 4.01's plane holds 64x64. Card (2026-11-19):
  WindowServer reports a hardware cursor, with a HiDPI and a 1x display, and moving the pointer no longer makes it
  redraw (about 15 frames in 5 s instead of about 250); one arrow on each display, and the box in Safari is gone.

**Native Metal (spike, `docs/native-metal-spike.md`)**
- First step towards our own Metal driver beside the paravirtual one (needed for ray tracing, which the paravirtual route
  cannot carry). `sudo sysctl debug.rdna4_nativemtl=1` publishes an `IOAccelerator` service
  naming our bundle (`tools/metal/native/`, installed into `/Library/GPUBundles`), and Metal loads it: its device class
  only has to be a `_MTLDevice`, not speak Apple's private accelerator protocol. The device exists only in processes
  started with `RDNA4_NATIVE_MTL=1`. Card (Tahoe 26.6.2, 2026-11-19): `mtlprobe devices` lists it beside the paravirtual
  device.
- The native device computes: buffers, metallib libraries, compute pipelines (the AIR translator in file mode) and command
  buffers run through the kext's runtime client (root only for now). Card (2026-11-19): `mtlprobe native` runs two
  dispatches (an add, then a scale by a `setBytes` constant) over 1000 floats, all right.
- The native device renders: 2D RGBA8 / BGRA8 textures, render pipelines (vertex and fragment functions through the
  translator) and render passes whose draws go to the card as the device's own gfx IBs, built as the paravirtual host
  builds its draws. Card (2026-11-19): `mtlprobe native` draws the kext's colour triangle into a cleared texture,
  8192 pixels, colours within half a step.
- Ray tracing on the native device: acceleration structures of triangles (a BVH the CPU builds, in a format of the
  device's own) and ray queries in kernels (`intersector<triangle_data>`), which the translator turns into a stackless
  traversal it links in (`tools/metal/m3/rtlib.c`). The paravirtual GPU has no way to build them. Card (2026-11-19):
  1024 rays against 300 triangles, every hit the same as the CPU's.

## 0.3.1 (2026-11-18)

**Cards**
- The RX 9070 GRE (device 0x7550, PCI revision 0xC2) is told apart: System Report and ioreg name it "AMD Radeon RX
  9070 GRE", and the fake paravirtual GPU reports its 48 compute units (`src/sku.hpp`). It is the same Navi 48 with
  12 GB on a 192-bit bus; the VRAM size, shader engines, display paths and the compute pool's place are read from the
  card, and a second-display plan whose link the VBIOS does not have is refused. The revision is from a driver
  database's hardware IDs, not from a card: not run on one yet.

**Metal (`make PVGPU=1`)**
- Vulkan games through MoltenVK (vkQuake). MoltenVK aborted at start: it makes a Metal argument encoder, which Apple's
  x86 paravirtual Metal driver does not have (`newIndirectArgumentEncoderWithLayout:` calls `abort()`), and Metal
  reports argument buffers on every device. `userspace/moltenvk/install.sh` sets `MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS=0`
  in the login session (a LaunchAgent), so apps started from the Finder have it. What its shaders and draws needed:
  - buffers 28-30 (MoltenVK's push constants at 28, its vertex buffers from 30 down), past the stage tables;
  - local arrays indexed at run time made into selects (a matrix's column, padded float3s), also in compute kernels,
    which are refused if they still need scratch; threadgroup variables' initial values dropped;
  - `[[sample_id]]` read as 0, `[[sample_mask]]` 0 discarding the pixel, `get_sample_position` the pixel's centre,
    integer `texture2d_ms` reads; the layer a vertex shader writes dropped (MoltenVK's layered blit);
  - viewports in fractions of a pixel rounded to whole ones, draw 0x005's primitive type read as 16 bits (vkQuake's
    carry 0x0004 or 0x010a above it);
  - depth textures (`Depth32Float`, `Depth32Float_Stencil8`) sampled from the card's depth buffer, which is kept by
    the texture a pass's view is of, and made with the pass's clear when no draw has used it yet;
  - its world: compute kernels with up to 31 buffers (8 before) and with arrays of textures (with the first
    descriptor's address in their place, the lightmap kernel hung the compute queue), texture atomics (the depth
    pyramid), texture-buffer reads; indirect indexed draws (0x011), their arguments read once the culling kernels
    that write them are done; resolves set at a pass's end (`setColorStoreAction`, how MoltenVK ends its passes),
    RGB10A2 samples resolved in their own format.
  Card (Tahoe 26.6.2, 2026-11-18): vkQuake started from the Finder plays, its world in the right colours; no draw
  left unrun but the culled ones. Not measured: its frame rate (each indirect draw waits for the card; the depth
  pyramid takes about 22 ms). Failed libraries are now kept in `/var/db/rdna4-air2amdgpu/failed` for translating
  them again by hand.
- Faster 3D: vkQuake's `timedemo demo1` at 4K, 30.0 frames a second with vsync and 41.8 without, now 43.7 and 43.5.
  An indirect draw waits for the card only when a pending dispatch writes its arguments (it waited at each: 2200 of
  the host's 2700 waits in 5 s); clears of buffers on the card (depth, multisampled colour) are drawn by the colour
  block as one linear R32Uint image between idle barriers, not filled by CP DMA (681 ms of each 5 s on the card, now
  211 ms; 37-39 frames a second for 41 with only this changed); the waits for a kernel poll for 20 ms before they
  sleep (2 ms before; 42.0 for 43.5). Left: the depth-pyramid kernel takes 8 ms a frame on the card (its mip
  textures are in the Mac's memory).
- A shadow of an IOSurface kept on the card is refreshed from the card copy, not from its memory (it had the pixels
  from before the draws). Safari's hovered tab still flickers (vertical lines).
- The blend colour on BGRA8 targets: drawn with the colour block's channel swap (`COMP_SWAP ALT`, how the host draws
  them in place and held since 2026-10), green took the alpha blend constant; no order of the `CB_BLEND_*` registers
  fixes it (green and alpha both read alpha's). A draw whose colour factors use the blend colour, with green and alpha
  differing, is now staged and swapped by the CPU. Card (Tahoe 26.6.2, 2026-11-17): `mtlprobe blendx` 0 of 16 channels
  off (2 before), `mtlprobe all` passes.
- RG16Uint render targets (WindowServer's `brim_init_lpf` and `brim_jump_lpf` at 4K, about 7000 draws not run in a
  session with a full-screen game before): 16_16 UINT, its clears as two 16-bit halves.

## 0.3.0 (2026-11-17)

**Displays**
- The display microcontroller can run the kext's own firmware (`rdna4-dmubload=1`): the first part of lighting the
  displays when nothing set them up (after a power loss, what system sleep waits for). After the PSP stage the PSP
  loads linux-firmware's `dcn_4_0_1_dmcub.bin` (0x0a005000), the GOP's firmware is stopped and the controller started
  on the new one with its windows in the compute pool, as amdgpu does at load (`src/dmubload.cpp`).
  `tools/gen/pipegen/dmubgen.sh` runs Linux's own DMUB code on the host and `make test` holds the kext's 101 register
  steps against it. The kext finds the command inbox from `DMCUB_INBOX1_BASE_ADDRESS` in whichever region holds it
  (the GOP's firmware: REGION4; Linux's: window 4); with REGION4 alone the new firmware read empty commands. With the
  boot-arg the firmware's trace is logged after each command. Card (Tahoe 26.6.2, 2026-11-14): the firmware comes up
  in 6 ms, the second display's mode switches go through it (1680x1050 measured 59.885 Hz, 1080p 60.003 Hz).
- The display hardware started from nothing, as Linux's dcn401_init_hw does it (`rdna4-dcninit=1`, a test on a warm
  card): the second part of lighting the displays when nothing set them up. `tools/gen/pipegen/run.sh <linux> init`
  runs Linux's own code on hardware with nothing running (all pipes and DIGs off) and records 168 steps
  (`src/dcn_init_linux.inc`: DCCG stream clocks off, the link encoders' AUX, plane power gating, every pipe blanked
  and gated, the DSCs, clock gating, the HPO block, the watermark sets as copies, the CRB). The test takes the
  GOP's DisplayPort boot display down (its link, then its timing generator as `optc401_disable_crtc` stops one),
  runs them, and lights pipe 0 again from a new Linux-generated table (`pipe2_linux_p0_dp1_uhd.inc`) with the
  kext's own link training; the second display then lights next to it as on every boot. The scanout address is
  computed (the MM hub's VRAM base plus the console's offset, as amdgpu addresses a buffer; the test requires it to
  equal the GOP's), and a pipe lit with nothing beside it leaves its VM aperture as the hardware has it, as amdgpu
  does on a discrete card (the second pipes go on copying it from the lit pipe). Still from the GOP: the clocks it starts
  from. Card (Tahoe 26.6.2, 2026-11-15): the Samsung down and back in 0.35 s, its link trained in
  one attempt (4 lanes HBR2), 60.001 Hz; the HDMI display lit after it at 60.002 Hz; desktop up. With the computed
  address and no aperture copies (2026-11-15, two boots): the same, 60.001 and 59.998 Hz.
- The test also stops the DCHUB global timer and starts it again as after a power loss: nothing else would, since
  Linux only reads it on DCN 4 (and requires it running) and the VBIOS's asic_init touches no display register (it
  waits for the PSP and the SMU). Its divider follows DC's rule from the VBIOS's display reference clock (`dce_info`,
  100 MHz: 2, a 50 MHz hub clock), set as `dcn10_hubbub_global_timer_enable` sets it. The kext's list of VBIOS data
  tables was one off from `dce_info` on (unused until now). Card (2026-11-15): the GOP's 0x00001002 stopped and
  started again as 0x00001002, the Samsung lit again at 59.996 Hz, the HDMI display at 60.004 Hz.
- The test now runs in a cold start's order: once the kext's DMUB firmware runs and the display clocks are raised
  (when the SMU is up, `deviceSmuReady`), where it ran before both on the GOP's firmware and clocks. The extra
  displays are lit by then: each is put to sleep by its table, its timing generator stopped as Linux stops one
  (pipegen records `optc401_disable_crtc` for all four OTGs now), an HDMI one's link then taken off as Linux's
  warm-card init does (`dce110_power_down`: the transmitter disable; the DIG back end as `releaseBootPipe` takes it),
  and after the boot display each is lit again by its own plan. The order matters: an HDMI timing generator runs on
  its link's clock and does not stop with the transmitter off. Card (2026-11-15): the Samsung lit again at
  59.996 Hz on the kext's DMUB firmware and clocks, the HDMI display at 59.998 Hz; no step timed out.
- A DisplayPort boot display's EDID blocks past the first extension are read (the E-DDC segment pointer first, as
  Linux's `drm_do_probe_ddc_edid` writes it) and logged with their DisplayID timings (Type I and VII, as Linux reads
  them); macOS's EDID and the modes stay the first two blocks. Card (2026-11-15): the Samsung's block 2 is DisplayID
  with 3840x2160@120 and @144, 2560x1440@144 (604.25 MHz) and 1920x1080@144. The same boot, the Lenovo through a
  passive DP-to-HDMI cable (DP++ type 1, 165 MHz) on the second DisplayPort connector: lit from its HDMI table,
  taken down and lit again by the cold-start test.
- A DisplayPort boot display takes modes above the pixel clock it booted with, up to what its trained link carries
  at 8 bpc and the DISPCLK the kext holds (650 MHz), with its DisplayID timings in the mode table; the stream is
  retimed on the link as it is (not retrained), above the boot clock only once the kext's clocks are raised.
  `rdna4-pvfast=1` gives the paravirtual displays the fastest refresh of each size for the boot display (macOS
  picks a size there, not a refresh). Card (2026-11-15, the Samsung booted by the GOP at 3840x2160@30, 297 MHz):
  2560x1440@120 (497.75 MHz) measured 120.003 Hz, then 3840x2160@60 (533.25 MHz) measured 59.994 Hz.
- System sleep is on by default (2026-11-15): `rdna4-syssleep=0` turns it off (macOS then refuses it, as before);
  off in VM test builds. It ran on the card with one and with two displays, the desktop back each time
  (`RDNA4Device::systemSleepWanted`, read by the device's sleep notifiers and the plugin's power routes).
- System sleep (`rdna4-syssleep=1`, roadmap item 5, stage 1): IONDRVFramebuffer refuses it for any framebuffer on
  IOBootNDRV, which ours always are (its `initForPM` sets `kIOPMPreventSystemSleep` in the power states it registers;
  IONDRVSupport of Tahoe 26.6.2, disassembled). The kext routes `IOService::registerPowerDriver` and takes that flag
  out for its own framebuffers, and logs the power calls they get. Card (2026-11-15): the machine sleeps (Sleep from
  the Apple menu, then 30 s without input) and wakes on a key; after the wake the card reads 0xffffffff, a
  framebuffer's wake times out after 45 s and the displays stay dark: bringing the card back is stage 2.
  Stage 2: the card's PCI state is logged at sleep and wake (it wakes at its power-on defaults, then answers unposted
  once macOS has restored its config space); without `rdna4-pm` (which stalls the sleep) the runtime is quiesced at
  the sleep notice and brought up again once the card's PCI device has powered on, the PSP, SMU, DMUB and clocks
  from nothing, and the cold start relights the displays from the GOP's state kept at boot. After a power loss the
  DisplayPort pads are out of AUX mode: the cold start puts them back, as Linux does for every AUX transfer. Card
  (2026-11-15): after a real sleep both displays lit again (DP trained at the first attempt, 60.002 Hz; HDMI on);
  VRAM does not survive the sleep; the desktop stays black: the paravirtual GPU's host still holds the runtime's old
  objects.
- The desktop back after a real system sleep (`rdna4-syssleep=1`): at the sleep request, while the card still takes
  submissions, the paravirtual GPU's host writes back what lives only in VRAM (held render targets, the surfaces kept on
  the card), then gives back everything it holds of the runtime and forgets the work in flight; it opens the runtime
  again once the wake has rebuilt it (`rtGeneration`). Card-verified 2026-11-15: the desktop comes back as it was on both
  displays (without the write-back, the DP display kept a black overlay until things were drawn again). The wake still
  takes about 95 s before the desktop shows (IONDRVFramebuffer's 45 s waits).
- Sleep and wake without IOGraphics' timeouts (`rdna4-syssleep=1`, IOGraphicsFamily routes in `src/plugin.cpp`,
  Tahoe 26.6.2 offsets, card-verified 2026-11-15): the wake shows the desktop within seconds instead of about 95 s, and
  the sleep no longer waits 90 s before the system powers down. Found with a trace of IOFramebuffer's power path:
  - On a board that names the GPU `VGA` (this one since the rebuild) IONDRVSupport's expander wraps our head nubs again,
    so six framebuffers shared three `IOFBDependentIndex` slots, and the controller's table, walked as a list that ends
    at the first empty slot, left some framebuffers without their power changes: a 45 s timeout each, at boot, sleep
    and wake. Each of our framebuffers now opens into its controller's first free slot, and one whose open fails leaves
    the table again.
  - The controller's state is cached, and a framebuffer without a WindowServer port (ours, hidden behind the
    paravirtual displays) never marked it: the sleep waited for a server that looked on (`gIOGNotifyTO`, 90 s). The
    controller is now marked after each notification, and our framebuffers' "not up for WindowServer" bits cleared.
  - In a dark wake (a key press wakes this board through GPE 8) the card powers on before
    `kIOMessageSystemWillPowerOn`: the card is now known to have lost its power when its PCI device powers on, so the
    displays are lit again.
  - A dark wake deadlocked WindowServer on the paravirtual framebuffer (`_extEntry` waiting for it to be on) until the
    watchdog panicked; it is now let through, and given its wake (`handleEvent(4)`) so its display pipe takes frames
    again ("Fallback GPU Display Pipe transaction submission failed" before).
  - The paravirtual framebuffer joined the power tree without power states, so its display could never sleep and
    WindowServer held back its answer to every system sleep for 30 s ("WindowServer timed out(30000 ms)"). It is now
    given the two states a framebuffer has, acknowledged at once (with IOFramebuffer's power work, one of two
    paravirtual framebuffers waited 45 s at each change); the system then sleeps about 2 s after macOS's own 30 s
    display-off step.
  - A second DisplayPort display after the wake: a power loss leaves its DDC pads in I2C mode, so no AUX transaction
    got a reply and its link did not train; set to AUX mode before it is lit again, as the boot display's.
  Card-verified 2026-11-15 with two DisplayPort displays: about 34 s from Sleep to off, both displays and the desktop
  back about 2 s after a key press (an `SSDT-USBW` for this board in the rig's OpenCore config, on GPE 8 where the
  key press wakes it, makes it a full wake; with USBWakeFixup).
- Two DisplayPort displays from boot (`rdna4-head2dp=1`, card-verified 2026-11-15: Odyssey G70D at 3840x2160 and a
  Lenovo G25-10 at 1920x1080 on a second DP port, link trained at the first attempt, 60.002 Hz, desktop on both). With
  the second one plugged in at boot the boot hung in the cold start (`rdna4-dcninit=1`): taking the extra DP pipe down
  ran its recorded sleep sequence, never run on the card before, and the next register access hung the machine. A warm
  boot with a lit DP extra pipe now leaves the cold start out (the boot display keeps the GOP's set-up); after a power
  loss such a pipe is only marked dark and lit again. Found with NVRAM breadcrumbs through `smuReady` and the cold
  start (`RDNA4Device::breadcrumb`, with the running timing generators), read back from Windows when macOS would not
  boot.
- A second DisplayPort display's own sleep (2026-11-16): DMUB's transmitter disable for link 1 stopped the whole card a
  fraction of a second after it ran (every register 0xffffffff, then a hard hang; the same command on link 0 is fine).
  It is left out on DisplayPort links other than 0 (`src/pipe2.cpp`, cause unknown): the rest of the sleep runs (stream
  blanked, sink in D3, stream encoder and its symbol clock off) and the wake trains the link again on the transmitter
  that was left on. The cold start now takes such a pipe down too (with its link encoder off) instead of leaving the
  cold start out. Found with `debug.rdna4_head2sleep` (1 sleeps the second display's pipe, 2 wakes it, each register
  step logged and left as an NVRAM breadcrumb, the run stopped when the card no longer answers). Card-verified: both
  DisplayPort displays through the cold start at boot, the second's sleep and wake.
- A real cold start (`rdna4-coldboot=1`): at boot, once the kext has read what the GOP left (the pipes, EDIDs, the
  boot link, the scanout address, the DCHUB timer), the card is reset as Linux resets it on this SMU (mode 1 through
  the SMU's debug mailbox, `amdgpu_device_mode1_reset`), its PCI config space (BARs, Resizable BAR) restored and the
  VBIOS's asic_init done (decoded: the PSP's mailbox ready at once, two registers). The PSP, the SMU and the kext's
  DMUB firmware come up as on every boot, then the cold start lights the displays; the extra displays are lit
  after it and only then set up as lit heads. Found on the card: VRAM survives a mode-1 reset, the timing generators
  keep running with their links dark. `rdna4-coldprobe=1` logs what the reset depends on and adds
  `sysctl debug.rdna4_coldreset=1`, the reset alone at run time (the GPU work running then hangs the machine).
  Card (Tahoe 26.6.2, 2026-11-15): both displays (DP 3840x2160 at 59.995 Hz, HDMI 1920x1080 at 59.997 Hz) and the
  desktop after the reset.
- The boot DisplayPort display's mode switches take the plane's request timing (HUBP DLG/TTU, DET) from Linux's DML
  for the mode, from pipe 0's table as the second pipes take theirs; before, every mode ran on the GOP's boot mode's,
  and 2560x1440@120 underflowed on the 4K mode's (its lines are delivered in 5.5 us, not 7.5). pipegen records the
  Samsung's fast modes for that table alone (`modes-boot-dp.txt`: 2560x1440 and 1920x1080 at 120 and 144 Hz); a
  mode without Linux's values that has to deliver its lines faster than the plane's are set for is refused.
  Card (2026-11-15): 2560x1440@120 in 112 steps, 120.018 Hz, no underflows; 2560x1440@144 (604.25 MHz, above the
  533.25 MHz boot mode) measured 143.999 Hz, no underflows, no glitches.
- Under the paravirtual displays the boot display goes to the mode macOS was given for its size at the first frame,
  also when the size is the one it runs (`PvScanout::wantsMode`): the GOP once lit the Samsung at 3840x2160@30 while
  macOS was told 60 Hz, and it stayed at 30 Hz until a switch to another size. Card (2026-11-15): a boot the GOP lit at
  60 Hz switches nothing; with the Samsung put into 2560x1440@60 behind macOS's back (a test-only sysctl), the next
  frame took it back to macOS's 2560x1440@120 (119.996 Hz).
- The extra displays' pipe selection is held under one lock from selection through use: the hot-plug poll, macOS's
  mode switches (paravirtual host thread or NDRV) and the heads' start-up selected pipes under one another (card
  2026-11-14: a switch logged another slot's empty mode). Card (2026-11-14): six switches of the HDMI display, each
  logged and measured as asked (1024x768, 1280x1024, 1920x1080).

**Metal (`make PVGPU=1`)**
- No more GPU resets while shaders are translated: Apple's display pipe resets the GPU when a present is not complete
  within 300 ms ("IOAccelDisplayPipeTransaction time out after 300ms"), and the host thread waited for the translator
  (up to 1.8 s a shader after the boot) with the display stopped. Translations now run before a draw or dispatch is
  built (and for the pipelines found between command buffers), and every 20 ms of the wait the host does a tick's
  display half: the display channels, stamps, flips, VBLs and the interrupt. A present waits at most 150 ms for its
  barriers, then shows its surface as it is. Card (Tahoe 26.6.2, 2026-11-15): with every translation moved aside
  (408 made again after the boot) no reset, two presents ran at 150 and 163 ms; the boot before, with the display
  channels alone, still reset at 44 s.
- The animated wallpapers (Tahoe's "Macintosh"; Jan saw the same on Sequoia) no longer slow everything down. Two host
  costs, found with timers on the draw path: a 4K RGBA16Float surface of 4 samples (255 MiB) was never cleared (the
  clear's 1 MiB packets did not fit its page), so every draw into it made and freed its memory again, 48 ms each;
  the clear now uses 32 MiB packets. And mappings of the guest's pages counted against the 1 GiB a client may pin,
  though nothing is allocated: the wallpaper's 66-130 MiB textures were mapped again every frame (2.5 s of every 5).
  They now count against the address space only. The 4K wallpaper is now drawn with its 4 samples (before, as one).
  Card (Tahoe 26.6.2, 2026-11-17): the host's time 4.5 s of every 5 -> 0.6 s, about 42 frames a second (was 6-10),
  the card 97 % busy at about 1.5 GHz. `debug.rdna4_pvnotrun` lists the draws not run since the boot by reason.
- 3D: shaders with a small local array read at a run-time index (a table of colours) translate: the array stayed in private
  memory behind flat pointers, which the translator refused; the pointers are now made private again so that AMDGPU keeps
  the array in registers (selects), and a shader whose array still needs scratch is refused by its scratch size. Only
  shaders that kept such an array get this, so those that translated before stay as they were (run on all of them, the
  passes gave one of WindowServer's 16 bytes of scratch). `mtlprobe cube` (a cube in perspective, a Depth32Float buffer,
  an indexed draw with its hidden faces last, each pixel's face checked against the CPU) and `mtlprobe spin` (nine lit,
  textured cubes in a window). Card (Tahoe 26.6.2, 2026-11-17): `cube` passes with the same pixels as Apple's GPU, `spin`
  runs at 60 frames a second (1920x1200), `mtlprobe all` passes but for `blendx` (the blend colour's green, 32 for 64:
  not from this change, its shaders keep no array; it passed in 2026-10).
- WebGL in Safari (`rdna4-pvmac2=1`, off by default): Tahoe x86's AppleParavirtGPUMetal reports feature profile 0x2710, which
  Metal gives Common1, Common2 and Mac1 alone, and ANGLE (Safari's and Chrome's WebGL) refuses a device without Mac GPU family 2
  (the context is lost at creation). With the boot-arg the kext patches that one value to 0x2711 (Common3, Mac2) where the
  bundle's page comes in from disk, as it patches the OpenGL renderer; the IOGPUFamily variant that takes it from the host's
  device info is ARM only. The translator takes `[[base_instance]]` (ANGLE's vertex shaders). `tools/metal/webgl/`: the cube
  check and the spinning cubes as a WebGL page, served with its results reported back. Card (Tahoe 26.6.2, 2026-11-17): in
  Safari the cube passes with Apple's GPU's pixels and the cubes run at 60 frames a second at 3840x1836. Off by default
  because Chrome then takes its Dawn path, whose shaders do not translate yet (buffer slots above 27, scratch memory), and
  WindowServer hung while it ran (the watchdog restarted it twice).
- MetalQuake runs on the card (`tools/metal/metalquake/`: a patch to the game and how to build it for Intel). The
  translator passes an array of textures or samplers (`array<texture2d, 16>`, AIR's pointer to n handles) as such an
  array: with the first T#'s address in its place, MetalQuake's UI shader read the T#'s bytes as handles, faulted at 0
  and hung the graphics ring at the game's first frame. The host's statistics count the draws into targets held on the
  card, in place, staged and multisampled. Card (Tahoe 26.6.2, 2026-11-17): the demo and e1m1 at 3840x1878 in HDR, 60
  frames a second on the display, the card at about 2.8 GHz.

## 0.2.2 (2026-11-14)

**OpenGL (`make PVGPU=1`)**
- On the card by default (`rdna4-pvgl=0` turns it off): the renderer is named on the accelerator only when its file
  on disk has the bytes the kext patches (Tahoe 26.6.2's); another renderer keeps OpenGL in software instead of
  aborting every GL app. Card (Tahoe 26.6.2, 2026-11-14, no `rdna4-pvgl` in the boot-args): the renderer named and
  patched, kitty draws on the card.

**Displays (`make PVGPU=1`, `rdna4-pvgpu-disp=7`)**
- A DisplayPort boot display has its modes as a paravirtual display: macOS was offered only 3840x2160 for it (the
  heads' mode lists only knew heads, and only an HDMI boot display behind an adapter becomes one). Port 0 now offers the
  boot framebuffer's own modes and switches through its mode-set engine (the stream retimed, the link as trained).
  A monitor's mode that is half of a scaled size above it is kept: 2560x1440 had gone beside 5120x2880, and macOS's
  1280x720 HiDPI with it. Card (Tahoe 26.6.2, 2026-11-14, Samsung 4K on DP): 2560x1440 and 1280x720 HiDPI listed,
  switched to 2560x1440 (measured 59.955 Hz) and back to 3840x2160.
- At most 15 modes are offered: macOS reads 4 blocks of the EDID the guest makes from them (5 modes a block) and lists
  only those; 17 were sent on the card and the last two (720x480, 640x480) never listed.
- The first WindowServer of a boot no longer dies: it opened 2 of the 8 framebuffers (ours refuse) and CoreDisplay
  asserted on that, every boot, so the desktop came about 10 s later from its restart. Our framebuffers are left out of
  user-space matching while the heads are the paravirtual displays, and WindowServer's first open of the GPU wrangler
  waits (about 2.5 s) until the paravirtual GPU and its accelerator are published, so that CoreDisplay opens their
  framebuffers with their display pipes. Card (Tahoe 26.6.2, 2026-11-14, two boots): the first WindowServer lives, both
  displays accelerated, no crash report.

**Metal (`make PVGPU=1`)**
- A mip level whose rows are not 128 bytes apart is sampled from its copy on the card (the one the pass that drew it
  left) instead of the level before: on most sizes WindowServer's glass blurs read level 0, and with Liquid Glass
  tinted the sidebar's colour flickered as a window was dragged. Card (Tahoe 26.6.2, 2026-11-14): mipprobe at 200x200
  and 100x100 matches 256x256, Finder dragged with the tint on does not flicker.
- The ranges dispatches in the draw batch write are kept for every batch that may be in flight (512), and those of
  finished batches dropped: 32, emptied only by waiting for all draws, made kitty's scrolling wait for the card 3158
  times in 5 s (each of GL's draws writes a new index buffer). Card (Tahoe 26.6.2, 2026-11-14, `seq 1 3000000` in
  kitty): those waits gone, time waiting for the card 635 -> 218 ms in 5 s, 5.1 us of the host's a draw as before.
- A render pass's multisample resolve is carried out: at the end of its encoder the multisampled texture (its samples
  averaged, next entry) is copied into the resolve texture (store action resolve, or store and resolve; level 0). The Sequoia and
  Macintosh wallpapers draw into a multisampled texture and resolve into their drawable, which stayed black. The
  translator (air2amdgpu) also takes `air.[fast_]sincos` (Sequoia's vertex shader). Card (Tahoe 26.6.2, 2026-11-14):
  both wallpapers show.
- The translator takes `air.simdgroup.barrier` (a SIMD group is one wave: a fence at the wave's scope); CoreImage's
  4:2:0 kernels were not translated without it. Card (2026-11-14): a kernel reading its neighbour's threadgroup memory
  after the barrier, 4096 of 4096 right.
- sRGB colour targets (BGRA8 and RGBA8 sRGB) are written as sRGB: the hardware encodes the shader's linear colour, as
  Metal does; unencoded, the Sequoia wallpaper came out dark and dull. Card (2026-11-14): its colours as Apple's.
- Multisampled colour attachments (2x and 4x, 4 or 8 bytes a pixel) are drawn with all their samples: into a 64KB_2D
  surface of the samples on the card (cleared there, with depth and stencil of as many samples), which the host's own
  kernel (`rdna4_resolve`, translated like a guest's; `rdna4_resolve_srgb` averages an sRGB target's in linear light)
  averages into the texture at the end of the pass, before the resolve copy. The translator reads `texture2d_ms`
  (`read`, `get_num_samples`, `get_width`/`get_height`). Clears of sRGB targets are encoded. Drawn as one sample, the
  Sequoia wallpaper's edges were rough; with the samples' spread left at 0 (`PA_SC_SAMPLE_PROPERTIES`) the rasterizer
  missed edge samples and lines of dots crossed it. Card (Tahoe 26.6.2, 2026-11-14): Sequoia's edges smooth, on the 4K
  DisplayPort display and the 1080p HDMI one.

## 0.2.1 (2026-11-14)

**OpenGL (`make PVGPU=1`, `rdna4-pvgl=1`)**
- macOS's OpenGL 4.1 on Metal (`AppleMetalOpenGLRenderer.bundle`) runs on the paravirtual GPU, so unmodified OpenGL
  programs draw on the card. `rdna4-pvgl=1` names the renderer on the accelerator (`IOGLBundleName`) and patches it
  where its pages come in (`cs_validate_page`): its GPU vendor test and the default raster sample count it sets on
  every pass, which the paravirtual device does not have. Tahoe 26.6.2's renderer only; off by default. Card
  (2026-11-12 to 2026-11-14): kitty 0.50.0 (GL 3.3 core) shows its text at once and scrolls smoothly, and Mixxx
  2.5.6 (GL 2.1) shows its waveforms.
- What GL needed of the host: `setViewports`/`setScissorRects` and viewports of negative height, the depth test with
  Depth32Float attachments, draws into a plain view's texture, RGBA16Unorm targets and textures, 2D array textures
  (and in the translator their samples and reads, and constant tables), every chunk of a split command buffer (only
  the last one ran), and a pipeline's function made from a metallib Apple's host reads at an address (looked for
  again once its pages are mapped: kitty's first window was dark).

**Metal (`make PVGPU=1`)**
- Faster with many small draws (kitty scrolling: the host's loop busy 0.75 s in 5 s at 78000 draws): compute
  dispatches go into the draw batch on the graphics ring, their buffers mapped in place, and buffers up to 512 KiB
  mapped by their 2 MiB window. Vertical blanks due inside a long command buffer are raised there (they were up to
  11 ms late).
- Mip levels: a render pass draws into the level its attachment names (each level's own memory, size and rows), clears
  it there, and blits copy any level; a shader that samples at an explicit LOD reads the two levels around it, each
  a level-0 image of the guest's memory, and blends them (`RDNA4_MTLC_LEVEL_FIRST`: the guest's levels are largest
  first, the hardware's linear ones smallest first, so one T# cannot hold them). Tahoe's glass blurs its backdrop
  that way; Finder's sidebar was black, now it is glass. Level 0 of a mipmapped RGBA8 texture was drawn as BGRA8
  (its format is past where it was looked for). A level whose rows are not 128 bytes apart is read as the level
  before it. Card (Tahoe 26.6.2, 2026-11-14): Finder's sidebar; `mipprobe` (four levels drawn and sampled at LODs
  0 to 3, shared and private) gives what an Apple GPU gives.
- RG32Uint and RG32Sint colour targets, as WindowServer's `brim_init_lpf` and `brim_jump_lpf` use: the translator
  exports a shader's integers as they are, the host draws them with an integer format, and clears them to a whole
  value. Card (2026-11-14): `intprobe`, shared, managed and private, drawn and cleared. WindowServer's own brim
  draws were not seen on the card again after this; a refused colour target now logs its format, size, rows and
  storage the first time each kind is refused.

## 0.2.0 (2026-11-12)

**Cards**
- The RX 9070 (device 0x7550, PCI revision 0xC3) is told apart from the RX 9070 XT (0xC0): System Report and
  ioreg name it "AMD Radeon RX 9070", and the fake paravirtual GPU reports its 56 compute units instead of 64
  (`src/sku.hpp`). The display paths of a Sapphire RX 9070 (1DA2:E489, VBIOS `2E489 Navi48 XT`) were read from its
  ROM and are the XT board's four (DP on HPD1/2, HDMI on HPD3/4), so the second-display tables apply unchanged; it
  uses the same firmware as the XT (the kicker variants are for revision 0xC8). Runs on a Sapphire RX 9070 under
  macOS Sequoia 15.8.2.

**Displays**
- A monitor on a DisplayPort connector through a passive DP++ (DP-to-HDMI) adapter: the boot display's EDID is
  read over DDC with the connector's pads switched to I2C mode (`DC_GPIO_DDCx_MASK.AUX_PADx_MODE`,
  `DC_GPIO_AUX_CTRL_5.DDC_PADx_I2CMODE`, `PHY_AUX_CNTL.AUXx_PAD_RXSEL`, as amdgpu's `hw_ddc.c` does), so it gets
  its name and mode list. Chosen when the lit pipe carries TMDS on a DP connector; another DP connector whose
  sink does not answer on AUX gets the same second try. Run on the card 2026-11-03 (Sapphire RX 9070, Dell
  P2723QE on both DP connectors through DP-to-HDMI cables, macOS 15.8.2): both EDIDs read, name and mode list.
- A second display behind such an adapter: the DP connectors have an HDMI table each as well
  (`pipe2_linux_dp{1,2}_tmds.inc`, pipegen's new `dpdual` scenario: a DisplayPort connector with an HDMI stream
  and sink, as amdgpu has a link with a DP-HDMI dongle). `Pipe2::use(hpd, tmds)` picks the one for the sink the
  connector has, and a hot-plug reads the EDID on AUX or DDC, whichever answers (a DP connector's sink that has
  not been read yet is offered with its HDMI table unless `rdna4-head2dp=1`). Not yet run on the card.
- What a passive DP++ adapter carries is read from its ID block (I2C 0x40, as amdgpu does): a type 2 adapter's
  maximum TMDS clock, otherwise 165 MHz. It caps the modes offered on that connector, for the boot display (never
  below its boot mode) and the second one; the boot log says `dp++: HPDn: ...`. The test card's cables are type 2
  (CS5216) at 300 MHz, which carries 3840x2160@30 but not 4K60 in RGB. Not yet run on the card.

- Boots where the kext never took over the display (only the firmware's picture, on the DisplayPort display) are
  explained: another kext (SimpleHDA, which restores AppleHDA on Tahoe) can load `IONDRVSupport` before Lilu notices
  kext loads, so the kext's hook never ran. From 30 s on the kext now checks whether it did, and if not routes
  `IONDRVSupport` itself and registers the GPU again. On two such boots (2026-10-22) this brought the boot display
  under the kext at 31-34 s. Not yet: the second display stays dark on these boots (it is made where the framebuffer
  starts, which happened before), and compute stopped at its PSP step on both (cause not known).

**Compute runtime**
- Address spaces lent per job (`rdna4-vmshared=2`), which lifts the 1 GiB limit of a client's address space, ran
  on the card for the first time on 2026-10-12: the diagnostic script's table all PASS, and the full benchmark in a
  client address space passes (SGEMM n=4096 at 12.1 TFLOPS, n=8192 at 12.8; the matrix units at 53 TFLOPS in FP16;
  host to GPU 4.1 GB/s). A client beyond 1 GiB works: `rdna4-run bigva 2048` fills 2 GiB of its address space and
  computes correctly on buffers past that. The default stays `rdna4-vmshared=1`, and the Vulkan interface does not
  open in mode 2.
- The copy engine's compression setting (`SDMA0_DCC_CNTL`, 0x0000aabe on this card) does not alter uniform blocks in
  any direction this kext copies in; the boot log says so at every start (`runtime: dma: SDMA0_DCC_CNTL ...`).

**Vulkan**
- Swapchains: the driver offers `VK_KHR_surface`, `VK_EXT_headless_surface` and `VK_KHR_swapchain`, and shows a
  headless swapchain on the boot display (Mesa patch 0008). Verified on the card 2026-10-13: `swapprobe`, 300
  frames in 5 s.
- A Vulkan application that is not ours: `make vkcube` builds Khronos's loader and `vkcube` beside the driver.
  Verified on the card 2026-10-13: the cube on the boot display for ten seconds, through the loader. Limits: the
  program has to be given the display's size, three images at most, B8G8R8A8 only, and every present waits for the
  GPU and copies the picture.

**Metal** (macOS Tahoe and Sequoia; built in only with `make PVGPU=1`, experimental; README *Metal*, `docs/m0-pvgpu.md`,
`docs/m1-stream.md` section 5b). Most of it by Jan Claußen (PR 6), reviewed and card-tested on Tahoe 26.6.2.
- A paravirtual GPU on the card: Apple's own `AppleParavirtGPU` driver runs on it, Metal finds an "Apple Paravirtual
  device", and the kext carries out its command stream on the RX 9070 XT.
- The displays: with `rdna4-pvgpu-disp=7` the heads are the paravirtual GPU's displays, their frames scanned out by the
  card's display engine, and WindowServer composites with Metal on the card. `rdna4-iop` (a LaunchDaemon) switches
  CoreDisplay's IOPresentment to what the boot needs. Verified on the card on Sequoia (2026-11-05, Jan Claußen) and on
  Tahoe 26.6.2 (2026-11-10): the login window, the desktop and apps' windows.
- Shaders are translated from Apple's AIR to gfx1201 at run time by a root helper (`tools/metal/m3/air2amdgpu.cpp`,
  `make metal-helper`). Compute: buffers, constant data, math, threadgroup memory and threadgroup buffers, barriers,
  atomics, SIMD-group functions, conversions (to bool as Metal does). Rendering: vertex and fragment functions, vertex
  descriptors, up to 16 values between the stages, `front_facing`, discard, several colour attachments.
- Drawing: every draw command form (64-bit counts and offsets, instances, base vertex and base instance), primitive
  restart for indexed strips, blending per attachment, the stencil test, viewports and scissors, clears to any colour
  in more formats; textures, samplers, texture views (also of a later mip level), textures over buffers; IOSurface
  targets (BGRA8, BGRA8 sRGB, RGBA16Float).
- Tahoe 26.6.2: the Dock with every icon (RenderBox's drawing; Metal's failures are ignored there because a binary
  archive asserts on the paravirtual device, `METAL_ERROR_MODE` set by `rdna4-iop`), Liquid Glass's brightness kernels,
  Finder's glass (2026-11-12). The device is published as soon as the card is up after `rdna4-pvgpu-delay` (about 15 s
  after boot with `rdna4-pvgpu-delay=5`; it waits up to 2 minutes for the card).
- Speed: targets, textures and buffers are mapped in place and kept between draws, textures drawn into are held on the
  card, copies run on the card, draws go to the card in batches.
- Checked by `tools/metal/m1/mtlprobe.m` (`mtlprobe all`: blits, compute, draws) on every run.
- Limits: it is Apple's paravirtual Metal: no Metal heaps, argument buffers or indirect command buffers, no texture
  swizzles (the Intel build of the guest driver drops them); OpenGL stays in software. The card ignores separate alpha
  blending here, so such draws run twice. Viewports in whole pixels. The IOSurface lookup depends on Tahoe 25G83's
  IOSurface internals. No device is published when the compute runtime does not come up (a build without
  `firmware/amdgpu/` never does).

**macOS Tahoe** (the rig runs 26.6.2, 25G83, since 2026-10-13)
- Restart and Shut Down from the Apple menu froze the whole machine whenever the paravirtual GPU's code was in the
  kext, even with `rdna4-off=1`. They were kernel panics the screen never showed: the kext linker had filled the
  device class's inherited vtable slots by redirecting the base-class symbols kext-wide, so every IOService of the
  kext ran `IOPCIDevice` methods (`IORegistryEntry::setProperty`, `getProperty`, ...). The device class now overrides
  them (found 2026-10-15, in `e27811a`), and `tools/metal/m0/check-vtable.py` finds such slots. The paravirtual GPU stays built
  in only with `make PVGPU=1`.

**Tools**
- `tools/rig/spike-bar.sh` and `tools/metal/air/sample-operands.py`, the two spikes of the roadmap (issue #3).
- `tools/rig/boot-history.sh` (how the last boots ended, from the log on disk) and `tools/rig/freeze-watch.sh` (a
  launch daemon that keeps each boot's kernel log on disk while it runs, so that a freeze leaves its last lines);
  both are in `bin/`. `rdna4-steptrace=<ms>`: a log line and a pause after each step of a compute client's open,
  info call and close and of the shutdown quiesce, for finding where a freeze happens.

**Layout and build**
- The repository is sorted: the submodules in `lib/`, the GPU test kernels' sources in `src/shaders/`, the programs
  that talk to the kext in `userspace/rdna4-run/` and `userspace/vulkan/`, the host tests in `test/`, and the
  development scripts by purpose in `tools/{build,gen,rig,vm,linux,metal}/` (`tools/README.md`). Paths written in
  older documents and logs were updated; a path in an old kernel log or test record names the old place.
- Everything that is built goes to `Build/`. The kext and the programs for the test machine land in
  `Build/AMDRadeonRDNA4-<version>-<CONFIG>/` (`AMDRadeonRDNA4.kext`, `bin/`, with `diagnostic-log.sh` in it), the VM
  variant under `Build/vmtest/`. `CONFIG` is `RELEASE` (the default: what ran on the card, same code as before the
  move) or `DEBUG` (`-O0`, `DEBUG` defined; not run on the card). `make product-dir` prints the directory.
- The `Makefile` works with GNU make (3.81 and later) and BSD make. `make clean` no longer removes the Mesa tree of
  `make mesa`; `make distclean` does. A firmware fetched after a build is now noticed (it was not before: the kext
  stayed without it until the objects were deleted).
- `AMDRadeonRDNA4.xcodeproj`: targets that run `make`, for building and browsing in Xcode.
- `make test` also runs three host tests that had to be started by hand (`test/test-gfx12tri.c`,
  `test-gfx12tricol.c`, `test-w12k-pm4.cpp`).
- The card's ROM dump is no longer in the repository (`firmware/README.md` says where it is to be had). Without it
  `make test` leaves out the AtomBIOS and IP discovery checks, says so, and runs the rest.

## 0.1.0 (2026-10-12)

**The name.** The driver is AMDRadeonRDNA4 (before: RDNA4FB). The bundle is `AMDRadeonRDNA4.kext`, its identifier
`com.hackintosh.AMDRadeonRDNA4`, its kernel-log lines begin `AMDRadeonRDNA4:`, its registry properties
`AMDRadeonRDNA4,`, and the diagnostic script writes `amdradeonrdna4-diag-<date>-<time>.txt`. The OpenCore entry has to
name the new bundle and executable. Boot-args (`rdna4-...`) are unchanged. Logs written by older kexts keep the old
names. The renamed build loaded on the card on 2026-10-12 (commit `5bdc020b`): both displays, the diagnostic
script's table all PASS.

**Builds say what they are.** The kernel log's first line and the registry property `AMDRadeonRDNA4,Build` give the
version and the commit, for example `0.1.0 (a634d7d9-dirty)`; the diagnostic script prints it.

**Displays** (verified on the card 2026-10-04 to 2026-10-06)
- A second display on the second pipe, on either HDMI connector, with its own modes; mode switching on both.
- Display sleep and wake; an HDMI boot display that really sleeps.
- Hot-plug of the second display, also through a long sleep and from one HDMI port to the other.
- DisplayPort link training by the kext (4 lanes HBR2).
- The top of the picture no longer cut off after a switch to a smaller mode.
- `rdna4-head2=4`, `rdna4-hotplug=2` and `rdna4-modeset=1` are the defaults.
- Not run on the card: HDMI 2.0 modes above 340 MHz, a second display on DisplayPort.

**Compute runtime** (verified on the card 2026-10-07)
- With `rdna4-vm=1` every client has its own GPU address space; the whole self-test passes, the graphics tests of
  `rdna4-run` included, and the GPU idles at 3 %.
- A job whose shader faults is ended and reported within milliseconds, and its queue runs the next job.

**Vulkan** (verified on the card 2026-10-06 and 2026-10-07)
- A kernel interface for the RADV driver (`userspace/vulkan/`): buffers, a private address space, submit and wait, and pictures
  on the boot display. `vkprobe` runs fills, a compute shader, a rendered triangle and 60 frames a second.
- It works in the same boot as the compute runtime's clients, and at the same time.
- A program whose compute shader hangs loses its own device after ten seconds; the graphics ring stays in service.
- Not solved: a draw that hangs still costs the ring until the reboot. No window-system layer; no Metal.

## 0.0.1 (`main`, 2026-08-21)

The display driver as a Lilu plugin under the name RDNA4FB: the boot display with its EDID modes through Apple's
generic framebuffer driver. The README of that commit says what had been verified.
