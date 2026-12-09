# FSR 2 and FSR 4: are they worth adding? (2026-11-26)

Asked for in the work queue: evaluate FSR 2 and FSR 4 as `lib/` submodules. Short answer: neither is a `lib/` submodule.
FSR 2 adds nothing the FSR 3.1 upscaler we already run does not do. FSR 4 has no source to build from, but AMD's own
FidelityFX SDK 2.4.0 ships it as DLLs that may be passed on, and since 2026-12-09 it runs on the card for Windows
programs under Wine (see "FSR 4, revisited" below). The first reading (2026-11-26) looked only at the repos' GitHub pages.

## What we have

- FSR 1 (spatial, `lib/FidelityFX-FSR`): the driver's render scale and MetalFX's spatial scaler.
- FSR 3.1's upscaler (temporal, `lib/FidelityFX-SDK` at AMD FidelityFX SDK 1.1.4, MIT): MetalFX's temporal scaler on our
  device (docs/fsr3-metalfx-plan.md). Games reach it through MetalFX, so they need no AMD code of their own.

## FSR 2 (GPUOpen-Effects/FidelityFX-FSR2)

- AMD's own repo, FSR 2.2.1 (May 2023), MIT-style licence from AMD with no extra conditions.
- C/C++ runtime with HLSL compute shaders and DX12 and Vulkan backends; no Metal backend, no ML weights.
- FSR 3.1's upscaler is FSR 2's successor (same temporal design, later fixes) and is already in `lib/FidelityFX-SDK`
  with the same licence. FSR 2 would be a second, older copy of the same pass.
- A game that ships FSR 2 compiles it into itself (through Vulkan/MoltenVK on macOS); the driver has nothing to provide
  for it.

Verdict: do not add. If a lighter temporal pass is ever wanted, FSR 3.1's upscaler has the same quality presets.

## FSR 4

AMD ships FSR 4 (the ML upscaler, made for RDNA 4's WMMA instructions) as signed prebuilt Windows DLLs. Neither repo
changes that:

- **UzenUPoZiTiV4ik/fsr4-native-macos** (individual): runs "FSR 4.1.2 INT8 Lite" on Apple silicon through CrossOver's
  D3DMetal. Its importer takes the shaders and the model's initializers from AMD's Windows driver DLL
  (`amdvkffx64.dll`, supplied by the user) and translates them to Metal; its optional lossy profiles use weights it
  describes as GPL-trained. No licence file (the README calls the code MIT). Not usable here: it is built on AMD's
  proprietary DLL contents, targets Apple GPUs (not RDNA 4 under macOS), and hooks D3DMetal rather than a driver.
- **Uklosk/FidelityFX-SDK-2.0.0** (individual, one commit): a copy of AMD's FidelityFX SDK 2.0.0 tree with an MIT
  licence in someone else's name (2025). The FSR 4 files in it (ML runtime and `initializers.bin` weights) carry
  "Copyright AMD. All rights reserved.", so the repo's MIT licence does not cover them. DX12 only. Not usable: the FSR 4
  part is not licensed for redistribution.

Verdict at the time: FSR 4 stays out until AMD publishes it under a licence that allows it. Superseded below.

## FSR 4, revisited (2026-12-09)

The verdict above came from third-party copies. AMD's own FidelityFX SDK (GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, tag
v2.4.0) has FSR 4.1.2 in `Kits/FidelityFX/signedbin`: `amd_fidelityfx_upscaler_vk.dll` (36 MB) and `..._dx12.dll` (58 MB),
each with a small `amd_fidelityfx_loader_*.dll`. They hold the FP8 model for RDNA 4 and an INT8 one for older cards. The
SDK's `LICENSE.md` lists these DLLs among the files under its MIT section; its main licence, which covers the rest of the
SDK, also allows passing them on in binary form, with AMD's notice kept and no reverse engineering. So the unchanged DLLs
may be shipped beside a program, or fetched by the user.

They are Windows DLLs, so only Windows programs can load them: on macOS that means Wine.

