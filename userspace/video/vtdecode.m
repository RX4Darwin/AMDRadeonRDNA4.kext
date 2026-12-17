// vtdecode: decode a video file through VideoToolbox and write the frames as raw NV12 in presentation order, to compare with a CPU decode
// (docs/vcn-plan.md). An .h264 file is read as Annex B, a .jpg as one motion-JPEG sample; anything else (an .mp4 with H.264, HEVC
// or VP9, a .mov with motion JPEG) through AVFoundation, whose compressed samples go to VideoToolbox unchanged. With "hw" the session
// requires a hardware decoder (fails without one); without it VideoToolbox picks, and the log says which it used.
//
//   clang -fobjc-arc -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework AVFoundation \
//         -framework Foundation -framework Metal -framework ImageIO -o vtdecode vtdecode.m
//   vtdecode clip.mp4 out.nv12 [hw] [x420]      (x420: 10-bit frames, written as P010)
//   vtdecode image.jpg out.yuv hw native         (native: the decoder's own pixel format, each plane's rows written as they are:
//                                                 '420f' NV12, 'yuvf' YUYV, '444f' Y then CbCr pairs)
//   RDNA4_VT_PLUGIN=<plug-in binary> vtdecode ...  the driver's VideoToolbox decoders registered in this process first
//                                                  (tools/metal/native/RDNA4VTDecoder.mm), without installing them
//   RDNA4_VT_METAL=1 vtdecode ...  a Metal device made first, as an app that draws with Metal has one before it plays video
//                                  (the driver registers its decoders when it makes its device)
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#import <ImageIO/ImageIO.h>
#include <dlfcn.h>

static FILE *out;
static size_t sampleBytes = 1;   // 2 for 'x420' (10 bits in 16, as P010)
static int frames, errors;
static NSMutableArray *decodedFrames;   // {pts, bytes}: written in presentation order at the end (frames arrive in decode order)

static void decoded(void *ref, void *frameRef, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts,
                    CMTime dur) {
	if (status != noErr || !image) {
		fprintf(stderr, "vtdecode: frame %d: status %d\n", frames, (int)status);
		errors++;
		return;
	}
	CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	const size_t w = CVPixelBufferGetWidth(image), h = CVPixelBufferGetHeight(image);
	if (!frames)
		fprintf(stderr, "vtdecode: frames of %zux%zu, pixel format %.4s\n", w, h,
		        (char *)&(FourCharCode){ CFSwapInt32HostToBig(CVPixelBufferGetPixelFormatType(image)) });
	NSMutableData *bytes = [NSMutableData dataWithCapacity:w * h * 3 / 2 * sampleBytes];
	if (!CVPixelBufferIsPlanar(image)) {   // ('yuvf': two bytes a pixel)
		const uint8_t *base = CVPixelBufferGetBaseAddress(image);
		for (size_t y = 0; y < h; y++)
			[bytes appendBytes:base + y * CVPixelBufferGetBytesPerRow(image) length:(w + 1) / 2 * 4];
	}
	for (size_t plane = 0; plane < CVPixelBufferGetPlaneCount(image); plane++) {   // (luma, then interleaved chroma)
		const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, plane);
		const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane), rows = CVPixelBufferGetHeightOfPlane(image, plane);
		const size_t rowBytes = CVPixelBufferGetWidthOfPlane(image, plane) * (plane ? 2 : 1) * sampleBytes;
		for (size_t y = 0; y < rows; y++)
			[bytes appendBytes:base + y * stride length:rowBytes];
	}
	CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	@synchronized(decodedFrames) {
		[decodedFrames addObject:@[ @(CMTimeGetSeconds(pts)), bytes ]];
	}
	frames++;
}

