// RDNA4Encoder: see RDNA4Encoder.h. Every picture is a reference; two DPB slots (the picture being encoded and the one it refers
// to). H.264: pic_order_cnt_type 2 (output order is decode order). HEVC: each P picture's short-term set, in its slice header, names
// the picture before it. RADV writes the slice headers and the parameter sets from Vulkan's codec structures (aligning HEVC's coded
// size itself and cropping with the conformance window).
#include "RDNA4Encoder.h"

#include "RDNA4VkVideo.h"

#include <algorithm>
#include <string.h>

#define LOG(...) VKV_LOG("encode: " __VA_ARGS__)

namespace enc {

namespace {

// H.264 Table A-1: the smallest level whose macroblock rate, frame size and bitrate (kbit/s, Baseline and Main; High allows 1.25
// times) take the stream.
struct H264Level { StdVideoH264LevelIdc idc; uint32_t mbps, fs, kbps; };
constexpr H264Level kH264Levels[] = {
	{ STD_VIDEO_H264_LEVEL_IDC_3_0, 40500, 1620, 10000 },      { STD_VIDEO_H264_LEVEL_IDC_3_1, 108000, 3600, 14000 },
	{ STD_VIDEO_H264_LEVEL_IDC_3_2, 216000, 5120, 20000 },     { STD_VIDEO_H264_LEVEL_IDC_4_0, 245760, 8192, 20000 },
	{ STD_VIDEO_H264_LEVEL_IDC_4_1, 245760, 8192, 50000 },     { STD_VIDEO_H264_LEVEL_IDC_4_2, 522240, 8704, 50000 },
	{ STD_VIDEO_H264_LEVEL_IDC_5_0, 589824, 22080, 135000 },   { STD_VIDEO_H264_LEVEL_IDC_5_1, 983040, 36864, 240000 },
	{ STD_VIDEO_H264_LEVEL_IDC_5_2, 2073600, 36864, 240000 },  { STD_VIDEO_H264_LEVEL_IDC_6_0, 4177920, 139264, 240000 },
	{ STD_VIDEO_H264_LEVEL_IDC_6_1, 8355840, 139264, 480000 }, { STD_VIDEO_H264_LEVEL_IDC_6_2, 16711680, 139264, 800000 },
};
// HEVC Table A.8 (Main tier): picture size and sample rate in luma samples, bitrate in kbit/s.
struct H265Level { StdVideoH265LevelIdc idc; uint64_t ps, sr; uint32_t kbps; };
constexpr H265Level kH265Levels[] = {
	{ STD_VIDEO_H265_LEVEL_IDC_3_0, 552960, 16588800, 6000 },       { STD_VIDEO_H265_LEVEL_IDC_3_1, 983040, 33177600, 10000 },
	{ STD_VIDEO_H265_LEVEL_IDC_4_0, 2228224, 66846720, 12000 },     { STD_VIDEO_H265_LEVEL_IDC_4_1, 2228224, 133693440, 20000 },
	{ STD_VIDEO_H265_LEVEL_IDC_5_0, 8912896, 267386880, 25000 },    { STD_VIDEO_H265_LEVEL_IDC_5_1, 8912896, 534773760, 40000 },
	{ STD_VIDEO_H265_LEVEL_IDC_5_2, 8912896, 1069547520, 60000 },   { STD_VIDEO_H265_LEVEL_IDC_6_0, 35651584, 1069547520, 60000 },
	{ STD_VIDEO_H265_LEVEL_IDC_6_1, 35651584, 2139095040, 120000 }, { STD_VIDEO_H265_LEVEL_IDC_6_2, 35651584, 4278190080, 240000 },
};

} // namespace

struct Encoder::State {
	Config c;
	VkVideoEncodeH264ProfileInfoKHR h264Profile { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR };
	VkVideoEncodeH265ProfileInfoKHR h265Profile { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR };
	VkVideoEncodeH264CapabilitiesKHR h264Caps { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR };
	VkVideoEncodeH265CapabilitiesKHR h265Caps { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR };
	vkv::Profile profile;
	vkv::Encoder encoder;
	// H.264
	StdVideoH264SequenceParameterSetVui vui {};
	StdVideoH264SequenceParameterSet sps {};
	StdVideoH264PictureParameterSet pps {};
	// HEVC
	StdVideoH265ProfileTierLevel ptl {};
	StdVideoH265DecPicBufMgr dpbMgr {};
	StdVideoH265VideoParameterSet vps {};
	StdVideoH265SequenceParameterSetVui vui5 {};
	StdVideoH265SequenceParameterSet sps5 {};
	StdVideoH265PictureParameterSet pps5 {};
	// rate control
	VkVideoEncodeH264RateControlInfoKHR h264Rate { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_INFO_KHR };
	VkVideoEncodeH265RateControlInfoKHR h265Rate { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_INFO_KHR };
	VkVideoEncodeRateControlLayerInfoKHR layer { VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_LAYER_INFO_KHR };
	VkVideoEncodeRateControlInfoKHR rate { VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR };
	std::vector<uint8_t> parameterSets;
	bool ok = false;
	static constexpr int32_t kMaxDpbSlots = 8;
	int32_t dpbSlots = 2;
	uint32_t frame = 0, sinceKey = 0, idrId = 0;   // pictures encoded, since the last IDR picture, IDR pictures
	int32_t lastSlot = -1;                         // the slot of the last picture (fallback when refKey is 0)
	uint64_t slotKey[kMaxDpbSlots] {};             // caller's reconKey stored in each DPB slot (0: empty)
	uint32_t slotUse[kMaxDpbSlots] {};             // frame+1 when each DPB slot was written (for LRU eviction)
	int32_t  slotPoc[kMaxDpbSlots] {};             // PicOrderCntVal of the picture in each DPB slot
	StdVideoEncodeH264ReferenceInfo refInfo[kMaxDpbSlots] {};
	StdVideoEncodeH265ReferenceInfo refInfo5[kMaxDpbSlots] {};

