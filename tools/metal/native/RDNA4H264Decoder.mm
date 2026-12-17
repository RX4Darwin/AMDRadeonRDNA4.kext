// RDNA4H264Decoder: see RDNA4H264Decoder.h. Moved from the plug-in's H.264 class (RDNA4VTDecoder.mm), 2026-11-29.
#include "RDNA4H264Decoder.h"

#include "RDNA4H264.h"
#include "RDNA4VkVideo.h"

#include <algorithm>
#include <string.h>
#include <vector>

#define LOG(...) VKV_LOG("vt: " __VA_ARGS__)

namespace h264 {

namespace {
constexpr uint32_t kH264Slots = 17;   // 16 references and the picture being decoded
} // namespace

struct Decoder::State {
	using Result = Decoder::Result;
	static constexpr Result badData = Decoder::badData, unsupported = Decoder::unsupported, failed = Decoder::failed;

	Result decode(const uint8_t *const *nals, const size_t *sizes, size_t nalCount, IOSurfaceRef surface) {
		bits_.clear();
		offsets_.clear();
		h264::Slice first;
		bool haveFirst = false, allIntra = true;
		for (size_t i = 0; i < nalCount; i++) {
			const uint8_t *nal = nals[i];
			const size_t size = sizes[i];
			if (!size)
				continue;
			const uint8_t type = nal[0] & 0x1f;
			if (type == 7 || type == 8) {
				if (!parameterSet(nal, size))
					return badData;
				continue;
			}
			if (type != 1 && type != 5)
				continue;   // (SEI, delimiters, ... ; partitions 2-4 are Extended profile only)
			std::vector<uint8_t> rbsp = h264::unescape(nal + 1, std::min<size_t>(size - 1, 64));   // (the header fits in 64 bytes)
			h264::Slice s;
			if (!h264::parseSlice(rbsp.data(), rbsp.size(), type, nal[0] >> 5 & 3, sps_, pps_, s)) {
				LOG("h264: slice header not parsed");
				return badData;
			}
			if (!haveFirst) {
				first = s;
				haveFirst = true;
			}
			allIntra &= s.intra();
			offsets_.push_back(uint32_t(bits_.size()));
			static const uint8_t startCode[3] = { 0, 0, 1 };
			bits_.insert(bits_.end(), startCode, startCode + 3);
			bits_.insert(bits_.end(), nal, nal + size);
		}
		if (!haveFirst)
			return badData;
		const h264::Pps &pps = pps_[first.ppsId];
		const h264::Sps &sps = sps_[pps.spsId];
		if (!sps.valid || !supported(sps))
			return unsupported;
		if (session_.session && (sps.width() != session_.width || sps.height() != session_.height)) {
			if (!first.idr()) {
				LOG("h264: size changed to %ux%u at a picture that is not IDR", sps.width(), sps.height());
				return unsupported;
			}
			LOG("h264: size changed from %ux%u to %ux%u", session_.width, session_.height, sps.width(), sps.height());
			vkv::destroy(session_);
			dpb_.reset();
			dirty_ = true;   // (the parameters belong to the session)
		}
		if (!session_.session && !setUp(sps))
			return failed;
		if (dirty_ && !updateParameters())
			return failed;

		int32_t poc[2], slot;
		std::vector<h264::Ref> refs;
		if (!dpb_.begin(sps, pps, first, poc, slot, refs)) {
			LOG("h264: no free DPB slot");
			return failed;
		}
		StdVideoDecodeH264PictureInfo pic {};
		pic.flags.is_intra = allIntra;
		pic.flags.IdrPicFlag = first.idr();
		pic.flags.is_reference = first.nalRefIdc != 0;
		pic.seq_parameter_set_id = sps.id;
		pic.pic_parameter_set_id = pps.id;
		pic.frame_num = uint16_t(first.frameNum);
		pic.idr_pic_id = uint16_t(first.idrPicId);
		pic.PicOrderCnt[0] = poc[0];
		pic.PicOrderCnt[1] = poc[1];
		VkVideoDecodeH264PictureInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR, nullptr, &pic,
			                                   uint32_t(offsets_.size()), offsets_.data() };
		StdVideoDecodeH264ReferenceInfo refInfo[kH264Slots + 1] {};
		VkVideoDecodeH264DpbSlotInfoKHR slotInfo[kH264Slots + 1] {};
		vkv::Slot slots[kH264Slots];
		uint32_t count = 0;
		for (const h264::Ref &r : refs) {
			if (count >= kH264Slots - 1)
				break;
			refInfo[count].flags.used_for_long_term_reference = r.longTerm;
			refInfo[count].FrameNum = uint16_t(r.longTerm ? r.longTermFrameIdx : r.frameNum);
			refInfo[count].PicOrderCnt[0] = r.poc[0];
			refInfo[count].PicOrderCnt[1] = r.poc[1];
			slotInfo[count] = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR, nullptr, &refInfo[count] };
			slots[count] = { r.slot, &slotInfo[count] };
			count++;
		}
		refInfo[kH264Slots].FrameNum = uint16_t(first.frameNum);
		refInfo[kH264Slots].PicOrderCnt[0] = poc[0];
		refInfo[kH264Slots].PicOrderCnt[1] = poc[1];
		slotInfo[kH264Slots] = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR, nullptr, &refInfo[kH264Slots] };
		const bool ok = vkv::decode(session_, bits_.data(), bits_.size(), &info, { slot, &slotInfo[kH264Slots] }, slots, count);
		dpb_.end(sps, first);
		if (!ok)
			return failed;
		cropped(sps, shownW_, shownH_);
		return vkv::copyOut(session_, surface, 0, 0, shownW_, shownH_) ? Decoder::ok : Decoder::failed;
	}

	bool showAgain(IOSurfaceRef surface) { return shownW_ && vkv::copyOut(session_, surface, 0, 0, shownW_, shownH_); }

	bool ready(uint32_t &w, uint32_t &h) const {
		w = shownW_;   // (the last picture's: the stream may have changed size since its first parameter sets)
		h = shownH_;
		if (w)
			return true;
		const h264::Sps *sps = activeSps();
		if (!sps || !supported(*sps))
			return false;
		cropped(*sps, w, h);
		return true;
	}

	~State() { vkv::destroy(session_); }

	// The picture without its frame cropping (4:2:0 frames: in units of 2 samples, 7.4.2.1.1).
	static void cropped(const h264::Sps &s, uint32_t &w, uint32_t &h) {
		w = s.width() - 2 * (s.cropLeft + s.cropRight);
		h = s.height() - 2 * (s.cropTop + s.cropBottom);
	}

	// Progressive 4:2:0 8-bit Baseline, Main or High, without slice groups (checked when the PPS parses), as VCN decodes it.
	static bool supported(const h264::Sps &s) {
		if (!s.frameMbsOnly || s.chromaFormatIdc != 1 || s.bitDepthLumaMinus8 || s.bitDepthChromaMinus8 ||
		    !(s.profileIdc == 66 || s.profileIdc == 77 || s.profileIdc == 100)) {
			LOG("h264: profile %u, chroma %u, %u bits, frame_mbs_only %d: not decoded here", s.profileIdc, s.chromaFormatIdc,
			    s.bitDepthLumaMinus8 + 8, s.frameMbsOnly);
			return false;
		}
		return true;
	}

	const h264::Sps *activeSps() const {
		for (const h264::Pps &p : pps_)
			if (p.valid && sps_[p.spsId].valid)
				return &sps_[p.spsId];
		return nullptr;
	}

	bool parameterSet(const uint8_t *nal, size_t size) {
		if (size < 2)
			return false;
		std::vector<uint8_t> rbsp = h264::unescape(nal + 1, size - 1);
		if ((nal[0] & 0x1f) == 7) {
			h264::Sps s;
			if (!h264::parseSps(rbsp.data(), rbsp.size(), s))
				return false;
			dirty_ |= !sps_[s.id].valid || rbsp != spsBytes_[s.id];
			spsBytes_[s.id] = rbsp;
			sps_[s.id] = s;
		} else {
			h264::Pps p;
			if (!h264::parsePps(rbsp.data(), rbsp.size(), sps_, p))
				return false;
			dirty_ |= !pps_[p.id].valid || rbsp != ppsBytes_[p.id];
			ppsBytes_[p.id] = rbsp;
			pps_[p.id] = p;
		}
		return true;
	}

	bool setUp(const h264::Sps &sps) {
		profile_.h264 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR, nullptr,
			              sps.profileIdc == 66 ? STD_VIDEO_H264_PROFILE_IDC_BASELINE
			              : sps.profileIdc == 77 ? STD_VIDEO_H264_PROFILE_IDC_MAIN : STD_VIDEO_H264_PROFILE_IDC_HIGH,
			              VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR };
		VkVideoDecodeH264CapabilitiesKHR caps { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR };
		return vkv::queryProfile(profile_.p, &profile_.h264, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, false, &caps) &&
		       vkv::create(session_, profile_.p, sps.width(), sps.height(), kH264Slots);
	}

	static void scaling(const h264::ScalingLists &in, StdVideoH264ScalingLists &out) {
		out.scaling_list_present_mask = in.present;
		out.use_default_scaling_matrix_mask = in.useDefault;
		memcpy(out.ScalingList4x4, in.list4x4, sizeof(out.ScalingList4x4));
		memcpy(out.ScalingList8x8, in.list8x8, sizeof(out.ScalingList8x8));
	}

	// Every parameter set the stream has given, as Vulkan's (session parameters made again when one changes).
	bool updateParameters() {
		std::vector<StdVideoH264SequenceParameterSet> spss;
		std::vector<StdVideoH264PictureParameterSet> ppss;
		std::vector<std::unique_ptr<StdVideoH264ScalingLists>> lists;
		for (const h264::Sps &s : sps_) {
			if (!s.valid)
				continue;
			StdVideoH264SequenceParameterSet v {};
			v.flags.constraint_set0_flag = s.constraints >> 7 & 1;
			v.flags.constraint_set1_flag = s.constraints >> 6 & 1;
			v.flags.constraint_set2_flag = s.constraints >> 5 & 1;
			v.flags.constraint_set3_flag = s.constraints >> 4 & 1;
			v.flags.constraint_set4_flag = s.constraints >> 3 & 1;
			v.flags.constraint_set5_flag = s.constraints >> 2 & 1;
			v.flags.direct_8x8_inference_flag = s.direct8x8Inference;
			v.flags.mb_adaptive_frame_field_flag = s.mbAdaptiveFrameField;
			v.flags.frame_mbs_only_flag = s.frameMbsOnly;
			v.flags.delta_pic_order_always_zero_flag = s.deltaPicOrderAlwaysZero;
			v.flags.separate_colour_plane_flag = s.separateColourPlane;
			v.flags.gaps_in_frame_num_value_allowed_flag = s.gapsInFrameNumAllowed;
			v.flags.qpprime_y_zero_transform_bypass_flag = s.qpprimeYZeroTransformBypass;
			v.flags.frame_cropping_flag = s.frameCropping;
			v.flags.seq_scaling_matrix_present_flag = s.scalingMatrixPresent;
			v.profile_idc = StdVideoH264ProfileIdc(s.profileIdc);
			v.level_idc = levelIdc(s.levelIdc);
			v.chroma_format_idc = StdVideoH264ChromaFormatIdc(s.chromaFormatIdc);
			v.seq_parameter_set_id = s.id;
			v.bit_depth_luma_minus8 = s.bitDepthLumaMinus8;
			v.bit_depth_chroma_minus8 = s.bitDepthChromaMinus8;
			v.log2_max_frame_num_minus4 = s.log2MaxFrameNumMinus4;
			v.pic_order_cnt_type = StdVideoH264PocType(s.pocType);
			v.offset_for_non_ref_pic = s.offsetForNonRefPic;
			v.offset_for_top_to_bottom_field = s.offsetForTopToBottomField;
			v.log2_max_pic_order_cnt_lsb_minus4 = s.log2MaxPocLsbMinus4;
			v.num_ref_frames_in_pic_order_cnt_cycle = uint8_t(s.offsetForRefFrame.size());
			v.max_num_ref_frames = s.maxNumRefFrames;
			v.pic_width_in_mbs_minus1 = s.widthInMbsMinus1;
			v.pic_height_in_map_units_minus1 = s.heightInMapUnitsMinus1;
			v.frame_crop_left_offset = s.cropLeft;
			v.frame_crop_right_offset = s.cropRight;
			v.frame_crop_top_offset = s.cropTop;
			v.frame_crop_bottom_offset = s.cropBottom;
			v.pOffsetForRefFrame = s.offsetForRefFrame.empty() ? nullptr : s.offsetForRefFrame.data();
			if (s.scalingMatrixPresent) {
				lists.push_back(std::make_unique<StdVideoH264ScalingLists>());
				scaling(s.scaling, *lists.back());
				v.pScalingLists = lists.back().get();
			}
			spss.push_back(v);
		}
		for (const h264::Pps &p : pps_) {
			if (!p.valid || !sps_[p.spsId].valid)
				continue;
			StdVideoH264PictureParameterSet v {};
			v.flags.transform_8x8_mode_flag = p.transform8x8Mode;
			v.flags.redundant_pic_cnt_present_flag = p.redundantPicCntPresent;
			v.flags.constrained_intra_pred_flag = p.constrainedIntraPred;
			v.flags.deblocking_filter_control_present_flag = p.deblockingFilterControlPresent;
			v.flags.weighted_pred_flag = p.weightedPred;
			v.flags.bottom_field_pic_order_in_frame_present_flag = p.bottomFieldPicOrderInFramePresent;
			v.flags.entropy_coding_mode_flag = p.entropyCodingMode;
			v.flags.pic_scaling_matrix_present_flag = p.scalingMatrixPresent;
			v.seq_parameter_set_id = p.spsId;
			v.pic_parameter_set_id = p.id;
			v.num_ref_idx_l0_default_active_minus1 = p.numRefIdxL0DefaultActiveMinus1;
			v.num_ref_idx_l1_default_active_minus1 = p.numRefIdxL1DefaultActiveMinus1;
			v.weighted_bipred_idc = StdVideoH264WeightedBipredIdc(p.weightedBipredIdc);
			v.pic_init_qp_minus26 = p.picInitQpMinus26;
			v.pic_init_qs_minus26 = p.picInitQsMinus26;
			v.chroma_qp_index_offset = p.chromaQpIndexOffset;
			v.second_chroma_qp_index_offset = p.secondChromaQpIndexOffset;
			if (p.scalingMatrixPresent) {
				lists.push_back(std::make_unique<StdVideoH264ScalingLists>());
				scaling(p.scaling, *lists.back());
				v.pScalingLists = lists.back().get();
			}
			ppss.push_back(v);
		}
		VkVideoDecodeH264SessionParametersAddInfoKHR add { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr,
			                                               uint32_t(spss.size()), spss.data(), uint32_t(ppss.size()), ppss.data() };
		VkVideoDecodeH264SessionParametersCreateInfoKHR h264 { VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR, nullptr,
			                                                   32, 256, &add };
		dirty_ = false;
		return vkv::setParameters(session_, &h264);
	}

	static StdVideoH264LevelIdc levelIdc(uint8_t level) {   // level_idc (10 x the level; 9 for 1b) as Vulkan's enumeration
		static const uint8_t levels[] = { 10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62 };
		for (size_t i = 0; i < sizeof(levels); i++)
			if (level <= levels[i])
				return StdVideoH264LevelIdc(i);
		return STD_VIDEO_H264_LEVEL_IDC_6_2;
	}

	h264::Sps sps_[32];
	h264::Pps pps_[256];
	std::vector<uint8_t> spsBytes_[32], ppsBytes_[256];
	bool dirty_ = true;
	uint32_t shownW_ = 0, shownH_ = 0;   // the last picture's (cropped) size
	h264::Dpb dpb_ { kH264Slots };
	struct {
		VkVideoDecodeH264ProfileInfoKHR h264 {};
		vkv::Profile p;
	} profile_;
	vkv::Session session_;
	std::vector<uint8_t> bits_;
	std::vector<uint32_t> offsets_;
};

Decoder::Decoder() : s_(new State) {}
Decoder::~Decoder() = default;
bool Decoder::parameterSet(const uint8_t *nal, size_t size) { return s_->parameterSet(nal, size); }
bool Decoder::ready(uint32_t &width, uint32_t &height) const { return s_->ready(width, height); }
bool Decoder::showAgain(IOSurfaceRef surface) { return s_->showAgain(surface); }
Decoder::Result Decoder::decode(const uint8_t *const *nals, const size_t *sizes, size_t count, IOSurfaceRef surface) {
	return s_->decode(nals, sizes, count, surface);
}

} // namespace h264