// Annex B H.264: the format from the first SPS and PPS, one length-prefixed sample per slice NAL unit, any SPS and PPS before it
// inside that sample (as an avc3 stream carries them: a new size comes in-band).
static CMVideoFormatDescriptionRef annexB(NSData *file, NSMutableArray *samples) {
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
	if (!sps || !pps)
		return NULL;
	const uint8_t *sets[2] = { sps.bytes, pps.bytes };
	const size_t sizes[2] = { sps.length, pps.length };
	CMVideoFormatDescriptionRef format = NULL;
	if (CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &format))
		return NULL;
	NSMutableData *unit = [NSMutableData data];
	for (NSData *nal in nals) {
		const uint8_t type = ((const uint8_t *)nal.bytes)[0] & 0x1f;
		if (type != 1 && type != 5 && type != 7 && type != 8)
			continue;
		const uint32_t be = CFSwapInt32HostToBig((uint32_t)nal.length);
		[unit appendBytes:&be length:4];
		[unit appendData:nal];
		if (type == 7 || type == 8)
			continue;
		const size_t len = unit.length;
		uint8_t *buf = malloc(len);
		memcpy(buf, unit.bytes, len);
		unit.length = 0;
		CMBlockBufferRef block = NULL;
		CMBlockBufferCreateWithMemoryBlock(NULL, buf, len, kCFAllocatorMalloc, NULL, 0, len, 0, &block);
		CMSampleBufferRef sample = NULL;
		CMSampleBufferCreateReady(NULL, block, format, 1, 0, NULL, 1, &len, &sample);
		[samples addObject:(__bridge_transfer id)sample];
		CFRelease(block);
	}
	return format;
}

// A JPEG image as one motion-JPEG ('jpeg') sample, its size from ImageIO.
static CMVideoFormatDescriptionRef stillJpeg(NSString *path, NSMutableArray *samples) {
	NSData *file = [NSData dataWithContentsOfFile:path];
	CGImageSourceRef source = file ? CGImageSourceCreateWithData((__bridge CFDataRef)file, NULL) : NULL;
	NSDictionary *props = source ? CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL)) : nil;
	if (source)
		CFRelease(source);
	CMVideoFormatDescriptionRef format = NULL;
	if (!props || CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_JPEG, [props[(id)kCGImagePropertyPixelWidth] intValue],
	                                             [props[(id)kCGImagePropertyPixelHeight] intValue], NULL, &format))
		return NULL;
	CMBlockBufferRef block = NULL;
	const size_t len = file.length;
	void *copy = malloc(len);
	memcpy(copy, file.bytes, len);
	CMBlockBufferCreateWithMemoryBlock(NULL, copy, len, kCFAllocatorMalloc, NULL, 0, len, 0, &block);
	CMSampleBufferRef sample = NULL;
	CMSampleBufferCreateReady(NULL, block, format, 1, 0, NULL, 1, &len, &sample);
	[samples addObject:(__bridge_transfer id)sample];
	CFRelease(block);
	return format;
}

// A container AVFoundation reads: the video track's format and its samples, still compressed.
static CMVideoFormatDescriptionRef container(NSString *path, NSMutableArray *samples) {
	AVAsset *asset = [AVAsset assetWithURL:[NSURL fileURLWithPath:path]];
	AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
	if (!track)
		return NULL;
	NSError *error = nil;
	AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
	AVAssetReaderTrackOutput *output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
	[reader addOutput:output];
	if (![reader startReading])
		return NULL;
	for (CMSampleBufferRef s; (s = [output copyNextSampleBuffer]);) {
		if (CMSampleBufferGetNumSamples(s) && CMSampleBufferGetDataBuffer(s))   // not the reader's markers
			[samples addObject:(__bridge id)s];
		CFRelease(s);
	}
	return (CMVideoFormatDescriptionRef)CFRetain((__bridge CFTypeRef)track.formatDescriptions.firstObject);
}