- **Vulkan: runs on the card.** `userspace/vulkan/fsr4probe.cpp` under Wine 11.23 (winevulkan onto our RADV) is offered
  FSR 4.1.2, 3.1.6 and 2.3.4, and FSR 4.1.2 upscales 960x540 to 1920x1080 in 0.97 ms a frame (3.1.6: 0.41 ms). It needed
  the kext to put a video memory buffer the CPU writes into system memory when the CPU's 96 MiB window of VRAM cannot hold
  it, as amdgpu does (FSR 4's descriptor pool is 500 MiB). The probe's synthetic scene does not show a quality difference
  between 4.1.2 and 3.1.6; that needs a real scene.
- **D3D12: runs on the card, as games use it.** The D3D12 version asks the driver for FSR 4 through `amdxc64.dll`'s
  `IAmdExtFfxApi`; AMD's Windows driver answers with its own `amdxcffx64.dll`. Proton has an `amdxc64` shim (LGPL) that
  passes the call on to `amdxcffx64.dll` when `FSR4_UPGRADE=1`. With that shim built by `tools/build/amdxc64.sh` (from the `lib/wine` submodule, ValveSoftware/wine), `amdxcffx64.dll` 4.0.0
  (the only build AMD still serves, at download.amd.com, 17.8 MB; its licence is not stated, so each user fetches it, as
  Proton does), and FSR 3.1's `amd_fidelityfx_dx12.dll` from SDK 1.1.4 (what FSR 3.1 games ship), `fsr4probe12.cpp`
  through vkd3d-proton is offered "4.0.0 *" and upscales in 0.94 ms a frame. SDK 2.4.0's D3D12 DLLs get 3.1.6 at most:
  `amdxcffx64.dll` 4.0.0 refuses their requests (E_INVALIDARG), and newer builds come only with AMD's driver package.
  RDNA4 Gadget's Tweaks tab installs both DLLs into a chosen Wine prefix and sets `FSR4_UPGRADE=1` in its registry
  (`userspace/gadget/Fsr4.swift`).
- **Measured on the card (2026-12-09).** `fsr4common.h`'s test: a camera panning over a checkered ground with thin poles,
  thinner wires and moving spheres, rendered one sample a pixel with exact depth and motion vectors, 960x540 -> 1920x1080;
  PSNR (sRGB) of frames 55 to 95 against a 4x4-supersampled render, then GPU time with the GPU kept busy (8 dispatches a
  submit; waiting after each let the clock drop and gave 0.92 ms for FSR 4 at 1080p):

  | upscaler | PSNR, frame | PSNR, poles and wires | 1080p perf. | 4K perf. | 4K quality |
  |---|---|---|---|---|---|
  | FSR 4.1.2, Vulkan | 26.92 dB | 22.99 dB | 0.62 ms | 2.25 ms | 2.42 ms |
  | FSR 4.0.0, D3D12 (`amdxcffx64.dll`) | 27.43 dB | 22.81 dB | 0.55 ms | 2.26 ms | 2.48 ms |
  | FSR 3.1.6 / 3.1.4 | 25.72 dB | 21.61 dB | 0.32 ms | 1.02 ms | 1.46 ms |
  | bilinear stretch | 22.59 dB | 19.64 dB | | | |

  By eye, FSR 4 keeps the thin wires whole and dark where FSR 3.1 breaks them up, and draws the far poles solid. All of
  them leave streaks on the ground just uncovered behind a pole as the camera pans (FSR 3.1's blotchier) and none recovers
  the far checker. FSR 4 costs about twice FSR 3.1 here. AMD gives 352 us for FSR 4.1.2 at 1080p performance on this card
  under Windows; 0.55 to 0.62 ms here, not looked into.
- **Native macOS (MetalFX): still no.** A Metal program cannot load a Windows DLL, and taking the shaders or the model out
  of one is the reverse engineering the licence forbids. MetalFX on our device keeps FSR 1 and FSR 3.1.

Verdict: no `lib/` submodule (there is no source). FSR 4 is for Windows games under Wine, and both of its routes run on
the card: Vulkan with the SDK's DLLs, D3D12 with the `amdxc64` shim and AMD's `amdxcffx64.dll`.
