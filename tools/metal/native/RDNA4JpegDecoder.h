// RDNA4JpegDecoder: baseline JPEG images decoded by the card's JPEG decoder (docs/jpeg-plan.md), through the kext's JPEG queue
// on a connection of its own (N48N, ABI 1.11): the image (RDNA4JPEG.h) and a decode command go into system memory, the picture
// comes back there and is copied into the session's IOSurface. Used by the VideoToolbox plug-in's 'jpeg' decoder and by vtdecode's tests.
#pragma once

#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>

#include <memory>

#include "RDNA4JPEG.h"

namespace rdna4jpeg {

// The pixel buffer format a picture of this sampling is given back in: 4:2:0 and greyscale '420f', 4:2:2 'yuvf', 4:4:4 '444f'.
OSType pixelFormat(jpeg::Sampling s);

class Decoder {
public:
	// A decoder on the process's connection to the card (made with the first one, closed with the last): null if the card has
	// no JPEG queue or no connection is free (the kext serves three at a time).
	static std::unique_ptr<Decoder> make();
	~Decoder();
	// One image into `out` (pixelFormat(image.sampling), the image's size). False if the card did not decode it.
	bool decode(const jpeg::Image &image, IOSurfaceRef out);

private:
	Decoder() = default;
	struct Buffer { uint32_t handle = 0, generation = 0; uint64_t va = 0, bytes = 0; uint8_t *cpu = nullptr; };
	bool reserve(Buffer &b, uint64_t bytes);
	Buffer ib_, stream_, picture_;
};

} // namespace rdna4jpeg
