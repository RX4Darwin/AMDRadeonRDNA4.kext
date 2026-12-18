/*
 *  pvdraw.hpp — the fake paravirtual GPU's pure helpers for draws (src/pvgpu.cpp): integer-only number conversions (no floating point in the
 *  kernel), the blend state from a render pipeline's descriptor and its registers, and a linear image's T#. Host-tested by
 *  test/pvdraw-test.cpp (make test).
 */
#pragma once

#include <stdint.h>
#include <string.h>

// A double in [0, 1] (its bits) as an n-bit unorm (n 1-10), round(v * (2^n - 1)), with integers only; below 0 (or NaN) 0, from 1 up the most.
static inline uint32_t unormN(uint64_t bits, uint32_t n) {
	const uint32_t e = static_cast<uint32_t>(bits >> 52) & 0x7ff, most = (1u << n) - 1;
	if (bits >> 63 || e < 1023 - (n + 1))
		return 0;   // negative, zero, below 2^-(n+1) (rounds to 0; also keeps the shift below 64) or NaN with the sign set
	if (e >= 1023)
		return e == 0x7ff && (bits & ((1ull << 52) - 1)) ? 0 : most;   // 1 and up (NaN: 0)
	const uint64_t m = (bits & ((1ull << 52) - 1)) | (1ull << 52);    // 53-bit significand, v = m * 2^(e - 1075)
	const uint32_t shift = 52 + (1023 - e);
	return static_cast<uint32_t>((m * most + (1ull << (shift - 1))) >> shift);
}

// A double (its bits) as one of RG11B10Float's unsigned floats (5 exponent bits, bias 15, m of mantissa), to the nearest, with integers
// only: below zero 0, past the largest finite value that value, infinity and NaN their own.
static inline uint32_t smallFloat(uint64_t bits, unsigned m) {
	const int32_t e = static_cast<int32_t>(bits >> 52 & 0x7ff), se = e - 1023 + 15;
	const uint64_t f = bits & ((1ull << 52) - 1);
	const uint32_t top = 30u << m | ((1u << m) - 1);
	if (e == 0x7ff && f)
		return 31u << m | 1;
	if (bits >> 63)
		return 0;
	if (e == 0x7ff)
		return 31u << m;
	if (se >= 31)
		return top;
	if (se <= 0) {   // a denormal (rounding up may reach the smallest normal value, which its bits then are)
		const int32_t shift = 53 - static_cast<int32_t>(m) - se;
		return e && shift < 64 ? static_cast<uint32_t>(((f | 1ull << 52) + (1ull << (shift - 1))) >> shift) : 0;
	}
	const uint32_t v = (static_cast<uint32_t>(se) << m) + static_cast<uint32_t>((f + (1ull << (51 - m))) >> (52 - m));
	return v > top ? top : v;
}

// The same, 8 bits.
static inline uint32_t unorm8(uint64_t bits) {
	return unormN(bits, 8);
}

// A double (its bits) as an IEEE-754 half's bits, its significand cut short (rounded toward zero), with integers only: below the half's
// normal range 0 of its sign, above it infinity of its sign, NaN a quiet NaN.
static inline uint32_t doubleAsHalf(uint64_t bits) {
	const uint32_t sign = static_cast<uint32_t>(bits >> 48) & 0x8000u;
	const int32_t e = static_cast<int32_t>(bits >> 52 & 0x7ff);
	if (e == 0x7ff)
		return sign | (bits & ((1ull << 52) - 1) ? 0x7e00u : 0x7c00u);
	const int32_t f = e - 1023 + 15;
	if (f >= 31)
		return sign | 0x7c00u;
	if (f <= 0)
		return sign;
	return sign | static_cast<uint32_t>(f) << 10 | static_cast<uint32_t>(bits >> 42 & 0x3ff);
}

