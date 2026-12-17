// vtdecode: decode a video file through VideoToolbox and write the frames as raw NV12 in presentation order, to compare with a CPU decode
// (docs/vcn-plan.md). An .h264 or .h265 file is read as Annex B, a .jpg as one motion-JPEG sample; anything else (an .mp4 with H.264, HEVC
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

static unsigned nalType(NSData *nal, bool hevc) { const uint8_t b = ((const uint8_t *)nal.bytes)[0]; return hevc ? (b >> 1) & 0x3f : b & 0x1f; }
static bool nalIsSet(unsigned t, bool hevc) { return hevc ? t >= 32 && t <= 34 : t == 7 || t == 8; }
static bool nalIsSlice(unsigned t, bool hevc) { return hevc ? t < 32 : t == 1 || t == 5; }

// Annex B H.264 (.h264) or HEVC (.h265): the format from the first parameter sets, one length-prefixed sample per slice NAL unit, any
// parameter sets before it inside that sample (as an avc3/hev1 stream carries them: a new size comes in-band).
static CMVideoFormatDescriptionRef annexB(NSData *file, NSMutableArray *samples, bool hevc) {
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
	// H.264: SPS 7, PPS 8, slices 1 and 5. HEVC: VPS 32, SPS 33, PPS 34, slices 0-31.
	NSData *initial[3] = {};   // (H.264: SPS, PPS; HEVC: VPS, SPS, PPS)
	for (NSData *nal in nals) {
		const unsigned t = nalType(nal, hevc);
		if (nalIsSet(t, hevc) && !initial[hevc ? t - 32 : t - 7])
			initial[hevc ? t - 32 : t - 7] = nal;
	}
	const unsigned count = hevc ? 3 : 2;
	const uint8_t *sets[3];
	size_t sizes[3];
	for (unsigned i = 0; i < count; i++) {
		if (!initial[i])
			return NULL;
		sets[i] = initial[i].bytes, sizes[i] = initial[i].length;
	}
	CMVideoFormatDescriptionRef format = NULL, first = NULL;
	if (hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, 3, sets, sizes, 4, NULL, &format)
	         : CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &format))
		return NULL;
	first = format;
	// A parameter set that differs from the format's: a new format for the samples after it, as a player hands VideoToolbox (Apple's
	// decoders refuse a new size that comes in-band only, -12909 from the first frame of the new size).
	NSData *current[3] = {initial[0], initial[1], hevc ? initial[2] : nil};
	bool changed = false;
	NSMutableData *unit = [NSMutableData data];
	for (NSData *nal in nals) {
		const unsigned type = nalType(nal, hevc);
		if (!nalIsSet(type, hevc) && !nalIsSlice(type, hevc))
			continue;
		const uint32_t be = CFSwapInt32HostToBig((uint32_t)nal.length);
		[unit appendBytes:&be length:4];
		[unit appendData:nal];
		if (nalIsSet(type, hevc)) {
			const unsigned k = hevc ? type - 32 : type - 7;
			if (![current[k] isEqualToData:nal])
				current[k] = nal, changed = true;
			continue;
		}
		if (changed) {
			for (unsigned i = 0; i < count; i++)
				sets[i] = current[i].bytes, sizes[i] = current[i].length;
			CMVideoFormatDescriptionRef next = NULL;
			if (!(hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, 3, sets, sizes, 4, NULL, &next)
			           : CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &next)))
				format = next;   // (kept for the samples' life: they retain it)
			changed = false;
		}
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
	return first;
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
		fprintf(stderr, "usage: vtdecode in.{h264,h265,mp4,mov,jpg} out.yuv [hw] [x420|native]\n");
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
	const bool h265 = [path.pathExtension isEqualToString:@"h265"];
	CMVideoFormatDescriptionRef format = [path.pathExtension isEqualToString:@"h264"] || h265 ? annexB([NSData dataWithContentsOfFile:path], samples, h265)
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
		// a sample of a new format (a size change): the session takes it, or a new session for it, as AVFoundation does
		CMFormatDescriptionRef sf = CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)sample);
		if (sf && !CFEqual(sf, format)) {
			format = sf;
			if (!VTDecompressionSessionCanAcceptFormatDescription(session, format)) {
				VTDecompressionSessionWaitForAsynchronousFrames(session);
				VTDecompressionSessionInvalidate(session);
				CFRelease(session);
				session = NULL;
				if ((st = VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)attrs, &cb, &session))) {
					fprintf(stderr, "vtdecode: new session for a new format: %d\n", (int)st);
					return 1;
				}
				fprintf(stderr, "vtdecode: new session for a new format\n");
			}
		}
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
