// RDNA4VTDecoder: the driver's VideoToolbox decoder plug-in (route 4 of docs/vcn-plan.md): VideoToolbox loads it from
// /Library/Video/Plug-Ins (CMClassImplementations in its Info.plist) or registers it in a test process
// (RDNA4RegisterVideoDecoders), and it decodes on the card's VCN through RADV (RDNA4VkVideo). H.264 so far (RDNA4H264.cpp parses
// it), VP9 (RDNA4VP9.cpp) and AV1 (RDNA4AV1.cpp).
//
// VideoToolbox's decoder interface is not in the SDK: it is read from Apple's own plug-ins (AV1DecoderSW's vtable, 2026-11-29).
// A decoder is a CMBaseObject made by CMDerivedObjectCreate from {reserved, base class, decoder class}, both classes packed to 4
// bytes; the decoder class (version 1) has startSession, decodeFrame, copySupportedPropertyDictionary, setProperties,
// copySerializableProperties, canAcceptFormatDescription and finishDelayedFrames. Pictures go back to VideoToolbox through
// VTDecoderSessionEmitDecodedFrame, in decode order (VideoToolbox's client reorders them).
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "RDNA4AV1.h"
#include "RDNA4H264.h"
#include "RDNA4VP9.h"
#include "RDNA4VkVideo.h"

#include <memory>
#include <vector>

#define LOG(...) VKV_LOG("vt: " __VA_ARGS__)

extern "C" {
typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;
typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const struct OpaqueCMBaseClassID *CMBaseClassID;

#pragma pack(push, 4)
struct CMBaseClass {
	uint32_t version;
	size_t derivedStorageSize;
	Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus (*invalidate)(CMBaseObjectRef);
	void (*finalize)(CMBaseObjectRef);
	CFStringRef (*copyFormattingDesc)(CMBaseObjectRef, CFDictionaryRef);
	CFStringRef (*copyDebugDesc)(CMBaseObjectRef);
	OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus (*notificationBarrier)(CMBaseObjectRef);
	const void *reserved[2];
};
struct VTVideoDecoderClass {
	uint32_t version;
	OSStatus (*startSession)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
	OSStatus (*decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *);
	OSStatus (*copySupportedPropertyDictionary)(VTVideoDecoderRef, CFDictionaryRef *);
	OSStatus (*setProperties)(VTVideoDecoderRef, CFDictionaryRef);
	OSStatus (*copySerializableProperties)(VTVideoDecoderRef, CFAllocatorRef, CFDictionaryRef *);
	Boolean (*canAcceptFormatDescription)(VTVideoDecoderRef, CMFormatDescriptionRef);
	OSStatus (*finishDelayedFrames)(VTVideoDecoderRef);
	const void *reserved[5];
};
#pragma pack(pop)
struct CMBaseVTable {
	const void *reserved;
	const CMBaseClass *baseClass;
	const VTVideoDecoderClass *derivedClass;
};

CMBaseClassID VTVideoDecoderGetClassID(void);
CMBaseObjectRef VTVideoDecoderGetCMBaseObject(VTVideoDecoderRef);
OSStatus CMDerivedObjectCreate(CFAllocatorRef, const CMBaseVTable *, CMBaseClassID, CMBaseObjectRef *);
void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession, CFDictionaryRef);
CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(VTVideoDecoderSession);
OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession, VTVideoDecoderFrame, OSStatus, VTDecodeInfoFlags, CVImageBufferRef);
OSStatus VTRegisterVideoDecoderWithInfo(CMVideoCodecType, CFDictionaryRef,
                                        OSStatus (*)(FourCharCode, CFAllocatorRef, VTVideoDecoderRef *));
extern const CFStringRef kVTVideoDecoder_IsHardwareAccelerated;
}

namespace {

// A codec's part of a decoder: its stream's start (from the format description), one sample at a time into a surface.
class Codec {
public:
	virtual ~Codec() = default;
	virtual bool start(CMVideoFormatDescriptionRef format) = 0;
	// `shown`: whether the sample had a picture to show (a VP9 sample may hold only a hidden frame).
	virtual OSStatus decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown) = 0;
	virtual void size(uint32_t &w, uint32_t &h) const = 0;
	virtual OSType pixelFormat() const { return kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange; }
};

// ---- H.264 -----------------------------------------------------------------------------------------------------------------

constexpr uint32_t kH264Slots = 17;   // 16 references and the picture being decoded

