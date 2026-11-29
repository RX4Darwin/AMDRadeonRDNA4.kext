// RDNA4VP9: the VP9 front end of the VideoToolbox decoder plug-in (RDNA4VTDecoder.mm), from the VP9 Bitstream & Decoding Process
// Specification v0.6: superframes split into frames, the uncompressed header parsed (6.2), and the state that lasts between frames
// (loop filter deltas, segmentation, the eight reference frames' sizes). The compressed header and the tiles are VCN's to read.
// 4:2:0 only (profiles 0 and 2). Plain C++, no Apple or Vulkan types; the interpolation filter is in Vulkan's (and libvpx's)
// numbering, not the specification's.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

namespace vp9 {

// The frames of a sample: a superframe's (its index at the end), else the sample itself. {offset, size} each.
std::vector<std::pair<size_t, size_t>> frames(const uint8_t *p, size_t n);

struct LoopFilter {
	uint8_t level = 0, sharpness = 0;
	bool deltaEnabled = false, deltaUpdate = false;
	uint8_t updateRefDelta = 0, updateModeDelta = 0;   // which deltas this frame changed (bit i)
	int8_t refDeltas[4] { 1, 0, -1, -1 }, modeDeltas[2] {};
};

struct Segmentation {
	bool enabled = false, updateMap = false, temporalUpdate = false, updateData = false, absOrDeltaUpdate = false;
	uint8_t treeProbs[7] { 255, 255, 255, 255, 255, 255, 255 }, predProbs[3] { 255, 255, 255 };
	uint8_t featureEnabled[8] {};   // bit j: feature j
	int16_t featureData[8][4] {};
};

struct Frame {
	bool showExisting = false;
	uint8_t showIdx = 0;   // the reference shown, when showExisting
	uint8_t profile = 0;
	bool keyFrame = false, showFrame = false, errorResilient = false, intraOnly = false;
	uint8_t resetFrameContext = 0, refreshFrameFlags = 0;
	uint8_t refIdx[3] {};      // LAST, GOLDEN, ALTREF: which of the eight references
	uint8_t signBiasMask = 0;  // bit 1 LAST, 2 GOLDEN, 3 ALTREF
	bool allowHighPrecisionMv = false, refreshFrameContext = false, frameParallel = false;
	uint8_t interpolationFilter = 0, frameContextIdx = 0;
	uint8_t bitDepth = 8, colorSpace = 0;
	bool colorRange = false;
	uint32_t width = 0, height = 0;
	LoopFilter loopFilter;
	uint8_t baseQIdx = 0;
	int8_t deltaQYDc = 0, deltaQUvDc = 0, deltaQUvAc = 0;
	Segmentation segmentation;
	uint8_t tileColsLog2 = 0, tileRowsLog2 = 0;
	uint32_t uncompressedSize = 0, compressedSize = 0;   // the headers' sizes in bytes (the tiles follow)
	bool usePrevFrameMvs = false;
};

class Parser {
public:
	// One frame's uncompressed header; false if malformed or not 4:2:0. The state that lasts (loop filter, segmentation, the
	// references' sizes) moves on when the frame is decoded: decoded().
	bool parse(const uint8_t *p, size_t n, Frame &f);
	void decoded(const Frame &f);

private:
	LoopFilter loopFilter_;
	Segmentation segmentation_;
	uint32_t refWidth_[8] {}, refHeight_[8] {};
	bool haveLast_ = false, lastShowFrame_ = false, lastIntraOnly_ = false;
	uint32_t lastWidth_ = 0, lastHeight_ = 0;
	uint8_t bitDepth_ = 8;
};

} // namespace vp9
