// Draws that sample at explicit LODs through OpenGL on the card, whose level tables the driver keeps in each draw's table page. Thousands of
// draws (more than the driver has pages, so each is used again) switch between programs that read different texture units, and between
// textures of 1 to 7 levels or none on each unit. Every draw has its own tile and its colour is worked out here. Then the CPU's time per
// draw, with explicit and with implicit LODs (not part of the result; other work on the machine changes it, run it again). GL puts a black
// texture of its own on a unit with none, so a page that keeps an earlier draw's texture does not show here: test/level-table-probe.m does.
//
//   clang -O2 -Wall test/gl-level-table-probe.c -framework OpenGL -o /tmp/gl-level-table-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/gl-level-table-probe
//
// RDNA4_TEST_DRIVER is the driver executable, loaded first by path (nothing has to be installed; without it the installed driver is used).
// Program 7 (textureGrad) is not part of the result: the driver gives it level 0, before and after. The hash is of every pixel read back, so
// two drivers that draw alike print the same one. The vertex shaders read one attribute they have no use for: a program without any gets
// no textures from the driver without #85. Exit 0: every other draw is right. Exit 2: the setup failed.
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <time.h>

enum { TILE = 8, COLS = 64, TILES = COLS * COLS, SIDE = TILE * COLS, TEX = 12, UNITS = 10, PROGRAMS = 8, ROUNDS = 4 };
static const int levelsOf[TEX] = { 7, 7, 7, 3, 7, 1, 7, 2, 7, 5, 7, 4 };

static uint32_t seed = 12345;
static uint32_t rnd(uint32_t n) { seed = seed * 1103515245u + 12345u; return (seed >> 16) % n; }

static GLuint shader(GLenum kind, const char *src) {
	GLuint s = glCreateShader(kind);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) { char log[2048]; glGetShaderInfoLog(s, sizeof log, NULL, log); printf("compile: %s\n%s\n", log, src); exit(2); }
	return s;
}

static GLuint program(const char *vsBody, const char *fsBody) {
	char vs[2048], fs[4096];
	snprintf(vs, sizeof vs, "#version 410\nin float zero;\nuniform float lod, lod2;\nout vec4 fromVertex;\n%s\n", vsBody);
	snprintf(fs, sizeof fs, "#version 410\nuniform float lod, lod2;\nin vec4 fromVertex;\nout vec4 o;\n%s\n", fsBody);
	GLuint p = glCreateProgram();
	glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glLinkProgram(p);
	GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) { char log[2048]; glGetProgramInfoLog(p, sizeof log, NULL, log); printf("link: %s\n", log); exit(2); }
	return p;
}

#define CORNER "vec2 corner() { return vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0) + zero; }\n"
#define PLAIN_VS CORNER "void main() { fromVertex = vec4(0.0); gl_Position = vec4(corner(), 0.0, 1.0); }"

static void unit(GLuint p, const char *name, int u) {
	glUseProgram(p);
	const GLint at = glGetUniformLocation(p, name);
	if (at >= 0)
		glUniform1i(at, u);
}

