// Signed normalized render targets through OpenGL on the card, as a shader pack uses one for normals (Minecraft with Iris: RGBA8 snorm the
// screen's size). Each of the six formats (R8, RG8, RGBA8, R16, RG16, RGBA16 snorm) is attached to a framebuffer, cleared to a colour with
// negative parts, drawn over on its left half, read back, and sampled into a float target. Without a row in the driver's format tables the
// framebuffer is incomplete (GL_FRAMEBUFFER_UNSUPPORTED) and the texture samples as zero.
//
//   clang -O2 -Wall test/gl-snorm-probe.c -framework OpenGL -o /tmp/gl-snorm-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/gl-snorm-probe
//
// RDNA4_TEST_DRIVER is the driver executable, loaded first by path (nothing has to be installed; without it the installed driver is used).
// Exit 0: every format passed. Exit 2: the setup failed (no accelerated GL context, a program that does not link).
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef GL_R16_SNORM
#define GL_R16_SNORM 0x8F98
#define GL_RG16_SNORM 0x8F99
#define GL_RGBA16_SNORM 0x8F9B
#endif

static GLuint program(const char *fs) {
	const char *vs = "#version 150\nin float zero;\nvoid main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, zero, 1.0); }\n";
	const char *src[2] = { vs, fs };
	GLuint p = glCreateProgram();
	for (int i = 0; i < 2; i++) {
		GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
		glShaderSource(s, 1, &src[i], NULL); glCompileShader(s); glAttachShader(p, s);
	}
	glLinkProgram(p);
	GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) { printf("link failed\n"); exit(2); }
	return p;
}

static int close4(const float *got, const float *want, int channels, float slack) {
	for (int c = 0; c < channels; c++)
		if (fabsf(got[c] - want[c]) > slack)
			return 0;
	return 1;
}

int main(void) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	const char *driver = getenv("RDNA4_TEST_DRIVER");
	if (driver && !dlopen(driver, RTLD_NOW | RTLD_GLOBAL)) { printf("load: %s\n", dlerror()); return 2; }
	const CGLPixelFormatAttribute a[] = { kCGLPFAAccelerated, kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core, 0 };
	CGLPixelFormatObj pf; GLint n; CGLContextObj ctx;
	if (CGLChoosePixelFormat(a, &pf, &n) || !pf || CGLCreateContext(pf, NULL, &ctx) || CGLSetCurrentContext(ctx)) { printf("no accelerated GL context\n"); return 2; }
	GLuint vao, vb; static const float zeros[3];
	glGenVertexArrays(1, &vao); glBindVertexArray(vao);
	glGenBuffers(1, &vb); glBindBuffer(GL_ARRAY_BUFFER, vb); glBufferData(GL_ARRAY_BUFFER, sizeof zeros, zeros, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0); glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, 0, 0);
	const GLuint write = program("#version 150\nout vec4 o;\nvoid main() { o = vec4(0.75, -0.75, 0.5, -0.25); }\n");
	const GLuint read = program("#version 150\nuniform sampler2D t;\nout vec4 o;\nvoid main() { o = texelFetch(t, ivec2(gl_FragCoord.xy), 0); }\n");
	static const struct { const char *name; GLenum f; int channels, bits; } fm[] = {
		{ "R8_SNORM", GL_R8_SNORM, 1, 8 }, { "RG8_SNORM", GL_RG8_SNORM, 2, 8 }, { "RGBA8_SNORM", GL_RGBA8_SNORM, 4, 8 },
		{ "R16_SNORM", GL_R16_SNORM, 1, 16 }, { "RG16_SNORM", GL_RG16_SNORM, 2, 16 }, { "RGBA16_SNORM", GL_RGBA16_SNORM, 4, 16 } };
	enum { W = 512, H = 256 };
	int failed = 0;
	for (unsigned k = 0; k < sizeof fm / sizeof fm[0]; k++) {
		GLuint tex, fbo, ftex, ffbo;
		glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
		glTexImage2D(GL_TEXTURE_2D, 0, fm[k].f, W, H, 0, GL_RGBA, GL_FLOAT, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
		const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		glViewport(0, 0, W, H);
		const float cleared[4] = { -0.5f, 0.25f, -1.0f, 1.0f }, drawn[4] = { 0.75f, -0.75f, 0.5f, -0.25f };
		glClearColor(cleared[0], cleared[1], cleared[2], cleared[3]); glClear(GL_COLOR_BUFFER_BIT);
		glEnable(GL_SCISSOR_TEST); glScissor(0, 0, W / 2, H);
		glUseProgram(write); glDrawArrays(GL_TRIANGLES, 0, 3);
		glDisable(GL_SCISSOR_TEST);
		float l[4] = { 9, 9, 9, 9 }, r[4] = { 9, 9, 9, 9 }, s[4] = { 9, 9, 9, 9 }, s2[4] = { 9, 9, 9, 9 };
		glReadPixels(10, 10, 1, 1, GL_RGBA, GL_FLOAT, l);
		glReadPixels(W - 10, H - 10, 1, 1, GL_RGBA, GL_FLOAT, r);
		glGenTextures(1, &ftex); glBindTexture(GL_TEXTURE_2D, ftex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, W, H, 0, GL_RGBA, GL_FLOAT, NULL);
		glGenFramebuffers(1, &ffbo); glBindFramebuffer(GL_FRAMEBUFFER, ffbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ftex, 0);
		glBindTexture(GL_TEXTURE_2D, tex); glUseProgram(read); glUniform1i(glGetUniformLocation(read, "t"), 0);
		glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT); glDrawArrays(GL_TRIANGLES, 0, 3);
		glReadPixels(10, 10, 1, 1, GL_RGBA, GL_FLOAT, s);
		glReadPixels(W - 10, H - 10, 1, 1, GL_RGBA, GL_FLOAT, s2);
		const GLenum err = glGetError();
		const float slack = fm[k].bits == 8 ? 1.5f / 127 : 3.0f / 32767;
		const int ok = status == GL_FRAMEBUFFER_COMPLETE && !err && close4(l, drawn, fm[k].channels, slack) && close4(r, cleared, fm[k].channels, slack) &&
		               close4(s, drawn, fm[k].channels, slack) && close4(s2, cleared, fm[k].channels, slack);
		printf("%s %-13s fbo 0x%x error 0x%x\n   drawn   read %6.3f %6.3f %6.3f %6.3f  sampled %6.3f %6.3f %6.3f %6.3f\n   cleared read %6.3f %6.3f %6.3f %6.3f  sampled %6.3f %6.3f %6.3f %6.3f\n",
		       ok ? "PASS" : "FAIL", fm[k].name, status, err, l[0], l[1], l[2], l[3], s[0], s[1], s[2], s[3], r[0], r[1], r[2], r[3], s2[0], s2[1], s2[2], s2[3]);
		failed += !ok;
		glDeleteFramebuffers(1, &fbo); glDeleteFramebuffers(1, &ffbo); glDeleteTextures(1, &tex); glDeleteTextures(1, &ftex);
	}
	printf("%d failed\n", failed);
	return failed ? 1 : 0;
}