// A colour target's CB_COLOR0_INFO by its Metal pixel format (gfx12.json: FORMAT 0-4, NUMBER_TYPE 8-10, COMP_SWAP 11-12, BLEND_CLAMP 15,
// BLEND_BYPASS 16, SIMPLE_FLOAT 17; as Mesa's ac_formats.c maps them): 16_16_16_16 float, 16_16 float, 8 unorm, 16 float, 2_10_10_10 unorm,
// 32_32 uint and sint, 16_16 uint; else
// 8_8_8_8 unorm, with COMP_SWAP ALT when BGRA8 is drawn as the guest has it (`swap`), and NUMBER_SRGB (6) for RGBA8 and BGRA8 sRGB: the
// hardware encodes the shader's linear colour as Metal does (unencoded, the Sequoia wallpaper came out dark and dull, 2026-11-14).
static inline uint32_t colourInfo(uint32_t format, bool swap) {
	switch (format) {
	case 115: return 0x0002070cu;   // RGBA16Float
	case 110: return 0x0002000cu;   // RGBA16Unorm
	case 65: return 0x00020705u;    // RG16Float
	case 10: return 0x00020001u;    // R8Unorm
	case 25: return 0x00020702u;    // R16Float
	case 90: return 0x00020009u;    // RGB10A2Unorm
	case 94: return 0x00020809u;    // BGR10A2Unorm: 2_10_10_10, COMP_SWAP ALT (WindowServer's display surfaces on the native device)
	case 103: return 0x0003040bu;   // RG32Uint: 32_32 UINT, BLEND_BYPASS as Mesa's for integers (WindowServer's brim_init_lpf, Tahoe)
	case 104: return 0x0003050bu;   // RG32Sint
	case 63: return 0x00030405u;    // RG16Uint: 16_16 UINT, BLEND_BYPASS (WindowServer's brim_init_lpf at 4K, Tahoe)
	case 53: return 0x00030404u;    // R32Uint: 32 UINT, BLEND_BYPASS (clearOnCard's fills: the bits as exported)
	case 54: return 0x00030504u;    // R32Sint: 32 SINT, BLEND_BYPASS
	case 13: return 0x00030401u;    // R8Uint: 8 UINT, BLEND_BYPASS (Quake II's G-buffer materials, ref_metal)
	case 55: return 0x00020704u;    // R32Float: 32 float (MoltenVK's, vkQuake)
	case 105: return 0x0002070bu;   // RG32Float: 32_32 float
	case 125: return 0x0002070eu;   // RGBA32Float: 32_32_32_32 float
	case 92: return 0x00020706u;    // RG11B10Float: 10_11_11 float
	case 30: return 0x00020003u;    // RG8Unorm: 8_8 unorm
	case 12: return 0x00028101u;    // R8Snorm: 8, NUMBER_SNORM (1), BLEND_CLAMP as Mesa's for normalized ones
	case 32: return 0x00028103u;    // RG8Snorm
	case 72: return 0x0002810au;    // RGBA8Snorm
	case 22: return 0x00028102u;    // R16Snorm
	case 62: return 0x00028105u;    // RG16Snorm
	case 112: return 0x0002810cu;   // RGBA16Snorm
	default: return (swap ? 0x0002880au : 0x0002800au) | (format == 71 || format == 81 ? 6u << 8 : 0u);
	}
}

// GFX12 CB_COLOR*_FDCC_CONTROL (0x28c70 / reg 0x31c): MAX_UNCOMPRESSED_BLOCK_SIZE=1 (256B, bit 2), MAX_COMPRESSED_BLOCK_SIZE=2
// (256B, bits 5..6), COMPRESSION_MODE=0 (bits 26..27), ENABLE_MAX_COMP_FRAG_OVERRIDE=1 (bit 28), MAX_COMP_FRAGS (bits 29..30:
// 2 for 4x MSAA, else 0). The mapping's AMDGPU_PTE_DCC decides whether the CB compresses.
static inline uint32_t fdccControl(bool dcc, uint32_t logSamples) {
	if (!dcc)
		return 0u;
	return (1u << 2) | (2u << 5) | (1u << 28) | ((logSamples >= 2 ? 2u : 0u) << 29);
}

// A double (its bits) as a whole number of magnitude below 2^30; false if it has a fraction or is larger (no floating point in the kernel).
static inline bool wholeDouble(uint64_t bits, int64_t &out) {
	out = 0;
	if (!(bits << 1))
		return true;   // +-0
	const uint32_t e = static_cast<uint32_t>(bits >> 52) & 0x7ff;
	if (e < 1023 || e > 1023 + 29)
		return false;
	const uint32_t shift = 52 - (e - 1023);
	const uint64_t m = (bits & ((1ull << 52) - 1)) | (1ull << 52);
	if (m & ((1ull << shift) - 1))
		return false;
	out = static_cast<int64_t>(m >> shift);
	if (bits >> 63)
		out = -out;
	return true;
}

// A double (its bits) times 2^frac rounded to the nearest whole number (halves away from zero), of magnitude below 2^30; false if larger:
// with frac 0 the whole number nearest it, with 8 it in 1/256 units.
static inline bool roundedDouble(uint64_t bits, int64_t &out, unsigned frac = 0) {
	out = 0;
	const uint32_t e = static_cast<uint32_t>(bits >> 52) & 0x7ff;
	const int32_t scaled = static_cast<int32_t>(e) - 1023 + static_cast<int32_t>(frac);   // the exponent of the value times 2^frac
	if (!e || scaled < -1)
		return true;   // below half a unit in magnitude (+-0 too)
	if (scaled > 29)
		return false;
	const uint32_t shift = static_cast<uint32_t>(52 - scaled);   // 53 for half a unit up to one
	const uint64_t m = (bits & ((1ull << 52) - 1)) | (1ull << 52);
	const uint64_t v = (m + (1ull << (shift - 1))) >> shift;
	out = bits >> 63 ? -static_cast<int64_t>(v) : static_cast<int64_t>(v);
	return true;
}

