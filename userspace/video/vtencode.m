// vtencode: encode raw NV12 frames through VideoToolbox's VTCompressionSession and write the stream as Annex B (docs/vcn-plan.md),
// to decode it back and measure it against the source (ffmpeg's psnr filter). It reports which encoder VideoToolbox picked and
// whether that one is hardware-accelerated.
//
//   clang -fobjc-arc -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework Foundation -o vtencode vtencode.m
//   vtencode list                                         the encoders VideoToolbox knows, hardware ones marked
//   vtencode in.nv12 1280x720 h264|hevc out.h264 [hw] [kbps=N] [frames=N] [gop=N] [noreorder] [realtime]
//                                                         hw: require a hardware encoder (the session fails without one)
//   ffmpeg -i out.h264 -s 1280x720 -pix_fmt nv12 -f rawvideo -i in.nv12 -lavfi psnr -f null -
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

static FILE *out;
static int encoded, errors, keyFrames;
static size_t bytesOut;

// Annex B: the parameter sets before each key frame, then the sample's length-prefixed NAL units behind start codes.
static void emitted(void *ref, void *frameRef, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
	if (status != noErr || !sample) {
		fprintf(stderr, "vtencode: frame %d: status %d flags 0x%x\n", encoded, (int)status, (unsigned)flags);
		errors++;
		return;
	}
	static const uint8_t start[4] = { 0, 0, 0, 1 };
	CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
	const bool key = !attachments || !CFArrayGetCount(attachments) ||
	                 !CFDictionaryContainsKey(CFArrayGetValueAtIndex(attachments, 0), kCMSampleAttachmentKey_NotSync);
	CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
	const bool hevc = CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC;
	int lengthBytes = 4;
	if (key) {
		keyFrames++;
		size_t count = 0;
		for (size_t i = 0;; i++) {
			const uint8_t *set = NULL;
			size_t size = 0;
			const OSStatus s = hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, i, &set, &size, &count, &lengthBytes)
			                        : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &set, &size, &count, &lengthBytes);
			if (s != noErr || i >= count)
				break;
			fwrite(start, 1, 4, out);
			fwrite(set, 1, size, out);
		}
	}
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
	size_t total = 0;
	char *p = NULL;
	if (CMBlockBufferGetDataPointer(block, 0, NULL, &total, &p) != kCMBlockBufferNoErr) {
		NSMutableData *copy = [NSMutableData dataWithLength:CMBlockBufferGetDataLength(block)];
		CMBlockBufferCopyDataBytes(block, 0, copy.length, copy.mutableBytes);
		p = copy.mutableBytes;
		total = copy.length;
	}
	for (size_t at = 0; at + lengthBytes <= total;) {
		uint32_t n = 0;
		for (int i = 0; i < lengthBytes; i++)
			n = n << 8 | (uint8_t)p[at + i];
		at += lengthBytes;
		if (at + n > total)
			break;
		fwrite(start, 1, 4, out);
		fwrite(p + at, 1, n, out);
		at += n;
	}
	bytesOut += total;
	encoded++;
}

static void list(void) {
	CFArrayRef encoders = NULL;
	VTCopyVideoEncoderList(NULL, &encoders);
	for (NSDictionary *e in (__bridge NSArray *)encoders)
		printf("%-60s %-34s %s\n", [e[(__bridge NSString *)kVTVideoEncoderList_EncoderID] UTF8String],
		       [e[(__bridge NSString *)kVTVideoEncoderList_DisplayName] UTF8String],
		       [e[(__bridge NSString *)kVTVideoEncoderList_IsHardwareAccelerated] boolValue] ? "hardware" : "");
	if (encoders)
		CFRelease(encoders);
}

