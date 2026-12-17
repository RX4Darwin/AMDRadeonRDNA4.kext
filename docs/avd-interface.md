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
| 0x000 | `uint32` kind: 1 decode, 0x20 encode, 2 video processing (deinterlace, dither, ...), 0x80 conversion, 0x10, 0x200, 0x400 |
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
- **QueryAVDCommandStatus**: the list `{uint32 count; entries}`, 0x18 bytes each: the refcon at 0, a wait flag at 0xc, and out the
  status at 0x10 (1 done, 2 not yet, 3 with error 4 at 0x14: timed out) and an error at 0x14 (AMD:
  `AvdVAContext::QueryCommandStatus`). Anything but 1 makes AppleGVA log "query retun (0), query status (..)".
- **AVD_CmdInfo**: kind at 0 and sub-kind at 8 as in the function entries (decode: kind 1, HEVC 0x800; AMD also takes kind 0x80),
  the context (from `CreateContexts`) at 0x18, the decode data at 0x20, a dependency at 0x28. (0x30 is zero for HEVC: AMD reads
  an output there for other kinds only.)
- **The decode data (HEVC)**: byte 0 the picture's DPB slot (curr_idx), `int32` POC at 4, the **output `IOSurfaceRef` at 0x10**
  (AMD's `DecodePicture` hands it to `VAContext::getIOSurfaceBuffer`; read 2026-11-29 and decoded into on the card), 0x18
  AppleGVA's parsed SPS (93, the clip's level, at 0x40; AMD's HEVC branch reads +0xe10 of it: the size, `uint32` width and
  height), 0x20 the parsed PPS, `uint32` slice count at 0x28, the slice entries at 0x30, values at 0x38, 0x3c, 0x40 and 16 bytes
  at 0x44 (content protection: zero here).
- **A slice entry** (0x328 bytes): the bitstream buffer's CPU address at 0, its index in the pool at 8 (AMD looks the buffer up
  by it), the slice's offset in it at 0x10 (zero for the first; several slices not seen yet), its size at 0x18, the parsed slice
  header at 0x20 (References, below).
- **The bitstream buffer** holds the picture's slice NAL units only, Annex B (`00 00 00 01` + slice header and data); no VPS, SPS or
  PPS bytes appear in it or behind the decode data's pointers: the parameter sets come parsed.

## Decoding

The parsed SPS and PPS layouts, read from AMD's `AvdVcnHevcDecDataProcessor::SetDecodeMessageFields`, which copies their fields
into VCN's HEVC decode message (`rvcn_dec_message_hevc_t`, Mesa `src/amd/common/ac_vcn_dec.h`; Mesa's `build_hevc_msg` in
`ac_vcn_dec.c` names each field from VA-API-style parameters). `sps` = decode data +0x18 (AMD: `hevc_sequence_parameter_set_t`),
`pps` = +0x20 (`hevc_picture_parameter_set_t`); "b" a byte, "w" a 32-bit word (only its low byte reaches the message).

