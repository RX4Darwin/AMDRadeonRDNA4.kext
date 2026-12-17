# Hardware video decode and encode (VCN), plan

Status, 2026-11-29: step 0 is done. On the card, the kext starts VCN 5 (`rdna4-vcn=1`, src/vcn.cpp), the MM hub translates
client address spaces for it, the Vulkan interface has a video queue (ABI 1.10), and RADV's Vulkan Video decodes H.264
through it (mesa-patches/0011): an 8-frame 1280x720 clip decoded by `ffmpeg -hwaccel vulkan` (tools/build/ffmpeg-vulkan.sh)
gives the same bytes as the CPU decode. Next: step 1, picking the route to VideoToolbox. Goal: VideoToolbox's hardware decode (H.264,
HEVC, then AV1 and VP9) and encode (H.264, HEVC) on the card, so Safari, QuickTime, Music videos and apps that ask for hardware
encode get it.

## What the card has

- Navi 48 has VCN 5.0.0 (plus JPEG 5.0.0). Linux drives it in `amdgpu/vcn_v5_0_0.c` through one "unified queue" ring per instance,
  as VCN 4 does. The firmware is `vcn_5_0_0.bin`, loaded through the PSP like the other firmware the kext already loads. It is
  not in our `lib/linux-firmware` sparse checkout yet, and neither is the Linux VCN source in `lib/linux`.
- Mesa builds the commands: `radeonsi`'s `radeon_vcn_dec.c` / `radeon_vcn_enc*.c`, and RADV's Vulkan Video (`radv_video*.c`),
  which covers VCN 5 decode (H.264, H.265, AV1, VP9) and encode (H.264, H.265, AV1). We already run RADV on the card
  (docs/vulkan-port.md), so its video code is the nearest working driver for these commands.

## What macOS has (Tahoe 26.6.2 on the rig)

- **AMD's own path:** `AMDRadeonVADriver2.bundle` (7.1.6) is still shipped. AMDRadeonX6000.kext's Navi personalities (Navi 10 to
  23) publish `IOGVACodec` = `AMDVCN2`, `IOVARendererID` = 16908288 and `IOGVA*DecodeCapabilities` / `EncodeCapabilities`, and
  AppleGVA picks the VA driver from those. The VA driver then talks to the X6000 accelerator: the shared user client's
  `CreateVcnContext` / `RemoveVcnContext` (selectors 263-264, docs/metal-spike.md) and the video context (user-client type 0x100,
  selector table not decoded). Its commands are for VCN 2/3.
- **Apple's paravirtual path:** `AppleVideoToolboxParavirtualization.kext` matches a virtio PCI device `106b:1a03` (through
  AppleVirtIO's PCI transport) and depends on `AppleParavirtIOSurface`. In a VM the guest's VideoToolbox sessions are carried over
  virtio to the host, which decodes them with its own VideoToolbox. The host side is in Virtualization.framework.
- `MediaExtension` decoders (macOS 15+) are app extensions that apps opt into. They do not replace the built-in H.264/HEVC
  decoders, so they are no route to system-wide hardware decode.

## Routes

**1. AMD's VA driver on our accelerator.** We publish AMD's `IOGVA*` properties and answer the VA driver's VCN context and
submission calls, translating its VCN 3-era decode commands into VCN 5 unified-queue submissions. The decode messages
(`rdecode`) are largely shared between VCN 3 and 5. For: the user-space side is AMD's finished driver, with every codec it knows.
Against: the kext interface is undocumented and has to be read out of AMDRadeonX6000 and the VA bundle (the route A problem from
docs/metal-spike.md on a smaller scale), and encode's firmware interface changed more between VCN 3 and 5 than decode's.

**2. Apple's paravirtual VideoToolbox on a device of ours.** The kext publishes a virtio device `106b:1a03`, as it does the
paravirtual GPU nub, and serves the queue's requests with a user-space daemon that decodes and encodes with RADV's Vulkan Video
on the card, writing into the sessions' IOSurfaces. For: Mesa's maintained VCN 5 code does the hardware part, and the
techniques (a fake PCI nub, a root helper) are ones the project already uses. Against: the virtio protocol is private (read it
from the guest kext and Virtualization.framework's host side), we would emulate a virtio PCI transport (capabilities, queues,
notifications), and what codecs the guest offers is Apple's choice.

