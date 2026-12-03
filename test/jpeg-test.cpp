// jpeg-test: the VideoToolbox plug-in's JPEG front end (tools/metal/native/RDNA4JPEG.cpp) on the host. For each image: whether the
// card is given it (or why not), its size and sampling; with -o DIR the stream the card is given is written to DIR/<name>, so
// that a CPU decoder can show it decodes as the original does (test/jpeg-test.sh). Exit 1 if an image expected to parse did not.
//
//   c++ -std=c++17 -Itools/metal/native test/jpeg-test.cpp tools/metal/native/RDNA4JPEG.cpp -o jpeg-test
//   jpeg-test [-o DIR] image.jpg... (a name starting "no-" is expected to be declined)
#include "RDNA4JPEG.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

int main(int argc, char **argv) {
	const char *dir = nullptr;
	int failures = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-o") && i + 1 < argc) {
			dir = argv[++i];
			continue;
		}
		std::ifstream f(argv[i], std::ios::binary);
		const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		jpeg::Image image;
		const bool ok = jpeg::parse(bytes.data(), bytes.size(), image);
		const std::string name = std::string(argv[i]).substr(std::string(argv[i]).rfind('/') + 1);
		const bool declineExpected = name.rfind("no-", 0) == 0;
		static const char *const kSampling[] = { "4:2:0", "4:2:2", "4:4:4", "4:0:0" };
		if (ok)
			printf("%-28s %5ux%-5u %s (0x%06x), %zu -> %zu bytes\n", name.c_str(), image.width, image.height,
			       kSampling[int(image.sampling)], image.factors, bytes.size(), image.stream.size());
		else
			printf("%-28s declined: %s\n", name.c_str(), image.why);
		if (ok == declineExpected) {
			printf("  FAIL: %s\n", declineExpected ? "expected to be declined" : "expected to parse");
			failures++;
		}
		if (ok && dir) {
			std::ofstream o(std::string(dir) + "/" + name, std::ios::binary);
			o.write(reinterpret_cast<const char *>(image.stream.data()), std::streamsize(image.stream.size()));
		}
	}
	return failures ? 1 : 0;
}
