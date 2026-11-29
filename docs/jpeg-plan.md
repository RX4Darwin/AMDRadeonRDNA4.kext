# Hardware JPEG decode, plan

Status, 2026-11-29: step 1 is half done. On the card the kext starts the JPEG block, its ring and IB test pass, and the N48N
JPEG queue runs client decodes; on one boot every still image came out within ±1 of the CPU decode. But when a picture is really
finished cannot yet be told reliably (below), so results varied between boots and the VideoToolbox front end is **not in the
tree**: it is kept outside it, as patches and files in `docs/notes/jpeg-frontend/` (`frontend.patch` for the plug-in, its
`Info.plist` and `build.sh`; `RDNA4VA-jpeg.patch` for the Metal driver's registration; `RDNA4JpegDecoder.{h,mm}` go to
`tools/metal/native/`). Step 2 (whether ImageIO can reach the card) is read; findings below.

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
- **Decode command** (`RDNA4JpegDecoder.mm`, in `docs/notes/jpeg-frontend/`): Mesa's `vcn_jpeg_build_decode_cmd` for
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
  can trust to belong to the job just submitted. Next: a completion the decoder itself writes to memory, or the JPEG trap
  interrupt (`VCN_5_0__SRCID__JPEG_DECODE`, which Linux's fence processing runs on), read from Linux and Mesa before
  more register sequences are tried on the card.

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

Not built towards: Sunneva's decision (2026-11-29: step 2 is investigation only).

Tools: `userspace/video/iiodecode.m` (an image through ImageIO, the driver's decoders registered first if asked);
AppleVPA's strings and disassembly from the Tahoe dyld cache (`Build/dsc-tahoe-26.6.2`, `ipsw dyld extract ... AppleVPA`;
x86_64 caches are read with `otool -tV`, ipsw disassembles arm64 only, and the preference names came from the cfstrings with
`ipsw dyld dump`).