struct H264Profile {
	VkVideoDecodeH264ProfileInfoKHR h264 {};
	vkv::Profile p;
};

class H264 : public Codec {
public:
	// The stream's parameter sets, from the avcC of the format description: false if it is not one this decodes.
	bool start(CMVideoFormatDescriptionRef format) override {
		CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
		CFDataRef avcC = atoms ? (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("avcC")) : nullptr;
		if (!avcC || CFGetTypeID(avcC) != CFDataGetTypeID() || CFDataGetLength(avcC) < 7) {
			LOG("h264: no avcC");
			return false;
		}
		const uint8_t *c = CFDataGetBytePtr(avcC);
		const size_t n = size_t(CFDataGetLength(avcC));
		lengthSize_ = (c[4] & 3) + 1;
		size_t at = 6;
		for (int kind = 0; kind < 2; kind++) {   // SPSs, then PPSs (ISO/IEC 14496-15 5.3.3.1)
			if (at >= n)
				return false;
			const uint32_t count = kind ? c[at] : c[5] & 0x1f;
			at += kind ? 1 : 0;
			for (uint32_t i = 0; i < count; i++) {
				if (at + 2 > n)
					return false;
				const size_t size = size_t(c[at]) << 8 | c[at + 1];
				at += 2;
				if (at + size > n || !parameterSet(c + at, size))
					return false;
				at += size;
			}
		}
		const h264::Sps *sps = activeSps();
		if (!sps || !supported(*sps))
			return false;
		return true;
	}