**3. Our own VA bundle.** The VA bundles' code is in the dyld shared cache (the bundle folders are empty; `dyld_info -exports`
reads it). The decode entry points are two C functions, `AVD_CreateAVDAccelerator` and `AVD_DestroyAVDAccelerator`, exported
by both `AMDRadeonVADriver2.bundle` and Intel's `AppleIntelKBLGraphicsVADriver.bundle` (Apple's own `AppleVADriver.bundle` has a
different set, `AVACreateRenderer` and others). So the interface is AppleGVA's, not AMD's, and two independent implementations
of it can be compared. Besides these, AMD's bundle carries AddrLib (the `Addr*` functions, open source in Mesa) and
`AMDAVD_ASMF_*` key-exchange functions (likely the protected-content path, left out). It links only IOKit, IOSurface and
IOAccelerator besides system libraries. We write a bundle that exports the same two functions and builds VCN 5 commands with
code from Mesa's `radeon_vcn_dec.c` or RADV's video code (MIT), submitting through our kext. AMD's and Intel's bundles are read
only to learn the interface; none of their code is used or shipped. For: no command translation (route 1), no virtio emulation
(route 2), and Mesa's VCN 5 code. Against: what `AVD_CreateAVDAccelerator` receives and returns (probably an object whose
functions AppleGVA calls) has to be read from AppleGVA's call sites. Encode entry points are not in these exports; how hardware
encode is reached is unread.

**Where AppleGVA loads a VA bundle from (read 2026-11-29, Tahoe 26.6.2):** `LoadAllGPUAccelerators` takes the accelerator
service's `IOVARendererID` and its `IODVDBundleName` (AMD's: `AMDRadeonVADriver2`, Intel's: `AppleIntelKBLGraphicsVADriver`), and
formats `<name>.bundle/Contents/MacOS/<name>`. `PluginConnect` then tries that under two directories from a table in
`__TEXT,__const`, in this order: `/Library/GPUBundles/`, then `/System/Library/Extensions/`, and `dlopen`s the first that is
there. `/Library/GPUBundles` is where our Metal driver bundle already installs, so a VA bundle of ours there is found: route 3
needs no way into the sealed volume. (Read with `dyld_info -disassemble` and `-section __TEXT __const` on the rig; that
disassembler names every stub call wrongly, so the `dlsym` names were not found that way.)

**Which codecs can reach AppleGVA at all (read 2026-11-29, Tahoe 26.6.2):** VideoToolbox's hardware decoders are plug-ins in
`/System/Library/Video/Plug-Ins`, each enabled by a registry key on some service (`CMDependencies.IORegistryRequiredKey`). The
GVA ones are `AppleGVAHEVCDecoder.bundle` (HEVC, needs `IOGVAHEVCDecode`, capabilities from `IOGVAHEVCDecodeCapabilities`) and
`AppleGVAVPXDecoder.bundle` (VP9, needs `IOGVAXDecode`); both `dlopen` AppleGVA and call its
`AVFCODEC_CreateMediaAcceleratorInterface`. H.264 and AV1 have no GVA plug-in on Tahoe: their only hardware decoders are Apple's
own AVD (`AppleVideoDecoder.bundle`, `IOAVD*` keys), and `VTCopyVideoDecoderList` on the rig lists just the software ones (VCP
AVC, VCP HEVC, SW AV1). So route 3 brings **HEVC and VP9** decode to VideoToolbox (Safari's YouTube uses VP9; HEVC is what
Apple's apps prefer); H.264 stays on the CPU, and `userspace/video/vtdecode.m` with `hw` fails on it with -12906
(kVTCouldNotFindVideoDecoderErr) as it must. H.264 and AV1 in hardware would need Apple's AVD interface instead (a different,
firmware-message protocol; clee/avd read it for Apple silicon).