// what unit u gives at level L: the bound texture's (its last level past it), black without one
static void sample(const int *bound, int u, int L, double *rgb) {
	const int t = bound[u];
	if (t < 0) { rgb[0] = rgb[1] = rgb[2] = 0; return; }
	const int l = L < levelsOf[t] ? L : levelsOf[t] - 1;
	rgb[0] = 20 * t + 10, rgb[1] = 30 * l + 20, rgb[2] = 200 - 10 * t;
}

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(void) {
	const char *driver = getenv("RDNA4_TEST_DRIVER");
	if (driver && !dlopen(driver, RTLD_NOW | RTLD_GLOBAL)) { printf("load: %s\n", dlerror()); return 2; }
	const CGLPixelFormatAttribute a[] = { kCGLPFAAccelerated, kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core, 0 };
	CGLPixelFormatObj pf; GLint n; CGLContextObj ctx;
	if (CGLChoosePixelFormat(a, &pf, &n) || !pf || CGLCreateContext(pf, NULL, &ctx) || CGLSetCurrentContext(ctx)) { printf("no accelerated GL context\n"); return 2; }

	GLuint p[PROGRAMS];
	// 0: eight fragment textures, one picked
	p[0] = program(PLAIN_VS,
		"uniform sampler2D s0, s1, s2, s3, s4, s5, s6, s7; uniform int pick;\n"
		"void main() { vec2 c = vec2(0.5);\n"
		"  vec4 v[8] = vec4[8](textureLod(s0, c, lod), textureLod(s1, c, lod), textureLod(s2, c, lod), textureLod(s3, c, lod),\n"
		"                      textureLod(s4, c, lod), textureLod(s5, c, lod), textureLod(s6, c, lod), textureLod(s7, c, lod));\n"
		"  o = vec4(v[pick].rgb, 1.0); }");
	// 1: one texture, on unit 3
	p[1] = program(PLAIN_VS, "uniform sampler2D a; void main() { o = vec4(textureLod(a, vec2(0.5), lod).rgb, 1.0); }");
	// 2: units 1 and 6
	p[2] = program(PLAIN_VS, "uniform sampler2D a, b; void main() { o = vec4((textureLod(a, vec2(0.5), lod).rgb + textureLod(b, vec2(0.5), lod2).rgb) * 0.5, 1.0); }");
	// 3: two vertex textures, units 8 and 9
	p[3] = program(CORNER "uniform sampler2D va, vb; void main() { fromVertex = (textureLod(va, vec2(0.5), lod) + textureLod(vb, vec2(0.5), lod2)) * 0.5; gl_Position = vec4(corner(), 0.0, 1.0); }",
		"void main() { o = vec4(fromVertex.rgb, 1.0); }");
	// 4: one vertex texture (unit 9) and one fragment texture (unit 0)
	p[4] = program(CORNER "uniform sampler2D va; void main() { fromVertex = textureLod(va, vec2(0.5), lod); gl_Position = vec4(corner(), 0.0, 1.0); }",
		"uniform sampler2D a; void main() { o = vec4((fromVertex.rgb + textureLod(a, vec2(0.5), lod2).rgb) * 0.5, 1.0); }");
	// 5: no textures, no explicit LOD
	p[5] = program(PLAIN_VS, "uniform vec3 colour; void main() { o = vec4(colour, 1.0); }");
	// 6: an implicit LOD (constant coordinates: level 0), unit 2
	p[6] = program(PLAIN_VS, "uniform sampler2D a; void main() { o = vec4(texture(a, vec2(0.5)).rgb, 1.0); }");
	// 7: gradients that give level lod, unit 5
	p[7] = program(PLAIN_VS, "uniform sampler2D a; void main() { float g = exp2(lod) / 64.0; o = vec4(textureGrad(a, vec2(0.5), vec2(g, 0.0), vec2(0.0, g)).rgb, 1.0); }");
	const char *names0[8] = { "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7" };
	for (int i = 0; i < 8; i++)
		unit(p[0], names0[i], i);
	unit(p[1], "a", 3); unit(p[2], "a", 1); unit(p[2], "b", 6); unit(p[3], "va", 8); unit(p[3], "vb", 9);
	unit(p[4], "va", 9); unit(p[4], "a", 0); unit(p[6], "a", 2); unit(p[7], "a", 5);

	GLuint vao, fbo, colour, tex[TEX], elements;
	glGenVertexArrays(1, &vao); glBindVertexArray(vao);
	const unsigned char three[3] = { 0, 1, 2 };
	glGenBuffers(1, &elements); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, elements);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof three, three, GL_STATIC_DRAW);
	glGenTextures(TEX, tex);
	for (int t = 0; t < TEX; t++) {
		glBindTexture(GL_TEXTURE_2D, tex[t]);
		for (int l = 0; l < levelsOf[t]; l++) {
			const int side = 64 >> l;
			unsigned char *px = malloc((size_t)side * side * 4);
			for (int i = 0; i < side * side; i++)
				px[4 * i] = 20 * t + 10, px[4 * i + 1] = 30 * l + 20, px[4 * i + 2] = 200 - 10 * t, px[4 * i + 3] = 255;
			glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA8, side, side, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
			free(px);
		}
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, levelsOf[t] - 1);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	}
	glGenTextures(1, &colour); glBindTexture(GL_TEXTURE_2D, colour);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SIDE, SIDE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colour, 0);
	glBindTexture(GL_TEXTURE_2D, 0);

	static double want[TILES][3];
	static int which[TILES];
	static unsigned char got[SIDE * SIDE * 4];
	int wrong = 0, checked = 0, perProgram[PROGRAMS] = { 0 };
	uint64_t hash = 1469598103934665603ull;   // of every pixel read back: two drivers that draw alike print the same
	for (int round = 0; round < ROUNDS; round++) {
		int bound[UNITS];
		for (int u = 0; u < UNITS; u++) {
			bound[u] = u % TEX;
			glActiveTexture(GL_TEXTURE0 + u); glBindTexture(GL_TEXTURE_2D, tex[u % TEX]);
		}
		glViewport(0, 0, SIDE, SIDE);
		glClearColor(1, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);
		for (int d = 0; d < TILES; d++) {
			// runs of one program now and then, so a slot's next user differs from its last in every way
			const int k = (int)rnd(PROGRAMS);
			for (int changes = (int)rnd(4); changes; changes--) {
				const int u = (int)rnd(UNITS), t = rnd(16) ? (int)rnd(TEX) : -1;
				bound[u] = t;
				glActiveTexture(GL_TEXTURE0 + u); glBindTexture(GL_TEXTURE_2D, t < 0 ? 0 : tex[t]);
			}
			const int lod = (int)rnd(7), lod2 = (int)rnd(7), pick = (int)rnd(8);
			glUseProgram(p[k]);
			glUniform1f(glGetUniformLocation(p[k], "lod"), (float)lod);
			glUniform1f(glGetUniformLocation(p[k], "lod2"), (float)lod2);
			double x[3] = { 0 }, y[3] = { 0 };
			switch (k) {
			case 0: glUniform1i(glGetUniformLocation(p[k], "pick"), pick); sample(bound, pick, lod, x); break;
			case 1: sample(bound, 3, lod, x); break;
			case 2: sample(bound, 1, lod, x); sample(bound, 6, lod2, y); for (int c = 0; c < 3; c++) x[c] = (x[c] + y[c]) / 2; break;
			case 3: sample(bound, 8, lod, x); sample(bound, 9, lod2, y); for (int c = 0; c < 3; c++) x[c] = (x[c] + y[c]) / 2; break;
			case 4: sample(bound, 9, lod, x); sample(bound, 0, lod2, y); for (int c = 0; c < 3; c++) x[c] = (x[c] + y[c]) / 2; break;
			case 5: x[0] = 51, x[1] = 102, x[2] = 153; glUniform3f(glGetUniformLocation(p[k], "colour"), 0.2f, 0.4f, 0.6f); break;
			case 6: sample(bound, 2, 0, x); break;
			case 7: sample(bound, 5, lod, x); break;
			}
			memcpy(want[d], x, sizeof x);
			which[d] = k;
			glViewport(d % COLS * TILE, d / COLS * TILE, TILE, TILE);
			if (rnd(16))
				glDrawArrays(GL_TRIANGLES, 0, 3);
			else
				glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_BYTE, 0);
		}
		glReadPixels(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, got);
		for (size_t i = 0; i < sizeof got; i++)
			hash = (hash ^ got[i]) * 1099511628211ull;
		for (int d = 0; d < TILES; d++, checked++) {
			const unsigned char *px = got + 4 * ((d / COLS * TILE + 4) * SIDE + d % COLS * TILE + 4);
			if (abs(px[0] - (int)want[d][0]) > 2 || abs(px[1] - (int)want[d][1]) > 2 || abs(px[2] - (int)want[d][2]) > 2) {
				perProgram[which[d]]++;
				// (program 7: see above)
				if (which[d] != 7 && wrong++ < 8)
					printf("FAIL round %d draw %d program %d: %d,%d,%d wanted %.0f,%.0f,%.0f\n", round, d, which[d], px[0], px[1], px[2], want[d][0],
					       want[d][1], want[d][2]);
			}
		}
	}
	printf("pixels: %d of %d draws wrong outside program 7, hash %016llx (wrong by program:", wrong, checked, hash);
	for (int k = 0; k < PROGRAMS; k++)
		printf(" %d", perProgram[k]);
	printf("), GL error 0x%x\n", glGetError());

	// Speed: many small draws, so the CPU's work per draw decides. As a shader pack's terrain: explicit LODs in four fragment textures and
	// one in the vertex stage; beside it the same with implicit LODs.
	GLuint fast[2];
	fast[0] = program(CORNER "uniform sampler2D va; uniform vec2 at; void main() { fromVertex = textureLod(va, vec2(0.5), 0.0); gl_Position = vec4(corner() * 0.01 + at, 0.0, 1.0); }",
		"uniform sampler2D a, b, c, d; void main() { o = fromVertex + textureLod(a, vec2(0.5), lod) + textureLod(b, vec2(0.5), lod) + textureLod(c, vec2(0.5), lod) + textureLod(d, vec2(0.5), lod); }");
	fast[1] = program(CORNER "uniform sampler2D va; uniform vec2 at; void main() { fromVertex = vec4(0.1); gl_Position = vec4(corner() * 0.01 + at, 0.0, 1.0); }",
		"uniform sampler2D a, b, c, d; void main() { o = fromVertex + texture(a, vec2(0.5)) + texture(b, vec2(0.5)) + texture(c, vec2(0.5)) + texture(d, vec2(0.5)); }");
	for (int k = 0; k < 2; k++) {
		unit(fast[k], "a", 0); unit(fast[k], "b", 1); unit(fast[k], "c", 2); unit(fast[k], "d", 3); unit(fast[k], "va", 4);
	}
	for (int u = 0; u < 5; u++) {
		glActiveTexture(GL_TEXTURE0 + u); glBindTexture(GL_TEXTURE_2D, tex[u == 3 ? 4 : u]);
	}
	glViewport(0, 0, SIDE, SIDE);
	enum { kDraws = 4000, kFrames = 20, kTimed = 5 };
	double best[2] = { 1e9, 1e9 };
	for (int r = -1; r < kTimed; r++)
		for (int k = 0; k < 2; k++) {
			glUseProgram(fast[k]);
			const GLint where = glGetUniformLocation(fast[k], "at");
			glFinish();
			const double from = now();
			for (int f = 0; f < kFrames; f++) {
				glClear(GL_COLOR_BUFFER_BIT);
				for (int d = 0; d < kDraws; d++) {
					glUniform2f(where, -0.9f + (d % 60) * 0.03f, -0.9f + (d / 60) * 0.02f);
					glDrawArrays(GL_TRIANGLES, 0, 3);
				}
				glFlush();
			}
			glFinish();
			const double us = (now() - from) * 1e6 / kFrames / kDraws;
			if (r >= 0 && us < best[k])
				best[k] = us;
		}
	printf("speed: explicit LODs %.2f us a draw, implicit %.2f us a draw (best of %d rounds of %d x %d draws)\n", best[0], best[1], kTimed, kFrames, kDraws);
	return wrong ? 1 : 0;
}
