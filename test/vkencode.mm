// vkencode: the driver's H.264 and HEVC encoder (tools/metal/native/RDNA4Encoder.mm) on the card, without VideoToolbox: raw NV12 frames
// in, an Annex B stream out, to decode back and compare with ffmpeg's psnr filter. RADV comes from the installed driver bundle.
//
//   N=tools/metal/native; clang++ -std=c++17 -fobjc-arc -arch x86_64 -mmacosx-version-min=13.0 -Ilib/Mesa/include -I$N \
//       test/vkencode.mm $N/RDNA4Encoder.mm $N/RDNA4VkVideo.mm -framework IOSurface -framework Foundation -o vkencode
//   vkencode in.nv12 1280x720 out.h264|out.hevc [kbps=N] [qp=N] [gop=N] [profile=66|77|100] [frames=N]   (.hevc: HEVC)
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#include "RDNA4Encoder.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
	@autoreleasepool {
		enc::Config c;
		int frames = 1 << 30;
		if (argc < 4 || sscanf(argv[2], "%ux%u", &c.width, &c.height) != 2) {
			fprintf(stderr, "usage: vkencode in.nv12 WxH out.h264 [kbps=N] [qp=N] [gop=N] [profile=N] [frames=N]\n");
			return 2;
		}
		for (int i = 4; i < argc; i++) {
			unsigned long long kbps = 0;
			if (sscanf(argv[i], "kbps=%llu", &kbps) == 1)
				c.bitrate = kbps * 1000;
			sscanf(argv[i], "qp=%u", &c.qp);
			sscanf(argv[i], "gop=%u", &c.keyInterval);
			sscanf(argv[i], "profile=%u", &c.profile);
			sscanf(argv[i], "frames=%d", &frames);
		}
		c.hevc = strstr(argv[3], ".hevc") != nullptr;
		FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[3], "wb");
		if (!in || !out) {
			perror("vkencode");
			return 1;
		}
		enc::Encoder encoder(c);
		if (!encoder.ready()) {
			fprintf(stderr, "vkencode: no encoder (see log stream --predicate 'subsystem == \"org.rdna4.va\"')\n");
			return 1;
		}
		NSDictionary *props = @{
			(id)kIOSurfaceWidth: @(c.width), (id)kIOSurfaceHeight: @(c.height), (id)kIOSurfacePixelFormat: @(0x34323076u),   // '420v'
			(id)kIOSurfacePlaneInfo: @[
				@{ (id)kIOSurfacePlaneWidth: @(c.width), (id)kIOSurfacePlaneHeight: @(c.height), (id)kIOSurfacePlaneBytesPerElement: @1,
				   (id)kIOSurfacePlaneBytesPerRow: @((c.width + 63) / 64 * 64) },
				@{ (id)kIOSurfacePlaneWidth: @(c.width / 2), (id)kIOSurfacePlaneHeight: @(c.height / 2),
				   (id)kIOSurfacePlaneBytesPerElement: @2, (id)kIOSurfacePlaneBytesPerRow: @((c.width + 63) / 64 * 64) },
			],
		};
		IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
		const size_t frameBytes = size_t(c.width) * c.height * 3 / 2;
		std::vector<uint8_t> frame(frameBytes), bits;
		size_t total = 0;
		int n = 0, keys = 0;
		const NSTimeInterval began = [NSDate timeIntervalSinceReferenceDate];
		for (; n < frames && fread(frame.data(), 1, frameBytes, in) == frameBytes; n++) {
			IOSurfaceLock(surface, 0, nullptr);
			const uint8_t *src = frame.data();
			for (size_t plane = 0; plane < 2; plane++) {
				auto *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surface, plane));
				for (size_t y = 0; y < (plane ? c.height / 2 : c.height); y++, src += c.width)
					memcpy(dst + y * IOSurfaceGetBytesPerRowOfPlane(surface, plane), src, c.width);
			}
			IOSurfaceUnlock(surface, 0, nullptr);
			bool key = false;
			if (!encoder.encode(surface, false, bits, key)) {
				fprintf(stderr, "vkencode: frame %d not encoded\n", n);
				return 1;
			}
			keys += key;
			total += bits.size();
			fwrite(bits.data(), 1, bits.size(), out);
		}
		const double seconds = [NSDate timeIntervalSinceReferenceDate] - began;
		fclose(out);
		fprintf(stderr, "vkencode: %d frames (%d key), %zu bytes, %.1f fps\n", n, keys, total, seconds > 0 ? n / seconds : 0);
		return 0;
	}
}
