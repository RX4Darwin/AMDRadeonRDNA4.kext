// RDNA4H264Decoder: H.264 decoding on the card's VCN through RADV (RDNA4VkVideo), for both of the driver's H.264 front ends: the
// VideoToolbox decoder plug-in (RDNA4VTDecoder.mm, parameter sets from the avcC) and the VA driver under VideoToolbox's own
// H.264 (GVA) decoder (RDNA4VAH264.mm, parameter sets rebuilt from AppleGVA's parsed ones). It parses the slice headers itself
// (RDNA4H264.cpp) and keeps the references in its own DPB. Progressive 4:2:0 8-bit Baseline, Main or High.
#pragma once

#include <IOSurface/IOSurface.h>

#include <memory>
#include <stddef.h>
#include <stdint.h>

namespace h264 {

class Decoder {
public:
	enum Result { ok, badData, unsupported, failed };
	Decoder();
	~Decoder();
	// A sequence or picture parameter set NAL unit, its header byte included; false if malformed.
	bool parameterSet(const uint8_t *nal, size_t size);
	// Whether the parameter sets given so far describe a stream decoded here, and its (cropped) picture size.
	bool ready(uint32_t &width, uint32_t &height) const;
	// One picture: its NAL units, header bytes included (parameter sets are taken, SEI and the like skipped), into `surface`.
	// An IDR picture may change the size (the session is made again for it); ready() then gives the new one.
	Result decode(const uint8_t *const *nals, const size_t *sizes, size_t count, IOSurfaceRef surface);
	// The last picture into `surface` again (one of its new size, after a size change).
	bool showAgain(IOSurfaceRef surface);

private:
	struct State;
	std::unique_ptr<State> s_;
};

} // namespace h264
