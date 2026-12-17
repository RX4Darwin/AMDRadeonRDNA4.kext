// The VA driver's HEVC decoder: AppleGVA's parsed parameter sets and slices (docs/avd-interface.md) decoded through RADV's
// Vulkan Video on the card's VCN, the picture copied into AppleGVA's output IOSurface. RADV is the driver bundle's own copy, opened
// in this process (VideoToolbox's decoder service: its sandbox lets it reach the card through our accelerator only, which RADV
// tries first). One Vulkan device per process, one video session per AppleGVA context; decoding is synchronous (the command is
// done when ScheduleAVDCommands returns).
#import <IOSurface/IOSurface.h>

#include "RDNA4VkVideo.h"

#include <algorithm>
#include <mutex>
#include <string.h>

namespace {

#define LOG(...) VKV_LOG("hevc: " __VA_ARGS__)

// H.265 4:2:0 Main and Main 10, what the capabilities offer AppleGVA (RDNA4VA.mm): 'NV12'/'420v' surfaces, and 'x420' ones (10 bits
// in 16, as VCN's P010).
struct Profile {
	VkVideoDecodeH265ProfileInfoKHR h265;
	vkv::Profile p;
};
Profile profiles[2];   // [0] Main, [1] Main 10
constexpr uint32_t kSlots = 17;   // H.265's 16 references and the picture being decoded

bool queryProfiles() {
	for (int ten = 0; ten < 2; ten++) {
		Profile &p = profiles[ten];
		p.h265 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR, nullptr,
			       ten ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10 : STD_VIDEO_H265_PROFILE_IDC_MAIN };
		VkVideoDecodeH265CapabilitiesKHR caps { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR };
		vkv::queryProfile(p.p, &p.h265, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, ten, &caps);
	}
	return profiles[0].p.ok;
}

// AppleGVA's parsed structures, by offset (docs/avd-interface.md).
uint8_t b(const uint8_t *p, size_t at) { return p[at]; }
uint32_t w(const uint8_t *p, size_t at) {
	uint32_t v;
	memcpy(&v, p + at, 4);
	return v;
}
template <typename T> T *ptr(const uint8_t *p, size_t at) {
	T *v;
	memcpy(&v, p + at, sizeof(v));
	return v;
}

struct Decoder {
	vkv::Session s;
	StdVideoH265SequenceParameterSet sps {};
	StdVideoH265PictureParameterSet pps {};
	StdVideoH265DecPicBufMgr dpbManager {};
	StdVideoH265ProfileTierLevel tierLevel {};
	StdVideoH265ScalingLists scalingLists {};
	bool slotUsed[kSlots] {};      // the pictures kept for reference: slot (AppleGVA's curr_idx) -> POC
	int32_t slotPoc[kSlots] {};
	uint32_t tiles = 0;            // pictures put at a place in their surface (logged once)
	bool broken = false;           // setting up failed: every picture is refused
};

// The scaling lists AppleGVA parsed (the PPS's at +0x100 when its +0xfc says it has them, else the SPS's at +0x1158; AMD's
// setupScalingListBuffer): 32-bit values in raster order, 4x4 at +0xac, 8x8 at +0x6ac, 16x16 at +0xcac (six lists of 0x100 bytes
// each), 32x32 at +0x12ac (two), the DC values at +0x18ac (six) and +0x18c4 (two). Vulkan, as VCN, wants each list in up-right
// diagonal order (the order AMD's tables give). False when the lists are all zero (none parsed).
bool readScalingLists(const uint8_t *l, StdVideoH265ScalingLists &out) {
	static const uint8_t diag4[16] = { 0, 4, 1, 8, 5, 2, 12, 9, 6, 3, 13, 10, 7, 14, 11, 15 };
	static const uint8_t diag8[64] = { 0, 8, 1, 16, 9, 2, 24, 17, 10, 3, 32, 25, 18, 11, 4, 40, 33, 26, 19, 12, 5, 48, 41, 34, 27, 20,
		                               13, 6, 56, 49, 42, 35, 28, 21, 14, 7, 57, 50, 43, 36, 29, 22, 15, 58, 51, 44, 37, 30, 23, 59, 52,
		                               45, 38, 31, 60, 53, 46, 39, 61, 54, 47, 62, 55, 63 };
	uint32_t any = 0;
	for (int m = 0; m < 6; m++) {
		for (int k = 0; k < 16; k++)
			any |= out.ScalingList4x4[m][k] = uint8_t(w(l, 0xac + 0x100 * m + 4 * diag4[k]));
		for (int k = 0; k < 64; k++) {
			any |= out.ScalingList8x8[m][k] = uint8_t(w(l, 0x6ac + 0x100 * m + 4 * diag8[k]));
			any |= out.ScalingList16x16[m][k] = uint8_t(w(l, 0xcac + 0x100 * m + 4 * diag8[k]));
		}
		out.ScalingListDCCoef16x16[m] = uint8_t(w(l, 0x18ac + 4 * m));
	}
	for (int m = 0; m < 2; m++) {
		for (int k = 0; k < 64; k++)
			any |= out.ScalingList32x32[m][k] = uint8_t(w(l, 0x12ac + 0x100 * m + 4 * diag8[k]));
		out.ScalingListDCCoef32x32[m] = uint8_t(w(l, 0x18c4 + 4 * m));
	}
	return any != 0;
}