// q / 2^frac as an IEEE-754 single's bits, rounded to nearest (no floating point in the kernel): fixed-point viewport values, |q| < 2^40.
static inline uint32_t fixedAsFloat(int64_t q, unsigned frac) {
	if (!q)
		return 0;
	const uint32_t sign = q < 0 ? 0x80000000u : 0;
	uint64_t m = static_cast<uint64_t>(q < 0 ? -q : q);
	int32_t e = 63 - __builtin_clzll(m);   // m's leading bit
	if (e > 23) {   // to 24 bits, rounded (a carry past them moves the leading bit up)
		const uint32_t shift = static_cast<uint32_t>(e - 23);
		m = (m + (1ull << (shift - 1))) >> shift;
		if (m >> 24) {
			m >>= 1;
			e++;
		}
	} else {
		m <<= 23 - e;
	}
	const int32_t exponent = e - static_cast<int32_t>(frac) + 127;
	return sign | static_cast<uint32_t>(exponent) << 23 | (static_cast<uint32_t>(m) & 0x7fffff);
}

// An 8-bit linear value as 8-bit sRGB (round(255 * encode(i / 255))): a clear colour for an sRGB target, which Metal gives linear.
static const uint8_t kSrgbOf[256] = {
	  0,  13,  22,  28,  34,  38,  42,  46,  50,  53,  56,  59,  61,  64,  66,  69,
	 71,  73,  75,  77,  79,  81,  83,  85,  86,  88,  90,  92,  93,  95,  96,  98,
	 99, 101, 102, 104, 105, 106, 108, 109, 110, 112, 113, 114, 115, 117, 118, 119,
	120, 121, 122, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136,
	137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 148, 149, 150, 151,
	152, 153, 154, 155, 155, 156, 157, 158, 159, 159, 160, 161, 162, 163, 163, 164,
	165, 166, 167, 167, 168, 169, 170, 170, 171, 172, 173, 173, 174, 175, 175, 176,
	177, 178, 178, 179, 180, 180, 181, 182, 182, 183, 184, 185, 185, 186, 187, 187,
	188, 189, 189, 190, 190, 191, 192, 192, 193, 194, 194, 195, 196, 196, 197, 197,
	198, 199, 199, 200, 200, 201, 202, 202, 203, 203, 204, 205, 205, 206, 206, 207,
	208, 208, 209, 209, 210, 210, 211, 212, 212, 213, 213, 214, 214, 215, 215, 216,
	216, 217, 218, 218, 219, 219, 220, 220, 221, 221, 222, 222, 223, 223, 224, 224,
	225, 226, 226, 227, 227, 228, 228, 229, 229, 230, 230, 231, 231, 232, 232, 233,
	233, 234, 234, 235, 235, 236, 236, 237, 237, 238, 238, 238, 239, 239, 240, 240,
	241, 241, 242, 242, 243, 243, 244, 244, 245, 245, 246, 246, 246, 247, 247, 248,
	248, 249, 249, 250, 250, 251, 251, 251, 252, 252, 253, 253, 254, 254, 255, 255,
};

// A double (its bits) as an n-bit signed normalized value in two's complement: clamped to [-1, 1], times 2^(n-1) - 1, to the nearest.
static inline uint32_t snormN(uint64_t bits, unsigned n) {
	const int64_t top = (1 << (n - 1)) - 1;
	int64_t q = 0;
	if (!roundedDouble(bits, q, 24))   // (64 and above, infinity; not a number: 0)
		q = (bits & ~(1ull << 63)) > (0x7ffull << 52) ? 0 : bits >> 63 ? -(1 << 24) : 1 << 24;
	int64_t v = ((q < 0 ? -q : q) * top + (1 << 23)) >> 24;
	if (v > top)
		v = top;
	return static_cast<uint32_t>(q < 0 ? -v : v) & ((1u << n) - 1);
}