int main(int argc, char **argv) {
	@autoreleasepool {
		if (argc == 2 && !strcmp(argv[1], "list")) {
			list();
			return 0;
		}
		unsigned w = 0, h = 0;
		if (argc < 5 || sscanf(argv[2], "%ux%u", &w, &h) != 2 || !w || !h) {
			fprintf(stderr, "usage: vtencode list | vtencode in.nv12 WxH h264|hevc out [hw] [kbps=N] [frames=N] [gop=N] [noreorder] "
			                "[realtime]\n");
			return 2;
		}
		const bool hevc = !strcmp(argv[3], "hevc");
		bool hw = false, noReorder = false, realTime = false;
		int kbps = 0, maxFrames = 1 << 30, gop = 0;
		for (int i = 5; i < argc; i++) {
			hw |= !strcmp(argv[i], "hw");
			noReorder |= !strcmp(argv[i], "noreorder");
			realTime |= !strcmp(argv[i], "realtime");
			sscanf(argv[i], "kbps=%d", &kbps);
			sscanf(argv[i], "frames=%d", &maxFrames);
			sscanf(argv[i], "gop=%d", &gop);
		}
		FILE *in = fopen(argv[1], "rb");
		out = fopen(argv[4], "wb");
		if (!in || !out) {
			perror("vtencode");
			return 1;
		}
		NSDictionary *spec = hw ? @{ (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES }
		                        : @{ (__bridge NSString *)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @YES };
		NSDictionary *source = @{ (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
		                          (__bridge NSString *)kCVPixelBufferWidthKey: @(w), (__bridge NSString *)kCVPixelBufferHeightKey: @(h),
		                          (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{} };
		VTCompressionSessionRef session = NULL;
		OSStatus s = VTCompressionSessionCreate(NULL, (int32_t)w, (int32_t)h, hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
		                                        (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)source, NULL, emitted, NULL, &session);
		if (s != noErr) {
			fprintf(stderr, "vtencode: VTCompressionSessionCreate: %d\n", (int)s);
			return 1;
		}
		if (kbps)
			VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef) @(kbps * 1000));
		if (gop)
			VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef) @(gop));
		if (noReorder)
			VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
		if (realTime)
			VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
		VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef) @30);
		VTCompressionSessionPrepareToEncodeFrames(session);
		CFBooleanRef usingHw = NULL;
		CFStringRef encoderID = NULL;
		VTSessionCopyProperty(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &usingHw);
		VTSessionCopyProperty(session, kVTCompressionPropertyKey_EncoderID, NULL, &encoderID);
		fprintf(stderr, "vtencode: encoder %s, hardware %s\n", encoderID ? [(__bridge NSString *)encoderID UTF8String] : "?",
		        usingHw == kCFBooleanTrue ? "yes" : "no");

		CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
		const size_t frameBytes = (size_t)w * h * 3 / 2;
		NSMutableData *frame = [NSMutableData dataWithLength:frameBytes];
		const NSTimeInterval began = [NSDate timeIntervalSinceReferenceDate];
		int n = 0;
		for (; n < maxFrames && fread(frame.mutableBytes, 1, frameBytes, in) == frameBytes; n++) {
			CVPixelBufferRef pb = NULL;
			if (pool)
				CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb);
			else
				CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)source, &pb);
			CVPixelBufferLockBaseAddress(pb, 0);
			const uint8_t *src = frame.bytes;
			for (size_t plane = 0; plane < 2; plane++) {
				uint8_t *dst = CVPixelBufferGetBaseAddressOfPlane(pb, plane);
				const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, plane), rows = plane ? h / 2 : h;
				for (size_t y = 0; y < rows; y++, src += w)
					memcpy(dst + y * stride, src, w);
			}
			CVPixelBufferUnlockBaseAddress(pb, 0);
			s = VTCompressionSessionEncodeFrame(session, pb, CMTimeMake(n, 30), CMTimeMake(1, 30), NULL, NULL, NULL);
			CVPixelBufferRelease(pb);
			if (s != noErr) {
				fprintf(stderr, "vtencode: EncodeFrame %d: %d\n", n, (int)s);
				errors++;
				break;
			}
		}
		VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
		const double seconds = [NSDate timeIntervalSinceReferenceDate] - began;
		VTCompressionSessionInvalidate(session);
		CFRelease(session);
		fclose(out);
		fprintf(stderr, "vtencode: %d frames in, %d out (%d key), %zu bytes, %d errors, %.1f fps\n", n, encoded, keyFrames, bytesOut,
		        errors, seconds > 0 ? n / seconds : 0);
		return errors || encoded != n;
	}
}