	// One access unit (length-prefixed NAL units) into `surface`.
	OSStatus decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown) override {
		shown = true;
		bits_.clear();
		offsets_.clear();
		h264::Slice first;
		bool haveFirst = false, allIntra = true;
		for (size_t at = 0; at + lengthSize_ <= n;) {
			size_t size = 0;
			for (uint32_t i = 0; i < lengthSize_; i++)
				size = size << 8 | p[at + i];
			at += lengthSize_;
			if (!size || at + size > n)
				break;
			const uint8_t *nal = p + at;
			at += size;
			const uint8_t type = nal[0] & 0x1f;
			if (type == 7 || type == 8) {
				if (!parameterSet(nal, size))
					return kVTVideoDecoderBadDataErr;
				continue;
			}
			if (type != 1 && type != 5)
				continue;   // (SEI, delimiters, ... ; partitions 2-4 are Extended profile only)
			std::vector<uint8_t> rbsp = h264::unescape(nal + 1, std::min<size_t>(size - 1, 64));   // (the header fits in 64 bytes)
			h264::Slice s;
			if (!h264::parseSlice(rbsp.data(), rbsp.size(), type, nal[0] >> 5 & 3, sps_, pps_, s)) {
				LOG("h264: slice header not parsed");
				return kVTVideoDecoderBadDataErr;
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
			return kVTVideoDecoderBadDataErr;
		const h264::Pps &pps = pps_[first.ppsId];
		const h264::Sps &sps = sps_[pps.spsId];
		if (!sps.valid || !supported(sps))
			return kVTVideoDecoderUnsupportedDataFormatErr;
		if (!session_.session && !setUp(sps))
			return kVTVideoDecoderMalfunctionErr;
		if (sps.width() != session_.width || sps.height() != session_.height) {
			LOG("h264: size changed to %ux%u within a session", sps.width(), sps.height());
			return kVTVideoDecoderUnsupportedDataFormatErr;
		}
		if (dirty_ && !updateParameters())
			return kVTVideoDecoderMalfunctionErr;

		int32_t poc[2], slot;
		std::vector<h264::Ref> refs;
		if (!dpb_.begin(sps, pps, first, poc, slot, refs)) {
			LOG("h264: no free DPB slot");
			return kVTVideoDecoderMalfunctionErr;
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
			return kVTVideoDecoderMalfunctionErr;
		uint32_t w, h;
		cropped(sps, w, h);
		return vkv::copyOut(session_, surface, 0, 0, w, h) ? noErr : kVTVideoDecoderMalfunctionErr;
	}

	// The output size VideoToolbox's pixel buffers need (the cropped picture).
	void size(uint32_t &w, uint32_t &h) const override {
		w = h = 0;
		if (const h264::Sps *sps = activeSps())
			cropped(*sps, w, h);
	}

	~H264() override { vkv::destroy(session_); }

private:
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

	uint32_t lengthSize_ = 4;
	h264::Sps sps_[32];
	h264::Pps pps_[256];
	std::vector<uint8_t> spsBytes_[32], ppsBytes_[256];
	bool dirty_ = true;
	h264::Dpb dpb_ { kH264Slots };
	H264Profile profile_;
	vkv::Session session_;
	std::vector<uint8_t> bits_;
	std::vector<uint32_t> offsets_;
};

// ---- VP9 -------------------------------------------------------------------------------------------------------------------

constexpr uint32_t kVP9Slots = 9;   // the eight reference frames and the frame being decoded

class VP9 : public Codec {
public:
	// Profile 0 (8 bits) or 2 (10 bits), 4:2:0, from the vpcC (ISO/IEC 14496 VP codec configuration: version and flags, then
	// profile, level, bitDepth << 4 | chromaSubsampling << 1 | videoFullRangeFlag).
	bool start(CMVideoFormatDescriptionRef format) override {
		const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format);
		width_ = uint32_t(d.width);
		height_ = uint32_t(d.height);
		CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
		CFDataRef vpcC = atoms ? (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("vpcC")) : nullptr;
		uint32_t profile = 0, depth = 8, chroma = 1;
		if (vpcC && CFGetTypeID(vpcC) == CFDataGetTypeID() && CFDataGetLength(vpcC) >= 7) {
			const uint8_t *c = CFDataGetBytePtr(vpcC);
			profile = c[4];
			depth = c[6] >> 4;
			chroma = c[6] >> 1 & 7;
		}
		if (!(profile == 0 && depth == 8) && !(profile == 2 && depth == 10)) {
			LOG("vp9: profile %u, %u bits: not decoded here", profile, depth);
			return false;
		}
		if (chroma > 1) {   // (0, 1: 4:2:0)
			LOG("vp9: chroma subsampling %u: not decoded here", chroma);
			return false;
		}
		tenBits_ = depth == 10;
		for (int32_t &slot : names_)
			slot = -1;
		return width_ && height_;
	}

	OSStatus decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown) override {
		shown = false;
		const auto frames = vp9::frames(p, n);
		if (frames.empty())
			return kVTVideoDecoderBadDataErr;
		for (auto [at, size] : frames) {
			vp9::Frame f;
			if (!parser_.parse(p + at, size, f)) {
				LOG("vp9: frame header not parsed");
				return kVTVideoDecoderBadDataErr;
			}
			if (f.showExisting) {   // a reference shown again
				const int32_t slot = names_[f.showIdx];
				if (slot < 0 || !session_.session || !vkv::copyOut(session_, surface, 0, 0, width_, height_, slot))
					return kVTVideoDecoderBadDataErr;
				parser_.decoded(f);
				shown = true;
				continue;
			}
			if (f.width != width_ || f.height != height_ || (f.bitDepth == 10) != tenBits_) {
				LOG("vp9: a %ux%u %u-bit frame in a %ux%u session: not decoded", f.width, f.height, f.bitDepth, width_, height_);
				return kVTVideoDecoderUnsupportedDataFormatErr;
			}
			if (!session_.session && !setUp())
				return kVTVideoDecoderMalfunctionErr;
			// The frame's slot: one no reference name holds; its references: the slots of LAST, GOLDEN and ALTREF.
			int32_t slot = -1;
			for (int32_t i = 0; i < int32_t(kVP9Slots) && slot < 0; i++) {
				bool held = false;
				for (int32_t name : names_)
					held |= name == i;
				if (!held)
					slot = i;
			}
			const bool inter = !f.keyFrame && !f.intraOnly;
			VkVideoDecodeVP9PictureInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR };
			vkv::Slot refs[3];
			uint32_t refCount = 0;
			for (int i = 0; i < 3; i++) {
				info.referenceNameSlotIndices[i] = inter ? names_[f.refIdx[i]] : -1;
				if (inter && names_[f.refIdx[i]] < 0) {
					LOG("vp9: reference %u missing", f.refIdx[i]);
					return kVTVideoDecoderBadDataErr;
				}
				bool seen = false;
				for (uint32_t j = 0; j < refCount; j++)
					seen |= refs[j].index == info.referenceNameSlotIndices[i];
				if (inter && !seen)
					refs[refCount++] = { info.referenceNameSlotIndices[i], nullptr };
			}
			Std std(f);
			info.pStdPictureInfo = &std.pic;
			info.uncompressedHeaderOffset = 0;
			info.compressedHeaderOffset = f.uncompressedSize;
			info.tilesOffset = f.uncompressedSize + f.compressedSize;
			if (!vkv::decode(session_, p + at, size, &info, { slot, nullptr }, refs, refCount)) {
				LOG("vp9: frame not decoded");
				return kVTVideoDecoderMalfunctionErr;
			}
			parser_.decoded(f);
			for (int i = 0; i < 8; i++)
				if (f.refreshFrameFlags >> i & 1)
					names_[i] = slot;
			if (f.showFrame) {
				if (!vkv::copyOut(session_, surface, 0, 0, width_, height_))
					return kVTVideoDecoderMalfunctionErr;
				shown = true;
			}
		}
		return noErr;
	}

	void size(uint32_t &w, uint32_t &h) const override {
		w = width_;
		h = height_;
	}
	OSType pixelFormat() const override {
		return tenBits_ ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	}
	~VP9() override { vkv::destroy(session_); }

