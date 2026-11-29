// av1-test: the VideoToolbox plug-in's AV1 front end (tools/metal/native/RDNA4AV1.cpp) over a low-overhead OBU stream
// (`ffmpeg -i clip.mp4 -c copy -f obu clip.obu`), on the host. One line per frame, in the fields ffmpeg's trace_headers
// bitstream filter prints, so the two can be compared: `ffmpeg -i clip.mp4 -c copy -bsf:v trace_headers -f null -`.
// Checked: every temporal unit parses, each has one shown frame, the tiles lie inside it. Exit 1 on a failed check.
//
//   c++ -std=c++17 -Ilib/Mesa/include -Itools/metal/native test/av1-test.cpp tools/metal/native/RDNA4AV1.cpp -o av1-test
//   av1-test clip.obu
#include "RDNA4AV1.h"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: av1-test clip.obu\n");
		return 2;
	}
	std::ifstream in(argv[1], std::ios::binary);
	const std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	// Temporal units start at temporal delimiters (OBU type 2); every OBU here carries its size.
	std::vector<size_t> starts;
	for (size_t at = 0; at < data.size();) {
		const uint8_t header = data[at];
		if ((header >> 3 & 15) == 2)
			starts.push_back(at);
		size_t p = at + 1 + (header & 4 ? 1 : 0);
		uint64_t size = 0;
		for (int i = 0; i < 8; i++) {
			const uint8_t b = data[p++];
			size |= uint64_t(b & 0x7f) << (7 * i);
			if (!(b & 0x80))
				break;
		}
		at = p + size;
	}
	starts.push_back(data.size());
	av1::Parser parser;
	std::vector<av1::Frame> frames;
	int failures = 0, frameNo = 0;
	for (size_t t = 0; t + 1 < starts.size(); t++) {
		const uint8_t *p = data.data() + starts[t];
		const size_t n = starts[t + 1] - starts[t];
		if (!parser.parse(p, n, frames)) {
			printf("TU %zu: parse failed\n", t);
			failures++;
			continue;
		}
		int shown = 0;
		for (const av1::Frame &f : frames) {
			if (f.showExisting) {
				printf("%d show_existing %u\n", frameNo++, f.showIdx);
				shown++;
				continue;
			}
			const StdVideoDecodeAV1PictureInfo &pi = f.pic;
			printf("%d type %d show %d hint %u refresh %02x pri %u q %u tiles %ux%u cdef %u lr %d%d%d/%u lf %u,%u tx %d refsel %d "
			       "skip %d gm %d%d%d%d%d%d%d seg %d refs",
			       frameNo++, pi.frame_type, f.showFrame, pi.OrderHint, pi.refresh_frame_flags, pi.primary_ref_frame,
			       f.quantization.base_q_idx, f.tileInfo.TileCols, f.tileInfo.TileRows, f.cdef.cdef_bits,
			       f.loopRestoration.FrameRestorationType[0], f.loopRestoration.FrameRestorationType[1],
			       f.loopRestoration.FrameRestorationType[2], f.loopRestoration.LoopRestorationSize[0],
			       f.loopFilter.loop_filter_level[0], f.loopFilter.loop_filter_level[1], pi.TxMode, pi.flags.reference_select,
			       pi.flags.skip_mode_present, f.globalMotion.GmType[1], f.globalMotion.GmType[2], f.globalMotion.GmType[3],
			       f.globalMotion.GmType[4], f.globalMotion.GmType[5], f.globalMotion.GmType[6], f.globalMotion.GmType[7],
			       pi.flags.segmentation_enabled);
			for (int i = 0; i < 7 && !f.intra; i++)
				printf(" %d", f.refFrameIdx[i]);
			printf("\n");
			shown += f.showFrame;
			for (size_t i = 0; i < f.tileOffsets.size(); i++)
				if (f.tileOffsets[i] + f.tileSizes[i] > n) {
					printf("  tile %zu outside the temporal unit\n", i);
					failures++;
				}
			if (f.tileOffsets.size() != size_t(f.tileInfo.TileCols) * f.tileInfo.TileRows) {
				printf("  %zu tiles\n", f.tileOffsets.size());
				failures++;
			}
		}
		if (shown != 1) {
			printf("TU %zu: %d frames shown\n", t, shown);
			failures++;
		}
	}
	printf("%d frames, %d failures\n", frameNo, failures);
	return failures ? 1 : 0;
}
