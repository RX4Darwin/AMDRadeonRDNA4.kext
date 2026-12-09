// Clearing an R11F_G11F_B10F target (MTLPixelFormatRG11B10Float) through OpenGL on the card: shader packs keep their colour buffers in it, and
// Minecraft with Iris cleared its fog colour to black. Eight colours, some out of the format's range, are cleared into a small target and a
// screen-sized one and read back as floats from two corners. The driver had no clear value for the format, so a clear it did on the CPU (the
// small target here) came out zero.
//
//   clang -O2 -Wall test/gl-rg11b10-clear-probe.c -framework OpenGL -o /tmp/gl-rg11b10-clear-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/gl-rg11b10-clear-probe
//
// RDNA4_TEST_DRIVER is the driver executable, loaded first by path (nothing has to be installed; without it the installed driver is used).
// Exit 0: every case passed. Exit 2: the setup failed (no accelerated GL 4.1 context).
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>

int main(void) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	const char *driver = getenv("RDNA4_TEST_DRIVER");
	if (driver && !dlopen(driver, RTLD_NOW | RTLD_GLOBAL)) { printf("load: %s\n", dlerror()); return 2; }
	const CGLPixelFormatAttribute a[] = { kCGLPFAAccelerated, kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core, 0 };
	CGLPixelFormatObj pf; GLint n; CGLContextObj ctx;
	if (CGLChoosePixelFormat(a, &pf, &n) || !pf || CGLCreateContext(pf, NULL, &ctx) || CGLSetCurrentContext(ctx)) { printf("no accelerated GL context\n"); return 2; }
	const float colours[][3] = {{0.355847f, 0.400079f, 0.569197f}, {0, 0, 0}, {1, 1, 1}, {0.5f, 2.0f, 100.0f}, {0.001f, 0.00002f, 0.00003f},
	                            {65000.0f, 1e9f, 1e9f}, {-1.0f, 0.75f, -0.5f}, {0.9999f, 0.0000610f, 31.9f}};
	const float limit[3] = {65024.0f, 65024.0f, 64512.0f};
	int failed = 0;
	for (int s = 0; s < 2; s++) {
		const int w = s ? 3440 : 64, h = s ? 1440 : 64;
		GLuint fbo, tex;
		glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R11F_G11F_B10F, w, h, 0, GL_RGB, GL_FLOAT, NULL);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("FAIL incomplete\n"); return 1; }
		for (unsigned i = 0; i < sizeof colours / sizeof colours[0]; i++) {
			glClearColor(colours[i][0], colours[i][1], colours[i][2], 1);
			glClear(GL_COLOR_BUFFER_BIT);
			float got[2][3] = {{-1}};
			glReadPixels(1, 1, 1, 1, GL_RGB, GL_FLOAT, got[0]);
			glReadPixels(w - 2, h - 2, 1, 1, GL_RGB, GL_FLOAT, got[1]);
			const GLenum err = glGetError();
			int bad = !!err;
			for (int p = 0; p < 2; p++)
				for (int c = 0; c < 3; c++) {
					const float want = fminf(fmaxf(colours[i][c], 0), limit[c]);   // (the format's own clamps)
					const float room = fmaxf(want / (c < 2 ? 64 : 32), c < 2 ? 1.0f / (1 << 20) : 1.0f / (1 << 19));
					bad += fabsf(got[p][c] - want) > room;
				}
			printf("%s %4dx%-4d cleared to %g %g %g: read %g %g %g, GL error 0x%x\n", bad ? "FAIL" : "PASS", w, h, colours[i][0], colours[i][1], colours[i][2], got[0][0], got[0][1], got[0][2], err);
			failed += !!bad;
		}
		glDeleteFramebuffers(1, &fbo); glDeleteTextures(1, &tex);
	}
	printf("%d failed\n", failed);
	return failed ? 1 : 0;
}
