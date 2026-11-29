// RDNA4VP9: the VP9 front end (RDNA4VP9.h). Section numbers are the VP9 Bitstream & Decoding Process Specification v0.6's.
#include "RDNA4VP9.h"

namespace vp9 {

std::vector<std::pair<size_t, size_t>> frames(const uint8_t *p, size_t n) {   // Annex B: the superframe index
	std::vector<std::pair<size_t, size_t>> out;
	if (n) {
		const uint8_t marker = p[n - 1];
		if ((marker & 0xe0) == 0xc0) {
			const size_t count = (marker & 7) + 1, bytes = (marker >> 3 & 3) + 1, index = 2 + bytes * count;
			if (n >= index && p[n - index] == marker) {
				size_t at = 0;
				for (size_t i = 0; i < count; i++) {
					size_t size = 0;
					for (size_t b = 0; b < bytes; b++)
						size |= size_t(p[n - index + 1 + i * bytes + b]) << (8 * b);
					if (at + size > n - index)
						return {};
					out.push_back({ at, size });
					at += size;
				}
				return out;
			}
		}
		out.push_back({ 0, n });
	}
	return out;
}

namespace {

class Bits {   // 4.10: f(n), MSB first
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
	int32_t su(int count) {   // 4.10.6
		const int32_t v = int32_t(f(count));
		return f(1) ? -v : v;
	}
	uint8_t prob() { return f(1) ? uint8_t(f(8)) : 255; }   // read_prob()
	size_t bytes() const { return (pos_ + 7) / 8; }           // (trailing_bits: to the byte)
	bool bad() const { return bad_; }

private:
	const uint8_t *p_;
	size_t n_, pos_ = 0;
	bool bad_ = false;
};

} // namespace

bool Parser::parse(const uint8_t *p, size_t n, Frame &f) {   // 6.2 uncompressed_header()
	Bits b(p, n);
	f = Frame {};
	if (b.f(2) != 2)   // frame_marker
		return false;
	const uint32_t low = b.f(1), high = b.f(1);
	f.profile = uint8_t(high << 1 | low);
	if (f.profile == 3)
		b.f(1);
	if (b.f(1)) {   // show_existing_frame
		f.showExisting = true;
		f.showIdx = uint8_t(b.f(3));
		f.uncompressedSize = uint32_t(b.bytes());
		return !b.bad();
	}
	f.keyFrame = b.f(1) == 0;
	f.showFrame = b.f(1);
	f.errorResilient = b.f(1);
	bool ok420 = true;
	auto colorConfig = [&] {   // 6.2.2
		bitDepth_ = f.profile >= 2 ? (b.f(1) ? 12 : 10) : 8;
		f.colorSpace = uint8_t(b.f(3));
		if (f.colorSpace != 7) {   // CS_RGB
			f.colorRange = b.f(1);
			if (f.profile == 1 || f.profile == 3) {
				ok420 = b.f(1) && b.f(1);   // subsampling_x, subsampling_y
				b.f(1);
			}
		} else {
			f.colorRange = true;
			ok420 = false;   // 4:4:4
			if (f.profile == 1 || f.profile == 3)
				b.f(1);
		}
	};
	auto frameSize = [&] {   // 6.2.3, 6.2.4
		f.width = b.f(16) + 1;
		f.height = b.f(16) + 1;
	};
	auto renderSize = [&] {
		if (b.f(1)) {
			b.f(16);
			b.f(16);
		}
	};
	if (f.keyFrame) {
		if (b.f(24) != 0x498342)   // frame_sync_code
			return false;
		colorConfig();
		frameSize();
		renderSize();
		f.refreshFrameFlags = 0xff;
	} else {
		f.intraOnly = f.showFrame ? false : b.f(1);
		f.resetFrameContext = f.errorResilient ? 0 : uint8_t(b.f(2));
		if (f.intraOnly) {
			if (b.f(24) != 0x498342)
				return false;
			if (f.profile > 0)
				colorConfig();
			else
				bitDepth_ = 8;
			f.refreshFrameFlags = uint8_t(b.f(8));
			frameSize();
			renderSize();
		} else {
			f.refreshFrameFlags = uint8_t(b.f(8));
			for (int i = 0; i < 3; i++) {
				f.refIdx[i] = uint8_t(b.f(3));
				if (b.f(1))
					f.signBiasMask |= uint8_t(1u << (1 + i));
			}
			bool found = false;   // 6.2.5 frame_size_with_refs()
			for (int i = 0; i < 3 && !found; i++) {
				if (b.f(1)) {
					found = true;
					f.width = refWidth_[f.refIdx[i]];
					f.height = refHeight_[f.refIdx[i]];
				}
			}
			if (!found)
				frameSize();
			renderSize();
			f.allowHighPrecisionMv = b.f(1);
			if (b.f(1)) {   // is_filter_switchable
				f.interpolationFilter = 4;
			} else {   // literal_to_type: EIGHTTAP_SMOOTH, EIGHTTAP, EIGHTTAP_SHARP, BILINEAR, in Vulkan's numbering
				static const uint8_t type[4] = { 1, 0, 2, 3 };
				f.interpolationFilter = type[b.f(2)];
			}
		}
	}
	f.bitDepth = bitDepth_;
	if (!f.errorResilient) {
		f.refreshFrameContext = b.f(1);
		f.frameParallel = b.f(1);
	} else {
		f.frameParallel = true;
	}
	f.frameContextIdx = uint8_t(b.f(2));
	if (f.keyFrame || f.intraOnly || f.errorResilient) {   // setup_past_independence() (8.4.1): what lasts between frames, reset
		loopFilter_ = LoopFilter {};
		for (int i = 0; i < 8; i++) {
			segmentation_.featureEnabled[i] = 0;
			for (int j = 0; j < 4; j++)
				segmentation_.featureData[i][j] = 0;
		}
		segmentation_.absOrDeltaUpdate = false;
	}
	if (f.keyFrame || f.intraOnly)
		f.frameContextIdx = 0;   // (as libvpx and FFmpeg give it to the hardware)

	LoopFilter &lf = loopFilter_;   // 6.2.8 loop_filter_params()
	lf.level = uint8_t(b.f(6));
	lf.sharpness = uint8_t(b.f(3));
	lf.deltaEnabled = b.f(1);
	lf.deltaUpdate = false;
	lf.updateRefDelta = lf.updateModeDelta = 0;
	if (lf.deltaEnabled) {
		lf.deltaUpdate = b.f(1);
		if (lf.deltaUpdate) {
			for (int i = 0; i < 4; i++)
				if (b.f(1)) {
					lf.refDeltas[i] = int8_t(b.su(6));
					lf.updateRefDelta |= uint8_t(1u << i);
				}
			for (int i = 0; i < 2; i++)
				if (b.f(1)) {
					lf.modeDeltas[i] = int8_t(b.su(6));
					lf.updateModeDelta |= uint8_t(1u << i);
				}
		}
	}
	f.loopFilter = lf;

	f.baseQIdx = uint8_t(b.f(8));   // 6.2.9 quantization_params()
	auto deltaQ = [&] { return int8_t(b.f(1) ? b.su(4) : 0); };
	f.deltaQYDc = deltaQ();
	f.deltaQUvDc = deltaQ();
	f.deltaQUvAc = deltaQ();

	Segmentation &s = segmentation_;   // 6.2.11 segmentation_params()
	s.enabled = b.f(1);
	s.updateMap = s.temporalUpdate = s.updateData = false;
	if (s.enabled) {
		s.updateMap = b.f(1);
		if (s.updateMap) {
			for (uint8_t &prob : s.treeProbs)
				prob = b.prob();
			s.temporalUpdate = b.f(1);
			for (uint8_t &prob : s.predProbs)
				prob = s.temporalUpdate ? b.prob() : 255;
		}
		s.updateData = b.f(1);
		if (s.updateData) {
			s.absOrDeltaUpdate = b.f(1);
			static const int bits[4] = { 8, 6, 2, 0 };
			static const bool sign[4] = { true, true, false, false };
			for (int i = 0; i < 8; i++) {
				s.featureEnabled[i] = 0;
				for (int j = 0; j < 4; j++) {
					int16_t value = 0;
					if (b.f(1)) {
						s.featureEnabled[i] |= uint8_t(1u << j);
						value = int16_t(b.f(bits[j]));
						if (sign[j] && b.f(1))
							value = int16_t(-value);
					}
					s.featureData[i][j] = value;
				}
			}
		}
	}
	f.segmentation = s;

	const uint32_t miCols = (f.width + 7) >> 3, sb64Cols = (miCols + 7) >> 3;   // 6.2.10 tile_info()
	uint32_t minLog2 = 0, maxLog2 = 1;
	while ((64u << minLog2) < sb64Cols)
		minLog2++;
	while ((sb64Cols >> maxLog2) >= 4)
		maxLog2++;
	maxLog2--;
	f.tileColsLog2 = uint8_t(minLog2);
	while (f.tileColsLog2 < maxLog2 && b.f(1))
		f.tileColsLog2++;
	f.tileRowsLog2 = uint8_t(b.f(1));
	if (f.tileRowsLog2)
		f.tileRowsLog2 = uint8_t(f.tileRowsLog2 + b.f(1));

	f.compressedSize = b.f(16);   // header_size_in_bytes
	f.uncompressedSize = uint32_t(b.bytes());
	f.usePrevFrameMvs = haveLast_ && !f.errorResilient && f.width == lastWidth_ && f.height == lastHeight_ && !lastIntraOnly_ &&
	                    lastShowFrame_;
	return !b.bad() && ok420 && f.width && f.height && f.uncompressedSize + f.compressedSize <= n;
}

void Parser::decoded(const Frame &f) {
	if (f.showExisting) {
		lastShowFrame_ = true;
		return;
	}
	for (int i = 0; i < 8; i++)
		if (f.refreshFrameFlags >> i & 1) {
			refWidth_[i] = f.width;
			refHeight_[i] = f.height;
		}
	haveLast_ = true;
	lastWidth_ = f.width;
	lastHeight_ = f.height;
	lastShowFrame_ = f.showFrame;
	lastIntraOnly_ = f.intraOnly;
}

} // namespace vp9
