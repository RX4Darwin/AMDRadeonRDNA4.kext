// RDNA4Encoder: H.264 and HEVC encoding on the card's VCN through RADV (RDNA4VkVideo). Progressive 4:2:0 8-bit, I and P pictures
// only (each P picture refers to the one before it; no reordering, so pictures come out in the order they went in), one slice a
// picture, rate control by VCN (VBR around an average bitrate, else CBR) or a constant QP.
#pragma once

#include <IOSurface/IOSurface.h>

#include <memory>
#include <stdint.h>
#include <vector>

namespace enc {

struct Config {
	bool hevc = false;
	uint32_t width = 0, height = 0;
	uint32_t fpsNum = 30, fpsDen = 1;
	uint64_t bitrate = 0;        // bits a second; 0: constant QP
	uint32_t qp = 23;            // (without a bitrate)
	uint32_t keyInterval = 60;   // pictures from one IDR picture to the next (0: only the first)
	uint32_t profile = 0;        // H.264 profile_idc (66 constrained Baseline, 77 Main, 100 High); HEVC: Main. 0: High, Main
	bool fullRange = false;
	uint8_t primaries = 1, transfer = 1, matrix = 1;   // the VUI's colour description (1: BT.709)
};

class Encoder {
public:
	explicit Encoder(const Config &c);
	~Encoder();
	// Whether the session could be made (RADV, the card's encode queue, the size within its limits).
	bool ready() const;
	// The parameter sets (H.264: SPS, PPS; HEVC: VPS, SPS, PPS), Annex B.
	const std::vector<uint8_t> &parameterSets() const;
	// One picture from `surface` (NV12). `out`: its access unit, Annex B, the parameter sets first when it is an IDR picture
	// (`key`); `forceKey` makes it one. `qp` >= 0: this picture's QP (constant-QP sessions: the caller's own rate control).
	// `refKey` / `reconKey`: opaque caller DPB handles (e.g. AppleGVAHEVCEncoder's reference and reconstructed IOSurface pointers)
	// so temporal-layer P-frames reference the exact picture the caller expects instead of always the immediately preceding frame.
	bool encode(IOSurfaceRef surface, bool forceKey, std::vector<uint8_t> &out, bool &key, int qp = -1,
	            uint64_t refKey = 0, uint64_t reconKey = 0);

private:
	struct State;
	std::unique_ptr<State> s_;
};

} // namespace enc
