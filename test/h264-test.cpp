// h264-test: the VideoToolbox plug-in's H.264 front end (tools/metal/native/RDNA4H264.cpp) over an Annex B stream, on the host.
// Each picture: its slice type, frame_num, POCs, the DPB slot it decodes into and how many references it sees. Checked: every
// picture parses, POCs are unique between IDRs, no picture decodes into a slot a reference holds, the references never exceed
// max_num_ref_frames. Exit 1 on a failed check.
//
//   c++ -std=c++17 -Itools/metal/native test/h264-test.cpp tools/metal/native/RDNA4H264.cpp -o h264-test
//   h264-test clip.h264 [-v]
#include "RDNA4H264.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <vector>

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: h264-test clip.h264 [-v]\n");
		return 2;
	}
	const bool verbose = argc > 2 && !strcmp(argv[2], "-v");
	std::ifstream in(argv[1], std::ios::binary);
	std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	// NAL units between start codes.
	std::vector<std::pair<size_t, size_t>> nals;
	size_t start = SIZE_MAX;
	for (size_t i = 0; i + 3 <= data.size(); i++) {
		if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
			if (start != SIZE_MAX) {
				size_t end = i;
				while (end > start && data[end - 1] == 0)
					end--;
				nals.push_back({ start, end - start });
			}
			start = i + 3;
			i += 2;
		}
	}
	if (start != SIZE_MAX)
		nals.push_back({ start, data.size() - start });

	static h264::Sps sps[32];
	static h264::Pps pps[256];
	h264::Dpb dpb(17);
	int pictures = 0, failures = 0;
	std::set<int32_t> pocs;
	bool open = false;
	h264::Slice first;
	for (auto [at, size] : nals) {
		const uint8_t header = data[at], type = header & 0x1f, refIdc = header >> 5 & 3;
		std::vector<uint8_t> rbsp = h264::unescape(&data[at + 1], size - 1);
		if (type == 7) {
			h264::Sps s;
			if (!h264::parseSps(rbsp.data(), rbsp.size(), s)) {
				printf("SPS: not parsed\n");
				return 1;
			}
			sps[s.id] = s;
			printf("SPS %u: profile %u level %u, %ux%u, poc type %u, %u refs, frame_mbs_only %d, scaling %d, crop %u/%u/%u/%u\n", s.id,
			       s.profileIdc, s.levelIdc, s.width(), s.height(), s.pocType, s.maxNumRefFrames, s.frameMbsOnly,
			       s.scalingMatrixPresent, s.cropLeft, s.cropRight, s.cropTop, s.cropBottom);
		} else if (type == 8) {
			h264::Pps p;
			if (!h264::parsePps(rbsp.data(), rbsp.size(), sps, p)) {
				printf("PPS: not parsed\n");
				return 1;
			}
			pps[p.id] = p;
			printf("PPS %u: cabac %d, 8x8 %d, weighted %d/%u, scaling %d\n", p.id, p.entropyCodingMode, p.transform8x8Mode, p.weightedPred,
			       p.weightedBipredIdc, p.scalingMatrixPresent);
		} else if (type == 1 || type == 5) {
			h264::Slice s;
			if (!h264::parseSlice(rbsp.data(), rbsp.size(), type, refIdc, sps, pps, s)) {
				printf("slice: not parsed (picture %d)\n", pictures);
				return 1;
			}
			if (s.firstMb != 0)
				continue;   // the picture's later slices
			if (open)
				dpb.end(sps[pps[first.ppsId].spsId], first);
			const h264::Sps &q = sps[pps[s.ppsId].spsId];
			if (s.idr())
				pocs.clear();
			int32_t poc[2];
			int32_t slot;
			std::vector<h264::Ref> refs;
			if (!dpb.begin(q, pps[s.ppsId], s, poc, slot, refs)) {
				printf("picture %d: no free slot\n", pictures);
				failures++;
			}
			for (const h264::Ref &r : refs)
				if (r.slot == slot) {
					printf("picture %d: slot %d held by a reference\n", pictures, slot);
					failures++;
				}
			if (refs.size() > std::max<uint32_t>(q.maxNumRefFrames, 1)) {
				printf("picture %d: %zu references, max %u\n", pictures, refs.size(), q.maxNumRefFrames);
				failures++;
			}
			if (!pocs.insert(poc[0]).second) {
				printf("picture %d: POC %d repeated\n", pictures, poc[0]);
				failures++;
			}
			if (verbose)
				printf("%3d: %s%c frame_num %2u POC %4d/%4d slot %2d refs %zu%s\n", pictures, s.idr() ? "IDR " : "", "PBIPI"[s.type],
				       s.frameNum, poc[0], poc[1], slot, refs.size(), s.adaptiveMarking ? " mmco" : "");
			first = s;
			open = true;
			pictures++;
		}
	}
	printf("%d pictures, %d failed checks\n", pictures, failures);
	return failures ? 1 : 0;
}