| Message field (Mesa name) | From |
|---|---|
| `sps_info_flags` bit 0 scaling_list_enabled | b sps+0x1154 |
| bit 1 amp_enabled, 2 sample_adaptive_offset_enabled, 3 pcm_enabled | b sps+0x2a34, +0x2a35, +0x2a36 |
| bit 4 pcm_loop_filter_disabled | b sps+0x2a48 |
| bit 5 long_term_ref_pics_present | b sps+0x8dd8 |
| bit 6 sps_temporal_mvp_enabled, 7 strong_intra_smoothing_enabled | b sps+0x8e80, +0x8e81 |
| bit 8 separate_colour_plane | b sps+0xe0c |
| `pps_info_flags` bit 0 dependent_slice_segments_enabled, 1 output_flag_present | b pps+0x8, +0x9 |
| bit 2 sign_data_hiding_enabled, 3 cabac_init_present | b pps+0x10, +0x11 |
| bit 4 constrained_intra_pred, 5 transform_skip_enabled, 6 cu_qp_delta_enabled | b pps+0x20, +0x21, +0x22 |
| bit 7 pps_slice_chroma_qp_offsets_present, 8 weighted_pred, 9 weighted_bipred, 10 transquant_bypass_enabled, 11 tiles_enabled, 12 entropy_coding_sync_enabled | b pps+0x30 .. +0x35 |
| bit 13 uniform_spacing | b pps+0x40 |
| bit 14 loop_filter_across_tiles_enabled, 15 pps_loop_filter_across_slices_enabled | b pps+0xec, +0xed |
| bit 16 deblocking_filter_override_enabled, 17 pps_deblocking_filter_disabled | b pps+0xef, +0xf0 |
| bit 18 lists_modification_present | b pps+0x19dc |
| bit 19 slice_segment_header_extension_present | b pps+0x19e4 |
| chroma_format | b sps+0xe08 |
| bit_depth_luma_minus8, bit_depth_chroma_minus8, log2_max_pic_order_cnt_lsb_minus4 | w sps+0xe2c, +0xe30, +0xe34 |
| sps_max_dec_pic_buffering_minus1 | w sps+0xe3c + 4 x (w sps+0x4: the highest temporal layer); AMD also uses it + 1 as the DPB size |
| log2_min_luma_coding_block_size_minus3, log2_diff_max_min_luma_coding_block_size | w sps+0x113c, +0x1140 |
| log2_min_transform_block_size_minus2, log2_diff_max_min_transform_block_size | w sps+0x1144, +0x1148 |
| max_transform_hierarchy_depth_inter, _intra | w sps+0x114c, +0x1150 |
| pcm_sample_bit_depth_luma_minus1, _chroma_minus1 | w sps+0x2a38, +0x2a3c |
| log2_min_pcm_luma_coding_block_size_minus3, log2_diff_max_min_pcm_luma_coding_block_size | w sps+0x2a40, +0x2a44 |
| num_extra_slice_header_bits | w pps+0xc |
| num_short_term_ref_pic_sets | w sps+0x2a4c (the sets: 0x188 bytes each from sps+0x2b34; byte 0 of each = its num_delta_pocs) |
| num_long_term_ref_pic_sps | b sps+0x8ddc |
| num_ref_idx_l0_default_active_minus1, _l1_ | b pps+0x14, +0x18 |
| pps_cb_qp_offset, pps_cr_qp_offset | b pps+0x28, +0x2c |
| pps_beta_offset_div2, pps_tc_offset_div2 | b pps+0xf4, +0xf8 |
| diff_cu_qp_delta_depth | b pps+0x24 |
| num_tile_columns_minus1, num_tile_rows_minus1 | w pps+0x38, +0x3c |
| column_width_minus1[i], row_height_minus1[i] | 16-bit from w pps+0x44 + 4i, pps+0x94 + 4i |
| log2_parallel_merge_level_minus2 | b pps+0x19e0 |
| init_qp_minus26 (message +0x74) | b pps+0x1c |
| num_delta_pocs_ref_rps_idx | the short-term set's byte 0 (sps+0x2b34 + 0x188 x index, the index from the picture's slice data) |
| curr_idx, curr_poc | b decode data +0, w decode data +4 |
| ref_pic_list, poc_list, ref_pic_set_st_curr_before / _after / lt_curr | the driver's own DPB bookkeeping, below |
| scaling lists | `setupScalingListBuffer(sps, pps)`: to be read |
| sps+0xe10 (64-bit) | the coded size AMD keeps for the decoder (`DecodePicture`) |

AMD's per-codec decode processors (`AvdAvcDecDataProcessor`, `AvdHevcDecDataProcessor`, `AvdVcn*DecDataProcessor`) take
AppleGVA's parsed parameter sets (`avc_seq_parameter_set_t`, `avc_pic_parameter_set_t`, ...) through `ScheduleAVDCommands`'
`AVD_CmdInfo` (`AvdVAContext::DecodePicture`) and `SetPictureDecodeParam`, and build VCN messages (`uvd_msg_s`) from them.

### References (AMD: `AvdHevcDecDataProcessor::decodeRPS`)

