# Vulkan: the RADV Darwin port, taken from Navi48-MacOS

Copied unchanged on 2026-10-06 from https://github.com/Almosst-DEV/Navi48-MacOS at commit `69695975`:

| File | From | Licence |
|---|---|---|
| `mesa-patches/0001..0005-*.patch`, `mesa-patches/README.txt` | `mesa-patches/` | MIT, as Mesa (`LICENSE-Navi48-MacOS`) |
| `navi48_native_abi.h` | `src/navi48-bringup/src/Navi48NativeABI.h` | BSD 3-Clause (`LICENSE-Navi48-bringup`) |

This repository's own:

| File | What |
|---|---|
| `mesa-patches/0006-*.patch` | One line: the IOKit connection opened without a symbol that only exists from macOS 12 on (MIT, as Mesa) |
| `mesa-patches/0007-*.patch` | The driver looks for this kext's service, `RDNA4ComputeService`, before `Navi48Bringup` (MIT, as Mesa) |
| `mesa-patches/0008-*.patch` | Swapchains: the driver offers `VK_KHR_surface`, `VK_EXT_headless_surface` and `VK_KHR_swapchain`, and shows a headless swapchain on the display the kext lends (MIT, as Mesa; written with an LLM and marked `Generated-by: LLM`, as Mesa's rules ask) |
| `mesa-patches/0009-*.patch` | Windows: the driver offers `VK_EXT_metal_surface` (Mesa's Metal window-system layer, built with `-Dplatforms=macos`); a driver that cannot render into a drawable's texture, as RADV here, takes the CPU-image path (each frame copied into a host buffer, waited for, blitted into the `CAMetalLayer`'s drawable through the system's Metal device: on the accelerated desktop the driver's own). MIT, as Mesa; `Generated-by: LLM` |
| `mesa-patches/0010-*.patch` | No sparse resources: the kext maps no PRT ranges, so RADV no longer offers sparse binding or residency (vulkaninfo's sparse image probe failed with VK_ERROR_OUT_OF_DEVICE_MEMORY). MIT, as Mesa; `Generated-by: LLM` |
| `mesa-patches/0011-*.patch` | The video queue: the driver offers VCN's unified queue when the kext runs it (ABI 1.10), with its firmware version and Linux's VCN 5 codec limits, so RADV's Vulkan Video runs on the card (H.264, H.265, VP9 and AV1 decode checked against a CPU decode, H.264 and H.265 encode tried); and no async compute rings (the kext runs the graphics ring only; ffmpeg's frame download on that family was refused). Codecs come from `build-mesa.sh`'s `VIDEO_CODECS` (all by default). MIT, as Mesa; `Generated-by: LLM` |
| `winprobe.m` | swapprobe's triangle in a window: an `NSWindow` with a `CAMetalLayer`, a metal surface, a swapchain of its size (`make mesa` builds it; runs as the logged-in user since the kext lets the console user open the Vulkan interface) |
| `n48nprobe.c` | The card test of the interface's memory half, without Mesa (`make n48nprobe`; `docs/vulkan-port.md` section 8) |
| `build-mesa.sh` | Copies Mesa from the `lib/Mesa` submodule (the patches' commit), applies the patches (to a tree it built before: the ones that tree lacks), builds the driver. `make mesa` runs it in `Build/radv-build` and puts the library, `vkprobe` and `swapprobe` into the product directory's `bin/` |
| `vkprobe.c` | A small Vulkan program that drives the built driver without a Vulkan loader: two fills by the GPU and a triangle drawn into an image, each submitted, waited for and checked; with `show`, a moving triangle on the boot display for five seconds |
| `swapprobe.c` | The same moving triangle as a program with a surface and a swapchain writes it: the test of patch 0008 (`make mesa` builds it) |
| `build-app.sh`, `vkcube-headless.patch` | Khronos's loader and their `vkcube`, fetched and built into the product directory's `bin/`, beside the driver: `vkcube`, the loader as `libvulkan.dylib`, and the manifest that names the driver in `vulkan/icd.d/`, where the loader looks beside a program (`make vkcube`). The patch gives vkcube's `--wsi display` mode a headless surface and makes it open the loader beside itself first; its own macOS version draws through Metal |
| `radv-app.sh` | A copy of a Vulkan app that links MoltenVK, running on RADV: its `libMoltenVK.dylib` replaced by Khronos's loader from `vkcube.app` (with MoltenVK's install name), the driver and manifest beside it, a `/usr/local/lib` rpath dropped, signed ad hoc. vkQuake's `timedemo demo1` in a 1280x720 window: 285.6 fps on RADV, 203.1 through MoltenVK on the Metal device (2026-11-21) |
| `shaders/` | The triangle's vertex and fragment shader (`vkprobe.vert`, `vkprobe.frag`) and each compiled to SPIR-V as a header (`glslangValidator -V --vn`) |

The first five patches (about 9,800 lines) add a macOS backend to RADV, Mesa's Vulkan driver for AMD cards. They
apply to Mesa commit `f5cb8ee032adabef599ae892ec4e42d796b84da9` (26.3.0-devel). Instead of a Linux DRM node the
driver talks to a kernel extension through an IOKit user client. The header is that interface: a close copy of
the part of Linux's amdgpu ioctls RADV uses (buffers, address-space mapping, contexts, command submission,
fences) plus calls to present to the screen.

**Status: the driver runs against this kext on the card and shows a picture.** On 2026-10-06 (Big Sur 11.6.6)
it found the interface, created its device, ran two fills of a buffer (both by the command processor; the second
was taken for a compute shader's until 2026-10-07, when a real one first ran; see `docs/vulkan-port.md` section 9), rendered a triangle into an
image with a vertex and a fragment shader it compiled and read it back right, and with `vkprobe ... show`
put a moving triangle on the boot display for five seconds at 60 frames a second, the desktop back afterwards.
Since 2026-10-13 (patch 0008) a program can also present the usual way, with a headless surface and a swapchain,
and Khronos's `vkcube` runs on the driver through their loader (**both on the card that day**: `swapprobe` 300
frames in 5 s, vkcube's cube for ten seconds); before
that a program had to call the six functions the driver exports (`radv_darwin_scanout_*`) itself. `docs/vulkan-port.md` has what the port needs from the kext, the order of work and
what each step showed; `docs/todo-vulkantest.md` is the record of the card tests and the way to repeat them.

Not taken from that project, on purpose: its Metal bundle, its helper accelerator kext and its hooks into Apple's
Radeon driver. They are built against the internals of one macOS build; the Vulkan driver and its kernel interface
are not.
