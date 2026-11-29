// RDNA4JPEG: the JPEG front end of the VideoToolbox decoder plug-in (RDNA4VTDecoder.mm), from ITU-T T.81 (ISO/IEC 10918-1):
// the markers of an interchange-format image read (B.2), the tables and the frame and scan headers kept, and the image written
// out again in the one layout the card's JPEG decoder is given (as Mesa's VA-API front end gives it): SOI, one DQT, one DHT,
// DRI, SOF0, SOS, the entropy-coded data, EOI. Baseline only: one interleaved scan, 8-bit samples, Huffman coding with at most
// two tables of each class; anything else (progressive, lossless, arithmetic coding, several scans, 12 bits) is declined and
// stays the CPU's. Tables an image leaves out (motion JPEG often does) are T.81 Annex K's. Plain C++, no Apple types.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

namespace jpeg {

// The chroma layouts the card decodes to (Mesa's ac_video.c, VCN 5.0.0): 4:2:0 as NV12, 4:2:2 as YUYV, 4:4:4 as three
// planes, greyscale as one.
enum class Sampling { k420, k422, k444, k400 };

struct Image {
	uint32_t width = 0, height = 0;
	Sampling sampling = Sampling::k420;
	uint32_t factors = 0;          // each component's (H << 4 | V), first component in the top byte used (Mesa's sampling_factor)
	std::vector<uint8_t> stream;   // the image as the card is given it
	const char *why = nullptr;     // parse() false: why the card is not given it
};

// One whole image (SOI to EOI). False with `why` set if it is not one the card decodes.
bool parse(const uint8_t *p, size_t n, Image &out);

} // namespace jpeg
