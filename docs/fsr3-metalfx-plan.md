# MetalFX on our device, backed by AMD FSR, plan

Status: steps 2 (spatial, FSR 1), 3 (temporal, FSR 3.1) and 4 (the Gadget switch) built and card-run 2026-11-25, with motion, HDR, cost and MetalQuake. Asked for by Sunneva after the FSR 1 work (docs/fsr1-upscaling-plan.md).

## Why

FSR 1 in the driver (Super Resolution) upscales only the finished frame. Temporal upscaling (FSR 2/3, DLSS, MetalFX's temporal scaler)
is much better, but needs what only the game has: its depth, motion vectors and camera jitter. A driver cannot add it to a game; it can
serve a game that asks for it. On macOS games ask through **MetalFX** (`MTLFXSpatialScaler`, `MTLFXTemporalScaler`). Answering those on our
device with AMD's FSR gives every MetalFX game FSR-quality upscaling on the card. FSR 4 is not an option for MetalFX: AMD ships it only as signed
Windows DLLs, which run under Wine (docs/fsr2-fsr4-evaluation.md) but cannot be loaded by a Metal program, and the macOS port that
exists extracts its model from that DLL (see the FSR 1 plan and fsr-and-submodules notes).

## What there is (checked on the rig, 2026-11-24)

- **Games:** two apps on the rig link MetalFX, both x86_64: Quake II's Metal port (`r_metalfx`, spatial, temporal, temporal denoised and
  frame interpolation; it logs what `supportsDevice` says) and MetalQuake (a "MetalFX Upscaling" preset: Spatial v1, Temporal v2).
- **MetalFX with our device today:** `+[MTLFXSpatialScalerDescriptor supportsDevice:]` and the temporal one both say YES. The spatial
  descriptor's `newSpatialScalerWithDevice:` returns nil. The temporal one returns Apple's `_MFXTemporalScalingEffectNRS`, whose command
  buffers complete with nothing run: our device refuses MetalFX's library ("no metallib at .../MetalFX.framework/Resources/default.metallib",
  though the file is there), its dispatches are left out ("a dispatch without a compute pipeline") and a render pipeline of it is refused.
  Its `default.metallib` is AIR (720 KB), so our translator could read it, but its temporal path is Apple's neural one (`.mtlpackage`
  networks for the Neural Engine, tile and imageblock functions): not something to make run on this card.
- **FSR 3.1's upscaler:** MIT, in the FidelityFX SDK. v1.1.4 is the last tag with both backends: `sdk/include/FidelityFX/gpu/fsr3upscaler/`
  (the passes, written for HLSL and GLSL through `ffx_core`) and `sdk/src/backends/vk/shaders/fsr3upscaler/*.glsl` (the nine compute passes:
  prepare inputs, luma pyramid (SPD), shading change pyramid, shading change, prepare reactivity, luma instability, accumulate, RCAS,
  debug view; and the optional autogen reactive). The 2.x tags are DirectX 12 only.

## Plan

