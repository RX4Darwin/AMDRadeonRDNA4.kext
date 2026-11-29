// RDNA4H264: the H.264 front end of the VideoToolbox decoder plug-in (RDNA4VTDecoder.mm), from ITU-T H.264 (08/2021): parameter
// sets and slice headers parsed as far as decoding through Vulkan Video needs them, picture order counts (8.2.1) and reference
// marking (8.2.5). Progressive (frame) coding, 4:2:0, 8 bits; anything else is refused when the stream starts. Plain C++, no Apple
// or Vulkan types: the plug-in maps these into Vulkan's.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

namespace h264 {

// A NAL unit's payload without its emulation-prevention bytes (00 00 03 -> 00 00).
std::vector<uint8_t> unescape(const uint8_t *nal, size_t size);

struct ScalingLists {   // as coded (zig-zag order), with which lists were present and which fell back to the defaults
	uint16_t present = 0, useDefault = 0;
	uint8_t list4x4[6][16] {};
	uint8_t list8x8[6][64] {};
};

struct Sps {
	bool valid = false;
	uint8_t profileIdc = 0, constraints = 0, levelIdc = 0, id = 0;
	uint8_t chromaFormatIdc = 1, bitDepthLumaMinus8 = 0, bitDepthChromaMinus8 = 0;
	bool separateColourPlane = false, qpprimeYZeroTransformBypass = false, scalingMatrixPresent = false;
	ScalingLists scaling;
	uint8_t log2MaxFrameNumMinus4 = 0, pocType = 0, log2MaxPocLsbMinus4 = 0;
	bool deltaPicOrderAlwaysZero = false;
	int32_t offsetForNonRefPic = 0, offsetForTopToBottomField = 0;
	std::vector<int32_t> offsetForRefFrame;
	uint8_t maxNumRefFrames = 0;
	bool gapsInFrameNumAllowed = false;
	uint32_t widthInMbsMinus1 = 0, heightInMapUnitsMinus1 = 0;
	bool frameMbsOnly = true, mbAdaptiveFrameField = false, direct8x8Inference = false;
	bool frameCropping = false;
	uint32_t cropLeft = 0, cropRight = 0, cropTop = 0, cropBottom = 0;
	bool vuiPresent = false;

	uint32_t width() const { return (widthInMbsMinus1 + 1) * 16; }
	uint32_t height() const { return (heightInMapUnitsMinus1 + 1) * 16 * (frameMbsOnly ? 1 : 2); }
	uint32_t maxFrameNum() const { return 1u << (log2MaxFrameNumMinus4 + 4); }
};

struct Pps {
	bool valid = false;
	uint8_t id = 0, spsId = 0;
	bool entropyCodingMode = false, bottomFieldPicOrderInFramePresent = false;
	uint32_t numSliceGroupsMinus1 = 0;
	uint8_t numRefIdxL0DefaultActiveMinus1 = 0, numRefIdxL1DefaultActiveMinus1 = 0;
	bool weightedPred = false;
	uint8_t weightedBipredIdc = 0;
	int8_t picInitQpMinus26 = 0, picInitQsMinus26 = 0, chromaQpIndexOffset = 0, secondChromaQpIndexOffset = 0;
	bool deblockingFilterControlPresent = false, constrainedIntraPred = false, redundantPicCntPresent = false;
	bool transform8x8Mode = false, scalingMatrixPresent = false;
	ScalingLists scaling;
};

struct Mmco {
	uint32_t op = 0, differenceOfPicNumsMinus1 = 0, longTermPicNum = 0, longTermFrameIdx = 0, maxLongTermFrameIdxPlus1 = 0;
};

struct Slice {
	uint8_t nalType = 0, nalRefIdc = 0;
	uint32_t firstMb = 0, type = 0;   // type modulo 5: 0 P, 1 B, 2 I, 3 SP, 4 SI
	uint8_t ppsId = 0;
	uint32_t frameNum = 0;
	bool fieldPic = false, bottomField = false;
	uint32_t idrPicId = 0;
	uint32_t pocLsb = 0;
	int32_t deltaPocBottom = 0, deltaPoc[2] {};
	bool noOutputOfPriorPics = false, longTermReference = false, adaptiveMarking = false;
	std::vector<Mmco> mmcos;

	bool idr() const { return nalType == 5; }
	bool intra() const { return type == 2 || type == 4; }
};

// Parsing: false on a malformed or unsupported unit. `rbsp` is the payload after the NAL header byte, unescaped.
bool parseSps(const uint8_t *rbsp, size_t size, Sps &out);
bool parsePps(const uint8_t *rbsp, size_t size, const Sps *spsById /* [32] */, Pps &out);
bool parseSlice(const uint8_t *rbsp, size_t size, uint8_t nalType, uint8_t nalRefIdc, const Sps *spsById, const Pps *ppsById, Slice &out);

// Picture order counts and reference marking across a stream (frames only). The DPB has `slots` entries; each picture is given a
// slot to decode into, and the reference pictures it must see.
struct Ref {
	int32_t slot = -1;
	bool longTerm = false;
	uint32_t frameNum = 0, longTermFrameIdx = 0;
	int32_t poc[2] {};
};

class Dpb {
public:
	explicit Dpb(uint32_t slots) : slots_(slots) {}
	// Before decoding the picture whose first slice is `s`: its POCs and slot, and the references in use (all of them).
	bool begin(const Sps &sps, const Pps &pps, const Slice &s, int32_t poc[2], int32_t &slot, std::vector<Ref> &refs);
	// After decoding it: mark it (and apply its memory management operations).
	void end(const Sps &sps, const Slice &s);
	void reset() { refs_.clear(); havePrev_ = false; }

private:
	uint32_t slots_;
	std::vector<Ref> refs_;
	// The current picture, between begin and end.
	int32_t curSlot_ = -1, curPoc_[2] {};
	// POC state (8.2.1).
	bool havePrev_ = false;
	int32_t prevPocMsb_ = 0, prevPocLsb_ = 0;          // type 0: of the previous reference picture
	int32_t curPocMsb_ = 0;
	uint32_t prevFrameNum_ = 0, prevFrameNumOffset_ = 0, frameNumOffset_ = 0;   // types 1, 2
	bool prevHadMmco5_ = false;
	int32_t maxLongTermFrameIdx_ = -1;                // "no long-term frame indices"
	int32_t picNum(const Sps &sps, const Ref &r, uint32_t currFrameNum) const;
};

} // namespace h264
