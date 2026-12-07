// 2D integer and float data textures through OpenGL on the card, as WebRender (Firefox) draws with them: a vertex attribute and an indexed,
// instanced draw (glDrawElementsInstanced), textures of every signed-integer format (R8I, R16I, R32I, RG8I, RG16I, RG32I, RGBA8I, RGBA16I, RGBA32I),
// RGBA32UI and four float and normalized ones, each filled the three ways Firefox does (glTexImage2D; an empty glTexImage2D and a glTexSubImage2D;
// the same from a pixel buffer) and sampled with texelFetch in a fragment shader that writes green for a match and red for a mismatch, read back.
// The values run from -100 to 99, so a signed format that came out unsigned fails. WebRender's primitive headers are RGBA32I 2D textures; the
// driver's format table had no row for it (MTLPixelFormat 124) and the texture was "unloadable and bound to sampler type (SignedInteger)", then the
// GPU helper died in Apple's GLRTextureResource::getGLViewResource.
//
//   clang -O2 -Wall test/gl-int-texture-probe.c -framework OpenGL -o /tmp/gl-int-texture-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/gl-int-texture-probe
//
// RDNA4_TEST_DRIVER is the driver executable, loaded first by path (nothing has to be installed; without it the installed driver is used).
// Format names after the program name (RGBA32I R8I ...) limit the run to those. Exit 0: every case passed. Exit 2: the setup failed (no accelerated GL 4.1 context, a shader that does not build).
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 512, H = 64, S = 16 };
static int failed, cases;

static GLuint shader(GLenum kind, const char *src) {
	GLuint s = glCreateShader(kind);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) { char log[1024]; glGetShaderInfoLog(s, sizeof log, NULL, log); printf("compile: %s\n%s\n", log, src); exit(2); }
	return s;
}

static const char *kVs = "#version 410\nin vec2 aPos;\nvoid main() {\n  gl_Position = vec4(aPos, 0.0, 1.0);\n}\n";

// value of component c at texel (x, y)
static int value(int x, int y, int c) { return (x * 3 + y * 7 + c * 11) % 200 - 100; }

typedef struct { const char *name; GLenum internal, format, type; int comps, kind; /* 0 int, 1 uint, 2 float */ int bytes; } Format;

static const Format formats[] = {
	{ "RGBA32I",  GL_RGBA32I,  GL_RGBA_INTEGER, GL_INT,          4, 0, 16 },
	{ "RGBA32UI", GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, 4, 1, 16 },
	{ "RGBA16I",  GL_RGBA16I,  GL_RGBA_INTEGER, GL_SHORT,        4, 0, 8 },
	{ "RG32I",    GL_RG32I,    GL_RG_INTEGER,   GL_INT,          2, 0, 8 },
	{ "R32I",     GL_R32I,     GL_RED_INTEGER,  GL_INT,          1, 0, 4 },
	{ "RGBA8I",   GL_RGBA8I,   GL_RGBA_INTEGER, GL_BYTE,         4, 0, 4 },
	{ "RG16I",    GL_RG16I,    GL_RG_INTEGER,   GL_SHORT,        2, 0, 4 },
	{ "RG8I",     GL_RG8I,     GL_RG_INTEGER,   GL_BYTE,         2, 0, 2 },
	{ "R16I",     GL_R16I,     GL_RED_INTEGER,  GL_SHORT,        1, 0, 2 },
	{ "R8I",      GL_R8I,      GL_RED_INTEGER,  GL_BYTE,         1, 0, 1 },
	{ "RGBA32F",  GL_RGBA32F,  GL_RGBA,         GL_FLOAT,        4, 2, 16 },
	{ "RGBA16F",  GL_RGBA16F,  GL_RGBA,         GL_FLOAT,        4, 2, 16 },
	{ "R16F",     GL_R16F,     GL_RED,          GL_FLOAT,        1, 2, 4 },
	{ "R8",       GL_R8,       GL_RED,          GL_UNSIGNED_BYTE,1, 2, 1 },
	{ "RGBA8",    GL_RGBA8,    GL_RGBA,         GL_UNSIGNED_BYTE,4, 2, 4 },
};

static void *pixels(const Format *f) {
	char *p = malloc((size_t)W * H * f->bytes);
	for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
		char *at = p + ((size_t)y * W + x) * f->bytes;
		for (int c = 0; c < f->comps; c++) {
			int v = value(x, y, c);
			switch (f->type) {
				case GL_INT: ((int32_t *)at)[c] = v; break;
				case GL_UNSIGNED_INT: ((uint32_t *)at)[c] = (uint32_t)(v + 100); break;
				case GL_SHORT: ((int16_t *)at)[c] = (int16_t)v; break;
				case GL_BYTE: ((int8_t *)at)[c] = (int8_t)v; break;
				case GL_FLOAT: ((float *)at)[c] = (float)v; break;
				case GL_UNSIGNED_BYTE: ((uint8_t *)at)[c] = (uint8_t)(v + 100); break;
			}
		}
	}
	return p;
}