// A clear colour (doubles' bits, R G B A) as a 32-bit pattern that fills a target of Metal pixel format `format` (0: unknown 32-bit, as
// BGRA8) pixel by pixel; any format to zero, others false.
static inline bool clearPattern(uint32_t format, const uint64_t rgba[4], uint32_t &pattern) {
	const uint32_t r = unorm8(rgba[0]), g = unorm8(rgba[1]), b = unorm8(rgba[2]), a = unorm8(rgba[3]);
	switch (format) {
	case 70: pattern = r | g << 8 | b << 16 | a << 24; return true;   // RGBA8: R, G, B, A in memory
	case 71: pattern = kSrgbOf[r] | kSrgbOf[g] << 8 | kSrgbOf[b] << 16 | a << 24; return true;
	case 0: case 80: pattern = b | g << 8 | r << 16 | a << 24; return true;
	case 81: pattern = kSrgbOf[b] | kSrgbOf[g] << 8 | kSrgbOf[r] << 16 | a << 24; return true;   // sRGB: the colour encoded, alpha as it is
	case 10: pattern = r * 0x01010101u; return true;
	case 12: pattern = snormN(rgba[0], 8) * 0x01010101u; return true;
	case 32: pattern = (snormN(rgba[0], 8) | snormN(rgba[1], 8) << 8) * 0x00010001u; return true;
	case 72: pattern = snormN(rgba[0], 8) | snormN(rgba[1], 8) << 8 | snormN(rgba[2], 8) << 16 | snormN(rgba[3], 8) << 24; return true;
	case 22: pattern = snormN(rgba[0], 16) * 0x00010001u; return true;
	case 62: pattern = snormN(rgba[0], 16) | snormN(rgba[1], 16) << 16; return true;
	case 25: pattern = doubleAsHalf(rgba[0]) * 0x00010001u; return true;
	case 65: pattern = doubleAsHalf(rgba[0]) | doubleAsHalf(rgba[1]) << 16; return true;
	case 92: pattern = smallFloat(rgba[0], 6) | smallFloat(rgba[1], 6) << 11 | smallFloat(rgba[2], 5) << 22; return true;   // RG11B10Float
	case 90: pattern = unormN(rgba[0], 10) | unormN(rgba[1], 10) << 10 | unormN(rgba[2], 10) << 20 | unormN(rgba[3], 2) << 30; return true;
	case 94: pattern = unormN(rgba[2], 10) | unormN(rgba[1], 10) << 10 | unormN(rgba[0], 10) << 20 | unormN(rgba[3], 2) << 30; return true;
	case 103: case 104: {   // RG32Uint, RG32Sint: both 32-bit halves the same whole number (WindowServer's brim passes, Tahoe)
		int64_t x, y;
		pattern = 0;
		if (!wholeDouble(rgba[0], x) || !wholeDouble(rgba[1], y) || x != y || (format == 103 && x < 0))
			return false;
		pattern = static_cast<uint32_t>(x);
		return true;
	}
	case 13: {   // R8Uint: a whole number that fits, in each byte
		int64_t x;
		pattern = 0;
		if (!wholeDouble(rgba[0], x) || x < 0 || x > 0xff)
			return false;
		pattern = static_cast<uint32_t>(x) * 0x01010101u;
		return true;
	}
	case 63: {   // RG16Uint: two 16-bit halves, each a whole number that fits
		int64_t x, y;
		pattern = 0;
		if (!wholeDouble(rgba[0], x) || !wholeDouble(rgba[1], y) || x < 0 || y < 0 || x > 0xffff || y > 0xffff)
			return false;
		pattern = static_cast<uint32_t>(x) | static_cast<uint32_t>(y) << 16;
		return true;
	}
	default: pattern = 0; return !(rgba[0] | rgba[1] | rgba[2] | rgba[3]);   // RGBA16Float's four halves do not fit in 32 bits
	}
}

// A double (its bits) as an IEEE-754 single's bits, its significand cut short (rounded toward zero), with integers only: below the
// single's normal range 0 of its sign, above it infinity of its sign, NaN a quiet NaN.
static inline uint32_t doubleAsFloat(uint64_t bits) {
	const uint32_t sign = static_cast<uint32_t>(bits >> 32) & 0x80000000u;
	const int32_t e = static_cast<int32_t>(bits >> 52 & 0x7ff);
	if (e == 0x7ff)
		return sign | (bits & ((1ull << 52) - 1) ? 0x7fc00000u : 0x7f800000u);
	const int32_t f = e - 1023 + 127;
	if (f <= 0)
		return sign;
	if (f >= 0xff)
		return sign | 0x7f800000u;
	return sign | static_cast<uint32_t>(f) << 23 | static_cast<uint32_t>(bits >> 29 & 0x7fffff);
}

// n / 2 as an IEEE-754 single's bits, negated if asked, for n < 2^24 (no floating point in the kernel).
static inline uint32_t halfAsFloat(uint32_t n, bool negative) {
	if (!n)
		return 0;
	const uint32_t e = 31 - static_cast<uint32_t>(__builtin_clz(n));
	return (negative ? 0x80000000u : 0) | ((126 + e) << 23) | ((n << (23 - e)) & 0x7fffff);
}

// The same for a signed n, |n| < 2^24.
static inline uint32_t halfAsFloat(int64_t n) { return halfAsFloat(static_cast<uint32_t>(n < 0 ? -n : n), n < 0); }

// A Metal pixel format's gfx12 image format, DST_SEL and bytes a pixel (what textures may be), or nullptr.
struct TextureFormat { uint32_t metal, gfx, sel, bpp; };