	void setUpH264(uint32_t mbW, uint32_t mbH) {
		vui.flags.video_signal_type_present_flag = 1;
		vui.flags.video_full_range_flag = c.fullRange;
		vui.flags.color_description_present_flag = 1;
		vui.flags.timing_info_present_flag = 1;
		vui.flags.fixed_frame_rate_flag = 1;
		vui.flags.bitstream_restriction_flag = 1;
		vui.video_format = 5;   // (unspecified)
		vui.colour_primaries = c.primaries;
		vui.transfer_characteristics = c.transfer;
		vui.matrix_coefficients = c.matrix;
		vui.num_units_in_tick = c.fpsDen;
		vui.time_scale = c.fpsNum * 2;
		vui.max_dec_frame_buffering = 1;
		sps.flags.direct_8x8_inference_flag = 1;
		sps.flags.frame_mbs_only_flag = 1;
		sps.flags.constraint_set1_flag = c.profile == 66;   // (constrained Baseline)
		sps.flags.vui_parameters_present_flag = 1;
		sps.profile_idc = StdVideoH264ProfileIdc(c.profile);
		const uint64_t mbps = uint64_t(mbW) * mbH * c.fpsNum / c.fpsDen, kbps = c.bitrate / (c.profile == 100 ? 1250 : 1000);
		sps.level_idc = h264Caps.maxLevelIdc;
		for (const H264Level &l : kH264Levels)
			if (l.idc <= h264Caps.maxLevelIdc && mbps <= l.mbps && mbW * mbH <= l.fs && kbps <= l.kbps) {
				sps.level_idc = l.idc;
				break;
			}
		sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
		sps.log2_max_frame_num_minus4 = 12;   // (16 bits: no wrap within a key interval)
		sps.pic_order_cnt_type = STD_VIDEO_H264_POC_TYPE_2;
		sps.max_num_ref_frames = 1;
		sps.pic_width_in_mbs_minus1 = mbW - 1;
		sps.pic_height_in_map_units_minus1 = mbH - 1;
		if (mbW * 16 != c.width || mbH * 16 != c.height) {
			sps.flags.frame_cropping_flag = 1;
			sps.frame_crop_right_offset = (mbW * 16 - c.width) / 2;
			sps.frame_crop_bottom_offset = (mbH * 16 - c.height) / 2;
		}
		sps.pSequenceParameterSetVui = &vui;
		pps.flags.deblocking_filter_control_present_flag = 1;
		pps.flags.entropy_coding_mode_flag = c.profile != 66;   // CABAC beyond Baseline
		pps.flags.transform_8x8_mode_flag = c.profile == 100;
	}