// AppleGVA's parsed SPS and PPS as Vulkan's (one of each, id 0); the session's parameters made again when they change.
bool updateParameters(Decoder &d, const uint8_t *s, const uint8_t *p) {
	StdVideoH265SequenceParameterSet sps {};
	StdVideoH265DecPicBufMgr dpbManager {};
	sps.flags.scaling_list_enabled_flag = b(s, 0x1154);
	sps.flags.amp_enabled_flag = b(s, 0x2a34);
	sps.flags.sample_adaptive_offset_enabled_flag = b(s, 0x2a35);
	sps.flags.pcm_enabled_flag = b(s, 0x2a36);
	sps.flags.pcm_loop_filter_disabled_flag = b(s, 0x2a48);
	sps.flags.long_term_ref_pics_present_flag = b(s, 0x8dd8);
	sps.flags.sps_temporal_mvp_enabled_flag = b(s, 0x8e80);
	sps.flags.strong_intra_smoothing_enabled_flag = b(s, 0x8e81);
	sps.flags.separate_colour_plane_flag = b(s, 0xe0c);
	sps.chroma_format_idc = static_cast<StdVideoH265ChromaFormatIdc>(b(s, 0xe08));
	sps.pic_width_in_luma_samples = d.s.width;
	sps.pic_height_in_luma_samples = d.s.height;
	sps.sps_max_sub_layers_minus1 = static_cast<uint8_t>(w(s, 0x4) < 7 ? w(s, 0x4) : 6);
	sps.bit_depth_luma_minus8 = static_cast<uint8_t>(w(s, 0xe2c));
	sps.bit_depth_chroma_minus8 = static_cast<uint8_t>(w(s, 0xe30));
	sps.log2_max_pic_order_cnt_lsb_minus4 = static_cast<uint8_t>(w(s, 0xe34));
	sps.log2_min_luma_coding_block_size_minus3 = static_cast<uint8_t>(w(s, 0x113c));
	sps.log2_diff_max_min_luma_coding_block_size = static_cast<uint8_t>(w(s, 0x1140));
	sps.log2_min_luma_transform_block_size_minus2 = static_cast<uint8_t>(w(s, 0x1144));
	sps.log2_diff_max_min_luma_transform_block_size = static_cast<uint8_t>(w(s, 0x1148));
	sps.max_transform_hierarchy_depth_inter = static_cast<uint8_t>(w(s, 0x114c));
	sps.max_transform_hierarchy_depth_intra = static_cast<uint8_t>(w(s, 0x1150));
	sps.num_short_term_ref_pic_sets = static_cast<uint8_t>(w(s, 0x2a4c));
	sps.num_long_term_ref_pics_sps = b(s, 0x8ddc);
	if (sps.flags.pcm_enabled_flag) {
		sps.pcm_sample_bit_depth_luma_minus1 = static_cast<uint8_t>(w(s, 0x2a38));
		sps.pcm_sample_bit_depth_chroma_minus1 = static_cast<uint8_t>(w(s, 0x2a3c));
		sps.log2_min_pcm_luma_coding_block_size_minus3 = static_cast<uint8_t>(w(s, 0x2a40));
		sps.log2_diff_max_min_pcm_luma_coding_block_size = static_cast<uint8_t>(w(s, 0x2a44));
	}
	for (uint32_t i = 0; i <= sps.sps_max_sub_layers_minus1; i++)
		dpbManager.max_dec_pic_buffering_minus1[i] = static_cast<uint8_t>(w(s, 0xe3c + 4 * i));

	StdVideoH265PictureParameterSet pps {};
	pps.flags.dependent_slice_segments_enabled_flag = b(p, 0x8);
	pps.flags.output_flag_present_flag = b(p, 0x9);
	pps.flags.sign_data_hiding_enabled_flag = b(p, 0x10);
	pps.flags.cabac_init_present_flag = b(p, 0x11);
	pps.flags.constrained_intra_pred_flag = b(p, 0x20);
	pps.flags.transform_skip_enabled_flag = b(p, 0x21);
	pps.flags.cu_qp_delta_enabled_flag = b(p, 0x22);
	pps.flags.pps_slice_chroma_qp_offsets_present_flag = b(p, 0x30);
	pps.flags.weighted_pred_flag = b(p, 0x31);
	pps.flags.weighted_bipred_flag = b(p, 0x32);
	pps.flags.transquant_bypass_enabled_flag = b(p, 0x33);
	pps.flags.tiles_enabled_flag = b(p, 0x34);
	pps.flags.entropy_coding_sync_enabled_flag = b(p, 0x35);
	pps.flags.uniform_spacing_flag = b(p, 0x40);
	pps.flags.loop_filter_across_tiles_enabled_flag = b(p, 0xec);
	pps.flags.pps_loop_filter_across_slices_enabled_flag = b(p, 0xed);
	pps.flags.deblocking_filter_override_enabled_flag = b(p, 0xef);
	pps.flags.pps_deblocking_filter_disabled_flag = b(p, 0xf0);
	pps.flags.lists_modification_present_flag = b(p, 0x19dc);
	pps.flags.slice_segment_header_extension_present_flag = b(p, 0x19e4);
	pps.num_extra_slice_header_bits = static_cast<uint8_t>(w(p, 0xc));
	pps.num_ref_idx_l0_default_active_minus1 = b(p, 0x14);
	pps.num_ref_idx_l1_default_active_minus1 = b(p, 0x18);
	pps.init_qp_minus26 = static_cast<int8_t>(b(p, 0x1c));
	pps.diff_cu_qp_delta_depth = b(p, 0x24);
	pps.pps_cb_qp_offset = static_cast<int8_t>(b(p, 0x28));
	pps.pps_cr_qp_offset = static_cast<int8_t>(b(p, 0x2c));
	pps.pps_beta_offset_div2 = static_cast<int8_t>(b(p, 0xf4));
	pps.pps_tc_offset_div2 = static_cast<int8_t>(b(p, 0xf8));
	pps.log2_parallel_merge_level_minus2 = b(p, 0x19e0);
	pps.num_tile_columns_minus1 = static_cast<uint8_t>(w(p, 0x38));
	pps.num_tile_rows_minus1 = static_cast<uint8_t>(w(p, 0x3c));
	for (uint32_t i = 0; i < STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_COLS_LIST_SIZE; i++)
		pps.column_width_minus1[i] = static_cast<uint16_t>(w(p, 0x44 + 4 * i));
	for (uint32_t i = 0; i < STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_ROWS_LIST_SIZE; i++)
		pps.row_height_minus1[i] = static_cast<uint16_t>(w(p, 0x94 + 4 * i));

	sps.pProfileTierLevel = &d.tierLevel;   // (as d.sps has them, for the comparison)
	sps.pDecPicBufMgr = &d.dpbManager;
	StdVideoH265ScalingLists lists {};
	if (sps.flags.scaling_list_enabled_flag && readScalingLists(b(p, 0xfc) ? p + 0x100 : s + 0x1158, lists)) {
		pps.flags.pps_scaling_list_data_present_flag = 1;   // (Vulkan takes the PPS's lists before anything else)
		pps.pScalingLists = &d.scalingLists;
	}
	if (d.s.parameters && !memcmp(&lists, &d.scalingLists, sizeof(lists)) && !memcmp(&sps, &d.sps, sizeof(sps)) && !memcmp(&pps, &d.pps, sizeof(pps)) &&
	    !memcmp(&dpbManager, &d.dpbManager, sizeof(dpbManager)))
		return true;
	if (sps.flags.scaling_list_enabled_flag && !pps.pScalingLists)
		LOG("the stream uses scaling lists, AppleGVA gave none: decoded with H.265's default ones");
	d.scalingLists = lists;
	d.sps = sps;
	d.pps = pps;
	d.dpbManager = dpbManager;
	d.tierLevel.general_profile_idc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
	d.tierLevel.general_level_idc = STD_VIDEO_H265_LEVEL_IDC_6_2;
	StdVideoH265VideoParameterSet vps {};
	vps.vps_max_sub_layers_minus1 = sps.sps_max_sub_layers_minus1;
	vps.pDecPicBufMgr = &d.dpbManager;
	vps.pProfileTierLevel = &d.tierLevel;
	VkVideoDecodeH265SessionParametersAddInfoKHR add { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr, 1,
		                                               &vps, 1, &d.sps, 1, &d.pps };
	VkVideoDecodeH265SessionParametersCreateInfoKHR h265 { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR,
		                                                   nullptr, 1, 1, 1, &add };
	if (!vkv::setParameters(d.s, &h265))
		return false;
	LOG("parameters: AppleGVA's size %ux%u, %ux%u, %u short-term sets, max DPB %u, sub-layers %u", w(s, 0xe10), w(s, 0xe14), d.s.width, d.s.height, sps.num_short_term_ref_pic_sets,
	    dpbManager.max_dec_pic_buffering_minus1[sps.sps_max_sub_layers_minus1] + 1u, sps.sps_max_sub_layers_minus1 + 1u);
	return true;
}

