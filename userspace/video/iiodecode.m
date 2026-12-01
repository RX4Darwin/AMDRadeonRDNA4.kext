// iiodecode: decode an image through ImageIO (as Preview, Finder and Safari do) and report how long it took and which pixel
// format came back, to see whether ImageIO's hardware path (CMPhoto, then VideoToolbox) reaches the driver's decoders
// (docs/jpeg-plan.md, step 2). With RDNA4_VT_PLUGIN=<plug-in binary> the driver's decoders are registered in this process first,
// as the Metal driver does in every process that makes its device; IIO_use_hw_decoder=1 is ImageIO's own switch for its hardware
// path. Each decode is CGImageSourceCreateImageAtIndex with kCGImageSourceShouldCacheImmediately; with "hw" also with ImageIO's
// private kCGImageSourceUseHardwareAcceleration set.
//
//   clang -fobjc-arc -framework ImageIO -framework CoreGraphics -framework Foundation -o iiodecode iiodecode.m
//   [RDNA4_VT_PLUGIN=...] [IIO_use_hw_decoder=1] iiodecode image.jpg [count] [hw|cpu] [out.rgba]
// With out.rgba the first decode's pixels are written there, drawn as 8-bit RGBA (sRGB) rows, to compare two decodes.
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include <dlfcn.h>

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: iiodecode image [count]\n");
		return 2;
	}
	const char *plugin = getenv("RDNA4_VT_PLUGIN");
	if (plugin) {
		void *lib = dlopen(plugin, RTLD_NOW);
		OSStatus (*registerDecoders)(void) = lib ? dlsym(lib, "RDNA4RegisterVideoDecoders") : NULL;
		fprintf(stderr, "iiodecode: plug-in %s: %s\n", plugin, registerDecoders ? (registerDecoders() ? "registration failed" : "registered") : dlerror());
	}
	const int count = argc > 2 ? atoi(argv[2]) : 1;
	NSData *file = [NSData dataWithContentsOfFile:@(argv[1])];
	if (!file)
		return 2;
	const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
	for (int i = 0; i < count; i++) {
		CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)file, NULL);
		NSMutableDictionary *options = [@{ (id)kCGImageSourceShouldCacheImmediately : @YES } mutableCopy];
		const CFStringRef *useHw = argc > 3 && !strcmp(argv[3], "hw") ? dlsym(RTLD_DEFAULT, "kCGImageSourceUseHardwareAcceleration") : NULL;
		if (useHw)
			options[(__bridge id)*useHw] = @YES;
		CGImageRef image = source ? CGImageSourceCreateImageAtIndex(source, 0, (__bridge CFDictionaryRef)options) : NULL;
		if (!image) {
			fprintf(stderr, "iiodecode: not decoded\n");
			return 1;
		}
		if (!i)
			fprintf(stderr, "iiodecode: %zux%zu, %zu bits a pixel, %s\n", CGImageGetWidth(image), CGImageGetHeight(image),
			        CGImageGetBitsPerPixel(image), CGImageGetUTType(image) ? [(__bridge NSString *)CGImageGetUTType(image) UTF8String] : "?");
		if (!i && argc > 4) {
			const size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
			NSMutableData *pixels = [NSMutableData dataWithLength:w * h * 4];
			CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
			CGContextRef cg = CGBitmapContextCreate(pixels.mutableBytes, w, h, 8, w * 4, srgb, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
			CGContextDrawImage(cg, CGRectMake(0, 0, w, h), image);
			CGContextRelease(cg);
			CGColorSpaceRelease(srgb);
			if (![pixels writeToFile:@(argv[4]) atomically:NO])
				fprintf(stderr, "iiodecode: %s not written\n", argv[4]);
		}
		CGImageRelease(image);
		CFRelease(source);
	}
	fprintf(stderr, "iiodecode: %d decodes, %.2f ms each\n", count, (CFAbsoluteTimeGetCurrent() - t0) * 1000 / count);
	return 0;
}