private:
	// A frame's header as Vulkan's VP9 structures (the picture info points at the other three).
	struct Std {
		StdVideoVP9ColorConfig color {};
		StdVideoVP9LoopFilter lf {};
		StdVideoVP9Segmentation seg {};
		StdVideoDecodeVP9PictureInfo pic {};
		explicit Std(const vp9::Frame &f) {
			color.flags.color_range = f.colorRange;
			color.BitDepth = f.bitDepth;
			color.subsampling_x = color.subsampling_y = 1;
			color.color_space = StdVideoVP9ColorSpace(f.colorSpace);
			lf.flags.loop_filter_delta_enabled = f.loopFilter.deltaEnabled;
			lf.flags.loop_filter_delta_update = f.loopFilter.deltaUpdate;
			lf.loop_filter_level = f.loopFilter.level;
			lf.loop_filter_sharpness = f.loopFilter.sharpness;
			lf.update_ref_delta = f.loopFilter.updateRefDelta;
			lf.update_mode_delta = f.loopFilter.updateModeDelta;
			memcpy(lf.loop_filter_ref_deltas, f.loopFilter.refDeltas, sizeof(lf.loop_filter_ref_deltas));
			memcpy(lf.loop_filter_mode_deltas, f.loopFilter.modeDeltas, sizeof(lf.loop_filter_mode_deltas));
			seg.flags.segmentation_update_map = f.segmentation.updateMap;
			seg.flags.segmentation_temporal_update = f.segmentation.temporalUpdate;
			seg.flags.segmentation_update_data = f.segmentation.updateData;
			seg.flags.segmentation_abs_or_delta_update = f.segmentation.absOrDeltaUpdate;
			memcpy(seg.segmentation_tree_probs, f.segmentation.treeProbs, sizeof(seg.segmentation_tree_probs));
			memcpy(seg.segmentation_pred_prob, f.segmentation.predProbs, sizeof(seg.segmentation_pred_prob));
			memcpy(seg.FeatureEnabled, f.segmentation.featureEnabled, sizeof(seg.FeatureEnabled));
			memcpy(seg.FeatureData, f.segmentation.featureData, sizeof(seg.FeatureData));
			pic.flags.error_resilient_mode = f.errorResilient;
			pic.flags.intra_only = f.intraOnly;
			pic.flags.allow_high_precision_mv = f.allowHighPrecisionMv;
			pic.flags.refresh_frame_context = f.refreshFrameContext;
			pic.flags.frame_parallel_decoding_mode = f.frameParallel;
			pic.flags.segmentation_enabled = f.segmentation.enabled;
			pic.flags.show_frame = f.showFrame;
			pic.flags.UsePrevFrameMvs = f.usePrevFrameMvs;
			pic.profile = StdVideoVP9Profile(f.profile);
			pic.frame_type = f.keyFrame ? STD_VIDEO_VP9_FRAME_TYPE_KEY : STD_VIDEO_VP9_FRAME_TYPE_NON_KEY;
			pic.frame_context_idx = f.frameContextIdx;
			pic.reset_frame_context = f.resetFrameContext;
			pic.refresh_frame_flags = f.refreshFrameFlags;
			pic.ref_frame_sign_bias_mask = f.signBiasMask;
			pic.interpolation_filter = StdVideoVP9InterpolationFilter(f.interpolationFilter);
			pic.base_q_idx = f.baseQIdx;
			pic.delta_q_y_dc = f.deltaQYDc;
			pic.delta_q_uv_dc = f.deltaQUvDc;
			pic.delta_q_uv_ac = f.deltaQUvAc;
			pic.tile_cols_log2 = f.tileColsLog2;
			pic.tile_rows_log2 = f.tileRowsLog2;
			pic.pColorConfig = &color;
			pic.pLoopFilter = &lf;
			pic.pSegmentation = &seg;
		}
		Std(const Std &) = delete;
	};

	bool setUp() {
		profile_.vp9 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR, nullptr, tenBits_ ? STD_VIDEO_VP9_PROFILE_2 : STD_VIDEO_VP9_PROFILE_0 };
		VkVideoDecodeVP9CapabilitiesKHR caps { VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR };
		return vkv::queryProfile(profile_.p, &profile_.vp9, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, tenBits_, &caps) &&
		       vkv::create(session_, profile_.p, width_, height_, kVP9Slots, true);
	}

	struct {
		VkVideoDecodeVP9ProfileInfoKHR vp9 {};
		vkv::Profile p;
	} profile_;
	vkv::Session session_;
	vp9::Parser parser_;
	int32_t names_[8];   // the eight reference frames' DPB slots (-1: none yet)
	uint32_t width_ = 0, height_ = 0;
	bool tenBits_ = false;
};