// fills texture `t` (bound) by `how`: 0 glTexImage2D, 1 an empty glTexImage2D + glTexSubImage2D, 2 empty image + sub image from a pixel buffer
static void fill(const Format *f, int how, void *data) {
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	if (how == 0) {
		glTexImage2D(GL_TEXTURE_2D, 0, f->internal, W, H, 0, f->format, f->type, data);
	} else {
		glTexImage2D(GL_TEXTURE_2D, 0, f->internal, W, H, 0, f->format, f->type, NULL);   /* macOS has no glTexStorage2D (GL 4.1): Firefox allocates this way */
		if (how == 1) {
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, f->format, f->type, data);
		} else {
			GLuint pbo; glGenBuffers(1, &pbo);
			glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
			glBufferData(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)W * H * f->bytes, data, GL_STREAM_DRAW);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, f->format, f->type, NULL);
			glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
			glDeleteBuffers(1, &pbo);
		}
	}
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static GLuint matcher(const Format *f) {
	const char *sampler = f->kind == 0 ? "isampler2D" : f->kind == 1 ? "usampler2D" : "sampler2D";
	const char *vec = f->kind == 0 ? "ivec4" : f->kind == 1 ? "uvec4" : "vec4";
	const int xs[6] = { 0, 1, 7, 100, 311, 511 }, ys[3] = { 0, 3, 63 };
	const int norm = f->type == GL_UNSIGNED_BYTE;
	char fs[8192];
	int at = snprintf(fs, sizeof fs, "#version 410\nuniform %s tex;\nout vec4 colour;\nvoid main() {\n  bool ok = true;\n", sampler);
	// no arrays and no loops: every texel is fetched at constant coordinates, so only the sampling is under test
	for (int i = 0; i < 6; i++) for (int j = 0; j < 3; j++) {
		at += snprintf(fs + at, sizeof fs - at, "  { %s t = %s(texelFetch(tex, ivec2(%d, %d), 0));\n", vec, vec, xs[i], ys[j]);
		for (int c = 0; c < f->comps; c++) {
			const int v = value(xs[i], ys[j], c);
			if (norm) at += snprintf(fs + at, sizeof fs - at, "    if (abs(float(t[%d]) - %.8f) > 0.004) ok = false;\n", c, (v + 100) / 255.0);
			else at += snprintf(fs + at, sizeof fs - at, "    if (abs(float(t[%d]) - %d.0) > 0.01) ok = false;\n", c, f->kind == 1 ? v + 100 : v);
		}
		at += snprintf(fs + at, sizeof fs - at, "  }\n");
	}
	snprintf(fs + at, sizeof fs - at, "  colour = ok ? vec4(0, 1, 0, 1) : vec4(1, 0, 0, 1);\n}\n");
	GLuint p = glCreateProgram();
	glAttachShader(p, shader(GL_VERTEX_SHADER, kVs));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glBindAttribLocation(p, 0, "aPos");
	glLinkProgram(p);
	GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) { char log[1024]; glGetProgramInfoLog(p, sizeof log, NULL, log); printf("link: %s\n%s\n", log, fs); exit(2); }
	return p;
}

int main(int argc, char **argv) {
	setvbuf(stdout, NULL, _IOLBF, 0);   /* a crash in the driver must not take the lines already printed with it */
	const char *driver = getenv("RDNA4_TEST_DRIVER");
	if (driver && !dlopen(driver, RTLD_NOW | RTLD_GLOBAL)) { printf("load: %s\n", dlerror()); return 2; }
	const CGLPixelFormatAttribute a[] = { kCGLPFAAccelerated, kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core, 0 };
	CGLPixelFormatObj pf; GLint n; CGLContextObj ctx;
	if (CGLChoosePixelFormat(a, &pf, &n) || !pf || CGLCreateContext(pf, NULL, &ctx) || CGLSetCurrentContext(ctx)) { printf("no accelerated GL context\n"); return 2; }

	GLuint vao; glGenVertexArrays(1, &vao); glBindVertexArray(vao);
	// a quad over the target from a vertex buffer and an index buffer, drawn instanced, as WebRender draws (glDrawElementsInstanced)
	const float quad[8] = { -1, -1, 1, -1, 1, 1, -1, 1 };
	const uint16_t idx[6] = { 0, 1, 2, 0, 2, 3 };
	GLuint vbo, ebo;
	glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo); glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
	glGenBuffers(1, &ebo); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof idx, idx, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
	GLuint fbo, out;
	glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glGenTextures(1, &out); glBindTexture(GL_TEXTURE_2D, out);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, S, S, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
	glViewport(0, 0, S, S);

	const char *how[] = { "glTexImage2D", "empty image + sub image", "empty image + sub image from a buffer" };
	for (size_t i = 0; i < sizeof formats / sizeof *formats; i++) {
		const Format *f = &formats[i];
		int wanted = argc < 2;   /* format names on the command line limit the run to those */
		for (int a = 1; a < argc; a++) wanted |= !strcmp(argv[a], f->name);
		if (!wanted) continue;
		void *data = pixels(f);
		GLuint prog = matcher(f);
		for (int h = 0; h < 3; h++) {
			GLuint tex; glGenTextures(1, &tex);
			glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, tex);
			fill(f, h, data);
			glBindFramebuffer(GL_FRAMEBUFFER, fbo);
			glClearColor(0, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
			glUseProgram(prog);
			glUniform1i(glGetUniformLocation(prog, "tex"), 0);
			glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 0, 1);
			uint8_t px[4] = { 0 };
			glReadPixels(S / 2, S / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
			const GLenum err = glGetError();
			const int ok = px[1] == 255 && px[0] == 0 && err == GL_NO_ERROR;
			printf("%s %-8s %-34s pixel %3d %3d %3d%s\n", ok ? "ok  " : "FAIL", f->name, how[h], px[0], px[1], px[2], err ? " (GL error)" : "");
			failed += !ok;
			cases++;
			glDeleteTextures(1, &tex);
		}
		free(data);
	}
	printf("integer and float data textures: %s (%d of %d failed)\n", failed ? "FAIL" : "PASS", failed, cases);
	return failed != 0;
}