**The chain runs to our code (2026-11-29, rig):** with `rdna4-gva=1` the accelerator publishes AMD's HEVC keys with
`IODVDBundleName` = `AMDRadeonRDNA4MTLDriver`, so AppleGVA opens the Metal driver binary, which exports the pair
(`tools/metal/native/RDNA4VA.mm`). A hardware-required HEVC session (`vtdecode clip-hevc.mp4 out hw`) now goes
VTDecoderXPCService -> AppleGVAHEVCDecoder -> AppleGVA -> our `AVD_CreateAVDAccelerator`. Its call, from AppleGVA's call site:
`int Create(void **accelerator, const struct { int flag; void *p; int i; uint8_t zero[16]; } *params, void *caps)` with
`*accelerator` zeroed before and required non-null after, `caps` 0x128 bytes zeroed before (AppleGVA writes the renderer ID into
its first word after a success), 0 = success. What goes into `caps` and behind `*accelerator` (AppleGVACore names an
`AVD_features` member) is to be read from AMD's implementation next. With a stub that returns an accelerator (any object) and leaves
`caps` zero, `Create` succeeds but AppleGVA still reports "Error creating the physical accelerator" and calls our `Destroy`
without calling the object: it checks `caps` first.

**Route 2 covers more codecs than route 3 (read 2026-11-29):** Apple's own decoder plug-in, `AppleVideoDecoder.bundle`, has
H.264, HEVC, VP9 and AV1 decoders, each marked `VTIsParavirtualizationAware` and enabled by `IOAVDHEVCDecodeCapabilities` /
`IOAVDH264DecodeCapabilities` / `IOAVDAV1DecodeCapabilities`. In a macOS VM those keys come from Apple's paravirtual kext and
the same plug-ins send their sessions through it to the host's VideoToolbox. So a service of ours that answers what that
plug-in asks of the paravirtual kext would get all four codecs, H.264 and AV1 included, which route 3 cannot. What the plug-in
sends is read only so far as this: on x86 the plug-in itself opens an `AppleAVD` service (Apple's decoder hardware, a
hardware-level user client, `kAVD_USERCLIENT_*`), and the VM case is VideoToolbox's own: it weak-links
`VideoToolboxParavirtualizationSupport`, whose exports are a guest API (`...SetUpWithHandlers`, `...RegisterGuestUUID`,
`...SendRawMessageToHost`) that carries VideoToolbox's serialized sessions to the host through the paravirtual driver service. So
route 2 means impersonating that service and answering VideoToolbox's private message protocol in a daemon, IOSurface sharing
included: more private surface than route 3, where AppleGVA hands per-frame work to our bundle inside VideoToolbox's decoder
service and the bundle can decode with RADV in the same process. **Order: route 3 first (HEVC, VP9), route 2 afterwards for
H.264 and AV1.**

Not a route: MediaExtension (above).

## Steps

0. **VCN 5 on the card (common to both routes).** Add `vcn_5_0_0.bin` and Linux's `vcn_v5_0_0.c` / VCN 5 register headers to the
   sparse checkouts. Then in the kext: load the firmware through the PSP, power VCN up through the SMU, set up the unified queue
   and its fence, and map it for a client VMID. Test: RADV decodes one H.264 frame through Vulkan Video with our winsys (the
   winsys gets a video queue), compared with a software decode.
1. **Read the private interfaces** far enough to pick a route. First, for route 3: where AppleGVA looks for VA bundles and how
   it picks one (`IOGVACodec`), then the `AVD_CreateAVDAccelerator` interface from AppleGVA's call sites and the two bundles.
   Then, if route 3 is closed: the VA driver's calls into AMDRadeonX6000 (selectors and submission layout) and the virtio-VT
   message set (guest kext plus host framework). Write the findings here, then decide.