The driver keeps the DPB itself. Every decoded picture is remembered as {slot = decode data byte 0 (AppleGVA picks it: the
message's `curr_idx`), POC = decode data word 4}. For a new picture AMD reads the parsed **slice header** `S` = (decode data +0x30
-> +0x20) and turns its reference picture set into POCs:

| Slice header field | What |
|---|---|
| w S+0x108, w S+0x10c | NumNegativePics, NumPositivePics (the short-term set in use) |
| b S+0x114[i], b S+0x124[i] | used_by_curr_pic_s0 / _s1 |
| w S+0x134[i], w S+0x174[i] | DeltaPocS0 / DeltaPocS1 (a reference's POC = the current POC + delta) |
| w S+0x1b4, w S+0x1b8 | num_long_term_sps, num_long_term_pics |
| w S+0x7bc[i], b S+0x7fc[i], w S+0x80c[i], b S+0x24c[i] | the long-term entries: PocLsbLt, UsedByCurrPicLt (both already resolved from the SPS's list or the slice: card-checked 2026-12-17 on all 600 long-term pictures of LTRPSPS_A and RPS_E), DeltaPocMsbCycleLt (shifted by log2_max_pic_order_cnt_lsb, from w S+0x20), delta_poc_msb_present_flag (the last two from AMD's code only) |
| w S+0x1bc[i], w S+0x1fc[i], b S+0x23c[i] | the syntax itself (card-read): lt_idx_sps, poc_lsb_lt, used_by_curr_pic_lt_flag; SPS: lt_ref_pic_poc_lsb_sps[32] at sps+0x8de0, used_by_curr_pic_lt_sps_flag[32] at sps+0x8e60 |

Used negative ones are StCurrBefore, used positive ones StCurrAfter, the rest StFoll; long-term ones LtCurr / LtFoll (matched by full
POC, or by LSBs without an MSB). Each is looked up in the remembered pictures; the message gets `ref_pic_list[k]` = its slot,
`poc_list[k]` = its POC, and `ref_pic_set_st_curr_before` / `_after` / `lt_curr` = indices k into that list (0xff where unused).
In Vulkan Video terms: the references are the DPB slots, and `StdVideoDecodeH265PictureInfo`'s `RefPicSetStCurrBefore`, `After`
and `LtCurr` are the same lists (of slot indices).

## VP9 (read 2026-11-29 by logging AppleGVA's commands on the rig)

VideoToolbox's `AppleGVAVPXDecoder` ("VPX HW Decoder", `vp09`) needs `IOGVAXDecode` on the accelerator. On Macs only Intel's
accelerators publish it, so Intel's VA driver (`CHAL_VP9Decoder`) is the only other VA driver with VP9 for AppleGVA. AMD's has none.

- **Which function:** AppleGVA's VP9 flow creates its accelerator with codec 0x10, but looks its decode function up with codec 0x80
  (stripped code before `"[VP9] GVA error: ailed to create context"`). The function finder answers that with kind 1, sub-kind
  **0x1000**, no buddy. With only a sub-kind-0x10 entry, the session fails before `GetDriverParameter`.
- **Calls:** `CreateDriver`, `AllocateBitstreamBufferPool` (one 24 MiB buffer), `CreateContexts` (the function info: kind 1, sub-kind
  0x1000, the size at 0x20/0x24 as HEVC's), then per frame `ScheduleAVDCommands` and `QueryAVDCommandStatus`. AppleGVA asks for no
  context or driver parameters.
- **The command** (`AVD_CmdInfo`): kind 1 at 0, sub-kind 0x1000 at 8, engine 4 at 0x10, the context at 0x18, the decode data at
  0x20. From the second frame on, 0x38..0x50 point at AppleGVA's reference tables, and the frame's index is at 0x58.
- **The decode data:** at +0 a pointer to the frame's whole bitstream, one frame and not a superframe: the uncompressed header,
  compressed header and tiles. Its size is at +8 (32 bits). Then AppleGVA's own parse of the header, which the driver can ignore.
  The **output IOSurface** is at +0x1250 (a new one for each frame, hidden frames included: AppleGVA shows a hidden frame later
  from it). Further IOSurfaces follow every 0x1258 bytes (+0x24b0, +0x3708, ...), AppleGVA's references.

So a VA driver can decode VP9 from the bitstream alone, with its own header parser and DPB, as ours does (`RDNA4VP9Decoder.mm`).
Found by matching each pointer's first word against an IOSurface's Objective-C class (the non-pointer isa's class bits,
`0x00007ffffffffff8`); calling `CFGetTypeID` on a guessed pointer crashed the decoder service.

## H.264 (read 2026-11-29 on the rig; decoded by RDNA4VAH264.mm since 5bec0e9)

VideoToolbox's built-in "H.264 (GVA)" decoder (needs only `IOGVACodec`) reaches a VA driver once its function table has:

- the decoder: kind 1, sub-kind **0x8**, `rawb` in, `NV12` out, with a kind-0x10 **buddy** (sub-kind 1, `NV12` in, `NV12`/`2vuy`
  out);
- a kind-0x80 "conversion" entry (sub-kind 1, `rawb`) whose buddy is the decoder;
- a type-0 engine (AppleGVA compares the name of the engine of a kind-2 function, a NULL name when there is none: it crashed);
- a **post-processor**: kind 2, sub-kind **0x10**, `NV12` in, `NV12`/`420v`/`420f`/`2vuy` out. VideoToolbox's request lists such a
  function, and without a format converter (kind 0x10, sub-kind 0x20, only looked for when `2vuy` or `BGRA` is asked for) AppleGVA
  wants one that takes the decoder's output and gives the format asked for (stripped code at 0x7ffa0c5b3488 and 0x7ffa0c5b385c in
  the extracted AppleGVA). Without it the setup ends in `ctx_info.error = d`, printed only with `defaults write com.apple.AppleGVA
  enableSyslog -bool YES` (delete it afterwards); VideoToolbox then says -12913.
- The outputs carry `{fourcc, 5}`, as Intel's driver lists them (HEVC's and VP9's matching looks at the fourcc alone).

With those, `CreateContexts` gets two contexts (sub-kinds 0x8 and 0x10, the size at 0x20/0x24 as for HEVC) and every frame comes
as one `ScheduleAVDCommands` holding two command entries, the decoder's (kind 1) and its buddy's (kind 0x10 at command +0x40,
its data at +0x60):

| Where | What |
|---|---|
| command +0x30 -> +0x20 -> +0x10 | the output IOSurface (the +0x20 structure starts with the width and height); the buddy's data +0x10 is the same surface |
| our bitstream buffer (pool 0, the 2 MiB one) from offset 0 | the picture's slice NAL units in Annex B form (`00 00 00 01 65 ...`); SPS, PPS and SEI are not there |
| decode data +0x04, +0x14, +0x18 | frame_num, then picture order counts (0/0, 2/2 on the second frame) |
| decode data +0x260 -> | AppleGVA's parsed SPS (`avc_seq_parameter_set_t`, 32-bit fields), in the order AMD's AvdUveAvcHeaderEncode::encodeSPS writes it: profile_idc +0x4, constraint_set0..3 +0x8..+0x14, 4 bits +0x20, level_idc +0x24, seq_parameter_set_id +0x28, chroma_format_idc +0x2c, separate_colour_plane +0x30, bit depths +0x34/+0x38, qpprime_y_zero_transform_bypass +0x3c, seq_scaling_matrix_present +0x40 (then 8 present flags +0x44 and the lists, our reading), log2_max_frame_num_minus4 +0x404, pic_order_cnt_type +0x408, log2_max_pic_order_cnt_lsb_minus4 +0x40c, delta_pic_order_always_zero +0x410, offset_for_non_ref_pic +0x414, offset_for_top_to_bottom_field +0x418, num_ref_frames_in_pic_order_cnt_cycle +0x41c (offsets from +0x420), max_num_ref_frames +0x820, gaps +0x824, width/height in MBs minus 1 +0x828/+0x82c, frame_mbs_only +0x830, mb_adaptive +0x834, direct_8x8 +0x838, frame_cropping +0x83c (offsets +0x840..+0x84c), vui_present +0x850 |
| decode data +0x268 -> | the parsed PPS (encodePPS's order): pic_parameter_set_id +0x4, seq_parameter_set_id +0x8, entropy_coding_mode +0xc, bottom_field_pic_order_in_frame_present +0x10, num_slice_groups_minus1 +0x14 (slice groups to +0x88), num_ref_idx_l0/l1_default_active_minus1 +0x90/+0x94, weighted_pred +0x98, weighted_bipred_idc +0x9c, pic_init_qp/qs_minus26 +0xa0/+0xa4, chroma_qp_index_offset +0xa8, deblocking_filter_control_present +0xac, constrained_intra_pred +0xb0, redundant_pic_cnt_present +0xb4; then (read from a dump) transform_8x8_mode +0xb8, the scaling matrix +0xbc.., second_chroma_qp_index_offset +0x480 |
| decode data +0x278 | the picture's slice count |
| decode data +0x280 -> | the first slice's NAL header: {1, 0, nal_ref_idc, nal_unit_type} |
| decode data +0x288 -> | two arrays of pointers, one element per slice: the parsed slice headers from +0, from +0x800 each slice's {size with its 4-byte start code (22848 for a 22844-byte IDR slice), its header's length in bits}. The slices' data lie one after another from the bitstream buffer's start |

## Encode (read 2026-11-29 on the rig; encoded by RDNA4Encoder.mm through RDNA4VA.mm)

VideoToolbox's own H.264 encoder (`com.apple.videotoolbox.videoencoder.h264.gva`, inside VideoToolbox, run in VTEncoderXPCService)
is listed as a hardware encoder when the accelerator carries `IOGVAH264EncodeCapabilities`; Apple's HEVC one
(AppleGVAHEVCEncoder.bundle) wants `IOGVAHEVCEncode` and, separately, an IORegistry entry *named* one of AMD's or Intel's
accelerator classes (Baffin to Navi 23, `IntelAccelerator`; `IOServiceNameMatching`) carrying `IOGVACodec`, `IOGVAHEVCEncode` and
`IOVARendererID` on that entry itself ("[AppleGVAHEVC] Error: matching IOService failed" without one). The H.264 one runs
AppleGVA's encoder framework, whose AMD branch (`Branch_Encoder1_AMD2`) keeps its own reference handling and rate control; the
HEVC plug-in has its own (HevcEncodeController, its own rate control and scene-change detection). Either way the driver encodes
each picture as it is told.

**Functions.** Kind 0x20 is encode (AMD's `AvdVAContext::ScheduleCommand` sends it to `EncodePicture`); AMD lists sub-kinds 0x20,
0x800 and 0x1000 (entries 24 to 26 of its 41; NV12 in, `rawb` out, no buddy, engine 2 or 4). The H.264 encoder takes 0x800, the
HEVC plug-in 0x1000 (its session is the same: contexts, a kind-0x1b pixel pool, one bitstream buffer of width x height x 8). Kind 2
is video processing (AMD: deinterlace 0x20, dither 0x10, ...), not encode.

**Session.** `CreateContexts` (kind 0x20, sub-kind, the size rounded up to whole macroblocks: 1920x1088 for 1080p; the source
surface has the real size), then `AllocatePixelBufferPool` kind 0xe (three width x height byte
buffers: AppleGVA's per-macroblock QP maps, which it writes; the info: kind 0, width 8, height 0xc, count 0x10, at 0x18 entries of
0x38 bytes whose word at 0x30 points to where the driver puts each buffer's CPU address, as AMD's `AllocatePixelBufferPool` does;
AppleGVA crashed writing a QP map into a pool never given), `SetContextParameter` ids 4 and 5 (not read yet), and one bitstream
pool (kind 0x16, one buffer of width x height x 1.5 bytes). `GetDriverParameter` id 12 is asked; unanswered is fine.

**Per picture** one command, kind 0x20, context at 0x18, the encode data at 0x20 (0x488 bytes, AppleGVA's per-frame record):

| Encode data | What |
|---|---|
| +0x00 | the output ring: `uint32` pool kind (0x16), +4 the buffer's index in the pool, +8 the ring's size, +0xc the read offset (AppleGVA's), +0x10 the write offset (the driver's: past the picture) |
| +0x18, +0x1c | the picture's POC (H.264: 2 x frames since the IDR picture; 0 for an IDR picture) |
| +0x20 | the source `IOSurfaceRef` (NV12; AMD: `ProcessSrcBuff` reads it there) |
| +0x2c | the source's index (0 to 2, AppleGVA's pool) |
| +0x328 -> +0x10 | `uint32` the QP AppleGVA's rate control chose (20 without a bitrate; 39 at 1 Mbit/s for 720p) |
| +0x330 -> | the status block: +0 flags (0x4004), +0x6c the picture's size in **bits** (the driver's), +0x3c read too (not set) |

`Branch_Encoder1_AMD2::outputFrame` (stripped code at 0x7ffa0c609052 in the extracted AppleGVA) takes the picture from the ring
between the read and the write offset (wrapping at its size), the size from the status block (`byte_count = 0` and `write_offset =
read_offset` are its errors), and hands Annex B NAL units to VideoToolbox, which builds the format description from the parameter
sets in the IDR picture's access unit. `QueryAVDCommandStatus` only reports done (AMD writes status and error there, nothing else).

**HEVC.** AppleGVAHEVCEncoder does not load the VA driver through AppleGVA's `IODVDBundleName`: by the entry's `IOGVACodec` (a
"Gen7" to "Gen95" Intel name, or one containing "AMD") it dlopens a fixed driver, `/Library/GPUBundles/<name>` before
`/System/Library/Extensions/<name>` with `<name>` = `AMDRadeonVADriver2.bundle/Contents/MacOS/AMDRadeonVADriver2` for AMD,
and looks up `AVD_CreateAVDAccelerator`/`AVD_DestroyAVDAccelerator` there. The installer makes that path a link to our driver
(`tools/metal/native/install.sh`, the package). VideoToolbox gives the plug-in a `MetalRegistryID`; it then takes only a named
entry that is that Metal device's own accelerator (`-[MTLDevice acceleratorPort]` equal to the entry it found): a separate nub of
the right name is found and refused ("Encoder failed for all vendors"), so our accelerator answers to
`AMDRadeonX6000_AMDNavi21GraphicsAccelerator` in `compareName` and carries the keys itself (`src/rdna4accel.cpp`).

Its per-picture data (sub-kind 0x1000; read on the card, and as AMD's `AVDHevcEncDataProcessor` reads it):

| HEVC encode data | What |
|---|---|
| +0x04 | the picture's number |
| +0x10 | the source `IOSurfaceRef` |
| +0x20, +0x28 | the number of references (1 for a P picture), the reference's reconstructed `IOSurfaceRef` |
| +0x318, +0x320, +0x328, +0x330 | the VPS's, SPS's, PPS's and SEI's fields (AMD's driver writes the NAL units from them), set on the first picture only |
| +0x350 -> +0x14 | the slice type (2: I, 1: P). It sends I pictures on scene changes and every 30 pictures, without parameter sets, and marks them sync samples: we encode them as IDR pictures |
| +0x390 | the reconstructed picture's `IOSurfaceRef` (not written by us) |
| +0x398 | the bitstream buffer's index |
| +0x3a8 | `uint64` the ring's write offset after the picture (the driver's) |
| +0x3b0 -> +0x10 | `uint32` the QP the plug-in's rate control chose (QpMod 3 at +4) |
| +0x3b8 -> | the status block: +0x68 the access unit's size in **bits** (parameter sets included) |

The output is a ring over the whole bitstream buffer whose write offset the driver keeps from picture to picture (AMD's
`copyParamSetNaluToExtRing`, `copyBitstreamToExtRing`): each access unit goes where the last one ended, wrapping at the end, and
the plug-in takes the parameter sets out of the first one for the format description.