// HEVC NAL unit type of the first NAL unit in `p` (after its start code).
int nalType(const uint8_t *p, size_t n) {
	for (size_t i = 0; i + 1 < n; i++)
		if (p[i] == 1)
			return p[i + 1] >> 1 & 0x3f;
		else if (p[i])
			break;
	return -1;
}

bool decode(Decoder &d, const uint8_t *data, IOSurfaceRef surface) {
	const uint8_t *sps = ptr<const uint8_t>(data, 0x18), *pps = ptr<const uint8_t>(data, 0x20);
	const uint32_t sliceCount = w(data, 0x28);
	const uint8_t *slices = ptr<const uint8_t>(data, 0x30);
	if (!sps || !pps || !slices || !sliceCount || sliceCount > 600) {
		LOG("decode data without parameter sets or slices (%u)", sliceCount);
		return false;
	}
	const uint32_t depthMinus8 = d.s.profile->bytes == 2 ? 2 : 0;   // the session's: Main 10 or Main
	if (w(sps, 0xe2c) != depthMinus8 || w(sps, 0xe30) != depthMinus8) {
		LOG("%u/%u bits in a %u-byte session: not decoded", w(sps, 0xe2c) + 8, w(sps, 0xe30) + 8, d.s.profile->bytes);
		return false;
	}
	// The slices: 0x328 bytes each, {bitstream buffer at 0, offset in it at 0x10, size at 0x18, the parsed slice header at 0x20}.
	const uint8_t *bitstream = ptr<const uint8_t>(slices, 0);
	uint32_t offsets[600], end = 0;
	for (uint32_t i = 0; i < sliceCount; i++) {
		const uint8_t *e = slices + 0x328 * i;
		offsets[i] = w(e, 0x10);
		if (offsets[i] + w(e, 0x18) > end)
			end = offsets[i] + w(e, 0x18);
	}
	const uint8_t *header = ptr<const uint8_t>(slices, 0x20);
	if (!bitstream || !header || !end)
		return false;
	if (!updateParameters(d, sps, pps))
		return false;

	const uint32_t slot = b(data, 0);
	int32_t poc;
	memcpy(&poc, data + 4, 4);
	const int type = nalType(bitstream + offsets[0], end - offsets[0]);
	StdVideoDecodeH265PictureInfo pic {};
	pic.flags.IrapPicFlag = type >= 16 && type <= 23;
	pic.flags.IdrPicFlag = type == 19 || type == 20;
	pic.flags.IsReference = 1;
	pic.flags.short_term_ref_pic_set_sps_flag = b(header, 0x24);
	if (!b(header, 0x24)) {   // the slice's own set, predicted from set num_short_term_ref_pic_sets - (delta_idx_minus1 + 1) (AMD's)
		const int k = int(d.sps.num_short_term_ref_pic_sets) - int(w(header, 0x30)) - 1;
		pic.NumDeltaPocsOfRefRpsIdx = k >= 0 ? b(sps, 0x2b34 + 0x188 * size_t(k)) : 0;
	}
	pic.PicOrderCntVal = poc;
	memset(pic.RefPicSetStCurrBefore, 0xff, sizeof(pic.RefPicSetStCurrBefore));
	memset(pic.RefPicSetStCurrAfter, 0xff, sizeof(pic.RefPicSetStCurrAfter));
	memset(pic.RefPicSetLtCurr, 0xff, sizeof(pic.RefPicSetLtCurr));
	if (pic.flags.IdrPicFlag)
		memset(d.slotUsed, 0, sizeof(d.slotUsed));

	// The references: the slice header's short-term set as POCs, found among the kept pictures (AMD's decodeRPS).
	bool inSet[kSlots] {}, longTerm[kSlots] {};
	uint32_t before = 0, after = 0;
	const uint32_t negatives = std::min(w(header, 0x108), 16u), positives = std::min(w(header, 0x10c), 16u);
	for (uint32_t i = 0; i < negatives + positives; i++) {
		const bool negative = i < negatives;
		const uint32_t j = negative ? i : i - negatives;
		int32_t delta;
		memcpy(&delta, header + (negative ? 0x134 : 0x174) + 4 * j, 4);
		const bool used = b(header, (negative ? 0x114 : 0x124) + j);
		uint32_t s = 0;
		while (s < kSlots && !(d.slotUsed[s] && d.slotPoc[s] == poc + delta))
			s++;
		if (s == kSlots) {
			if (used)
				LOG("POC %d: reference POC %d missing", poc, poc + delta);
			continue;
		}
		inSet[s] = true;
		if (used && negative && before < 8)
			pic.RefPicSetStCurrBefore[before++] = uint8_t(s);
		if (used && !negative && after < 8)
			pic.RefPicSetStCurrAfter[after++] = uint8_t(s);
	}
	// The long-term set, as AMD's decodeRPS reads it (docs/avd-interface.md): num_long_term_sps + num_long_term_pics entries
	// (w S+0x1b4, w S+0x1b8), each with PocLsbLt (w S+0x7bc[i]) and UsedByCurrPicLt (b S+0x7fc[i]) already taken from the SPS's
	// list or the slice (checked on the card against all 600 long-term pictures of the conformance streams LTRPSPS_A and RPS_E,
	// 2026-12-17), and delta_poc_msb_present_flag (b S+0x24c[i]) with DeltaPocMsbCycleLt (w S+0x80c[i]). A long-term picture is
	// the kept one, not in the short-term set, with that full POC, or those POC LSBs without an MSB (H.265 8.3.2).
	// ponytail: the MSB path follows AMD's offsets but no test stream has it.
	const uint32_t ltCount = std::min(w(header, 0x1b4) + w(header, 0x1b8), 16u);
	const uint32_t maxLsb = 1u << (d.sps.log2_max_pic_order_cnt_lsb_minus4 + 4);
	uint32_t ltCurr = 0;
	for (uint32_t i = 0; i < ltCount; i++) {
		const uint32_t lsb = w(header, 0x7bc + 4 * i);
		const bool msb = b(header, 0x24c + i);
		const int32_t full = poc - int32_t(w(header, 0x80c + 4 * i) * maxLsb) - int32_t(uint32_t(poc) & (maxLsb - 1)) + int32_t(lsb);
		uint32_t s = kSlots, matches = 0;
		for (uint32_t t = 0; t < kSlots; t++) {
			const bool same = msb ? d.slotPoc[t] == full : (uint32_t(d.slotPoc[t]) & (maxLsb - 1)) == lsb;
			if (d.slotUsed[t] && !inSet[t] && t != slot && same && matches++ == 0)
				s = t;   // (the first match)
		}
		if (matches > 1)
			LOG("POC %d: %u kept pictures for long-term POC LSB %u", poc, matches, lsb);
		if (s == kSlots) {
			if (b(header, 0x7fc + i))
				LOG("POC %d: long-term reference (POC LSB %u) missing", poc, lsb);
			continue;
		}
		inSet[s] = longTerm[s] = true;
		if (b(header, 0x7fc + i) && ltCurr < 8)
			pic.RefPicSetLtCurr[ltCurr++] = uint8_t(s);
	}

	if (slot >= kSlots) {
		LOG("slot %u out of range", slot);
		return false;
	}
	StdVideoDecodeH265ReferenceInfo refInfo[kSlots] {};
	VkVideoDecodeH265DpbSlotInfoKHR slotInfo[kSlots] {};
	vkv::Slot refs[kSlots];
	uint32_t refCount = 0;
	for (uint32_t s = 0; s < kSlots; s++) {
		slotInfo[s] = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR, nullptr, &refInfo[s] };
		if (!inSet[s] || s == slot)
			continue;
		refInfo[s].PicOrderCntVal = d.slotPoc[s];
		refInfo[s].flags.used_for_long_term_reference = longTerm[s];
		refs[refCount++] = { int32_t(s), &slotInfo[s] };
	}
	refInfo[slot].PicOrderCntVal = poc;
	VkVideoDecodeH265PictureInfoKHR h265 { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR, nullptr, &pic, sliceCount, offsets };
	if (!vkv::decode(d.s, bitstream, end, &h265, { int32_t(slot), &slotInfo[slot] }, refs, refCount)) {
		LOG("POC %d: not decoded", poc);
		return false;
	}
	// Kept for reference from now on: this picture and those in its set (the rest are no longer referenced, H.265 8.3.2).
	for (uint32_t s = 0; s < kSlots; s++)
		d.slotUsed[s] = d.slotUsed[s] && inSet[s];
	d.slotUsed[slot] = true;
	d.slotPoc[slot] = poc;
	// The tile's place (decode data +0x38, +0x3c: AMD's DecodePicture takes them when the context is in tile mode, multiples of 16).
	const uint32_t x = w(data, 0x38), y = w(data, 0x3c);
	if ((x || y) && !d.tiles++)
		LOG("tile at %u,%u (0x40 %u, 0x44 %08x %08x %08x %08x)", x, y, w(data, 0x40), w(data, 0x44), w(data, 0x48), w(data, 0x4c), w(data, 0x50));
	return vkv::copyOut(d.s, surface, x, y);
}

} // namespace