2. Decode on the chosen route: H.264 and HEVC in QuickTime and Safari; then AV1 and VP9. **Route 3, HEVC: done (2026-11-29)**:
   VideoToolbox's hardware HEVC session runs through `tools/metal/native/RDNA4VA.mm` and `RDNA4VAHevc.mm`, RADV's Vulkan Video
   in the decoder service (reached through our accelerator, Mesa patch 0012). Main and Main 10, scaling lists, several slices,
   B-frame GOPs, 4K, HEIC tile decoding (the Wallpaper settings' previews) all card-verified, frames bit for bit as the CPU
   decode; 4K60 at 74 frames/s. The driver declines when RADV cannot reach the card. Long-term references since 2026-12-17
   (conformance streams LTRPSPS_A, RPS_E, RPS_F frame for frame as ffmpeg's, which matches their checksums; MSB cycles
   untested). Left: the copy into the output surface on the GPU instead of the CPU, a by-eye check in QuickTime and Safari.
   **H.264 through AppleGVA: blocked (read 2026-11-29).** VideoToolbox's built-in "H.264 (GVA)" decoder needs only
   `IOGVACodec` and does reach our Create. With AMD's entries 0 (decoder, sub-kind 0x8), 20 (its kind-0x10 buddy, NV12 in and
   out) and 9 (a kind-0x80 "conversion" function whose buddy is the decoder; AppleGVA's `m_conv_cap`), a type-0 engine (its
   createDecoderInstance compares the name of the engine of an encoder function, type 0 without one: NULL crashed) and
   `GetBitstreamBufferInfo` answered as AMD does (64/128 at 0x1c, 0/128 at 0x2c), AppleGVA builds its decoder instance without
   error. VideoToolbox's decoder selection then rejects it before any context or picture (-12906, then -12913), with no reason
   logged. Apple's AMD kexts publish no H.264 decode keys, and AppleGVA has a `gvaForceAMDAVCDecode` switch (domain not found;
   `com.apple.coremedia` and the global domain did nothing): AMD H.264 decoding through GVA is off by design. The code is kept
   as a git stash ("experiment: H.264 through VideoToolbox's GVA decoder").
   **Route 4, H.264, VP9 and AV1: decoding in-process (2026-11-29).** Our own VideoToolbox decoder plug-in, the idea from
   wh0ami7/vcn-video-decoders (AV1 and VP9 on Navi 21, MIT), with none of its code: `RDNA4VideoDecoders.bundle` in the Metal
   driver bundle's `Contents/PlugIns` (`tools/metal/native/RDNA4VTDecoder.mm`, its interface read from Apple's AV1DecoderSW),
   decoding with RADV in-process through the shared core `RDNA4VkVideo.mm`. It parses the headers itself, written from the
   specifications: `RDNA4H264.cpp` (SPS, PPS, slice headers, POC and reference marking), `RDNA4VP9.cpp` (uncompressed header,
   superframes) and `RDNA4AV1.cpp` (OBUs, sequence and frame headers, tile groups; `test/av1-test.cpp` checks it against
   ffmpeg's `trace_headers` on the host). Card-verified through `vtdecode` with the plug-in registered in the process
   (`RDNA4_VT_PLUGIN`): 6 H.264, 5 VP9 and 6 AV1 clips (B-frames, pyramids, CAVLC, Apple's encoder, 4K; superframes,
   hidden frames, tiles, error resilience; show_existing_frame, 3x2 tiles, loop restoration, 10-bit) bit for bit as the CPU
   decode (dav1d for AV1). Pictures a stream shows again (VP9's and AV1's show_existing_frame) are kept in an output layer
   per DPB slot: RADV's distinct-DPB decodes keep each DPB layer's planes together, so the DPB cannot be copied out as a
   Vulkan image. Film grain (2026-12-17) and a size change at a key frame (2026-12-17: the session made again, the surfaces
   follow) are done, bit for bit as dav1d and ffmpeg. Not done: a size change at an inter frame (reference scaling) and
   superres (declined), AV1 global motion (parsed, never met in a test clip). System-wide use needs the bundle linked into `/Library/Video/Plug-Ins` (the package does it;
   on the rig it waits for a `sudo ln -s`), then VideoToolbox picks it from its `Info.plist` (gated on the kext's
   `RDNA4VideoDecode` key, published with `rdna4-vcn=1`).
   **`/Library/Video/Plug-Ins` is closed to us (read 2026-11-29, Tahoe 26.6.2).** CoreMedia's FigRegistry marks every
   bundle found there (VideoToolbox adds that path with search option 1; `registryCacheProcessBundle` copies the bit to the
   item) and, before using one, checks its signature against `kFigRegistryAppleCodeSignRequirement`: `anchor apple`, or
   `anchor apple generic` with a `com.apple.` bundle identifier and an Apple-issued leaf certificate. The way around it,
   `figregistry_ignore_codesign` in `com.apple.coremedia`, is read only on Apple-internal macOS
   (`os_variant_has_internal_content`). With the bundle linked there, VP9 and AV1 sessions found no decoder (-12906), and H.264
   went to VideoToolbox's built-in "H.264 (GVA)" decoder, whose AppleGVA call into our VA driver failed (error 7, -12913).
   What still works is registering the decoders in a process (`VTRegisterVideoDecoderWithInfo`, as `vtdecode` does).
   **Sunneva's decision (2026-11-29): VP9 through AppleGVA, H.264 and AV1 registered by the driver.** Both are done (066fbd6):
   - VP9: the kext publishes `IOGVAXDecode`, and the VA driver serves AppleGVA's VP9 decoder (`docs/avd-interface.md` "VP9")
     with the plug-in's VP9 decoding (`RDNA4VP9Decoder.mm`). Bit-exact on the card for 7 clips including 4K and 10-bit; Safari's
     VP9 WebM decodes through it. QuickTime Player opens no VP9 file at all (it is not compatible, Apple's refusal).
   - H.264 and AV1: the Metal driver registers the plug-in's decoders when it makes its device in a process, at once when
     VideoToolbox is loaded, else when it loads. VideoToolbox then picks ours over Apple's GVA H.264 in that process. Card: vtdecode
     (a Metal device made first) bit-exact for H.264 and AV1 up to 4K 10-bit; QuickTime plays 4K 10-bit AV1 through it.
     **Limit: VideoToolbox's first decoder lookup in a process misses AV1 (card, 2026-11-30).** VideoToolbox builds its decoder
     list lazily, inside the first `VTDecompressionSessionCreate` or `VTIsHardwareDecodeSupported`, and while doing so asks Metal
     for the GPUs (`MTLCopyAllDevices`, for the render IDs of its IORegistry-gated decoders). That load of our driver is what
     registers our decoders, nested inside the lookup that has already chosen its candidates. So in a process with no Metal
     device yet, the first AV1 session fails with -12906 (with or without hardware required: Apple's "SW AV1 Decoder" is listed but
     never chosen), and the first `VTIsHardwareDecodeSupported('av01')` answers 0. Every later call in the process finds our
     decoder: a second session decodes bit-exact (vtdecode with the call retried through an interposed library). Apps that draw
     with Metal or GL (QuickTime, WebKit's GPU process) make their device first and are not affected; a command-line tool whose
     first VideoToolbox call is an AV1 session is. **Fixed for AV1 the same day** (RDNA4VA.mm `joinLookupInProgress`): when our
     registration runs inside that lookup, the driver finds VideoToolbox's gating filter on the stack (the frame returning after
     its `VTCopyRenderIDArrayForIORegistryKey` call; the trigger is AppleVideoDecoder's AV1 decoder, gated on
     `IOAVDAV1DecodeCapabilities`) and appends our AV1 registry item to the filter's output list. Card: first AV1 sessions in a
     process without a Metal device bit-exact for 6 clips up to 4K 10-bit, first `VTIsHardwareDecodeSupported('av01')` 1, all
     H.264/HEVC/VP9 clips unchanged. It reads byte patterns of Tahoe 26.6.2's VideoToolbox and does nothing where they differ.
     H.264 is left out on purpose: its first lookup gets Apple's GVA decoder (bit-exact); with ours joined, VideoToolbox's decoder
     service ran the plug-in's H.264 instead and two clips (CAVLC, B-pyramid) differed from the CPU decode there.
   - H.264 in QuickTime and Safari, which run it out of process in VideoToolbox's decoder service and get VideoToolbox's own
     "H.264 (GVA)" decoder there: done by Sunneva's second decision ("figure it out with h.264 and fix it", 2026-11-29), 5bec0e9.
     That decoder now reaches our VA driver (the function table it needs and the frame layout: `docs/avd-interface.md` "H.264"),
     which rebuilds SPS/PPS from AppleGVA's parsed ones and decodes with the plug-in's H.264 code (now RDNA4H264Decoder.mm).
     Card: 6 clips bit-exact through it, QuickTime's and Safari's H.264 decode on the card. Safari's AV1 works since the kext's key became `IOGVARDNA4VideoDecode`: WebKit's
     GPU-process sandbox reads only listed IORegistry properties, any `IOGVA` name among them (card-verified 2026-11-29, kext
     5d4e190d: `canPlayType` and MSE answer yes for AV1, which plays through our decoder in the GPU process).
   Seen once: after several decoder-service crashes in a row (since fixed), VideoToolbox stopped offering the hardware HEVC
   decoder (-12906, AppleGVA never loaded) until a reboot.
3. Encode: H.264 and HEVC (VideoToolbox's hardware encoder, e.g. QuickTime export and screen recording). Through AppleGVA, like
   decode, so it reaches every process (hardware encoders run in VTEncoderXPCService); the interface is in
   `docs/avd-interface.md` "Encode". The kext publishes AMD's encode keys (`IOGVAH264EncodeCapabilities`, `IOGVAHEVCEncode`,
   `IOGVAHEVCEncodeCapabilities`, with `rdna4-gva=1`); the VA driver encodes each picture with RDNA4Encoder.mm (Vulkan Video
   encode on RADV: I and P pictures, one reference, constant QP per picture) at the QP AppleGVA's own rate control chose, so
   bitrates and key-frame intervals asked of VideoToolbox are kept by AppleGVA.
   - H.264: done 2026-11-29. Card: VTCompressionSession reports VideoToolbox's "Apple H.264 (HW)" (`h264.gva`), and the
     streams decode cleanly: 720p 50.5 dB (constant QP), 1080p 47.2 dB at 8 Mbit/s (7.5 kept), 4K 45.1 dB at 20 Mbit/s,
     1366x766 51.6 dB, real-time 720p at 3 Mbit/s 44.4 dB (3.19 kept); `avconvert` (AVFoundation export) re-encodes a 4K HEVC
     clip to 1080p H.264 through it. Test tool: `userspace/video/vtencode.m`; the encoder alone: `test/vkencode.mm`.
   - HEVC: done 2026-11-29. VideoToolbox's "Apple HEVC (HW)" (AppleGVAHEVCEncoder, its own plug-in with its own rate
     control) finds our accelerator by AMD's Navi 21 name (the kext's `compareName`) and dlopens our driver through
     `/Library/GPUBundles/AMDRadeonVADriver2.bundle`, a link the installer makes. Card (kext 27541358): 720p 44.1 dB at
     4 Mbit/s (3.7 kept), 1080p 44.5 dB at 8 Mbit/s, 4K 49.6 dB at 20 Mbit/s, 1366x766 44.6 dB, 480 pictures at 80 Mbit/s
     (13 MB through the 7.4 MB ring, so it wraps) 52.1 dB; IDR pictures where the plug-in marks sync samples (every 30 and on
     scene changes; it ignores `MaxKeyFrameInterval`); `avconvert` exports 1080p HEVC through it.
   - Screen recordings (QuickTime's New Screen Recording, `screencapture -v`, the Screenshot toolbar) stay on the CPU.
     replayd writes them, and VideoToolbox builds its list of hardware encoders from the process's Metal devices
     (`h264.gva.<registry ID>`). replayd's sandbox (`com.apple.replayd.sb`: `deny file-map-executable` except system paths,
     `/Library/Video/Plug-Ins` and `/usr/local/lib`) refuses to map our driver from `/Library/GPUBundles`, so replayd has no
     Metal device and no `.gva` encoders. VideoToolbox then picks "Apple H.264 (SW)". Reproduced on the card (2026-12-01):
     `sandbox-exec` with `(deny file-map-executable (subpath "/Library/GPUBundles"))` drops every `.gva` entry from
     `VTCopyVideoEncoderList`, and vtencode gets `h264`, hardware no. `defaults write com.apple.coremedia VTEncodeServer
     -bool YES` does not help: the encoder runs in VTEncoderXPCService, but the session already asked for the software encoder.
     No writable place is mappable by both replayd and WebKit's GPU process: WebKit maps only `/System`, `/usr/lib` and the
     cryptexes, and reads `/Library/GPUBundles`. Moving the driver would fix recordings but break WebGL. A fix needs the sealed
     system volume or a kernel-side sandbox exception for replayd. Neither has been tried.

Needs the rig for step 0 on: video files to decode and someone to look at the result for step 2.