// ---- AV1 -------------------------------------------------------------------------------------------------------------------

constexpr uint32_t kAV1Slots = 9;   // the eight reference frames and the frame being decoded

class AV1 : public Codec {
public:
	// Main profile (4:2:0, 8 or 10 bits), from the av1C (AV1 codec configuration: marker and version, seq_profile and level,
	// tier | high_bitdepth | twelve_bit | monochrome | subsampling_x | subsampling_y | chroma_sample_position, then the sequence
	// header OBU).
	bool start(CMVideoFormatDescriptionRef format) override {
		const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format);
		width_ = uint32_t(d.width);
		height_ = uint32_t(d.height);
		CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
		CFDataRef av1C = atoms ? (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("av1C")) : nullptr;
		if (!av1C || CFGetTypeID(av1C) != CFDataGetTypeID() || CFDataGetLength(av1C) < 4) {
			LOG("av1: no av1C");
			return false;
		}
		const uint8_t *c = CFDataGetBytePtr(av1C);
		const uint32_t profile = c[1] >> 5;
		const bool high = c[2] >> 6 & 1, mono = c[2] >> 4 & 1, subX = c[2] >> 3 & 1, subY = c[2] >> 2 & 1;
		if (profile != 0 || mono || !subX || !subY) {
			LOG("av1: profile %u%s: not decoded here", profile, mono ? ", monochrome" : "");
			return false;
		}
		tenBits_ = high;
		std::vector<av1::Frame> none;
		if (CFDataGetLength(av1C) > 4 && !parser_.parse(c + 4, size_t(CFDataGetLength(av1C)) - 4, none))
			LOG("av1: the av1C's sequence header not parsed");
		for (int32_t &slot : names_)
			slot = -1;
		return width_ && height_;
	}

	OSStatus decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown) override {
		shown = false;
		std::vector<av1::Frame> frames;
		if (!parser_.parse(p, n, frames)) {
			LOG("av1: temporal unit not parsed");
			return kVTVideoDecoderBadDataErr;
		}
		const av1::Sequence &seq = parser_.sequence();
		if (parser_.sequenceChanged() && session_.session && !setParameters())
			return kVTVideoDecoderMalfunctionErr;
		for (const av1::Frame &f : frames) {
			if (f.showExisting) {   // a reference shown again (a key frame shown so refreshes them all)
				const int32_t slot = names_[f.showIdx];
				if (slot < 0 || !session_.session || !vkv::copyOut(session_, surface, 0, 0, width_, height_, slot))
					return kVTVideoDecoderBadDataErr;
				if (f.pic.refresh_frame_flags)
					for (int32_t &name : names_)
						name = slot;
				shown = true;
				continue;
			}
			if (f.width != width_ || f.height != height_ || (seq.color.BitDepth == 10) != tenBits_ || f.pic.flags.use_superres) {
				LOG("av1: a %ux%u %u-bit frame%s in a %ux%u session: not decoded", f.width, f.height, seq.color.BitDepth,
				    f.pic.flags.use_superres ? " (superres)" : "", width_, height_);
				return kVTVideoDecoderUnsupportedDataFormatErr;
			}
			if (!session_.session && !setUp())
				return kVTVideoDecoderMalfunctionErr;
			int32_t slot = -1;   // one no reference name holds
			for (int32_t i = 0; i < int32_t(kAV1Slots) && slot < 0; i++) {
				bool held = false;
				for (int32_t name : names_)
					held |= name == i;
				if (!held)
					slot = i;
			}
			VkVideoDecodeAV1PictureInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR };
			vkv::Slot refs[7];
			uint32_t refCount = 0;
			for (int i = 0; i < 7; i++) {
				info.referenceNameSlotIndices[i] = f.intra ? -1 : names_[f.refFrameIdx[i]];
				if (f.intra)
					continue;
				if (info.referenceNameSlotIndices[i] < 0) {
					LOG("av1: reference %d missing", f.refFrameIdx[i]);
					return kVTVideoDecoderBadDataErr;
				}
				bool seen = false;
				for (uint32_t j = 0; j < refCount; j++)
					seen |= refs[j].index == info.referenceNameSlotIndices[i];
				if (!seen) {
					refs[refCount] = { info.referenceNameSlotIndices[i], &slotInfo_[info.referenceNameSlotIndices[i]].vk };
					refCount++;
				}
			}
			// The frame's header as Vulkan's structures: copies, pointing at each other.
			StdVideoDecodeAV1PictureInfo pic = f.pic;
			StdVideoAV1TileInfo tiles = f.tileInfo;
			StdVideoAV1Quantization quantization = f.quantization;
			StdVideoAV1Segmentation segmentation = f.segmentation;
			StdVideoAV1LoopFilter loopFilter = f.loopFilter;
			StdVideoAV1CDEF cdef = f.cdef;
			StdVideoAV1LoopRestoration restoration = f.loopRestoration;
			StdVideoAV1GlobalMotion motion = f.globalMotion;
			tiles.pMiColStarts = f.miColStarts;
			tiles.pMiRowStarts = f.miRowStarts;
			tiles.pWidthInSbsMinus1 = f.widthInSbsMinus1;
			tiles.pHeightInSbsMinus1 = f.heightInSbsMinus1;
			pic.flags.apply_grain = 0;   // ponytail: no film grain (the profile's filmGrainSupport is off); VCN can apply it
			pic.pTileInfo = &tiles;
			pic.pQuantization = &quantization;
			pic.pSegmentation = &segmentation;
			pic.pLoopFilter = &loopFilter;
			pic.pCDEF = &cdef;
			pic.pLoopRestoration = &restoration;
			pic.pGlobalMotion = &motion;
			pic.pFilmGrain = nullptr;
			info.pStdPictureInfo = &pic;
			info.frameHeaderOffset = f.headerOffset;
			info.tileCount = uint32_t(f.tileOffsets.size());
			info.pTileOffsets = f.tileOffsets.data();
			info.pTileSizes = f.tileSizes.data();
			SlotInfo &setup = slotInfo_[slot];
			setup.std = {};
			setup.std.flags.disable_frame_end_update_cdf = f.pic.flags.disable_frame_end_update_cdf;
			setup.std.flags.segmentation_enabled = f.pic.flags.segmentation_enabled;
			setup.std.frame_type = f.pic.frame_type;
			setup.std.RefFrameSignBias = f.signBiasMask;
			setup.std.OrderHint = f.pic.OrderHint;
			memcpy(setup.std.SavedOrderHints, f.pic.OrderHints, sizeof(setup.std.SavedOrderHints));
			if (!vkv::decode(session_, p, n, &info, { slot, &setup.vk }, refs, refCount)) {
				LOG("av1: frame not decoded");
				return kVTVideoDecoderMalfunctionErr;
			}
			for (int i = 0; i < 8; i++)
				if (f.pic.refresh_frame_flags >> i & 1)
					names_[i] = slot;
			if (f.showFrame) {
				if (!vkv::copyOut(session_, surface, 0, 0, width_, height_))
					return kVTVideoDecoderMalfunctionErr;
				shown = true;
			}
		}
		return noErr;
	}

	void size(uint32_t &w, uint32_t &h) const override {
		w = width_;
		h = height_;
	}
	OSType pixelFormat() const override {
		return tenBits_ ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	}
	~AV1() override { vkv::destroy(session_); }

