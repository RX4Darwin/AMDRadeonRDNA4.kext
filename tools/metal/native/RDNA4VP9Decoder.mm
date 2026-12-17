// RDNA4VP9Decoder: see RDNA4VP9Decoder.h.
#include "RDNA4VP9Decoder.h"

#include "RDNA4VP9.h"
#include "RDNA4VkVideo.h"

#include <string.h>

#define LOG(...) VKV_LOG("vp9: " __VA_ARGS__)

namespace vp9 {

namespace {

constexpr uint32_t kSlots = 9;   // the eight reference frames and the frame being decoded

// A frame's header as Vulkan's VP9 structures (the picture info points at the other three).
struct Std {
	StdVideoVP9ColorConfig color {};
	StdVideoVP9LoopFilter lf {};
	StdVideoVP9Segmentation seg {};
	StdVideoDecodeVP9PictureInfo pic {};
	explicit Std(const Frame &f) {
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

} // namespace

struct Decoder::State {
	uint32_t width, height;
	int tenBits;   // -1: not known yet
	VkVideoDecodeVP9ProfileInfoKHR profileInfo {};
	vkv::Profile profile;
	vkv::Session session;
	Parser parser;
	int32_t names[8] { -1, -1, -1, -1, -1, -1, -1, -1 };   // the eight reference frames' DPB slots (-1: none yet)
	int32_t shownSlot = -1;   // the last picture shown

	bool setUp() {
		profileInfo = { VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR, nullptr, tenBits ? STD_VIDEO_VP9_PROFILE_2 : STD_VIDEO_VP9_PROFILE_0 };
		VkVideoDecodeVP9CapabilitiesKHR caps { VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR };
		return vkv::queryProfile(profile, &profileInfo, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, tenBits, &caps) &&
		       vkv::create(session, profile, width, height, kSlots, true);
	}
	~State() { vkv::destroy(session); }
};

Decoder::Decoder(uint32_t width, uint32_t height, int tenBits) : s_(new State { width, height, tenBits }) {}
Decoder::~Decoder() = default;
bool Decoder::tenBits() const { return s_->tenBits == 1; }
void Decoder::size(uint32_t &width, uint32_t &height) const {
	width = s_->width;
	height = s_->height;
}
bool Decoder::showAgain(IOSurfaceRef surface) {
	State &s = *s_;
	return s.shownSlot >= 0 && s.session.session && vkv::copyOut(s.session, surface, 0, 0, s.width, s.height, s.shownSlot);
}

Decoder::Result Decoder::decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown, bool everyFrame) {
	State &s = *s_;
	shown = false;
	const auto frames = vp9::frames(p, n);
	if (frames.empty())
		return badData;
	for (size_t i = 0; i < frames.size(); i++) {
		const auto [at, size] = frames[i];
		const bool last = i + 1 == frames.size();
		Frame f;
		if (!s.parser.parse(p + at, size, f)) {
			LOG("frame header not parsed");
			return badData;
		}
		if (f.showExisting) {   // a reference shown again
			const int32_t slot = s.names[f.showIdx];
			if (slot < 0 || !s.session.session || !vkv::copyOut(s.session, surface, 0, 0, s.width, s.height, slot))
				return badData;
			s.parser.decoded(f);
			s.shownSlot = slot;
			shown = true;
			continue;
		}
		if (s.tenBits < 0)
			s.tenBits = f.bitDepth == 10;
		if (f.keyFrame && (f.width != s.width || f.height != s.height) && (f.bitDepth == 10) == bool(s.tenBits)) {
			// A key frame refreshes every reference: the session made again at its size. (An inter frame's references at
			// another size would need reference scaling: still refused below.)
			LOG("size changed from %ux%u to %ux%u at a key frame", s.width, s.height, f.width, f.height);
			vkv::destroy(s.session);
			s.width = f.width;
			s.height = f.height;
			for (int32_t &name : s.names)
				name = -1;
			s.shownSlot = -1;
		}
		if (f.width != s.width || f.height != s.height || (f.bitDepth == 10) != bool(s.tenBits)) {
			LOG("a %ux%u %u-bit frame in a %ux%u session: not decoded", f.width, f.height, f.bitDepth, s.width, s.height);
			return unsupported;
		}
		if (!s.session.session && !s.setUp())
			return failed;
		// The frame's slot: one no reference name holds; its references: the slots of LAST, GOLDEN and ALTREF.
		int32_t slot = -1;
		for (int32_t j = 0; j < int32_t(kSlots) && slot < 0; j++) {
			bool held = false;
			for (int32_t name : s.names)
				held |= name == j;
			if (!held)
				slot = j;
		}
		const bool inter = !f.keyFrame && !f.intraOnly;
		VkVideoDecodeVP9PictureInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR };
		vkv::Slot refs[3];
		uint32_t refCount = 0;
		for (int j = 0; j < 3; j++) {
			info.referenceNameSlotIndices[j] = inter ? s.names[f.refIdx[j]] : -1;
			if (inter && s.names[f.refIdx[j]] < 0) {
				LOG("reference %u missing", f.refIdx[j]);
				return badData;
			}
			bool seen = false;
			for (uint32_t k = 0; k < refCount; k++)
				seen |= refs[k].index == info.referenceNameSlotIndices[j];
			if (inter && !seen)
				refs[refCount++] = { info.referenceNameSlotIndices[j], nullptr };
		}
		Std std(f);
		info.pStdPictureInfo = &std.pic;
		info.uncompressedHeaderOffset = 0;
		info.compressedHeaderOffset = f.uncompressedSize;
		info.tilesOffset = f.uncompressedSize + f.compressedSize;
		if (!vkv::decode(s.session, p + at, size, &info, { slot, nullptr }, refs, refCount)) {
			LOG("frame not decoded");
			return failed;
		}
		s.parser.decoded(f);
		for (int j = 0; j < 8; j++)
			if (f.refreshFrameFlags >> j & 1)
				s.names[j] = slot;
		if (f.showFrame || (everyFrame && last)) {
			if (!vkv::copyOut(s.session, surface, 0, 0, s.width, s.height))
				return failed;
			shown |= f.showFrame;
			if (f.showFrame)
				s.shownSlot = slot;
		}
	}
	return ok;
}

} // namespace vp9
