# AppleGVA's VA driver interface ("AVD"), as read

What AppleGVA expects of a VA driver bundle, read from AMD's `AMDRadeonVADriver2` (7.1.6, Tahoe 26.6.2, which keeps its C++ symbol
names) and from AppleGVA's call sites (stripped). For route 3 of `docs/vcn-plan.md`: our driver bundle answers this interface
and decodes with RADV. Nothing here is AMD's code; only the shape of the interface.

How it was read: the rig's dyld shared cache copied to `Build/dsc-tahoe-26.6.2/`, the images taken out with
`ipsw dyld extract <cache> AMDRadeonVADriver2 AppleGVA AppleGVACore -o ex` (ipsw cannot disassemble x86 caches; the extracted
Mach-O files can be read with `otool -tV -p <symbol>`, whose stub names are wrong). On the rig, `dyld_info -disassemble` reads
AppleGVA in place but not the VA drivers.

## Loading

AppleGVA's `LoadAllGPUAccelerators` takes `IOVARendererID` and `IODVDBundleName` from the accelerator service and its
`PluginConnect` `dlopen`s `/Library/GPUBundles/<name>.bundle/Contents/MacOS/<name>`, else the same under
`/System/Library/Extensions/`, then looks up `AVD_CreateAVDAccelerator` and `AVD_DestroyAVDAccelerator`.

## AVD_CreateAVDAccelerator

`int AVD_CreateAVDAccelerator(AVDAccelerator **out, const CreateParams *params, DriverCaps *caps)`; 0 = success, AMD returns 5
for a null `params` or `caps` and 1 for a failure.

- AppleGVA zeroes `*out` and the 0x128 bytes of `caps` first, and after a success needs `*out` non-null; it then writes the
  renderer ID into `caps` word 0.
- `params` (AppleGVA's stack): `int` at 0, a pointer at 8 (into AppleGVA's plugin record), an `int` at 0x10 (AMD reads it as a
  bitmask and takes the highest set bit + 1 as a count), 16 bytes at 0x18 (AMD copies them). AMD then opens its accelerator's
  shared user client (`VAIOConnect`) and builds an `AvdCapability`.

### The accelerator object (AMD: 0x88 bytes, `operator new`)

| Offset | What |
|---|---|
| 0x00 | the driver's private state (AMD: 0x68 bytes) |
| 0x08 | `CreateDriver(void **driver, AVD_DriverCreate *)` |
| 0x10 | `DeleteDriver(void *driver)` |
| 0x18 | `CreateContexts(void *driver, AVD_DriverContextInit *)` |
| 0x20 | `DeleteContexts(void *driver, AVD_DriverContextDelete *)` |
| 0x28 | `GetBitstreamBufferInfo(void *driver, AVD_DriverBitstreamBufferRequirementInfo *)` |
| 0x30 | `AllocateBitstreamBufferPool(void *driver, AVD_DriverBitstreamBufferPoolInfo *)` |
| 0x38 | `FreeBitstreamBufferPool(void *driver, unsigned pool)` |
| 0x40 | `GetPixelBufferInfo(void *driver, AVD_DriverBufferRequirementInfo *)` |
| 0x48 | `AllocatePixelBufferPool(void *driver, AVD_DriverBufferPoolInfo *)` |
| 0x50 | `FreePixelBufferPool(void *driver, unsigned pool)` |
| 0x58 | `ScheduleAVDCommands(void *driver, AVD_CmdList *, AVD_RefConList *)` |
| 0x60 | `QueryAVDCommandStatus(void *driver, AVD_QueryList *)` |
| 0x68 | `SetContextParameter(void *driver, AVD_ContextParamList *)` |
| 0x70 | `GetContextParameter(void *driver, AVD_ContextParamList *)` |
| 0x78 | `SetDriverParameter(void *driver, AVD_DriverParamList *)` |
| 0x80 | `GetDriverParameter(void *driver, AVD_DriverParamList *)` |

