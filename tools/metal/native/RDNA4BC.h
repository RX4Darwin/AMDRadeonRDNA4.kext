// BC4, BC5 and BC7 blocks decoded on the CPU for the Metal driver's BC textures, kept as RGBA8 (RDNA4MTLDevice.mm bcDecode; BC1-3 are
// decoded there). Its own header so a host test can check it against another decoder.
#pragma once
#include <stdint.h>
#include "RDNA4BC7.h"

// One BC4 channel block (8 bytes: two end points, 3-bit indices; BC3's alpha block too) as its 16 values, row by row.
static inline void rdna4BcChannel(const uint8_t *b, uint8_t out[16])
{
	uint8_t v[8] = { b[0], b[1] };
	for (int k = 2; k < 8; k++)
		v[k] = b[0] > b[1] ? (uint8_t)(((8 - k) * b[0] + (k - 1) * b[1] + 3) / 7)
		       : k < 6 ? (uint8_t)(((6 - k) * b[0] + (k - 1) * b[1] + 2) / 5) : k == 6 ? 0 : 255;
	uint64_t bits = 0;
	for (int k = 0; k < 6; k++)
		bits |= (uint64_t)b[2 + k] << (8 * k);
	for (int i = 0; i < 16; i++)
		out[i] = v[bits >> (3 * i) & 7];
}

// BC4 (8 bytes) as (r, 0, 0, 1), BC5 (16: red's block, then green's) as (r, g, 0, 1): Metal samples them so.
static inline void rdna4Bc45Block(const uint8_t *b, bool two, uint8_t out[16][4])
{
	uint8_t r[16], g[16] = {};
	rdna4BcChannel(b, r);
	if (two)
		rdna4BcChannel(b + 8, g);
	for (int i = 0; i < 16; i++)
		out[i][0] = r[i], out[i][1] = g[i], out[i][2] = 0, out[i][3] = 255;
}