	void setUpH265() {
		const uint64_t ps = uint64_t(c.width) * c.height, sr = ps * c.fpsNum / c.fpsDen, kbps = c.bitrate / 1000;
		ptl.flags.general_progressive_source_flag = 1;
		ptl.flags.general_frame_only_constraint_flag = 1;
		ptl.general_profile_idc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
		ptl.general_level_idc = h265Caps.maxLevelIdc;
		for (const H265Level &l : kH265Levels)
			if (l.idc <= h265Caps.maxLevelIdc && ps <= l.ps && sr <= l.sr && kbps <= l.kbps) {
				ptl.general_level_idc = l.idc;
				break;
			}
		dpbMgr.max_dec_pic_buffering_minus1[0] = uint8_t(std::min<int32_t>(4, std::max<int32_t>(1, dpbSlots - 1)));
		vps.flags.vps_temporal_id_nesting_flag = 1;
		vps.flags.vps_sub_layer_ordering_info_present_flag = 1;
		vps.pDecPicBufMgr = &dpbMgr;
		vps.pProfileTierLevel = &ptl;
		vui5.flags.video_signal_type_present_flag = 1;
		vui5.flags.video_full_range_flag = c.fullRange;
		vui5.flags.colour_description_present_flag = 1;
		vui5.flags.vui_timing_info_present_flag = 1;
		vui5.video_format = 5;
		vui5.colour_primaries = c.primaries;
		vui5.transfer_characteristics = c.transfer;
		vui5.matrix_coeffs = c.matrix;
		vui5.vui_num_units_in_tick = c.fpsDen;
		vui5.vui_time_scale = c.fpsNum;
		sps5.flags.sps_temporal_id_nesting_flag = 1;
		sps5.flags.sps_sub_layer_ordering_info_present_flag = 1;
		sps5.flags.amp_enabled_flag = 1;
		sps5.flags.sample_adaptive_offset_enabled_flag = 1;   // (RADV clears it where VCN has none)
		sps5.flags.vui_parameters_present_flag = 1;
		sps5.chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420;
		sps5.pic_width_in_luma_samples = c.width;   // (RADV aligns it and crops)
		sps5.pic_height_in_luma_samples = c.height;
		sps5.log2_max_pic_order_cnt_lsb_minus4 = 12;
		sps5.max_transform_hierarchy_depth_inter = 3;
		sps5.max_transform_hierarchy_depth_intra = 3;
		sps5.pProfileTierLevel = &ptl;
		sps5.pDecPicBufMgr = &dpbMgr;
		sps5.pSequenceParameterSetVui = &vui5;
		pps5.flags.deblocking_filter_control_present_flag = 1;
		pps5.flags.pps_loop_filter_across_slices_enabled_flag = 1;
	}