(The names are AMD's `AvdVAInterface::` statics; AppleGVA calls the table, not a C++ vtable.)

### DriverCaps (0x128 bytes)

| Offset | What AMD writes |
|---|---|
| 0x00 | `0x1020002`, then `VAAcceleratorInfo::getVendorID(caps)` (AppleGVA overwrites word 0 with the renderer ID afterwards) |
| 0x04 | 0 |
| 0x08 | a pointer to the capability data: AMD's `AvdCapability` object + 8 (filled by `initDriverCapability`) |
| 0x10 | 1 (64-bit) |
| 0x18 | 0 |
| 0x1c | the driver's name, 16 bytes: `"ATIAVDVADriver "` |

With `caps` left zero (and any non-null `*out`), AppleGVA refuses the accelerator ("Error creating the physical accelerator")
without calling the table: it checks the capability data at 0x08 first.

### The capability data (`caps` + 0x08 points to it; AMD: `AvdCapability` + 8, filled by `initDriverCapability`)

| Offset | What |
|---|---|
| 0x00 | `uint32` engine count |
| 0x08 | `Engine **`: the engines |
| 0x10 | `uint32` function count |
| 0x18 | `Function **`: the functions the hardware has (AMD lists 41 kinds and keeps the available ones) |

**Engine** (0x98 bytes): `uint32` type at 0 (AMD: 0 `"uvd0 engine"` or 4 `"vcn0 engine"`, 1 `"graphics engine"`, 2 `"vce engine"`, 3
`"uvd1 engine"`, 5 `"vcn1 engine"`), its name at 4, a `uint64` at 0x88 (a per-chip throughput value from AMD's hardware table, the
same as the functions' bandwidth), `uint32` 0 at 0x90.

**Function** (0x438 bytes):

| Offset | What |
|---|---|
| 0x000 | `uint32` kind: 1 decode, 2 encode, 0x80 pixel processing, 0x10, 0x20, 0x200, 0x400 |
| 0x008 | `uint64` codec / sub-kind (decode: 0x2, 0x8 H.264, 0x10, 0x40, 0x200, 0x400 HEVC, 0x800 the 10-bit capable one, 0x1000000) |
| 0x010 | `uint32` the engine type it runs on (VCN decode: 4) |
| 0x018, 0x020 | `uint64` bandwidth, twice |
| 0x028 | `uint32` input format count, then at 0x02c up to 64 `{uint32 fourcc, uint32 1}` (decode: one, `'rawb'`) |
| 0x22c | `uint32` output format count, then at 0x230 up to 64 of the same (HEVC: `'NV12'`; the 0x800 one: `NV12`, `x420`, `420f`, `xf20`) |
| 0x430 | a "buddy" `Function *` or null (H.264's must be of kind 0x10; HEVC has none checked) |

How AppleGVA picks the decode function (stripped code at 0x7ffa0c5ae218 in the extracted AppleGVA): by its own codec value, it walks
the functions for kind 1 and sub-kind 0x400 (its codec 0x20: HEVC, no buddy check), 0x800 (0x40), 0x1000 (0x80), 0x8 or 0x200
with a kind-0x10 buddy (8), 0x10 with a buddy (0x10), 0x40 or 0x2 with a buddy (2).

### Which entry AppleGVA's HEVC decoder takes

Not 0x400: `createDecoderFunctionInfo` (AppleGVA, after asking `GetDriverParameter` for id 14) passes its codec value 0x40 to the
function finder, which wants kind 1, sub-kind **0x800** (AMD's entry 5), then that entry's input format `'rawb'` and the output
format it will ask for (`'NV12'`, or `'420v'` read as `NV12`). With only a 0x400 entry it fails as "Couldn't set the stream
resolution".

## The session (read 2026-11-29 by answering AppleGVA step by step on the rig)

Order of calls for a hardware HEVC session (VTDecoderXPCService): `AVD_CreateAVDAccelerator`, `CreateDriver`,
`AllocateBitstreamBufferPool`, `GetDriverParameter` (id 14), `CreateContexts`, then per frame `ScheduleAVDCommands` and
`QueryAVDCommandStatus`; at the end `FreeBitstreamBufferPool`, `DeleteContexts`, `DeleteDriver`, `AVD_DestroyAVDAccelerator`.
AppleGVA asks for no pixel buffer pool: it owns the output surfaces.

- **CreateDriver**`(void **driver, AVD_DriverCreate *)`: the driver handle out.
- **AllocateBitstreamBufferPool**`(driver, info)`: `info` = {`uint32` kind (0 or 0x16: pool 0, 5: pool 1), `uint32` size at 8
  (24 MiB for 1280x720 HEVC), fourcc `'rawb'` at 0xc, `uint32` count at 0x14 (1 to 32), at 0x18 an array the driver fills with
  each buffer's CPU address}; AppleGVA writes the bitstream into them (AMD: GPU-visible "AGP" memory).
- **GetDriverParameter**`(driver, list)`: `list` = {`uint32` count; {`uint32` id; `void *value`} *params}. AMD answers id 1 (two
  hardware words), 2 and 8 (content-protection key exchange), 9 (`{kind, sub, engine}` in, the function's bandwidth out at 0xc;
  1 if absent), 13 (`uint32` decoder bandwidth limit: the engine's units x 0x5a000), 14 (`value` = the capability data); others
  1 (unsupported).
- **CreateContexts**`(driver, init)`: `init` = {`AVD_DriverContextInfo *info`; out: the capability data}; `info` = {`uint32`
  count; `AVD_FunctionInfo **functions`; out: `void **contexts`}. An `AVD_FunctionInfo` (1280x720 HEVC): kind 1 at 0, sub-kind
  0x800 at 8, engine 4 at 0x10, `uint32` 41472000 at 0x18 (width x height x 45: the throughput asked for), width 0x20, height
  0x24, `{'rawb', 1}` at 0x28, `{'NV12', 1}` at 0x30, pointers at 0x50 and 0x60.

With these answered and the two per-frame calls doing nothing, VideoToolbox reports the session as hardware-accelerated and
delivers 8 frames for an 8-frame clip (their contents not decoded).

## The decode commands (read 2026-11-29)

- **ScheduleAVDCommands**`(driver, AVD_CmdList *, AVD_RefConList *)`: the list `{uint32 count; AVD_CmdInfo **commands}`, the
  refcons `{uint32 count (the same); void **refcons}`, one driver handle written per command (AMD: a `_CommandRefCon` from
  `VAContext::getRefCon`); `QueryAVDCommandStatus(driver, AVD_QueryList *)` is then asked about them.
- **AVD_CmdInfo**: kind at 0 and sub-kind at 8 as in the function entries (decode: kind 1, HEVC 0x800; AMD also takes kind 0x80),
  the context (from `CreateContexts`) at 0x18, the decode data at 0x20, a dependency at 0x28, the output at 0x30, whose +0x20 ->
  +0x10 is the output `IOSurfaceRef` (AMD: `DecodePicture`, `VAContext::getIOSurfaceBuffer`).
- **The decode data (HEVC)**: `uint32` frame counters at 0 and 4, pointers at 0x10 (per picture), 0x18 (AppleGVA's parsed SPS: 93,
  the clip's level, at 0x40; AMD's HEVC branch reads +0xe10 of it), 0x20 (the parsed PPS), `uint32` 1 at 0x28, the bitstream
  buffer at 0x30, values at 0x38, 0x3c, 0x40 and 16 bytes at 0x44 (zero here).
- **The bitstream buffer** holds the picture's slice NAL units only, Annex B (`00 00 00 01` + slice header and data); no VPS, SPS or
  PPS bytes appear in it or behind the decode data's pointers: the parameter sets come parsed.

## Decoding (to be read)

The parsed SPS and PPS layouts: AMD's `AvdVcnHevcDecDataProcessor::Process` copies their fields into VCN's HEVC decode message,
whose layout Mesa has (`rvcn_dec_message_hevc_t`, `src/amd/common/ac_vcn_dec.h`), which names each field.

AMD's per-codec decode processors (`AvdAvcDecDataProcessor`, `AvdHevcDecDataProcessor`, `AvdVcn*DecDataProcessor`) take
AppleGVA's parsed parameter sets (`avc_seq_parameter_set_t`, `avc_pic_parameter_set_t`, ...) through `ScheduleAVDCommands`'
`AVD_CmdInfo` (`AvdVAContext::DecodePicture`) and `SetPictureDecodeParam`, and build VCN messages (`uvd_msg_s`) from them.