0. **Submodules** (lib/, as the rule says): `lib/FidelityFX-SDK` at v1.1.4 (shallow; check its size first: the samples' media may be large)
   and `lib/SPIRV-Cross` (Khronos, Apache-2.0) for the shader conversion. glslang is already needed for Mesa.
1. **Shaders, at build time:** each GLSL pass compiled with glslang to SPIR-V (the defines the VK backend's CMake uses: FFX_GPU, FFX_GLSL,
   FFX_HALF on, the permutations MetalFX's options need: HDR or not, jittered motion vectors, depth inverted, low resolution motion
   vectors), converted to MSL by SPIRV-Cross (`--msl --msl-version 30000`), compiled by Apple's `metal` to AIR in one metallib in the bundle,
   translated by air2amdgpu at first use like any kernel. Check each pass translates on the Mac first (`air2amdgpu <metallib> <fn>`); the gaps
   are fixed in the translator as for MetalGraphicsPlayground. A metallib of the bundle (not an AIR copy of AMD's HLSL) keeps the build
   reproducible and the source AMD's.
2. **Spatial first, as a step on its own:** `newSpatialScalerWithDevice:` on our device answered by an object of ours conforming to
   `MTLFXSpatialScaler` (colorTexture, outputTexture, inputContentWidth/Height, colorProcessingMode, encodeToCommandBuffer:), backed by the
   FSR 1 kernels already in the bundle (`upscale:into:`, extended to RGBA16Float for HDR colour). Small, and testable with Quake II's and
   MetalQuake's spatial modes. Replaces the nil of today, so those modes work at all.
   **Done 2026-11-25:** `RDNA4FXSpatialScaler` (end of `tools/metal/native/RDNA4MTLDevice.mm`) answers
   `newSpatialScalerWithDevice:` on our device (MetalFX found by name, not linked). The FSR kernels gained RGBA16Float and, in HDR
   mode, AMD's reversible tonemap. Quake II (`r_metalfx 1`, `r_metalfx_scale 0.5`) draws its 3D view at 1600x900, upscaled to
   3200x1800 on the card, in BGRA8 and in RGBA16Float HDR (`r_hdr 1`). MetalQuake's MetalFX preset not yet run.
3. **Temporal:** `newTemporalScalerWithDevice:` answered by an object conforming to `MTLFXTemporalScaler`: its inputs map one to one on
   FSR 3.1's dispatch description (color, depth, motion with motionVectorScaleX/Y, jitterOffsetX/Y, exposure or auto exposure, preExposure,
   reactiveMask on macOS 14+, reset, depthReversed, inputContentWidth/Height); `encodeToCommandBuffer:` records the passes as compute
   dispatches on our command buffer, FSR's own resources (history, lock and luma textures, the SPD counter) kept by the scaler. Report
   `supportedInputContentMin/MaxScaleForDevice` as FSR's (1x to 3x).
   **Done 2026-11-25:** `tools/metal/native/RDNA4FXTemporal.mm`. `lib/FidelityFX-SDK` (v1.1.4, shallow, checked out sparse here: the
   shaders and the host code, 4 MB of 427) -> `tools/gen/build-fsr3.sh` -> `Resources/fsr3.metallib`: seven passes (prepare inputs, luma
   pyramid, shading change pyramid, shading change, prepare reactivity, luma instability, accumulate) in four permutations (HDR for float
   colour, inverted depth from `depthReversed`), plus two clears of ours (`fsr3.metal`). The translator needed `extract_bits`,
   `insert_bits`, `quad_shuffle_xor` and vector shuffles; SPIRV-Cross's texture-atomic emulation gets its row alignment fixed at 256
   (those textures are made from buffers). Host side as the SDK's `fsr3upscalerDispatch`; no sharpening (no RCAS), the camera MetalFX does
   not give is fixed (near 0.1, far 1000, 69 degrees), frame time 1/60 s. Jitter as given (MetalFX's and FSR's convention agree;
   `RDNA4_FSR3_JITTER="sx,sy"` scales it for a game that differs). Card: Quake II `r_metalfx 2`, 1600x900 -> 3200x1800 BGRA8, correct
   still frames, smoother edges than spatial. Not yet: motion (ghosting, disocclusion), cost per pass, HDR colour, MetalQuake, resize.
   The GPU faults seen during these runs (VMID 0, VA 0) come with `r_metalfx 0` as well: Quake II's own path, not the scaler.
   **Follow-ups, 2026-11-25 evening (card):** motion (the player turning 40 degrees a second): edges clean, no doubling or trails.
   Cost by the game's `metal_stats 2` (the scaler alone in a command buffer, now that our command buffers report GPUStartTime/EndTime:
   the work queue's run, an upper bound): spatial 0.5 ms, temporal 8.9 ms at first, 2.3-2.4 ms once the scaler's textures were made
   render targets (our device keeps only those in VRAM; per pass in host memory vs VRAM: accumulate 4.4 -> 0.73 ms, luma instability
   2.8 -> 0.15, prepare inputs 1.0 -> 0.48, prepare reactivity 1.1 -> 0.63). HDR (`r_hdr 1`, RGBA16Float): correct, 2.3-2.6 ms.
   MetalQuake: both presets (spatial and temporal, 2880x1620 -> 3840x2160 RGBA16Float) draw correctly during its attract demo.
   RDNA4Gadget's Tweaks tab: "MetalFX upscaling: AMD FSR" (`MetalFXFSR`, on unless set off); off gives Apple's own (card-run).
   Jitter sign settled (card, Quake II, still view, the game window captured twice 1 s apart): as given, frame-to-frame difference 0.13;
   flipped (`RDNA4_FSR3_JITTER=-1,-1`) 0.98, a visible shimmer; zero 0.14. MetalFX's convention is FSR's: the default stays.
   Window resize (card, `vid_restart` to 1280x720 and back): a new scaler each time (1280x720 -> 2560x1440, then 1600x900 -> 3200x1800),
   both pictures correct. Display sleep (`pmset displaysleepnow`, off 12 s, woken): the game kept running, frames correct, no hang.
   Left: the reconstructed depth and SPD counter, still buffers in host memory (prepare inputs 0.48 ms, prepare reactivity 0.63 ms: putting buffers in VRAM is a
   device-wide change, not worth it for this alone).
4. **Hooks:** the two descriptor methods replaced once a process (as Super Resolution's CAMetalLayer methods), only for our device; any
   other device gets Apple's. A switch in RDNA4Gadget's Tweaks tab ("MetalFX: AMD FSR"), on by default once it works (without it, MetalFX
   does nothing on our device today).
5. **Card tests:** Quake II `r_metalfx` spatial and temporal, MetalQuake's two presets: picture, motion (ghosting, disocclusion), the
   cost per frame of each pass at 4K output, reset on camera cuts, a window resize (a new scaler), display sleep.

## Open questions

- Which of Quake II's and MetalQuake's MetalFX settings ask for what (formats, auto exposure, reactive mask). Read their source first.
- `frame interpolation` (MTLFXFrameInterpolator, macOS 26) and the denoised temporal scaler: out of scope; FSR 3's frame generation could
  answer the first later.
- The translator has to cope with SPIRV-Cross's MSL (its own idioms: spvUnsafeArray, texture2d<float, access::read_write>, packed types).
- Effort: several days of translator and bundle work; step 2 alone is small.