static inline const TextureFormat *textureFormat(uint32_t metal) {
	static const TextureFormat fmts[] = {{70, 42, 4 | 5 << 3 | 6 << 6 | 7 << 9, 4}, {71, 66, 4 | 5 << 3 | 6 << 6 | 7 << 9, 4},    // RGBA8 unorm, sRGB
	                                     {80, 42, 6 | 5 << 3 | 4 << 6 | 7 << 9, 4}, {81, 66, 6 | 5 << 3 | 4 << 6 | 7 << 9, 4},    // BGRA8 unorm, sRGB
	                                     {55, 22, 4 | 0 << 3 | 0 << 6 | 1 << 9, 4}, {115, 57, 4 | 5 << 3 | 6 << 6 | 7 << 9, 8},   // R32Float, RGBA16Float
	                                     {125, 63, 4 | 5 << 3 | 6 << 6 | 7 << 9, 16}, {105, 50, 4 | 5 << 3 | 1 << 9, 8},           // RGBA32Float, RG32Float
	                                     {110, 51, 4 | 5 << 3 | 6 << 6 | 7 << 9, 8},                                              // RGBA16 unorm
	                                     {1, 1, 4 << 9, 1}, {10, 1, 4 | 1 << 9, 1}, {11, 64, 4 | 1 << 9, 1},         // A8, R8 unorm, sRGB
	                                     {30, 14, 4 | 5 << 3 | 1 << 9, 2}, {31, 65, 4 | 5 << 3 | 1 << 9, 2},                      // RG8 unorm, sRGB
	                                     {20, 7, 4 | 1 << 9, 2}, {25, 13, 4 | 1 << 9, 2},                                          // R16 unorm, float
	                                     {60, 23, 4 | 5 << 3 | 1 << 9, 4}, {65, 29, 4 | 5 << 3 | 1 << 9, 4},                       // RG16 unorm, float
	                                     {90, 36, 4 | 5 << 3 | 6 << 6 | 7 << 9, 4}, {94, 36, 6 | 5 << 3 | 4 << 6 | 7 << 9, 4},    // RGB10A2, BGR10A2
	                                     {92, 30, 4 | 5 << 3 | 6 << 6 | 1 << 9, 4}, {110, 51, 4 | 5 << 3 | 6 << 6 | 7 << 9, 8},   // RG11B10Float, RGBA16
	                                     // integer formats (VideoToolbox's scaler writes RGBA32Uint and reads HEIC tiles' chroma as RG8Uint):
	                                     // gfx11/12 IMG_FORMAT 8_UINT 5, 16_UINT 11, 8_8_UINT 18, 32_UINT 20, 16_16_UINT 27, 8_8_8_8_UINT 46,
	                                     // 32_32_UINT 48, 16_16_16_16_UINT 55, 32_32_32_32_UINT 61
	                                     {13, 5, 4 | 1 << 9, 1}, {23, 11, 4 | 1 << 9, 2}, {53, 20, 4 | 1 << 9, 4},                 // R8, R16, R32 uint
	                                     {33, 18, 4 | 5 << 3 | 1 << 9, 2},                                                         // RG8 uint
	                                     {63, 27, 4 | 5 << 3 | 1 << 9, 4}, {73, 46, 4 | 5 << 3 | 6 << 6 | 7 << 9, 4},              // RG16, RGBA8 uint
	                                     {103, 48, 4 | 5 << 3 | 1 << 9, 8}, {113, 55, 4 | 5 << 3 | 6 << 6 | 7 << 9, 8},            // RG32, RGBA16 uint
	                                     {104, 49, 4 | 5 << 3 | 1 << 9, 8}, {54, 21, 4 | 1 << 9, 4},                                // RG32, R32 sint
	                                     {123, 61, 4 | 5 << 3 | 6 << 6 | 7 << 9, 16},                                             // RGBA32 uint
	                                     // the rest of the signed ones, IMG_FORMAT the uint's + 1 (WebRender's primitive headers are RGBA32 sint 2D textures)
	                                     {14, 6, 4 | 1 << 9, 1}, {24, 12, 4 | 1 << 9, 2},                                         // R8, R16 sint
	                                     {34, 19, 4 | 5 << 3 | 1 << 9, 2},                                                         // RG8 sint
	                                     {64, 28, 4 | 5 << 3 | 1 << 9, 4}, {74, 47, 4 | 5 << 3 | 6 << 6 | 7 << 9, 4},              // RG16, RGBA8 sint
	                                     {114, 56, 4 | 5 << 3 | 6 << 6 | 7 << 9, 8}, {124, 62, 4 | 5 << 3 | 6 << 6 | 7 << 9, 16},  // RGBA16, RGBA32 sint
	                                     // signed normalized (an OpenGL shader pack's normals: RGBA8 snorm the screen's size, Minecraft with Iris)
	                                     {12, 2, 4 | 1 << 9, 1}, {32, 15, 4 | 5 << 3 | 1 << 9, 2},                                 // R8, RG8 snorm
	                                     {72, 43, 4 | 5 << 3 | 6 << 6 | 7 << 9, 4}, {22, 8, 4 | 1 << 9, 2},                        // RGBA8, R16 snorm
	                                     {62, 24, 4 | 5 << 3 | 1 << 9, 4}, {112, 52, 4 | 5 << 3 | 6 << 6 | 7 << 9, 8}};            // RG16, RGBA16 snorm
	for (const TextureFormat &e : fmts)
		if (e.metal == metal)
			return &e;

	return nullptr;
}