int main(int argc, char **argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: vtdecode in.{h264,mp4,mov,jpg} out.yuv [hw] [x420|native]\n");
		return 2;
	}
	const char *plugin = getenv("RDNA4_VT_PLUGIN");
	if (plugin) {
		void *lib = dlopen(plugin, RTLD_NOW);
		OSStatus (*registerDecoders)(void) = lib ? dlsym(lib, "RDNA4RegisterVideoDecoders") : NULL;
		fprintf(stderr, "vtdecode: plug-in %s: %s\n", plugin, registerDecoders ? (registerDecoders() ? "registration failed" : "registered") : dlerror());
	}
	if (getenv("RDNA4_VT_METAL"))
		fprintf(stderr, "vtdecode: Metal device %s\n", MTLCreateSystemDefaultDevice().name.UTF8String ?: "none");
	const bool hw = argc > 3 && !strcmp(argv[3], "hw");
	const bool ten = argc > 4 && !strcmp(argv[4], "x420"), native = argc > 4 && !strcmp(argv[4], "native");
	sampleBytes = ten ? 2 : 1;
	NSString *path = @(argv[1]);
	NSMutableArray *samples = [NSMutableArray array];
	decodedFrames = [NSMutableArray array];
	CMVideoFormatDescriptionRef format = [path.pathExtension isEqualToString:@"h264"] ? annexB([NSData dataWithContentsOfFile:path], samples)
	                                   : [path.pathExtension isEqualToString:@"jpg"]  ? stillJpeg(path, samples)
	                                                                                  : container(path, samples);
	if (!format || !(out = fopen(argv[2], "wb"))) {
		fprintf(stderr, "vtdecode: cannot read %s\n", argv[1]);
		return 2;
	}
	const FourCharCode codec = CMFormatDescriptionGetMediaSubType(format);
	if (codec == kCMVideoCodecType_VP9 || codec == 'av01')
		VTRegisterSupplementalVideoDecoderIfAvailable(codec);   // (as Safari does: VideoToolbox decodes them only when asked to)
	NSDictionary *spec = hw ? @{ (id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder : @YES }
	                        : @{ (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES };
	NSDictionary *attrs = native ? @{} : @{ (id)kCVPixelBufferPixelFormatTypeKey : @(ten ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
		                                                                              : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) };
	VTDecompressionOutputCallbackRecord cb = { decoded, NULL };
	VTDecompressionSessionRef session = NULL;
	OSStatus st = VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)attrs, &cb,
	                                           &session);
	if (st) {
		fprintf(stderr, "vtdecode: %.4s session (%s): %d\n", (char *)&(FourCharCode){ CFSwapInt32HostToBig(codec) },
		        hw ? "hardware required" : "any decoder", (int)st);
		return 1;
	}
	CFBooleanRef usingHw = NULL;
	VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &usingHw);
	fprintf(stderr, "vtdecode: %.4s, %lu samples, hardware decoder: %s\n", (char *)&(FourCharCode){ CFSwapInt32HostToBig(codec) },
	        (unsigned long)samples.count, usingHw == kCFBooleanTrue ? "yes" : "no");
	const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
	for (id sample in samples) {
		st = VTDecompressionSessionDecodeFrame(session, (__bridge CMSampleBufferRef)sample, 0, NULL, NULL);
		if (st)
			fprintf(stderr, "vtdecode: decode: %d\n", (int)st), errors++;
	}
	VTDecompressionSessionWaitForAsynchronousFrames(session);
	const double seconds = CFAbsoluteTimeGetCurrent() - t0;
	VTDecompressionSessionInvalidate(session);
	[decodedFrames sortUsingComparator:^NSComparisonResult(NSArray *a, NSArray *b) { return [a[0] compare:b[0]]; }];
	for (NSArray *f in decodedFrames)
		fwrite([f[1] bytes], 1, [f[1] length], out);
	fclose(out);
	fprintf(stderr, "vtdecode: %d frames, %d errors, %.1f frames/s\n", frames, errors, frames / seconds);
	return errors ? 1 : 0;
}