private:
	struct SlotInfo {   // a DPB slot's picture, as its references see it
		StdVideoDecodeAV1ReferenceInfo std {};
		VkVideoDecodeAV1DpbSlotInfoKHR vk { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR, nullptr, &std };
		SlotInfo() = default;
		SlotInfo(const SlotInfo &) = delete;
	};

	bool setUp() {
		profile_.av1 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR, nullptr, STD_VIDEO_AV1_PROFILE_MAIN, VK_FALSE };
		VkVideoDecodeAV1CapabilitiesKHR caps { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR };
		return vkv::queryProfile(profile_.p, &profile_.av1, VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, tenBits_, &caps) &&
		       vkv::create(session_, profile_.p, width_, height_, kAV1Slots, true) && setParameters();
	}
	bool setParameters() {
		if (!parser_.sequence().valid) {
			LOG("av1: no sequence header");
			return false;
		}
		VkVideoDecodeAV1SessionParametersCreateInfoKHR ci { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR, nullptr,
			                                                &parser_.sequence().std };
		return vkv::setParameters(session_, &ci);
	}

	struct {
		VkVideoDecodeAV1ProfileInfoKHR av1 {};
		vkv::Profile p;
	} profile_;
	vkv::Session session_;
	av1::Parser parser_;
	SlotInfo slotInfo_[kAV1Slots];
	int32_t names_[8];   // the eight reference frames' DPB slots (-1: none yet)
	uint32_t width_ = 0, height_ = 0;
	bool tenBits_ = false;
};