bool hevcAvailable() {
	vkv::Lease lease = vkv::Lease::acquire();
	if (!lease)
		return false;
	static std::mutex lock;
	std::lock_guard<std::mutex> hold(lock);
	if (!profiles[0].p.ok)
		queryProfiles();
	return profiles[0].p.ok;
}

void *hevcDecoderCreate() {
	return hevcAvailable() ? new Decoder : nullptr;
}

void hevcDecoderDestroy(void *decoder) {
	auto *d = static_cast<Decoder *>(decoder);
	if (!d)
		return;
	{
		std::lock_guard<std::mutex> hold(d->s.lock);   // (no decode in flight: decoding waits for the queues)
		vkv::destroy(d->s);
	}
	delete d;
}

bool hevcDecode(void *decoder, const uint8_t *data, uint32_t width, uint32_t height, IOSurfaceRef surface) {
	auto *d = static_cast<Decoder *>(decoder);
	if (!d || !data || !surface)
		return false;
	std::lock_guard<std::mutex> hold(d->s.lock);
	if (!d->s.session && !d->broken) {   // the profile from the first picture's SPS: Main 10 when its luma has 10 bits
		const uint8_t *sps = ptr<const uint8_t>(data, 0x18);
		const Profile &p = profiles[sps && w(sps, 0xe2c) == 2];
		d->broken = !p.p.ok || !vkv::create(d->s, p.p, width, height, kSlots);
	}
	if (d->broken)
		return false;
	return decode(*d, data, surface);
}