// A linear 2D image's T# (SQ_IMG_RSRC_WORD0-7, as ac_build_gfx12_texture_descriptor, one mip level, a custom pitch) at t: gfx12 image format,
// DST_SEL x, y, z, w (4 X .. 7 W, 0 zero, 1 one), width, height, pitch in pixels.
static inline void linearImage(uint32_t *t, uint64_t gpu, uint32_t format, uint32_t sel, uint32_t w, uint32_t h, uint32_t pitchPx) {
	t[0] = static_cast<uint32_t>(gpu >> 8);
	t[1] = static_cast<uint32_t>((gpu >> 40) & 0xff) | format << 17 | ((w - 1) & 3) << 30;   // MAX_MIP 0, FORMAT, BASE_LEVEL 0, WIDTH_LO
	t[2] = (w - 1) >> 2 | (h - 1) << 14;                                                    // WIDTH_HI, HEIGHT
	t[3] = sel | 9u << 28;                                                                  // DST_SEL, LAST_LEVEL 0, SW_MODE linear, TYPE 2D
	t[4] = ((pitchPx - 1) & 0x3fff) | ((pitchPx - 1) >> 14 & 3) << 14;                       // DEPTH = pitch - 1 low, PITCH_MSB
	t[5] = 4u << 20;                                                                        // PERF_MOD 4
	t[6] = 1u << 15;                                                                        // MAX_UNCOMPRESSED_BLOCK_SIZE 256 B
	t[7] = 0;
}

// A multisampled 2D image's T# (as ac_build_gfx12_texture_descriptor for num_samples > 1): log2 of the samples in MAX_MIP and LAST_LEVEL,
// BASE_LEVEL 0, SW_MODE 64KB_2D (3, the colour surface runDraw draws a multisampled attachment into, and its depth), TYPE 2D_MSAA (14);
// of one sample (logSamples 0: a depth buffer) TYPE 2D (9).
static inline void msaaImage(uint32_t *t, uint64_t gpu, uint32_t format, uint32_t sel, uint32_t w, uint32_t h, uint32_t logSamples,
                             bool dcc = false, bool writeCompress = false) {
	linearImage(t, gpu, format, sel, w, h, 1);
	t[1] |= logSamples << 12;
	t[3] = sel | logSamples << 15 | 3u << 20 | (logSamples ? 14u : 9u) << 28;
	t[4] = 0;
	// GFX12 SQ_IMG_RSRC_WORD6: MAX_UNCOMPRESSED_BLOCK_SIZE=1 (256B, bit 15), MAX_COMPRESSED_BLOCK_SIZE=2 (256B, bits 17..18),
	// WRITE_COMPRESS_ENABLE (bit 20), COMPRESSION_EN (bit 21). The mapping's AMDGPU_PTE_DCC decides whether the TC compresses.
	t[6] = (1u << 15) | (dcc ? ((2u << 17) | (1u << 21) | (writeCompress ? (1u << 20) : 0u)) : 0u);
}

// A linear 3D image's T#, as linearImage: its slices `depth` deep, the hardware's own pitches: rows the row's bytes aligned to 128, slices
// `height` rows of them aligned to 256 (rdna4-mtltex3d, 2026-11-04).
static inline void linearVolume(uint32_t *t, uint64_t gpu, uint32_t format, uint32_t sel, uint32_t w, uint32_t h, uint32_t depth) {
	linearImage(t, gpu, format, sel, w, h, 1);
	t[3] = sel | 10u << 28;   // TYPE 3D
	t[4] = (depth - 1) & 0x3fff;
}

// A linear 1D array's T#: `layers` rows of `w` texels, the hardware's own slice pitch (the row's bytes aligned to 256, as a 3D image's).
static inline void linearArray1d(uint32_t *t, uint64_t gpu, uint32_t format, uint32_t sel, uint32_t w, uint32_t layers) {
	linearImage(t, gpu, format, sel, w, 1, 1);
	t[3] = sel | 12u << 28;   // TYPE 1D_ARRAY
	t[4] = (layers - 1) & 0x3fff;
}

// A linear 2D array's T#: `layers` slices of w x h, laid out as a 3D image's (linearVolume: the hardware's own pitches).
static inline void linearArray2d(uint32_t *t, uint64_t gpu, uint32_t format, uint32_t sel, uint32_t w, uint32_t h, uint32_t layers) {
	linearImage(t, gpu, format, sel, w, h, 1);
	t[3] = sel | 13u << 28;   // TYPE 2D_ARRAY
	t[4] = (layers - 1) & 0x3fff;
}

// One pass of colour attachment 0's Metal blend state: {source factor, destination factor, operation} -> CB_BLEND0_CONTROL and
// SX_MRT0_BLEND_OPT. The card ignores SEPARATE_ALPHA_BLEND here (rig 2026-10-22, mtlprobe blendx: alpha always takes the colour
// equation), so a pass has one equation for all four channels and differing alpha is a second pass (runDraw).
// Metal's factors are AMD's BlendOp in another order; for min and max AMD wants both factors One (Metal ignores them there).
struct BlendPass {
	uint32_t control, opt;
	BlendPass(uint32_t src, uint32_t dst, uint32_t op) {
		static const uint8_t factor[19] = {0, 1, 2, 3, 4, 5, 8, 9, 6, 7, 10, 11, 12, 17, 18, 13, 14, 15, 16};   // by MTLBlendFactor
		static const uint8_t comb[5] = {0, 1, 4, 2, 3};      // Add, Subtract (src - dst), ReverseSubtract, Min, Max -> COMB_*
		static const uint8_t optComb[5] = {1, 2, 5, 3, 4};   // the same -> OPT_COMB_*
		op = op < 5 ? op : 0;
		src = src < 19 ? factor[src] : 1;
		dst = dst < 19 ? factor[dst] : 1;
		if (op >= 3)
			src = dst = 1;
		const uint32_t eq = src | uint32_t{comb[op]} << 5 | dst << 8;
		control = eq | eq << 16 | 1u << 30;   // the same equation in the alpha fields, ENABLE
		opt = 0x00770077 | uint32_t{optComb[op]} << 8 | uint32_t{optComb[op]} << 24;   // PRESERVE_NONE_IGNORE_NONE, as RADV for factors it has no rule for
	}
};