// ---- The VideoToolbox decoder object ----------------------------------------------------------------------------------------

struct Decoder {
	FourCharCode codecType = 0;
	VTVideoDecoderSession session = nullptr;
	std::unique_ptr<Codec> codec;
};

Decoder *state(CMBaseObjectRef o) { return *static_cast<Decoder **>(CMBaseObjectGetDerivedStorage(o)); }
Decoder *state(VTVideoDecoderRef d) { return state(VTVideoDecoderGetCMBaseObject(d)); }

OSStatus invalidate(CMBaseObjectRef o) {
	if (Decoder *d = state(o))
		d->codec.reset();
	return noErr;
}

void finalize(CMBaseObjectRef o) {
	Decoder **storage = static_cast<Decoder **>(CMBaseObjectGetDerivedStorage(o));
	delete *storage;
	*storage = nullptr;
}

CFStringRef copyDebugDesc(CMBaseObjectRef) { return CFSTR("<RDNA4 video decoder (VCN, RADV)>"); }

OSStatus copyProperty(CMBaseObjectRef, CFStringRef key, CFAllocatorRef, void *value) {
	if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
		*static_cast<CFTypeRef *>(value) = CFRetain(kCFBooleanTrue);
		return noErr;
	}
	return kVTPropertyNotSupportedErr;
}

OSStatus startSession(VTVideoDecoderRef decoder, VTVideoDecoderSession session, CMVideoFormatDescriptionRef format) {
	Decoder *d = state(decoder);
	if (!d || !vkv::available())
		return kVTVideoDecoderNotAvailableNowErr;
	d->session = session;
	if (d->codecType == kCMVideoCodecType_H264)
		d->codec = std::make_unique<H264>();
	else if (d->codecType == kCMVideoCodecType_VP9)
		d->codec = std::make_unique<VP9>();
	else if (d->codecType == kCMVideoCodecType_AV1)
		d->codec = std::make_unique<AV1>();
	if (!d->codec || !d->codec->start(format)) {
		d->codec.reset();
		return kVTVideoDecoderUnsupportedDataFormatErr;
	}
	uint32_t w, h;
	d->codec->size(w, h);
	NSDictionary *attributes = @{
		(id)kCVPixelBufferPixelFormatTypeKey : @(d->codec->pixelFormat()),
		(id)kCVPixelBufferWidthKey : @(w),
		(id)kCVPixelBufferHeightKey : @(h),
		(id)kCVPixelBufferIOSurfacePropertiesKey : @{},
	};
	LOG("session %c%c%c%c %ux%u", char(d->codecType >> 24), char(d->codecType >> 16), char(d->codecType >> 8), char(d->codecType), w, h);
	return VTDecoderSessionSetPixelBufferAttributes(session, (__bridge CFDictionaryRef)attributes);
}

