// RDNA4JPEG: the JPEG front end (RDNA4JPEG.h). Section numbers are ITU-T T.81's.
#include "RDNA4JPEG.h"

#include <string.h>

namespace jpeg {

namespace {

// Annex K.3, tables K.3 to K.6: the Huffman tables an image without a DHT is decoded with (luminance 0, chrominance 1).
const uint8_t kDcBits[2][16] = { { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 }, { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 } };
const uint8_t kDcValues[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
const uint8_t kAcBits[2][16] = { { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d }, { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 } };
const uint8_t kAcValues[2][162] = {
	{ 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
	  0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18,
	  0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
	  0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
	  0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
	  0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
	  0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5,
	  0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa },
	{ 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08,
	  0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25,
	  0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
	  0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74,
	  0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
	  0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
	  0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4,
	  0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa },
};

struct Huffman {
	bool defined = false;
	uint8_t bits[16] {};
	std::vector<uint8_t> values;
};

struct Component { uint8_t id, h, v, tq, td, ta; };

uint32_t be16(const uint8_t *p) { return uint32_t(p[0]) << 8 | p[1]; }

bool fail(Image &out, const char *why) {
	out.why = why;
	return false;
}

} // namespace

bool parse(const uint8_t *p, size_t n, Image &out) {
	out = Image {};
	if (n < 4 || p[0] != 0xff || p[1] != 0xd8)
		return fail(out, "no SOI");
	bool qDefined[4] {};
	uint8_t q[4][64] {};
	Huffman dc[2], ac[2];
	uint32_t restart = 0;
	bool frame = false;
	std::vector<Component> comps;
	size_t at = 2;
	for (;;) {   // B.2.4: tables and miscellaneous segments, then the frame header, then the scan's
		while (at < n && p[at] == 0xff && at + 1 < n && p[at + 1] == 0xff)
			at++;   // (fill bytes, B.1.1.2)
		if (at + 4 > n || p[at] != 0xff)
			return fail(out, "truncated or not a marker");
		const uint8_t m = p[at + 1];
		if (m == 0xd9)
			return fail(out, "EOI before a scan");
		const uint32_t len = be16(p + at + 2);
		if (len < 2 || at + 2 + len > n)
			return fail(out, "segment runs past the end");
		const uint8_t *s = p + at + 4, *end = p + at + 2 + len;
		at += 2 + len;
		if (m == 0xdb) {   // B.2.4.1 DQT
			while (s < end) {
				const uint8_t pq = s[0] >> 4, tq = s[0] & 15;
				if (pq != 0)
					return fail(out, "16-bit quantization table");
				if (tq > 3 || s + 65 > end)
					return fail(out, "bad DQT");
				memcpy(q[tq], s + 1, 64);
				qDefined[tq] = true;
				s += 65;
			}
		} else if (m == 0xc4) {   // B.2.4.2 DHT
			while (s < end) {
				if (s + 17 > end)
					return fail(out, "bad DHT");
				const uint8_t tc = s[0] >> 4, th = s[0] & 15;
				if (tc > 1 || th > 1)
					return fail(out, tc > 1 ? "bad DHT class" : "more than two Huffman tables of a class");
				uint32_t count = 0;
				for (int i = 0; i < 16; i++)
					count += s[1 + i];
				if (count > (tc ? 162u : 12u) || s + 17 + count > end)
					return fail(out, "bad DHT counts");
				Huffman &t = tc ? ac[th] : dc[th];
				t.defined = true;
				memcpy(t.bits, s + 1, 16);
				t.values.assign(s + 17, s + 17 + count);
				s += 17 + count;
			}
		} else if (m == 0xdd) {   // B.2.4.4 DRI
			if (len != 4)
				return fail(out, "bad DRI");
			restart = be16(s);
		} else if (m == 0xc0 || m == 0xc1) {   // B.2.2, baseline or extended sequential with Huffman coding
			if (frame)
				return fail(out, "two frames");
			if (len < 8 || s[0] != 8)
				return fail(out, s[0] == 12 ? "12-bit samples" : "bad SOF");
			out.height = be16(s + 1), out.width = be16(s + 3);
			const uint8_t nf = s[5];
			if (!out.height)
				return fail(out, "height in a DNL segment");
			if ((nf != 1 && nf != 3) || len != 8 + 3u * nf)
				return fail(out, "not one or three components");
			for (uint8_t i = 0; i < nf; i++) {
				const uint8_t *c = s + 6 + 3 * i;
				if (!(c[1] >> 4) || !(c[1] & 15) || c[2] > 3)
					return fail(out, "bad component");
				comps.push_back(Component { c[0], uint8_t(c[1] >> 4), uint8_t(c[1] & 15), c[2], 0, 0 });
			}
			frame = true;
		} else if (m >= 0xc2 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
			return fail(out, m == 0xc2 || m == 0xc6 ? "progressive" : m == 0xc3 || m == 0xc7 ? "lossless" : "arithmetic or hierarchical coding");
		} else if (m == 0xda) {   // B.2.3 SOS
			if (!frame)
				return fail(out, "scan before the frame");
			const uint8_t ns = len >= 3 ? s[0] : 0;
			if (ns != comps.size() || len != 6 + 2u * ns)
				return fail(out, "scan without every component (several scans)");
			for (uint8_t i = 0; i < ns; i++) {
				const uint8_t *c = s + 1 + 2 * i;
				if (c[0] != comps[i].id || (c[1] >> 4) > 1 || (c[1] & 15) > 1)
					return fail(out, "scan components not in frame order, or a table past 1");
				comps[i].td = c[1] >> 4, comps[i].ta = c[1] & 15;
			}
			const uint8_t *t = s + 1 + 2 * ns;
			if (t[0] != 0 || t[1] != 63 || t[2] != 0)
				return fail(out, "not a sequential scan");
			break;
		}
		// (APPn, COM, DHP, EXP, JPG, ...: skipped)
	}

	// The entropy-coded data, to EOI: markers inside it are restarts only (B.1.1.5); another marker means another scan.
	const size_t data = at;
	size_t stop = at;
	for (; stop + 1 < n; stop++)
		if (p[stop] == 0xff && p[stop + 1] != 0 && p[stop + 1] != 0xff && (p[stop + 1] < 0xd0 || p[stop + 1] > 0xd7))
			break;
	if (stop + 1 >= n || p[stop + 1] != 0xd9)
		return fail(out, stop + 1 >= n ? "no EOI" : "a second scan");

	if (comps.size() == 1) {
		out.sampling = Sampling::k400, out.factors = 0x11;   // (a single component's factors say nothing, A.2.2)
	} else {
		out.factors = uint32_t(comps[0].h << 4 | comps[0].v) << 16 | uint32_t(comps[1].h << 4 | comps[1].v) << 8 | (comps[2].h << 4 | comps[2].v);
		if (out.factors == 0x221111)
			out.sampling = Sampling::k420;
		else if (out.factors == 0x211111)   // (0x221212, the same chroma in 16x16 blocks, stopped the decoder on the card: declined)
			out.sampling = Sampling::k422;
		else if (out.factors == 0x111111 || out.factors == 0x222222)
			out.sampling = Sampling::k444;
		else
			return fail(out, "chroma sampling the card does not lay out");
	}
	for (const Component &c : comps)
		if (!qDefined[c.tq])
			return fail(out, "quantization table not defined");
	for (int i = 0; i < 2; i++) {   // Annex K's tables in place of ones the image leaves out
		if (!dc[i].defined)
			dc[i].defined = true, memcpy(dc[i].bits, kDcBits[i], 16), dc[i].values.assign(kDcValues, kDcValues + 12);
		if (!ac[i].defined)
			ac[i].defined = true, memcpy(ac[i].bits, kAcBits[i], 16), ac[i].values.assign(kAcValues[i], kAcValues[i] + 162);
	}

	// Written out again: SOI, DQT, DHT, DRI, SOF0, SOS (B.2), the data and EOI.
	std::vector<uint8_t> &o = out.stream;
	o.reserve(stop + 2 - data + 1024);
	auto u8 = [&](uint32_t v) { o.push_back(uint8_t(v)); };
	auto u16 = [&](uint32_t v) { u8(v >> 8), u8(v); };
	auto segment = [&](uint8_t marker) { u8(0xff), u8(marker), u16(0); return o.size() - 2; };
	auto close = [&](size_t length) { o[length] = uint8_t((o.size() - length) >> 8), o[length + 1] = uint8_t(o.size() - length); };
	u8(0xff), u8(0xd8);
	size_t l = segment(0xdb);
	for (int i = 0; i < 4; i++)
		if (qDefined[i])
			u8(i), o.insert(o.end(), q[i], q[i] + 64);
	close(l);
	l = segment(0xc4);
	for (int tc = 0; tc < 2; tc++)
		for (int th = 0; th < 2; th++) {
			const Huffman &t = tc ? ac[th] : dc[th];
			u8(tc << 4 | th), o.insert(o.end(), t.bits, t.bits + 16), o.insert(o.end(), t.values.begin(), t.values.end());
		}
	close(l);
	if (restart)
		u8(0xff), u8(0xdd), u16(4), u16(restart);
	l = segment(0xc0);
	u8(8), u16(out.height), u16(out.width), u8(uint32_t(comps.size()));
	for (const Component &c : comps)
		u8(c.id), u8(c.h << 4 | c.v), u8(c.tq);
	close(l);
	l = segment(0xda);
	u8(uint32_t(comps.size()));
	for (const Component &c : comps)
		u8(c.id), u8(c.td << 4 | c.ta);
	u8(0), u8(63), u8(0);
	close(l);
	o.insert(o.end(), p + data, p + stop + 2);
	return true;
}

} // namespace jpeg