	bool setUp() {
		if (!c.fpsNum || !c.fpsDen)
			c.fpsNum = 30, c.fpsDen = 1;
		if (!c.profile)
			c.profile = c.hevc ? 1 : 100;
		bool queried;
		if (c.hevc) {
			h265Profile.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
			queried = vkv::queryEncodeProfile(profile, &h265Profile, VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, &h265Caps);
		} else {
			h264Profile.stdProfileIdc = StdVideoH264ProfileIdc(c.profile);
			queried = vkv::queryEncodeProfile(profile, &h264Profile, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, &h264Caps);
		}
		if (!queried)
			return false;
		// Rate control: VBR (else CBR) around the average by VCN's own control, or none and a constant QP.
		const VkVideoEncodeRateControlModeFlagsKHR modes = profile.encodeCaps.rateControlModes;
		if (c.bitrate && modes & (VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR | VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR)) {
			const bool vbr = modes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
			layer.averageBitrate = std::min<uint64_t>(c.bitrate, profile.encodeCaps.maxBitrate);
			layer.maxBitrate = std::min<uint64_t>(vbr ? c.bitrate * 3 / 2 : c.bitrate, profile.encodeCaps.maxBitrate);
			layer.frameRateNumerator = c.fpsNum;
			layer.frameRateDenominator = c.fpsDen;
			rate.rateControlMode = vbr ? VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR : VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR;
			rate.layerCount = 1;
			rate.pLayers = &layer;
			rate.virtualBufferSizeInMs = 1000;
			rate.initialVirtualBufferSizeInMs = 500;
		} else {
			c.bitrate = 0;
			rate.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
		}
		h264Rate.flags = VK_VIDEO_ENCODE_H264_RATE_CONTROL_REGULAR_GOP_BIT_KHR | VK_VIDEO_ENCODE_H264_RATE_CONTROL_REFERENCE_PATTERN_FLAT_BIT_KHR;
		h264Rate.gopFrameCount = h264Rate.idrPeriod = c.keyInterval;
		h264Rate.temporalLayerCount = 1;
		h265Rate.flags = VK_VIDEO_ENCODE_H265_RATE_CONTROL_REGULAR_GOP_BIT_KHR | VK_VIDEO_ENCODE_H265_RATE_CONTROL_REFERENCE_PATTERN_FLAT_BIT_KHR;
		h265Rate.gopFrameCount = h265Rate.idrPeriod = c.keyInterval;
		h265Rate.subLayerCount = 1;
		rate.pNext = c.hevc ? static_cast<const void *>(&h265Rate) : &h264Rate;
		dpbSlots = c.hevc ? std::max<int32_t>(2, std::min<int32_t>(kMaxDpbSlots, int32_t(profile.caps.maxDpbSlots))) : 2;
		if (!vkv::create(encoder, profile, c.width, c.height, uint32_t(dpbSlots), &rate))
			return false;
		bool made;
		if (c.hevc) {
			setUpH265();
			VkVideoEncodeH265SessionParametersAddInfoKHR add { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr,
				                                               1, &vps, 1, &sps5, 1, &pps5 };
			VkVideoEncodeH265SessionParametersCreateInfoKHR ci { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR,
				                                                 nullptr, 1, 1, 1, &add };
			VkVideoEncodeH265SessionParametersGetInfoKHR gi { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_GET_INFO_KHR, nullptr,
				                                              VK_TRUE, VK_TRUE, VK_TRUE, 0, 0, 0 };
			made = vkv::setParameters(encoder, &ci) && vkv::parameterBytes(encoder, &gi, parameterSets);
		} else {
			setUpH264((c.width + 15) / 16, (c.height + 15) / 16);
			VkVideoEncodeH264SessionParametersAddInfoKHR add { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr,
				                                               1, &sps, 1, &pps };
			VkVideoEncodeH264SessionParametersCreateInfoKHR ci { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR,
				                                                 nullptr, 1, 1, &add };
			VkVideoEncodeH264SessionParametersGetInfoKHR gi { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR, nullptr,
				                                              VK_TRUE, VK_TRUE, 0, 0 };
			made = vkv::setParameters(encoder, &ci) && vkv::parameterBytes(encoder, &gi, parameterSets);
		}
		if (!made)
			return false;
		LOG("%{public}s %ux%u, profile %u, %{public}s %llu bit/s (QP %u), key interval %u", c.hevc ? "HEVC" : "H.264", c.width, c.height,
		    c.profile, c.bitrate ? "VBR/CBR at" : "constant QP, no rate", c.bitrate, c.qp, c.keyInterval);
		return true;
	}
	~State() { vkv::destroy(encoder); }
};

Encoder::Encoder(const Config &c) : s_(new State) {
	s_->c = c;
	s_->ok = c.width && c.height && s_->setUp();
}
Encoder::~Encoder() = default;
bool Encoder::ready() const { return s_->ok; }
const std::vector<uint8_t> &Encoder::parameterSets() const { return s_->parameterSets; }

bool Encoder::encode(IOSurfaceRef surface, bool forceKey, std::vector<uint8_t> &out, bool &key, int qp,
                     uint64_t refKey, uint64_t reconKey) {
	State &s = *s_;
	if (!s.ok)
		return false;
	const int32_t sliceQp = qp >= 0 && !s.c.bitrate ? std::min(qp, 51) : int32_t(s.c.qp);
	key = forceKey || s.lastSlot < 0 || (s.c.keyInterval && s.sinceKey >= s.c.keyInterval);
	if (key) {
		s.sinceKey = 0;
		for (int32_t i = 0; i < s.dpbSlots; i++) {
			s.slotKey[i] = 0;
			s.slotUse[i] = 0;
			s.slotPoc[i] = 0;
		}
	}
	int32_t refSlot = s.lastSlot;
	if (!key && s.c.hevc && refKey) {
		for (int32_t i = 0; i < s.dpbSlots; i++)
			if (s.slotKey[i] == refKey) {
				refSlot = i;
				break;
			}
	}
	int32_t slot = 0;
	if (!s.c.hevc) {
		slot = s.lastSlot == 0 ? 1 : 0;
	} else if (!key) {
		slot = -1;
		if (reconKey) {
			for (int32_t i = 0; i < s.dpbSlots; i++)
				if (i != refSlot && s.slotKey[i] == reconKey) {
					slot = i;
					break;
				}
		}
		if (slot < 0) {
			uint32_t oldest = UINT32_MAX;
			for (int32_t i = 0; i < s.dpbSlots; i++)
				if (i != refSlot && s.slotUse[i] < oldest) {
					oldest = s.slotUse[i];
					slot = i;
				}
		}
	}
	std::vector<uint8_t> bits;
	bool encoded;
	if (s.c.hevc) {
		StdVideoEncodeH265ReferenceListsInfo lists {};
		memset(lists.RefPicList0, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList0));
		memset(lists.RefPicList1, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList1));
		StdVideoH265ShortTermRefPicSet rps {};
		if (!key) {
			const int32_t delta = std::max<int32_t>(1, int32_t(s.sinceKey) - s.slotPoc[refSlot]);
			lists.RefPicList0[0] = uint8_t(refSlot);
			rps.num_negative_pics = 1;
			rps.used_by_curr_pic_s0_flag = 1;
			rps.delta_poc_s0_minus1[0] = uint16_t(delta - 1);
		}
		StdVideoEncodeH265PictureInfo pic {};
		pic.flags.is_reference = 1;
		pic.flags.IrapPicFlag = key;
		pic.flags.pic_output_flag = 1;
		pic.pic_type = key ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
		pic.PicOrderCntVal = int32_t(s.sinceKey);
		pic.pRefLists = &lists;
		pic.pShortTermRefPicSet = &rps;
		StdVideoEncodeH265SliceSegmentHeader header {};
		header.flags.first_slice_segment_in_pic_flag = 1;
		header.slice_type = key ? STD_VIDEO_H265_SLICE_TYPE_I : STD_VIDEO_H265_SLICE_TYPE_P;
		header.MaxNumMergeCand = 5;
		VkVideoEncodeH265NaluSliceSegmentInfoKHR slice { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR, nullptr,
			                                             sliceQp, &header };
		VkVideoEncodeH265PictureInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR, nullptr, 1, &slice, &pic };
		StdVideoEncodeH265ReferenceInfo &self = s.refInfo5[slot];
		self = {};
		self.pic_type = pic.pic_type;
		self.PicOrderCntVal = pic.PicOrderCntVal;
		VkVideoEncodeH265DpbSlotInfoKHR selfInfo { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR, nullptr, &self };
		VkVideoEncodeH265DpbSlotInfoKHR refInfo { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR, nullptr,
			                                      key ? nullptr : &s.refInfo5[refSlot] };
		const vkv::Slot ref { refSlot, &refInfo };
		encoded = vkv::encode(s.encoder, surface, &info, { slot, &selfInfo }, key ? nullptr : &ref, key ? 0 : 1, bits);
	} else {
		StdVideoEncodeH264ReferenceListsInfo lists {};
		memset(lists.RefPicList0, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList0));
		memset(lists.RefPicList1, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList1));
		if (!key)
			lists.RefPicList0[0] = uint8_t(s.lastSlot);
		StdVideoEncodeH264PictureInfo pic {};
		pic.flags.IdrPicFlag = key;
		pic.flags.is_reference = 1;
		pic.idr_pic_id = uint16_t(s.idrId);
		pic.primary_pic_type = key ? STD_VIDEO_H264_PICTURE_TYPE_IDR : STD_VIDEO_H264_PICTURE_TYPE_P;
		pic.frame_num = s.sinceKey;
		pic.PicOrderCnt = int32_t(2 * s.sinceKey);
		pic.pRefLists = &lists;
		StdVideoEncodeH264SliceHeader header {};
		header.slice_type = key ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P;
		VkVideoEncodeH264NaluSliceInfoKHR slice { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR, nullptr, sliceQp, &header };
		VkVideoEncodeH264PictureInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR, nullptr, 1, &slice, &pic, VK_FALSE };
		StdVideoEncodeH264ReferenceInfo &self = s.refInfo[slot];
		self = {};
		self.primary_pic_type = pic.primary_pic_type;
		self.FrameNum = pic.frame_num;
		self.PicOrderCnt = pic.PicOrderCnt;
		VkVideoEncodeH264DpbSlotInfoKHR selfInfo { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR, nullptr, &self };
		VkVideoEncodeH264DpbSlotInfoKHR refInfo { VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR, nullptr,
			                                      key ? nullptr : &s.refInfo[s.lastSlot] };
		const vkv::Slot ref { s.lastSlot, &refInfo };
		encoded = vkv::encode(s.encoder, surface, &info, { slot, &selfInfo }, key ? nullptr : &ref, key ? 0 : 1, bits);
	}
	if (!encoded) {
		LOG("picture %u not encoded", s.frame);
		return false;
	}
	out.clear();
	if (key)
		out = s.parameterSets;
	static const uint8_t start[4] = { 0, 0, 0, 1 };   // (the slice behind a start code, if the encoder wrote none)
	if (bits.size() < 4 || bits[0] || bits[1] || (bits[2] != 1 && (bits[2] || bits[3] != 1)))
		out.insert(out.end(), start, start + 4);
	out.insert(out.end(), bits.begin(), bits.end());
	if (key)
		s.idrId++;
	if (reconKey)
		for (int32_t i = 0; i < s.dpbSlots; i++)
			if (i != slot && s.slotKey[i] == reconKey)
				s.slotKey[i] = 0;
	s.slotKey[slot] = reconKey;
	s.slotPoc[slot] = int32_t(s.sinceKey);
	s.slotUse[slot] = s.frame + 1;
	s.lastSlot = slot;
	s.sinceKey++;
	s.frame++;
	return true;
}

} // namespace enc
