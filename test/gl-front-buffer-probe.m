// A GL view in a window, resized through several widths, as a game's window is. A flushed frame goes into AppKit's front buffer (an
// IOSurface of an NSIOSurfacePool), made with the row rounded to 64 bytes; the card walks rows of a multiple of 128 only, and at other
// widths (2241, 3440) the driver draws a copy and writes the whole frame back with the CPU at every flush. At each width: the front
// buffer's bytes a row, and a pattern of 64 pixel cells read back from the window as the window server composited it, so rows of the
// wrong length show. Frames a second are printed and are not part of the result. A window is shown for about 15 s.
//
//   clang -O2 -Wall -fobjc-arc test/gl-front-buffer-probe.m -framework Cocoa -framework OpenGL -framework IOSurface -framework QuartzCore \
//       -o /tmp/gl-front-buffer-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/gl-front-buffer-probe [seconds a width, 1]
//
// RDNA4_TEST_DRIVER is the driver executable, loaded first by path (nothing has to be installed; without it the installed driver is used).
// Exit 0: at every width the rows are a multiple of 128 bytes and the window shows the pattern. Exit 2: the setup failed.
#define GL_SILENCE_DEPRECATION
#import <Cocoa/Cocoa.h>
#import <OpenGL/gl3.h>
#import <OpenGL/OpenGL.h>
#include <math.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <unistd.h>

static size_t lastPitch, lastWidth;
static id (*realNext)(id, SEL);
static id next(id self, SEL _cmd) {
	id s = realNext(self, _cmd);
	if (s) lastPitch = IOSurfaceGetBytesPerRow((__bridge IOSurfaceRef)s), lastWidth = IOSurfaceGetWidth((__bridge IOSurfaceRef)s);
	return s;
}
static void pump(void) {
	NSEvent *e;
	while ((e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:nil inMode:NSDefaultRunLoopMode dequeue:YES])) [NSApp sendEvent:e];
}
static int cell(int i, int j, int seed) { return (i * 5 + j * 3 + seed) % 8; }

