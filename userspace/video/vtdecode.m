// vtdecode: decode an H.264 Annex B file through VideoToolbox and write the frames as raw NV12, to compare with a CPU
// decode (docs/vcn-plan.md). With "hw" the session requires the hardware decoder (fails without one); without it VideoToolbox
// picks, and the log says which it used.
//
//   clang -fobjc-arc -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework CoreFoundation \
//         -o vtdecode vtdecode.m
//   vtdecode clip.h264 out.nv12 [hw]
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

static FILE *out;
static int frames, errors;

static void decoded(void *ref, void *frameRef, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts,
                    CMTime dur) {
	if (status != noErr || !image) {
		fprintf(stderr, "vtdecode: frame %d: status %d\n", frames, (int)status);
		errors++;
		return;
	}
	CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	const size_t w = CVPixelBufferGetWidth(image), h = CVPixelBufferGetHeight(image);
	for (size_t plane = 0; plane < 2; plane++) {
		const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, plane);
		const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane), rows = plane ? h / 2 : h;
		for (size_t y = 0; y < rows; y++)
			fwrite(base + y * stride, 1, w, out);
	}
	CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	frames++;
}

int main(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: vtdecode in.h264 out.nv12 [hw]\n");
		return 2;
	}
	NSData *file = [NSData dataWithContentsOfFile:@(argv[1])];
	const bool hw = argc > 3 && !strcmp(argv[3], "hw");
	if (!file || !(out = fopen(argv[2], "wb")))
		return 2;

	// Annex B: NAL units after 00 00 01 start codes.
	const uint8_t *p = file.bytes;
	const size_t n = file.length;
	NSMutableArray<NSData *> *nals = [NSMutableArray array];
	size_t start = SIZE_MAX;
	for (size_t i = 0; i + 3 <= n; i++) {
		if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
			if (start != SIZE_MAX) {
				size_t end = i;
				while (end > start && p[end - 1] == 0)
					end--;
				[nals addObject:[NSData dataWithBytes:p + start length:end - start]];
			}
			start = i + 3;
			i += 2;
		}
	}
	if (start != SIZE_MAX && start < n)
		[nals addObject:[NSData dataWithBytes:p + start length:n - start]];

	NSData *sps = nil, *pps = nil;
	for (NSData *nal in nals) {
		const uint8_t type = ((const uint8_t *)nal.bytes)[0] & 0x1f;
		if (type == 7 && !sps)
			sps = nal;
		if (type == 8 && !pps)
			pps = nal;
	}
	if (!sps || !pps) {
		fprintf(stderr, "vtdecode: no SPS/PPS\n");
		return 1;
	}
	const uint8_t *sets[2] = { sps.bytes, pps.bytes };
	const size_t sizes[2] = { sps.length, pps.length };
	CMVideoFormatDescriptionRef format = NULL;
	OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &format);
	if (st) {
		fprintf(stderr, "vtdecode: format description: %d\n", (int)st);
		return 1;
	}
	NSDictionary *spec = hw ? @{ (id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder : @YES }
	                        : @{ (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES };
	NSDictionary *attrs = @{ (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) };
	VTDecompressionOutputCallbackRecord cb = { decoded, NULL };
	VTDecompressionSessionRef session = NULL;
	st = VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)attrs, &cb, &session);
	if (st) {
		fprintf(stderr, "vtdecode: session (%s): %d\n", hw ? "hardware required" : "any decoder", (int)st);
		return 1;
	}
	CFBooleanRef usingHw = NULL;
	VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &usingHw);
	fprintf(stderr, "vtdecode: session made, hardware decoder: %s\n", usingHw == kCFBooleanTrue ? "yes" : "no");

	// One sample per coded picture: the slice NAL units (types 1 and 5), each length-prefixed.
	for (NSData *nal in nals) {
		const uint8_t type = ((const uint8_t *)nal.bytes)[0] & 0x1f;
		if (type != 1 && type != 5)
			continue;
		const size_t len = nal.length + 4;
		uint8_t *buf = malloc(len);
		const uint32_t be = CFSwapInt32HostToBig((uint32_t)nal.length);
		memcpy(buf, &be, 4);
		memcpy(buf + 4, nal.bytes, nal.length);
		CMBlockBufferRef block = NULL;
		CMBlockBufferCreateWithMemoryBlock(NULL, buf, len, kCFAllocatorMalloc, NULL, 0, len, 0, &block);
		CMSampleBufferRef sample = NULL;
		CMSampleBufferCreateReady(NULL, block, format, 1, 0, NULL, 1, &len, &sample);
		st = VTDecompressionSessionDecodeFrame(session, sample, 0, NULL, NULL);
		if (st)
			fprintf(stderr, "vtdecode: decode: %d\n", (int)st), errors++;
		CFRelease(sample);
		CFRelease(block);
	}
	VTDecompressionSessionWaitForAsynchronousFrames(session);
	VTDecompressionSessionInvalidate(session);
	fclose(out);
	fprintf(stderr, "vtdecode: %d frames, %d errors\n", frames, errors);
	return errors ? 1 : 0;
}