// The entry list {u8 n, n x {u8 key, u8 size, value}} at `at`: the 4-byte values of keys below `keys` into values (those absent keep theirs);
// returns where the list ends, 0 if it runs past len.
static inline uint32_t entryList(const uint8_t *pb, uint32_t len, uint32_t at, uint32_t *values, uint32_t keys) {
	if (at >= len)
		return 0;
	const uint32_t n = pb[at++];
	for (uint32_t k = 0; k < n; k++) {
		if (at + 2 > len || at + 2 + pb[at + 1] > len)
			return 0;
		if (pb[at] < keys && pb[at + 1] == 4)
			memcpy(&values[pb[at]], pb + at + 2, 4);
		at += 2 + pb[at + 1];
	}
	return at;
}

// A render pipeline's descriptor (pb, len bytes: the object with its 16-byte header) starts with an entry list: key 1 the vertex function, 2 the
// fragment function, 3 the vertex descriptor's offset and 8 the colour attachments', both counted from the descriptor (+16) (measured on Sequoia
// 24H232 with a vertex descriptor of known values, rdna4-mtlvdesc, 2026-11-04; with one the attachments no longer follow the label).
static inline void pipelineKeys(const uint8_t *pb, uint32_t len, uint32_t top[16]) {
	memset(top, 0, 16 * sizeof(uint32_t));
	if (len >= 17)
		(void)entryList(pb, len, 16, top, 16);
}

// The colour attachments' blend states from a render pipeline's descriptor (pb, len bytes; measured with mtlprobe's blendinfo, docs/m1-stream.md
// s.5b): a 16-byte header, the function list {u8 n, n x {u8 key, u8 size, value}}, the pipeline's label (a C string, then 4-aligned; empty: one
// zero byte; iTerm2's: "Pipeline for iTermMetalCellRenderer"), u32 colour attachments, u32 ?, then per attachment {u8 n, n x {u8 key, u8 size,
// value}}: 0 index, 1 pixel format, 2 blending, 3 / 4 / 5 colour source factor, destination factor, operation, 6 / 7 / 8 the same for alpha,
// 9 write mask. Keys not given keep Metal's defaults (off, One, Zero, Add, One, Zero, Add, 0xf); so does everything for a short descriptor.
// Where the list's key 8 says, the attachments are there (a vertex descriptor lies between the label and them).
static inline void readBlendStates(const uint8_t *pb, uint32_t len, uint32_t blend[8][10]) {
	static const uint32_t defaults[10] = {0, 0, 0, 1, 0, 0, 1, 0, 0, 0xf};
	for (uint32_t k = 0; k < 8; k++) {
		memcpy(blend[k], defaults, sizeof(defaults));
		blend[k][0] = k;
	}
	if (len < 17)
		return;
	uint32_t top[16], at = 17;
	pipelineKeys(pb, len, top);
	if (top[8]) {
		at = 16 + top[8];
	} else {
		for (uint32_t k = 0; k < pb[16] && at + 2 <= len; k++)   // the function list
			at += 2 + pb[at + 1];
		while (at < len && pb[at])   // the label
			at++;
		at = (at + 1 + 3) & ~3u;
	}
	// a table as the vertex descriptor's {u32 n, u32 offset of each attachment's list from the count}: {1, 8} for one; key 0 its index
	uint32_t n = 0;
	if (at + 4 <= len)
		memcpy(&n, pb + at, 4);
	if (n > 8 || at + 4 + 4 * n > len)
		return;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t off, v[10];
		memcpy(&off, pb + at + 4 + 4 * i, 4);
		memcpy(v, defaults, sizeof(v));
		if (entryList(pb, len, at + off, v, 10) && v[0] < 8)
			memcpy(blend[v[0]], v, sizeof(v));
	}
}

// Colour attachment 0's.
static inline void readBlendState(const uint8_t *pb, uint32_t len, uint32_t blend[10]) {
	uint32_t all[8][10];
	readBlendStates(pb, len, all);
	memcpy(blend, all[0], sizeof(all[0]));
}