OSStatus decodeFrame(VTVideoDecoderRef decoder, VTVideoDecoderFrame frame, CMSampleBufferRef sample, VTDecodeFrameFlags,
                     VTDecodeInfoFlags *info) {
	Decoder *d = state(decoder);
	if (info)
		*info = 0;   // (synchronous: the picture is emitted before this returns)
	if (!d || !d->codec)
		return kVTInvalidSessionErr;
	OSStatus status = kVTVideoDecoderBadDataErr;
	bool shown = false;
	CVPixelBufferRef out = nullptr;
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
	const size_t n = block ? CMBlockBufferGetDataLength(block) : 0;
	if (n) {
		std::vector<uint8_t> bytes(n);
		if (CMBlockBufferCopyDataBytes(block, 0, n, bytes.data()) == noErr) {
			CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(d->session);
			if (pool && CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &out) == kCVReturnSuccess && CVPixelBufferGetIOSurface(out))
				status = d->codec->decode(bytes.data(), n, CVPixelBufferGetIOSurface(out), shown);
			else
				status = kVTAllocationFailedErr;
		}
	}
	if (status)
		LOG("frame not decoded (%d)", int(status));
	if (status || !shown) {   // (nothing to show: a hidden VP9 or AV1 frame alone, reported as dropped)
		if (out)
			CFRelease(out);
		out = nullptr;
	}
	VTDecoderSessionEmitDecodedFrame(d->session, frame, status, status || shown ? 0 : kVTDecodeInfo_FrameDropped, out);
	if (out)
		CFRelease(out);
	return noErr;
}

OSStatus copySupportedPropertyDictionary(VTVideoDecoderRef, CFDictionaryRef *out) {
	NSDictionary *d = @{
		(id)kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder :
			@{ (id)kVTPropertyTypeKey : (id)kVTPropertyType_Boolean, (id)kVTPropertyReadWriteStatusKey : (id)kVTPropertyReadWriteStatus_ReadOnly },
	};
	*out = (CFDictionaryRef)CFBridgingRetain(d);
	return noErr;
}

Boolean canAcceptFormatDescription(VTVideoDecoderRef, CMFormatDescriptionRef) {
	return false;   // (a new format: VideoToolbox starts a new session)
}

OSStatus finishDelayedFrames(VTVideoDecoderRef) { return noErr; }

// Each class 4 bytes past an 8-byte boundary, as Apple's are: its function pointers then fall on 8-byte boundaries (the classes are
// packed to 4 after a 32-bit version).
#pragma pack(push, 4)
struct alignas(8) Classes {
	uint32_t pad0;
	CMBaseClass base;
	uint32_t pad1;
	VTVideoDecoderClass decoder;
};
#pragma pack(pop)
static_assert(offsetof(Classes, base) % 8 == 4 && offsetof(Classes, decoder) % 8 == 4, "the classes' pointers 8-aligned");
const Classes kClasses = {
	0,
	{ 1, sizeof(Decoder *), nullptr, invalidate, finalize, nullptr, copyDebugDesc, copyProperty, nullptr, nullptr, {} },
	0,
	{ 1, startSession, decodeFrame, copySupportedPropertyDictionary, nullptr, nullptr, canAcceptFormatDescription, finishDelayedFrames, {} },
};
const CMBaseVTable kVTable = { nullptr, &kClasses.base, &kClasses.decoder };

} // namespace

// The factory VideoToolbox calls (CMFactoryFunction in the Info.plist).
extern "C" __attribute__((visibility("default"))) OSStatus RDNA4VideoDecoder_CreateInstance(FourCharCode codecType, CFAllocatorRef allocator,
                                                                                            VTVideoDecoderRef *out) {
	CMBaseObjectRef object = nullptr;
	if (OSStatus r = CMDerivedObjectCreate(allocator, &kVTable, VTVideoDecoderGetClassID(), &object))
		return r;
	Decoder *d = new Decoder;
	d->codecType = codecType;
	*static_cast<Decoder **>(CMBaseObjectGetDerivedStorage(object)) = d;
	*out = reinterpret_cast<VTVideoDecoderRef>(object);
	return noErr;
}

// For a test process: the decoders registered in it, as hardware decoders (as the Info.plist does system-wide).
extern "C" __attribute__((visibility("default"))) OSStatus RDNA4RegisterVideoDecoders(void) {
	NSDictionary *info = @{ (__bridge id)kVTVideoDecoder_IsHardwareAccelerated : @YES };
	for (CMVideoCodecType codec : { kCMVideoCodecType_H264, kCMVideoCodecType_VP9, kCMVideoCodecType_AV1 })
		if (OSStatus r = VTRegisterVideoDecoderWithInfo(codec, (__bridge CFDictionaryRef)info, RDNA4VideoDecoder_CreateInstance))
			return r;
	return noErr;
}