int main(int argc, char **argv) {
	const char *driver = getenv("RDNA4_TEST_DRIVER");
	if (driver && !dlopen(driver, RTLD_NOW | RTLD_GLOBAL)) { printf("load: %s\n", dlerror()); return 2; }
	@autoreleasepool {
		const double seconds = argc > 1 ? atof(argv[1]) : 1;
		const int widths[] = { 2241, 2240, 1680, 855, 3440, 1281, 801, 2241 }, h = 900;
		[NSApplication sharedApplication];
		[NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
		[NSApp finishLaunching];
		NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 40, widths[0], h) styleMask:NSWindowStyleMaskTitled
		                                                 backing:NSBackingStoreBuffered defer:NO];
		window.title = @"driver test window";
		NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, widths[0], h)];
		window.contentView = view;
		const NSOpenGLPixelFormatAttribute a[] = { NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion4_1Core, NSOpenGLPFADoubleBuffer,
		                                           NSOpenGLPFAAccelerated, NSOpenGLPFAColorSize, 24, 0 };
		NSOpenGLContext *context = [[NSOpenGLContext alloc] initWithFormat:[[NSOpenGLPixelFormat alloc] initWithAttributes:a] shareContext:nil];
		[window orderFrontRegardless];
		context.view = view;
		[context makeCurrentContext];
		const GLint noSync = 0;
		[context setValues:&noSync forParameter:NSOpenGLContextParameterSwapInterval];
		Method m = class_getInstanceMethod(NSClassFromString(@"NSIOSurfacePool"), NSSelectorFromString(@"nextUnusedSurface"));
		if (m) realNext = (void *)method_setImplementation(m, (IMP)next);
		if (!realNext) { printf("AppKit has no NSIOSurfacePool to look at\n"); return 2; }
		printf("driver classes from: %s\n", class_getImageName(NSClassFromString(@"RDNA4GLDrawable")));
		CGImageRef (*capture)(CGRect, uint32_t, uint32_t, uint32_t) = dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");
		int bad = 0;
		for (int n = 0; n < (int)(sizeof widths / sizeof *widths); n++) {
			const int w = widths[n];
			[window setContentSize:NSMakeSize(w, h)];
			view.frame = NSMakeRect(0, 0, w, h);
			[context update];
			pump();
			// The screenshot uses points. GL viewport and scissor rectangles use backing pixels.
			GLint backing[2] = { 0, 0 };
			CGLGetParameter(context.CGLContextObj, kCGLCPSurfaceBackingSize, backing);
			const int scale = MAX(1, (int)lround(window.backingScaleFactor));
			const int bw = backing[0] > 0 ? backing[0] : w * scale;
			const int bh = backing[1] > 0 ? backing[1] : h * scale;
			glViewport(0, 0, bw, bh);
			NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
			int frames = 0;
			while (end.timeIntervalSinceNow > 0) @autoreleasepool {
				pump();
				glClearColor((frames % 120) / 120.0f, 0.3f, 0.5f, 1);
				glClear(GL_COLOR_BUFFER_BIT);
				[context flushBuffer];
				frames++;
			}
			for (int again = 0; again < 4; again++) @autoreleasepool {   // the pattern that stays
				glEnable(GL_SCISSOR_TEST);
				for (int j = 0; j * 64 < h; j++)
					for (int i = 0; i * 64 < w; i++) {
						const int v = cell(i, j, n);
						const int sx0 = (i * 64 * bw) / w, sy0 = (j * 64 * bh) / h;
						const int sx1 = ((i * 64 + 64) * bw) / w, sy1 = ((j * 64 + 64) * bh) / h;
						glScissor(sx0, sy0, sx1 - sx0, sy1 - sy0);
						glClearColor(v & 1 ? .86f : .12f, v & 2 ? .86f : .12f, v & 4 ? .86f : .12f, 1);
						glClear(GL_COLOR_BUFFER_BIT);
					}
				glDisable(GL_SCISSOR_TEST);
				[context flushBuffer];
				pump();
				usleep(100000);
			}
			[CATransaction flush];
			pump();
			usleep(500000);
			int cells = 0, wrong = -1;
			CGImageRef shot = capture ? capture(CGRectNull, 1 << 3, (uint32_t)window.windowNumber, 1 << 0 | 1 << 4) : NULL;
			size_t sw = 0, sh = 0;
			if (shot) {
				sw = CGImageGetWidth(shot), sh = CGImageGetHeight(shot);
				uint8_t *px = calloc(sw * sh, 4);
				CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
				CGContextRef c = CGBitmapContextCreate(px, sw, sh, 8, sw * 4, srgb, (uint32_t)kCGImageAlphaPremultipliedLast);
				CGContextDrawImage(c, CGRectMake(0, 0, sw, sh), shot);
				wrong = 0;
				for (int j = 0; j * 64 + 32 < h - 16; j++)
					for (int i = 0; i * 64 + 32 < w - 16 && (size_t)(i * 64 + 32) < sw; i++) {
						if (j == 0 && (i == 0 || (i + 1) * 64 + 32 >= w - 16)) continue;   // (the rounded corners)
						const uint8_t *p = px + ((sh - 1 - (j * 64 + 32)) * sw + i * 64 + 32) * 4;
						const int v = cell(i, j, n);
						cells++;
						if ((p[0] > 128) != !!(v & 1) || (p[1] > 128) != !!(v & 2) || (p[2] > 128) != !!(v & 4)) wrong++;
					}
				CGContextRelease(c);
				CGColorSpaceRelease(srgb);
				CGImageRelease(shot);
				free(px);
			}
			const int ok = wrong == 0 && cells > 0 && lastPitch && !(lastPitch % 128);
			bad += !ok;
			printf("%s width %4d: front buffer %zu wide, %zu bytes a row%s; %6.0f frames a second; window picture %zux%zu, %d of %d cells wrong\n",
			       ok ? "PASS" : "FAIL", w, lastWidth, lastPitch, lastPitch % 128 ? " (not a multiple of 128)" : "", frames / seconds, sw, sh, wrong, cells);
			fflush(stdout);
		}
		const GLenum error = glGetError();
		printf("GL error 0x%x; %s\n", error, bad || error ? "FAIL" : "pass");
		return bad || error;
	}
}
