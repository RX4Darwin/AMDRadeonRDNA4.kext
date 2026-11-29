// RDNA4AV1: the AV1 front end (RDNA4AV1.h). Section numbers are the AV1 Bitstream & Decoding Process Specification's.
#include "RDNA4AV1.h"

#include <algorithm>
#include <string.h>

namespace av1 {

namespace {

enum : uint8_t { KEY_FRAME = 0, INTER_FRAME = 1, INTRA_ONLY_FRAME = 2, SWITCH_FRAME = 3 };
enum : uint8_t { INTRA = 0, LAST = 1, LAST2 = 2, LAST3 = 3, GOLDEN = 4, BWDREF = 5, ALTREF2 = 6, ALTREF = 7 };
constexpr uint8_t PRIMARY_REF_NONE = 7, SELECT = 2;
constexpr int32_t WARPEDMODEL_PREC_BITS = 16;

class Bits {   // 4.10: f(n) MSB first, and the other descriptors
public:
	Bits(const uint8_t *p, size_t n) : p_(p), n_(n) {}
	uint32_t f(int count) {
		uint32_t v = 0;
		for (int i = 0; i < count; i++) {
			if (pos_ >= n_ * 8) {
				bad_ = true;
				return 0;
			}
			v = v << 1 | (p_[pos_ / 8] >> (7 - pos_ % 8) & 1);
			pos_++;
		}
		return v;
	}
	bool flag() { return f(1); }
	int32_t su(int n) {   // 4.10.6
		int32_t v = int32_t(f(n));
		const int32_t sign = 1 << (n - 1);
		return v & sign ? v - 2 * sign : v;
	}
	uint32_t ns(uint32_t n) {   // 4.10.7
		int w = 0;
		for (uint32_t x = n; x; x >>= 1)
			w++;
		const uint32_t m = (1u << w) - n, v = f(w - 1);
		return v < m ? v : (v << 1) - m + f(1);
	}
	uint32_t le(int n) {   // 4.10.4
		uint32_t t = 0;
		for (int i = 0; i < n; i++)
			t += f(8) << (i * 8);
		return t;
	}
	uint32_t uvlc() {   // 4.10.3
		int zeros = 0;
		while (!f(1)) {
			if (bad_ || ++zeros >= 32)
				return 0;
		}
		return zeros ? f(zeros) + (1u << zeros) - 1 : 0;
	}
	void align() { pos_ = (pos_ + 7) & ~size_t(7); }   // byte_alignment()
	size_t pos() const { return pos_; }
	bool bad() const { return bad_; }

private:
	const uint8_t *p_;
	size_t n_, pos_ = 0;
	bool bad_ = false;
};

bool leb128(const uint8_t *p, size_t n, size_t &at, uint64_t &value) {   // 4.10.5
	value = 0;
	for (int i = 0; i < 8; i++) {
		if (at >= n)
			return false;
		const uint8_t b = p[at++];
		value |= uint64_t(b & 0x7f) << (7 * i);
		if (!(b & 0x80))
			return true;
	}
	return false;
}

uint32_t tileLog2(uint32_t blk, uint32_t target) {
	uint32_t k = 0;
	while ((blk << k) < target)
		k++;
	return k;
}

int32_t inverseRecenter(int32_t r, int32_t v) {
	if (v > 2 * r)
		return v;
	return v & 1 ? r - ((v + 1) >> 1) : r + (v >> 1);
}

int32_t decodeSubexp(Bits &b, int32_t numSyms) {   // 5.9.27
	int32_t i = 0, mk = 0, k = 3;
	while (!b.bad()) {
		const int32_t b2 = i ? k + i - 1 : k, a = 1 << b2;
		if (numSyms <= mk + 3 * a)
			return int32_t(b.ns(uint32_t(numSyms - mk))) + mk;
		if (!b.flag())
			return int32_t(b.f(b2)) + mk;
		i++;
		mk += a;
	}
	return 0;
}

int32_t decodeUnsignedSubexpWithRef(Bits &b, int32_t mx, int32_t r) {
	const int32_t v = decodeSubexp(b, mx);
	return (r << 1) <= mx ? inverseRecenter(r, v) : mx - 1 - inverseRecenter(mx - 1 - r, v);
}

int32_t decodeSignedSubexpWithRef(Bits &b, int32_t low, int32_t high, int32_t r) {
	return decodeUnsignedSubexpWithRef(b, high - low, r - low) + low;
}

void defaultGmParams(int32_t gm[8][6]) {
	for (int r = 0; r < 8; r++)
		for (int i = 0; i < 6; i++)
			gm[r][i] = i % 3 == 2 ? 1 << WARPEDMODEL_PREC_BITS : 0;
}

} // namespace

bool Parser::sequenceHeader(const uint8_t *p, size_t n) {   // 5.5
	Bits b(p, n);
	Sequence s;
	StdVideoAV1SequenceHeader &h = s.std;
	h.seq_profile = StdVideoAV1Profile(b.f(3));
	h.flags.still_picture = b.flag();
	h.flags.reduced_still_picture_header = b.flag();
	int delayLength = 0;
	if (h.flags.reduced_still_picture_header) {
		b.f(5);   // seq_level_idx[0]
	} else {
		h.flags.timing_info_present_flag = b.flag();
		if (h.flags.timing_info_present_flag) {
			s.timing.num_units_in_display_tick = b.f(32);
			s.timing.time_scale = b.f(32);
			s.equalPictureInterval = s.timing.flags.equal_picture_interval = b.flag();
			if (s.equalPictureInterval)
				s.timing.num_ticks_per_picture_minus_1 = b.uvlc();
			s.decoderModelInfoPresent = b.flag();
			if (s.decoderModelInfoPresent) {
				delayLength = int(b.f(5)) + 1;
				b.f(32);   // num_units_in_decoding_tick
				s.bufferRemovalTimeLength = b.f(5) + 1;
				s.framePresentationTimeLength = b.f(5) + 1;
			}
		}
		h.flags.initial_display_delay_present_flag = b.flag();
		s.operatingPoints = b.f(5) + 1;
		for (uint32_t i = 0; i < s.operatingPoints; i++) {
			s.operatingPointIdc[i] = uint16_t(b.f(12));
			if (b.f(5) > 7)   // seq_level_idx
				b.f(1);           // seq_tier
			if (s.decoderModelInfoPresent) {
				s.decoderModelPresentForOp[i] = b.flag();
				if (s.decoderModelPresentForOp[i]) {
					b.f(delayLength);   // decoder_buffer_delay
					b.f(delayLength);   // encoder_buffer_delay
					b.f(1);                // low_delay_mode_flag
				}
			}
			if (h.flags.initial_display_delay_present_flag && b.flag())
				b.f(4);
		}
	}
	h.frame_width_bits_minus_1 = uint8_t(b.f(4));
	h.frame_height_bits_minus_1 = uint8_t(b.f(4));
	h.max_frame_width_minus_1 = uint16_t(b.f(h.frame_width_bits_minus_1 + 1));
	h.max_frame_height_minus_1 = uint16_t(b.f(h.frame_height_bits_minus_1 + 1));
	if (!h.flags.reduced_still_picture_header)
		h.flags.frame_id_numbers_present_flag = b.flag();
	if (h.flags.frame_id_numbers_present_flag) {
		h.delta_frame_id_length_minus_2 = uint8_t(b.f(4));
		h.additional_frame_id_length_minus_1 = uint8_t(b.f(3));
	}
	h.flags.use_128x128_superblock = b.flag();
	h.flags.enable_filter_intra = b.flag();
	h.flags.enable_intra_edge_filter = b.flag();
	h.seq_force_screen_content_tools = SELECT;
	h.seq_force_integer_mv = SELECT;
	if (!h.flags.reduced_still_picture_header) {
		h.flags.enable_interintra_compound = b.flag();
		h.flags.enable_masked_compound = b.flag();
		h.flags.enable_warped_motion = b.flag();
		h.flags.enable_dual_filter = b.flag();
		h.flags.enable_order_hint = b.flag();
		if (h.flags.enable_order_hint) {
			h.flags.enable_jnt_comp = b.flag();
			h.flags.enable_ref_frame_mvs = b.flag();
		}
		if (!b.flag())   // seq_choose_screen_content_tools
			h.seq_force_screen_content_tools = uint8_t(b.f(1));
		if (h.seq_force_screen_content_tools > 0) {
			if (!b.flag())   // seq_choose_integer_mv
				h.seq_force_integer_mv = uint8_t(b.f(1));
		} else {
			h.seq_force_integer_mv = SELECT;
		}
		if (h.flags.enable_order_hint)
			h.order_hint_bits_minus_1 = uint8_t(b.f(3));
	}
	h.flags.enable_superres = b.flag();
	h.flags.enable_cdef = b.flag();
	h.flags.enable_restoration = b.flag();
	// color_config() (5.5.2)
	StdVideoAV1ColorConfig &c = s.color;
	const bool high = b.flag();
	c.BitDepth = h.seq_profile == 2 && high ? (b.flag() ? 12 : 10) : (high ? 10 : 8);
	c.flags.mono_chrome = h.seq_profile == 1 ? 0 : b.flag();
	c.flags.color_description_present_flag = b.flag();
	c.color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_BT_UNSPECIFIED;
	c.transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
	c.matrix_coefficients = STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
	if (c.flags.color_description_present_flag) {
		c.color_primaries = StdVideoAV1ColorPrimaries(b.f(8));
		c.transfer_characteristics = StdVideoAV1TransferCharacteristics(b.f(8));
		c.matrix_coefficients = StdVideoAV1MatrixCoefficients(b.f(8));
	}
	if (c.flags.mono_chrome) {
		c.flags.color_range = b.flag();
		c.subsampling_x = c.subsampling_y = 1;
	} else if (c.color_primaries == STD_VIDEO_AV1_COLOR_PRIMARIES_BT_709 && c.transfer_characteristics == STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_SRGB &&
	           c.matrix_coefficients == STD_VIDEO_AV1_MATRIX_COEFFICIENTS_IDENTITY) {
		c.flags.color_range = 1;
	} else {
		c.flags.color_range = b.flag();
		if (h.seq_profile == 0) {
			c.subsampling_x = c.subsampling_y = 1;
		} else if (h.seq_profile == 2 && c.BitDepth == 12) {
			c.subsampling_x = uint8_t(b.f(1));
			c.subsampling_y = c.subsampling_x ? uint8_t(b.f(1)) : 0;
		} else if (h.seq_profile == 2) {
			c.subsampling_x = 1;
		}
		if (c.subsampling_x && c.subsampling_y)
			c.chroma_sample_position = StdVideoAV1ChromaSamplePosition(b.f(2));
	}
	if (!c.flags.mono_chrome)
		c.flags.separate_uv_delta_q = b.flag();
	h.flags.film_grain_params_present = b.flag();
	if (b.bad())
		return false;
	s.valid = true;
	seqChanged_ = !seq_.valid || memcmp(&s.std, &seq_.std, sizeof(s.std) - 2 * sizeof(void *)) || memcmp(&s.color, &seq_.color, sizeof(s.color));
	seq_ = s;
	seq_.std.pColorConfig = &seq_.color;
	seq_.std.pTimingInfo = seq_.std.flags.timing_info_present_flag ? &seq_.timing : nullptr;
	return true;
}

bool Parser::frameHeader(const uint8_t *p, size_t n, uint32_t base, Frame &f, size_t &headerBytes, uint8_t temporalId, uint8_t spatialId) {
	Bits b(p, n);
	const StdVideoAV1SequenceHeader &sh = seq_.std;
	StdVideoDecodeAV1PictureInfo &pi = f.pic;
	f = Frame {};
	f.headerOffset = base;
	const uint32_t idLen = sh.flags.frame_id_numbers_present_flag ? sh.additional_frame_id_length_minus_1 + sh.delta_frame_id_length_minus_2 + 3 : 0;
	const uint32_t orderHintBits = sh.flags.enable_order_hint ? sh.order_hint_bits_minus_1 + 1u : 0;
	auto relativeDist = [&](int32_t a, int32_t c) {   // get_relative_dist()
		if (!orderHintBits)
			return 0;
		int32_t diff = a - c;
		const int32_t m = 1 << (orderHintBits - 1);
		return (diff & (m - 1)) - (diff & m);
	};
	const uint8_t allFrames = 255;
	uint8_t frameType = KEY_FRAME;
	bool showFrame = true, showableFrame = false, errorResilient = false;
	// 5.9.2 uncompressed_header()
	if (sh.flags.reduced_still_picture_header) {
		errorResilient = true;
	} else {
		if (b.flag()) {   // show_existing_frame
			f.showExisting = true;
			f.showIdx = uint8_t(b.f(3));
			if (seq_.decoderModelInfoPresent && !seq_.equalPictureInterval)
				b.f(seq_.framePresentationTimeLength);
			if (idLen)
				b.f(idLen);
			pi.frame_type = StdVideoAV1FrameType(refs_[f.showIdx].frameType);
			pi.refresh_frame_flags = refs_[f.showIdx].frameType == KEY_FRAME ? allFrames : 0;
			headerBytes = (b.pos() + 7) / 8;
			return !b.bad() && refs_[f.showIdx].valid;
		}
		frameType = uint8_t(b.f(2));
		showFrame = b.flag();
		if (showFrame && seq_.decoderModelInfoPresent && !seq_.equalPictureInterval)
			b.f(seq_.framePresentationTimeLength);
		showableFrame = showFrame ? frameType != KEY_FRAME : b.flag();
		errorResilient = frameType == SWITCH_FRAME || (frameType == KEY_FRAME && showFrame) ? true : b.flag();
	}
	const bool intra = frameType == KEY_FRAME || frameType == INTRA_ONLY_FRAME;
	f.intra = intra;
	f.showFrame = showFrame;
	f.showableFrame = showableFrame;
	pi.frame_type = StdVideoAV1FrameType(frameType);
	pi.flags.error_resilient_mode = errorResilient;
	if (frameType == KEY_FRAME && showFrame)
		for (Ref &r : refs_) {
			r.valid = false;
			r.orderHint = 0;
		}
	pi.flags.disable_cdf_update = b.flag();
	pi.flags.allow_screen_content_tools = sh.seq_force_screen_content_tools == SELECT ? b.flag() : sh.seq_force_screen_content_tools;
	if (pi.flags.allow_screen_content_tools)
		pi.flags.force_integer_mv = sh.seq_force_integer_mv == SELECT ? b.flag() : sh.seq_force_integer_mv;
	if (intra)
		pi.flags.force_integer_mv = 1;
	if (idLen)
		pi.current_frame_id = b.f(idLen);
	if (frameType == SWITCH_FRAME)
		pi.flags.frame_size_override_flag = 1;
	else if (!sh.flags.reduced_still_picture_header)
		pi.flags.frame_size_override_flag = b.flag();
	pi.OrderHint = uint8_t(b.f(orderHintBits));
	pi.primary_ref_frame = intra || errorResilient ? PRIMARY_REF_NONE : uint8_t(b.f(3));
	if (seq_.decoderModelInfoPresent) {
		pi.flags.buffer_removal_time_present_flag = b.flag();
		if (pi.flags.buffer_removal_time_present_flag)
			for (uint32_t op = 0; op < seq_.operatingPoints; op++)
				if (seq_.decoderModelPresentForOp[op]) {
					const uint32_t idc = seq_.operatingPointIdc[op];
					if (!idc || ((idc >> temporalId & 1) && (idc >> (spatialId + 8) & 1)))
						b.f(seq_.bufferRemovalTimeLength);
				}
	}
	pi.refresh_frame_flags = frameType == SWITCH_FRAME || (frameType == KEY_FRAME && showFrame) ? allFrames : uint8_t(b.f(8));
	if ((!intra || pi.refresh_frame_flags != allFrames) && errorResilient && orderHintBits)
		for (Ref &r : refs_) {
			const uint8_t hint = uint8_t(b.f(orderHintBits));
			if (hint != r.orderHint) {
				r.valid = false;
				r.orderHint = hint;
			}
		}
	uint32_t frameWidth = 0, frameHeight = 0;
	auto frameSize = [&] {   // 5.9.5, with superres_params() (5.9.8)
		if (pi.flags.frame_size_override_flag) {
			frameWidth = b.f(sh.frame_width_bits_minus_1 + 1) + 1;
			frameHeight = b.f(sh.frame_height_bits_minus_1 + 1) + 1;
		} else {
			frameWidth = sh.max_frame_width_minus_1 + 1u;
			frameHeight = sh.max_frame_height_minus_1 + 1u;
		}
		if (sh.flags.enable_superres && b.flag()) {
			pi.flags.use_superres = 1;
			pi.coded_denom = uint8_t(b.f(3));
		}
	};
	auto renderSize = [&] {   // 5.9.6
		pi.flags.render_and_frame_size_different = b.flag();
		if (pi.flags.render_and_frame_size_different) {
			b.f(16);
			b.f(16);
		}
	};
	if (intra) {
		frameSize();
		renderSize();
		if (pi.flags.allow_screen_content_tools && !pi.flags.use_superres)
			pi.flags.allow_intrabc = b.flag();
	} else {
		if (orderHintBits)
			pi.flags.frame_refs_short_signaling = b.flag();
		if (pi.flags.frame_refs_short_signaling) {   // 7.8 set_frame_refs()
			const int32_t lastIdx = int32_t(b.f(3)), goldIdx = int32_t(b.f(3));
			for (int8_t &r : f.refFrameIdx)
				r = -1;
			f.refFrameIdx[LAST - LAST] = int8_t(lastIdx);
			f.refFrameIdx[GOLDEN - LAST] = int8_t(goldIdx);
			bool used[8] {};
			used[lastIdx] = used[goldIdx] = true;
			const int32_t curHint = 1 << (orderHintBits - 1);
			int32_t shifted[8];
			for (int i = 0; i < 8; i++)
				shifted[i] = curHint + relativeDist(refs_[i].orderHint, pi.OrderHint);
			auto find = [&](bool backward, bool latest) {
				int32_t ref = -1, best = 0;
				for (int i = 0; i < 8; i++) {
					const int32_t hint = shifted[i];
					if (used[i] || (backward ? hint < curHint : hint >= curHint))
						continue;
					if (ref < 0 || (latest ? hint >= best : hint < best)) {
						ref = i;
						best = hint;
					}
				}
				return ref;
			};
			int32_t ref = find(true, true);
			if (ref >= 0) {
				f.refFrameIdx[ALTREF - LAST] = int8_t(ref);
				used[ref] = true;
			}
			ref = find(true, false);
			if (ref >= 0) {
				f.refFrameIdx[BWDREF - LAST] = int8_t(ref);
				used[ref] = true;
			}
			ref = find(true, false);
			if (ref >= 0) {
				f.refFrameIdx[ALTREF2 - LAST] = int8_t(ref);
				used[ref] = true;
			}
			static const uint8_t list[5] = { LAST2, LAST3, BWDREF, ALTREF2, ALTREF };
			for (uint8_t name : list)
				if (f.refFrameIdx[name - LAST] < 0) {
					ref = find(false, true);
					if (ref >= 0) {
						f.refFrameIdx[name - LAST] = int8_t(ref);
						used[ref] = true;
					}
				}
			ref = -1;
			int32_t earliest = 0;
			for (int i = 0; i < 8; i++)
				if (ref < 0 || shifted[i] < earliest) {
					ref = i;
					earliest = shifted[i];
				}
			for (int8_t &r : f.refFrameIdx)
				if (r < 0)
					r = int8_t(ref);
		}
		for (int i = 0; i < 7; i++) {
			if (!pi.flags.frame_refs_short_signaling)
				f.refFrameIdx[i] = int8_t(b.f(3));
			if (idLen) {
				const uint32_t delta = b.f(sh.delta_frame_id_length_minus_2 + 2) + 1;
				pi.expectedFrameId[LAST + i] = (pi.current_frame_id + (1u << idLen) - delta) % (1u << idLen);
			}
		}
		bool found = false;
		if (pi.flags.frame_size_override_flag && !errorResilient) {   // 5.9.7 frame_size_with_refs()
			for (int i = 0; i < 7 && !found; i++)
				if (b.flag()) {
					found = true;
					frameWidth = refs_[f.refFrameIdx[i]].width;
					frameHeight = refs_[f.refFrameIdx[i]].height;
				}
		}
		if (!found) {
			frameSize();
			renderSize();
		} else if (sh.flags.enable_superres && b.flag()) {
			pi.flags.use_superres = 1;
			pi.coded_denom = uint8_t(b.f(3));
		}
		pi.flags.allow_high_precision_mv = pi.flags.force_integer_mv ? 0 : b.flag();
		pi.flags.is_filter_switchable = b.flag();
		pi.interpolation_filter = pi.flags.is_filter_switchable ? STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE
		                                                        : StdVideoAV1InterpolationFilter(b.f(2));
		pi.flags.is_motion_mode_switchable = b.flag();
		pi.flags.use_ref_frame_mvs = errorResilient || !sh.flags.enable_ref_frame_mvs ? 0 : b.flag();
		for (int i = 0; i < 7; i++) {
			const uint8_t hint = refs_[f.refFrameIdx[i]].orderHint;
			pi.OrderHints[LAST + i] = hint;
			if (orderHintBits && relativeDist(hint, pi.OrderHint) > 0)
				f.signBiasMask |= uint8_t(1u << (LAST + i));
		}
	}
	f.width = frameWidth;
	f.height = frameHeight;
	pi.flags.disable_frame_end_update_cdf = sh.flags.reduced_still_picture_header || pi.flags.disable_cdf_update ? 1 : b.flag();
	// load_previous() or setup_past_independence(): what the header's later parts start from.
	int8_t lfRef[8] = { 1, 0, 0, 0, -1, 0, -1, -1 }, lfMode[2] {};
	uint8_t featureEnabled[8] {};
	int16_t featureData[8][8] {};
	defaultGmParams(prevGmParams_);
	if (pi.primary_ref_frame != PRIMARY_REF_NONE) {
		const Ref &prev = refs_[f.refFrameIdx[pi.primary_ref_frame]];
		memcpy(prevGmParams_, prev.gmParams, sizeof(prevGmParams_));
		memcpy(lfRef, prev.lfRefDeltas, sizeof(lfRef));
		memcpy(lfMode, prev.lfModeDeltas, sizeof(lfMode));
		memcpy(featureEnabled, prev.featureEnabled, sizeof(featureEnabled));
		memcpy(featureData, prev.featureData, sizeof(featureData));
	}

	// 5.9.15 tile_info()
	const uint32_t miCols = 2 * ((frameWidth + 7) >> 3), miRows = 2 * ((frameHeight + 7) >> 3);
	const bool sb128 = sh.flags.use_128x128_superblock;
	const uint32_t sbCols = sb128 ? (miCols + 31) >> 5 : (miCols + 15) >> 4, sbRows = sb128 ? (miRows + 31) >> 5 : (miRows + 15) >> 4;
	const uint32_t sbShift = sb128 ? 5 : 4, sbSize = sbShift + 2;
	const uint32_t maxTileWidthSb = 4096 >> sbSize;
	uint32_t maxTileAreaSb = (4096 * 2304) >> (2 * sbSize);
	const uint32_t minLog2TileCols = tileLog2(maxTileWidthSb, sbCols);
	const uint32_t maxLog2TileCols = tileLog2(1, std::min(sbCols, 64u)), maxLog2TileRows = tileLog2(1, std::min(sbRows, 64u));
	const uint32_t minLog2Tiles = std::max(minLog2TileCols, tileLog2(maxTileAreaSb, sbRows * sbCols));
	StdVideoAV1TileInfo &ti = f.tileInfo;
	ti.flags.uniform_tile_spacing_flag = b.flag();
	uint32_t tileCols = 0, tileRows = 0;
	if (ti.flags.uniform_tile_spacing_flag) {
		tileColsLog2_ = minLog2TileCols;
		while (tileColsLog2_ < maxLog2TileCols && b.flag())
			tileColsLog2_++;
		const uint32_t tileWidthSb = (sbCols + (1u << tileColsLog2_) - 1) >> tileColsLog2_;
		for (uint32_t start = 0; start < sbCols && tileCols < 64; start += tileWidthSb)
			f.miColStarts[tileCols++] = uint16_t(start << sbShift);
		f.miColStarts[tileCols] = uint16_t(miCols);
		const uint32_t minLog2TileRows = minLog2Tiles > tileColsLog2_ ? minLog2Tiles - tileColsLog2_ : 0;
		tileRowsLog2_ = minLog2TileRows;
		while (tileRowsLog2_ < maxLog2TileRows && b.flag())
			tileRowsLog2_++;
		const uint32_t tileHeightSb = (sbRows + (1u << tileRowsLog2_) - 1) >> tileRowsLog2_;
		for (uint32_t start = 0; start < sbRows && tileRows < 64; start += tileHeightSb)
			f.miRowStarts[tileRows++] = uint16_t(start << sbShift);
		f.miRowStarts[tileRows] = uint16_t(miRows);
		for (uint32_t i = 0; i < tileCols; i++)
			f.widthInSbsMinus1[i] = uint16_t(std::min(tileWidthSb, sbCols - i * tileWidthSb) - 1);
		for (uint32_t i = 0; i < tileRows; i++)
			f.heightInSbsMinus1[i] = uint16_t(std::min(tileHeightSb, sbRows - i * tileHeightSb) - 1);
	} else {
		uint32_t widest = 0, start = 0;
		for (; start < sbCols && tileCols < 64; tileCols++) {
			f.miColStarts[tileCols] = uint16_t(start << sbShift);
			const uint32_t size = b.ns(std::min(sbCols - start, maxTileWidthSb)) + 1;
			f.widthInSbsMinus1[tileCols] = uint16_t(size - 1);
			widest = std::max(widest, size);
			start += size;
		}
		f.miColStarts[tileCols] = uint16_t(miCols);
		tileColsLog2_ = tileLog2(1, tileCols);
		maxTileAreaSb = minLog2Tiles ? (sbRows * sbCols) >> (minLog2Tiles + 1) : sbRows * sbCols;
		const uint32_t maxTileHeightSb = std::max(maxTileAreaSb / std::max(widest, 1u), 1u);
		for (start = 0; start < sbRows && tileRows < 64; tileRows++) {
			f.miRowStarts[tileRows] = uint16_t(start << sbShift);
			const uint32_t size = b.ns(std::min(sbRows - start, maxTileHeightSb)) + 1;
			f.heightInSbsMinus1[tileRows] = uint16_t(size - 1);
			start += size;
		}
		f.miRowStarts[tileRows] = uint16_t(miRows);
		tileRowsLog2_ = tileLog2(1, tileRows);
	}
	ti.TileCols = uint8_t(tileCols);
	ti.TileRows = uint8_t(tileRows);
	if (tileColsLog2_ || tileRowsLog2_) {
		ti.context_update_tile_id = uint16_t(b.f(int(tileRowsLog2_ + tileColsLog2_)));
		ti.tile_size_bytes_minus_1 = uint8_t(b.f(2));
		tileSizeBytes_ = ti.tile_size_bytes_minus_1 + 1u;
	} else {
		tileSizeBytes_ = 4;
	}

	// 5.9.12 quantization_params()
	StdVideoAV1Quantization &q = f.quantization;
	const bool mono = seq_.color.flags.mono_chrome;
	auto deltaQ = [&] { return int8_t(b.flag() ? b.su(7) : 0); };
	q.base_q_idx = uint8_t(b.f(8));
	q.DeltaQYDc = deltaQ();
	if (!mono) {
		q.flags.diff_uv_delta = seq_.color.flags.separate_uv_delta_q ? b.flag() : 0;
		q.DeltaQUDc = deltaQ();
		q.DeltaQUAc = deltaQ();
		if (q.flags.diff_uv_delta) {
			q.DeltaQVDc = deltaQ();
			q.DeltaQVAc = deltaQ();
		} else {
			q.DeltaQVDc = q.DeltaQUDc;
			q.DeltaQVAc = q.DeltaQUAc;
		}
	}
	q.flags.using_qmatrix = b.flag();
	if (q.flags.using_qmatrix) {
		q.qm_y = uint8_t(b.f(4));
		q.qm_u = uint8_t(b.f(4));
		q.qm_v = seq_.color.flags.separate_uv_delta_q ? uint8_t(b.f(4)) : q.qm_u;
	}

	// 5.9.14 segmentation_params()
	pi.flags.segmentation_enabled = b.flag();
	if (pi.flags.segmentation_enabled) {
		if (pi.primary_ref_frame == PRIMARY_REF_NONE) {
			pi.flags.segmentation_update_map = 1;
			pi.flags.segmentation_update_data = 1;
		} else {
			pi.flags.segmentation_update_map = b.flag();
			if (pi.flags.segmentation_update_map)
				pi.flags.segmentation_temporal_update = b.flag();
			pi.flags.segmentation_update_data = b.flag();
		}
		if (pi.flags.segmentation_update_data) {
			static const int bits[8] = { 8, 6, 6, 6, 6, 3, 0, 0 };
			static const bool sign[8] = { true, true, true, true, true, false, false, false };
			static const int max[8] = { 255, 63, 63, 63, 63, 7, 0, 0 };
			for (int i = 0; i < 8; i++) {
				featureEnabled[i] = 0;
				for (int j = 0; j < 8; j++) {
					int32_t value = 0;
					if (b.flag()) {
						featureEnabled[i] |= uint8_t(1u << j);
						value = sign[j] ? std::clamp(b.su(1 + bits[j]), -max[j], max[j]) : std::clamp(int32_t(b.f(bits[j])), 0, max[j]);
					}
					featureData[i][j] = int16_t(value);
				}
			}
		}
	} else {
		memset(featureEnabled, 0, sizeof(featureEnabled));
		memset(featureData, 0, sizeof(featureData));
	}
	memcpy(f.segmentation.FeatureEnabled, featureEnabled, sizeof(featureEnabled));
	memcpy(f.segmentation.FeatureData, featureData, sizeof(featureData));

	// 5.9.17, 5.9.18 delta_q_params(), delta_lf_params()
	if (q.base_q_idx > 0) {
		pi.flags.delta_q_present = b.flag();
		if (pi.flags.delta_q_present)
			pi.delta_q_res = uint8_t(b.f(2));
	}
	if (pi.flags.delta_q_present) {
		if (!pi.flags.allow_intrabc)
			pi.flags.delta_lf_present = b.flag();
		if (pi.flags.delta_lf_present) {
			pi.delta_lf_res = uint8_t(b.f(2));
			pi.flags.delta_lf_multi = b.flag();
		}
	}
	// CodedLossless (5.9.2): every segment's qindex 0 with no DC/AC deltas.
	bool codedLossless = true;
	for (int s = 0; s < 8; s++) {
		int32_t qindex = q.base_q_idx;
		if (pi.flags.segmentation_enabled && (featureEnabled[s] & 1))
			qindex = std::clamp(qindex + featureData[s][0], 0, 255);
		codedLossless &= qindex == 0 && !q.DeltaQYDc && !q.DeltaQUAc && !q.DeltaQUDc && !q.DeltaQVAc && !q.DeltaQVDc;
	}
	const bool allLossless = codedLossless && !pi.flags.use_superres;

	// 5.9.11 loop_filter_params()
	StdVideoAV1LoopFilter &lf = f.loopFilter;
	if (codedLossless || pi.flags.allow_intrabc) {
		const int8_t defaults[8] = { 1, 0, 0, 0, -1, 0, -1, -1 };
		memcpy(lfRef, defaults, sizeof(lfRef));
		memset(lfMode, 0, sizeof(lfMode));
	} else {
		lf.loop_filter_level[0] = uint8_t(b.f(6));
		lf.loop_filter_level[1] = uint8_t(b.f(6));
		if (!mono && (lf.loop_filter_level[0] || lf.loop_filter_level[1])) {
			lf.loop_filter_level[2] = uint8_t(b.f(6));
			lf.loop_filter_level[3] = uint8_t(b.f(6));
		}
		lf.loop_filter_sharpness = uint8_t(b.f(3));
		lf.flags.loop_filter_delta_enabled = b.flag();
		if (lf.flags.loop_filter_delta_enabled) {
			lf.flags.loop_filter_delta_update = b.flag();
			if (lf.flags.loop_filter_delta_update) {
				for (int i = 0; i < 8; i++)
					if (b.flag()) {
						lfRef[i] = int8_t(b.su(7));
						lf.update_ref_delta |= uint8_t(1u << i);
					}
				for (int i = 0; i < 2; i++)
					if (b.flag()) {
						lfMode[i] = int8_t(b.su(7));
						lf.update_mode_delta |= uint8_t(1u << i);
					}
			}
		}
	}
	memcpy(lf.loop_filter_ref_deltas, lfRef, sizeof(lfRef));
	memcpy(lf.loop_filter_mode_deltas, lfMode, sizeof(lfMode));

	// 5.9.19 cdef_params(): strengths as coded (the secondary ones 0-3)
	StdVideoAV1CDEF &cdef = f.cdef;
	if (!codedLossless && !pi.flags.allow_intrabc && sh.flags.enable_cdef) {
		cdef.cdef_damping_minus_3 = uint8_t(b.f(2));
		cdef.cdef_bits = uint8_t(b.f(2));
		for (uint32_t i = 0; i < (1u << cdef.cdef_bits); i++) {
			cdef.cdef_y_pri_strength[i] = uint8_t(b.f(4));
			cdef.cdef_y_sec_strength[i] = uint8_t(b.f(2));
			if (!mono) {
				cdef.cdef_uv_pri_strength[i] = uint8_t(b.f(4));
				cdef.cdef_uv_sec_strength[i] = uint8_t(b.f(2));
			}
		}
	}

	// 5.9.20 lr_params(): the unit size as log2(size) - 5 (as RADV gives it to VCN)
	StdVideoAV1LoopRestoration &lr = f.loopRestoration;
	if (!allLossless && !pi.flags.allow_intrabc && sh.flags.enable_restoration) {
		static const StdVideoAV1FrameRestorationType remap[4] = { STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SWITCHABLE,
			                                                      STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_WIENER, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SGRPROJ };
		for (int i = 0; i < (mono ? 1 : 3); i++) {
			lr.FrameRestorationType[i] = remap[b.f(2)];
			if (lr.FrameRestorationType[i] != STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE) {
				pi.flags.UsesLr = 1;
				if (i > 0)
					pi.flags.usesChromaLr = 1;
			}
		}
		if (pi.flags.UsesLr) {
			uint32_t shift = b.f(1);
			if (sb128)
				shift++;
			else if (shift)
				shift += b.f(1);
			const uint32_t uvShift = seq_.color.subsampling_x && seq_.color.subsampling_y && pi.flags.usesChromaLr ? b.f(1) : 0;
			lr.LoopRestorationSize[0] = uint16_t(1 + shift);   // log2(256 >> (2 - shift)) - 5
			lr.LoopRestorationSize[1] = lr.LoopRestorationSize[2] = uint16_t(1 + shift - uvShift);
		}
	}

	// 5.9.21 read_tx_mode(), 5.9.23 frame_reference_mode(), 5.9.22 skip_mode_params()
	pi.TxMode = codedLossless ? STD_VIDEO_AV1_TX_MODE_ONLY_4X4 : (b.flag() ? STD_VIDEO_AV1_TX_MODE_SELECT : STD_VIDEO_AV1_TX_MODE_LARGEST);
	pi.flags.reference_select = intra ? 0 : b.flag();
	bool skipModeAllowed = false;
	if (!intra && pi.flags.reference_select && orderHintBits) {
		int32_t forward = -1, backward = -1, forwardHint = 0, backwardHint = 0;
		for (int i = 0; i < 7; i++) {
			const int32_t hint = refs_[f.refFrameIdx[i]].orderHint;
			if (relativeDist(hint, pi.OrderHint) < 0) {
				if (forward < 0 || relativeDist(hint, forwardHint) > 0) {
					forward = i;
					forwardHint = hint;
				}
			} else if (relativeDist(hint, pi.OrderHint) > 0) {
				if (backward < 0 || relativeDist(hint, backwardHint) < 0) {
					backward = i;
					backwardHint = hint;
				}
			}
		}
		if (forward >= 0 && backward >= 0) {
			skipModeAllowed = true;
			pi.SkipModeFrame[0] = uint8_t(LAST + std::min(forward, backward));
			pi.SkipModeFrame[1] = uint8_t(LAST + std::max(forward, backward));
		} else if (forward >= 0) {
			int32_t second = -1, secondHint = 0;
			for (int i = 0; i < 7; i++) {
				const int32_t hint = refs_[f.refFrameIdx[i]].orderHint;
				if (relativeDist(hint, forwardHint) < 0 && (second < 0 || relativeDist(hint, secondHint) > 0)) {
					second = i;
					secondHint = hint;
				}
			}
			if (second >= 0) {
				skipModeAllowed = true;
				pi.SkipModeFrame[0] = uint8_t(LAST + std::min(forward, second));
				pi.SkipModeFrame[1] = uint8_t(LAST + std::max(forward, second));
			}
		}
	}
	pi.flags.skip_mode_present = skipModeAllowed ? b.flag() : 0;
	pi.flags.allow_warped_motion = intra || errorResilient || !sh.flags.enable_warped_motion ? 0 : b.flag();
	pi.flags.reduced_tx_set = b.flag();

	// 5.9.24 global_motion_params()
	StdVideoAV1GlobalMotion &gm = f.globalMotion;
	int32_t params[8][6];
	defaultGmParams(params);
	if (!intra) {
		for (int ref = LAST; ref <= ALTREF; ref++) {
			uint8_t type = 0;   // IDENTITY, TRANSLATION, ROTZOOM, AFFINE
			if (b.flag())
				type = b.flag() ? 2 : (b.flag() ? 1 : 3);
			gm.GmType[ref] = type;
			auto param = [&](int idx) {   // read_global_param()
				int32_t absBits = 12, precBits = 15;
				if (idx < 2) {
					if (type == 1) {
						absBits = 9 - !pi.flags.allow_high_precision_mv;
						precBits = 3 - !pi.flags.allow_high_precision_mv;
					} else {
						absBits = 12;
						precBits = 6;
					}
				}
				const int32_t precDiff = WARPEDMODEL_PREC_BITS - precBits;
				const int32_t round = idx % 3 == 2 ? 1 << WARPEDMODEL_PREC_BITS : 0, sub = idx % 3 == 2 ? 1 << precBits : 0;
				const int32_t mx = 1 << absBits, r = (prevGmParams_[ref][idx] >> precDiff) - sub;
				params[ref][idx] = (decodeSignedSubexpWithRef(b, -mx, mx + 1, r) << precDiff) + round;
			};
			if (type >= 2) {
				param(2);
				param(3);
				if (type == 3) {
					param(4);
					param(5);
				} else {
					params[ref][4] = -params[ref][3];
					params[ref][5] = params[ref][2];
				}
			}
			if (type >= 1) {
				param(0);
				param(1);
			}
		}
	}
	memcpy(gm.gm_params, params, sizeof(params));

	// 5.9.30 film_grain_params()
	StdVideoAV1FilmGrain &g = f.filmGrain;
	if (sh.flags.film_grain_params_present && (showFrame || showableFrame)) {
		pi.flags.apply_grain = b.flag();
		if (pi.flags.apply_grain) {
			g.grain_seed = uint16_t(b.f(16));
			g.flags.update_grain = frameType == INTER_FRAME ? b.flag() : 1;
			if (!g.flags.update_grain) {
				g.film_grain_params_ref_idx = uint8_t(b.f(3));
				const uint16_t seed = g.grain_seed;
				g = refs_[g.film_grain_params_ref_idx].filmGrain;
				g.grain_seed = seed;
				g.flags.update_grain = 0;
			} else {
				g.num_y_points = uint8_t(std::min<uint32_t>(b.f(4), 14));
				for (int i = 0; i < g.num_y_points; i++) {
					g.point_y_value[i] = uint8_t(b.f(8));
					g.point_y_scaling[i] = uint8_t(b.f(8));
				}
				g.flags.chroma_scaling_from_luma = mono ? 0 : b.flag();
				if (!mono && !g.flags.chroma_scaling_from_luma &&
				    !(seq_.color.subsampling_x == 1 && seq_.color.subsampling_y == 1 && g.num_y_points == 0)) {
					g.num_cb_points = uint8_t(std::min<uint32_t>(b.f(4), 10));
					for (int i = 0; i < g.num_cb_points; i++) {
						g.point_cb_value[i] = uint8_t(b.f(8));
						g.point_cb_scaling[i] = uint8_t(b.f(8));
					}
					g.num_cr_points = uint8_t(std::min<uint32_t>(b.f(4), 10));
					for (int i = 0; i < g.num_cr_points; i++) {
						g.point_cr_value[i] = uint8_t(b.f(8));
						g.point_cr_scaling[i] = uint8_t(b.f(8));
					}
				}
				g.grain_scaling_minus_8 = uint8_t(b.f(2));
				g.ar_coeff_lag = uint8_t(b.f(2));
				const int numPosLuma = 2 * g.ar_coeff_lag * (g.ar_coeff_lag + 1);
				const int numPosChroma = g.num_y_points ? numPosLuma + 1 : numPosLuma;
				if (g.num_y_points)
					for (int i = 0; i < numPosLuma; i++)
						g.ar_coeffs_y_plus_128[i] = int8_t(b.f(8));
				if (g.flags.chroma_scaling_from_luma || g.num_cb_points)
					for (int i = 0; i < numPosChroma; i++)
						g.ar_coeffs_cb_plus_128[i] = int8_t(b.f(8));
				if (g.flags.chroma_scaling_from_luma || g.num_cr_points)
					for (int i = 0; i < numPosChroma; i++)
						g.ar_coeffs_cr_plus_128[i] = int8_t(b.f(8));
				g.ar_coeff_shift_minus_6 = uint8_t(b.f(2));
				g.grain_scale_shift = uint8_t(b.f(2));
				if (g.num_cb_points) {
					g.cb_mult = uint8_t(b.f(8));
					g.cb_luma_mult = uint8_t(b.f(8));
					g.cb_offset = uint16_t(b.f(9));
				}
				if (g.num_cr_points) {
					g.cr_mult = uint8_t(b.f(8));
					g.cr_luma_mult = uint8_t(b.f(8));
					g.cr_offset = uint16_t(b.f(9));
				}
				g.flags.overlap_flag = b.flag();
				g.flags.clip_to_restricted_range = b.flag();
			}
		}
	}
	headerBytes = (b.pos() + 7) / 8;   // (byte_alignment)
	return !b.bad();
}

bool Parser::tileGroup(const uint8_t *p, size_t n, uint32_t base, Frame &f, uint32_t &tilesSeen) {   // 5.11.1
	Bits b(p, n);
	const uint32_t numTiles = uint32_t(f.tileInfo.TileCols) * f.tileInfo.TileRows;
	uint32_t start = 0, end = numTiles - 1;
	if (numTiles > 1 && b.flag()) {
		const int bits = int(tileColsLog2_ + tileRowsLog2_);
		start = b.f(bits);
		end = b.f(bits);
	}
	b.align();
	size_t at = b.pos() / 8;
	if (b.bad() || start != tilesSeen || end >= numTiles)
		return false;
	for (uint32_t t = start; t <= end; t++) {
		size_t size;
		if (t == end) {
			if (at > n)
				return false;
			size = n - at;
		} else {
			if (at + tileSizeBytes_ > n)
				return false;
			size = 0;
			for (uint32_t i = 0; i < tileSizeBytes_; i++)
				size |= size_t(p[at + i]) << (8 * i);
			size++;
			at += tileSizeBytes_;
			if (at + size > n)
				return false;
		}
		f.tileOffsets.push_back(base + uint32_t(at));
		f.tileSizes.push_back(uint32_t(size));
		at += size;
	}
	tilesSeen = end + 1;
	return true;
}

bool Parser::parse(const uint8_t *p, size_t n, std::vector<Frame> &frames) {   // 5.3 open_bitstream_unit(), one after another
	frames.clear();
	Frame current;
	bool inFrame = false;
	uint32_t tilesSeen = 0;
	for (size_t at = 0; at < n;) {
		const uint8_t header = p[at++];
		const uint8_t type = header >> 3 & 15;
		const bool extension = header & 4, hasSize = header & 2;
		uint8_t temporalId = 0, spatialId = 0;
		if (extension) {
			if (at >= n)
				return false;
			temporalId = p[at] >> 5;
			spatialId = p[at] >> 3 & 3;
			at++;
		}
		uint64_t size = n - at;
		if (hasSize && !leb128(p, n, at, size))
			return false;
		if (at + size > n)
			return false;
		const uint8_t *payload = p + at;
		const uint32_t base = uint32_t(at);
		at += size_t(size);
		switch (type) {
		case 1:   // OBU_SEQUENCE_HEADER
			if (!sequenceHeader(payload, size_t(size)))
				return false;
			break;
		case 3:   // OBU_FRAME_HEADER
		case 6: {   // OBU_FRAME
			if (inFrame && type == 3)
				break;   // (a copy of the header of the frame being read)
			if (!seq_.valid)
				return false;
			size_t headerBytes = 0;
			if (!frameHeader(payload, size_t(size), base, current, headerBytes, temporalId, spatialId))
				return false;
			current.pic.pTileInfo = nullptr;
			if (current.showExisting) {
				update(current);
				frames.push_back(current);
				break;
			}
			inFrame = true;
			tilesSeen = 0;
			if (type == 6 && !tileGroup(payload + headerBytes, size_t(size) - headerBytes, base + uint32_t(headerBytes), current, tilesSeen))
				return false;
			break;
		}
		case 4:   // OBU_TILE_GROUP
			if (!inFrame || !tileGroup(payload, size_t(size), base, current, tilesSeen))
				return false;
			break;
		default:   // temporal delimiters, metadata, padding, redundant headers
			break;
		}
		if (inFrame && tilesSeen == uint32_t(current.tileInfo.TileCols) * current.tileInfo.TileRows) {
			update(current);
			frames.push_back(current);
			inFrame = false;
		}
	}
	return !inFrame;
}

void Parser::update(const Frame &f) {   // 7.20 reference frame update, 7.21 loading (a shown key frame)
	if (f.showExisting) {
		if (f.pic.refresh_frame_flags) {
			const Ref shown = refs_[f.showIdx];
			for (Ref &r : refs_)
				r = shown;
		}
		return;
	}
	for (int i = 0; i < 8; i++) {
		if (!(f.pic.refresh_frame_flags >> i & 1))
			continue;
		Ref &r = refs_[i];
		r.valid = true;
		r.frameId = f.pic.current_frame_id;
		r.width = f.width;
		r.height = f.height;
		r.frameType = uint8_t(f.pic.frame_type);
		r.orderHint = f.pic.OrderHint;
		memcpy(r.savedOrderHints, f.pic.OrderHints, sizeof(r.savedOrderHints));
		memcpy(r.gmParams, f.globalMotion.gm_params, sizeof(r.gmParams));
		memcpy(r.lfRefDeltas, f.loopFilter.loop_filter_ref_deltas, sizeof(r.lfRefDeltas));
		memcpy(r.lfModeDeltas, f.loopFilter.loop_filter_mode_deltas, sizeof(r.lfModeDeltas));
		memcpy(r.featureEnabled, f.segmentation.FeatureEnabled, sizeof(r.featureEnabled));
		memcpy(r.featureData, f.segmentation.FeatureData, sizeof(r.featureData));
		r.filmGrain = f.filmGrain;
	}
}

} // namespace av1