// A MTLVertexFormat as the translator's attribute kind (include/rdna4mtlc.h) | components << 4 | BGRA << 7; 0 for formats not handled.
static inline uint32_t vertexFormat(uint32_t f) {
	static const struct { uint8_t first, last, kind, count; } groups[] = {
		{1, 3, 4, 2}, {4, 6, 5, 2}, {7, 9, 2, 2}, {10, 12, 3, 2}, {13, 15, 8, 2}, {16, 18, 9, 2}, {19, 21, 6, 2}, {22, 24, 7, 2},
		{25, 27, 1, 2}, {28, 31, 0, 1}, {32, 35, 10, 1}, {36, 39, 11, 1}, {45, 45, 4, 1}, {46, 46, 5, 1}, {47, 47, 2, 1}, {48, 48, 3, 1},
		{49, 49, 8, 1}, {50, 50, 9, 1}, {51, 51, 6, 1}, {52, 52, 7, 1}, {53, 53, 1, 1},
	};
	if (f == 42)   // uchar4Normalized_BGRA
		return 2 | 4u << 4 | 1u << 7;
	for (const auto &g : groups)
		if (f >= g.first && f <= g.last)
			return g.kind | (g.count + f - g.first) << 4;
	return 0;
}

// One table of the vertex descriptor at `at`: {u32 n, u32 offset of each entry list from the count}; each list's keys 0-3 by its key 0, the
// index (below `max`), into out[index], with present[index] set.
static inline bool vertexTable(const uint8_t *pb, uint32_t len, uint32_t at, uint32_t (*out)[4], bool *present, uint32_t max) {
	uint32_t n;
	if (at + 4 > len)
		return false;
	memcpy(&n, pb + at, 4);
	if (n > 31 || at + 4 + 4 * n > len)
		return false;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t off, v[4] = {};
		memcpy(&off, pb + at + 4 + 4 * i, 4);
		if (!entryList(pb, len, at + off, v, 4) || v[0] >= max)
			return false;
		present[v[0]] = true;
		memcpy(out[v[0]] + 1, v + 1, 3 * sizeof(uint32_t));
	}
	return true;
}

// The pipeline's vertex descriptor as the vertex stage's attribute records (RDNA4_MTLC_TABLE_ATTRIBUTES, include/rdna4mtlc.h): at the list's key 3,
// an entry list with key 0 the attributes' table and key 1 the layouts', both offsets from it. An attribute: key 1 format (MTLVertexFormat), 2
// offset, 3 buffer index; a layout (by buffer index): key 1 step function (default per vertex), 2 step rate (default 1), 3 stride. A record:
// {offset, stride, buffer | kind << 8 | components << 12 | BGRA << 15 | step function << 16, step rate}; all zero without a descriptor or for an
// attribute of a format not handled (the shader then reads (0, 0, 0, 1)). False if the descriptor is there but not understood.
static inline bool readVertexDescriptor(const uint8_t *pb, uint32_t len, uint32_t rec[16][4], uint32_t *skipped = nullptr) {
	uint32_t top[16], vd[2] = {}, attr[16][4] = {}, layout[31][4] = {};
	bool attrSeen[16] = {}, layoutSeen[31] = {};
	memset(rec, 0, 16 * 4 * sizeof(uint32_t));
	pipelineKeys(pb, len, top);
	if (!top[3])
		return true;
	const uint32_t at = 16 + top[3];
	if (!entryList(pb, len, at, vd, 2) || !vertexTable(pb, len, at + vd[0], attr, attrSeen, 16) ||
	    !vertexTable(pb, len, at + vd[1], layout, layoutSeen, 31))
		return false;
	for (uint32_t i = 0; i < 16; i++) {
		const uint32_t f = attrSeen[i] ? vertexFormat(attr[i][1]) : 0, buffer = attr[i][3];
		if (attrSeen[i] && (!f || buffer >= 31) && skipped)
			skipped[i] = attr[i][1] | buffer << 16;   // the Metal vertex format the host does not know, and its buffer
		if (!f || buffer >= 31)
			continue;
		const uint32_t step = layoutSeen[buffer] && layout[buffer][1] ? layout[buffer][1] : 1;
		const uint32_t rate = layoutSeen[buffer] && layout[buffer][2] ? layout[buffer][2] : 1;
		rec[i][0] = attr[i][2];
		rec[i][1] = layoutSeen[buffer] ? layout[buffer][3] : 0;
		rec[i][2] = buffer | (f & 15) << 8 | (f >> 4 & 7) << 12 | (f >> 7 & 1) << 15 | step << 16;
		rec[i][3] = rate;
	}
	return true;
}

// (the paravirtual host's and the native Metal device's) A view's swizzle over its format's DST_SEL (x bits 0-2 .. w 9-11): Metal's zero 0, one 1, red 2 .. alpha 5 per channel.
inline uint32_t viewSel(uint32_t sel, uint32_t swizzle) {
	if (!swizzle)
		return sel;
	uint32_t out = 0;
	for (uint32_t c = 0; c < 4; c++) {
		const uint32_t s = swizzle >> (8 * c) & 0xff;
		out |= (s == 0 ? 0 : s == 1 ? 1 : s <= 5 ? sel >> (3 * (s - 2)) & 7 : sel >> (3 * c) & 7) << (3 * c);
	}
	return out;
}

