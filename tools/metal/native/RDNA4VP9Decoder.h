// RDNA4VP9Decoder: VP9 decoding on the card's VCN through RADV (RDNA4VkVideo), for both of the driver's VP9 front ends: the
// VideoToolbox decoder plug-in (RDNA4VTDecoder.mm) and the VA driver under AppleGVA's VP9 decoder (RDNA4VA.mm). It parses each
// frame itself (RDNA4VP9.cpp) and keeps the eight references in its own DPB. 4:2:0, profile 0 (8 bits) or 2 (10 bits).
#pragma once

#include <IOSurface/IOSurface.h>

#include <memory>
#include <stddef.h>
#include <stdint.h>

namespace vp9 {

class Decoder {
public:
	enum Result { ok, badData, unsupported, failed };
	// `tenBits`: the stream's depth when the container says it (the plug-in's vpcC); else taken from the first frame.
	Decoder(uint32_t width, uint32_t height, int tenBits = -1);
	~Decoder();
	// One sample (a frame or a superframe) into `surface` (two planes, NV12 or P010). `shown`: whether it had a picture to show.
	// With `everyFrame`, the sample's last frame goes into the surface even when hidden (AppleGVA shows a hidden frame later from
	// the surface it decoded into); else only a shown one does (a show_existing_frame copies the reference it names).
	// A key frame may change the size (the session is made again for it); size() then gives the new one.
	Result decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown, bool everyFrame = false);
	bool tenBits() const;
	void size(uint32_t &width, uint32_t &height) const;
	// The last picture shown into `surface` again (one of its new size, after a size change).
	bool showAgain(IOSurfaceRef surface);

private:
	struct State;
	std::unique_ptr<State> s_;
};

} // namespace vp9
