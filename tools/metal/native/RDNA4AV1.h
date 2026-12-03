// RDNA4AV1: the AV1 front end of the VideoToolbox decoder plug-in (RDNA4VTDecoder.mm), from the AV1 Bitstream & Decoding Process
// Specification (2019, with errata): OBUs, the sequence header, the uncompressed frame header and the tile groups, as far as
// decoding through Vulkan Video needs them, with the state that lasts between frames (the eight references' sizes, order hints,
// loop filter deltas, segmentation features, global motion, film grain). The tiles themselves are VCN's to read. Main profile
// (4:2:0, 8 or 10 bits), frames of the sequence's maximum size, no superres. It fills Vulkan's AV1 structures (vk_video headers:
// plain C, no Vulkan calls).
#pragma once

#include <vk_video/vulkan_video_codec_av1std.h>
#include <vk_video/vulkan_video_codec_av1std_decode.h>

#include <stddef.h>
#include <stdint.h>
#include <vector>

namespace av1 {

struct Sequence {
	bool valid = false;
	StdVideoAV1SequenceHeader std {};
	StdVideoAV1ColorConfig color {};
	StdVideoAV1TimingInfo timing {};
	bool decoderModelInfoPresent = false, equalPictureInterval = false;
	uint32_t bufferRemovalTimeLength = 0, framePresentationTimeLength = 0;
	uint32_t operatingPoints = 1;
	uint16_t operatingPointIdc[32] {};
	bool decoderModelPresentForOp[32] {};
	uint32_t width() const { return std.max_frame_width_minus_1 + 1u; }
	uint32_t height() const { return std.max_frame_height_minus_1 + 1u; }
};

struct Frame {
	bool showExisting = false;
	uint8_t showIdx = 0;   // the reference shown, when showExisting
	bool showFrame = false, showableFrame = false, intra = false;
	uint32_t width = 0, height = 0;
	int8_t refFrameIdx[7] {};   // LAST .. ALTREF: which of the eight references
	uint8_t signBiasMask = 0;   // bit (LAST + i): RefFrameSignBias of reference name LAST + i
	StdVideoDecodeAV1PictureInfo pic {};
	StdVideoAV1TileInfo tileInfo {};
	uint16_t miColStarts[65] {}, miRowStarts[65] {}, widthInSbsMinus1[64] {}, heightInSbsMinus1[64] {};
	StdVideoAV1Quantization quantization {};
	StdVideoAV1Segmentation segmentation {};
	StdVideoAV1LoopFilter loopFilter {};
	StdVideoAV1CDEF cdef {};
	StdVideoAV1LoopRestoration loopRestoration {};
	StdVideoAV1GlobalMotion globalMotion {};
	StdVideoAV1FilmGrain filmGrain {};
	// Where its parts are in the temporal unit given to Parser::parse.
	uint32_t headerOffset = 0;
	std::vector<uint32_t> tileOffsets, tileSizes;
};

class Parser {
public:
	// One temporal unit (a sample): its frames, decoded ones complete with their tiles, and shown references (showExisting).
	// Each frame's refreshed references take its state before the next frame's header is read (later frames of a temporal
	// unit depend on earlier ones). False if malformed.
	bool parse(const uint8_t *p, size_t n, std::vector<Frame> &frames);
	const Sequence &sequence() const { return seq_; }
	bool sequenceChanged() { const bool c = seqChanged_; seqChanged_ = false; return c; }

private:
	struct Ref {
		bool valid = false;
		uint32_t frameId = 0, width = 0, height = 0;
		uint8_t frameType = 0, orderHint = 0;
		uint8_t savedOrderHints[8] {};
		int32_t gmParams[8][6] {};
		int8_t lfRefDeltas[8] { 1, 0, 0, 0, -1, 0, -1, -1 }, lfModeDeltas[2] {};
		uint8_t featureEnabled[8] {};
		int16_t featureData[8][8] {};
		StdVideoAV1FilmGrain filmGrain {};
	};
	bool sequenceHeader(const uint8_t *p, size_t n);
	bool frameHeader(const uint8_t *p, size_t n, uint32_t base, Frame &f, size_t &headerBytes, uint8_t temporalId, uint8_t spatialId);
	bool tileGroup(const uint8_t *p, size_t n, uint32_t base, Frame &f, uint32_t &tilesSeen);
	void update(const Frame &f);

	Sequence seq_;
	bool seqChanged_ = false;
	Ref refs_[8];
	// The frame header being parsed's state: what later parts of the header need.
	uint32_t tileColsLog2_ = 0, tileRowsLog2_ = 0, tileSizeBytes_ = 4;
	int32_t prevGmParams_[8][6] {};
};

} // namespace av1
