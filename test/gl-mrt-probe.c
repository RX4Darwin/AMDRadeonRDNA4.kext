// Draws into several colour attachments at once through OpenGL on the card, as a shader pack's g-buffer does (Minecraft with Iris: two to
// five attachments). What every attachment holds is checked against OpenGL itself: the same draws with a program that writes that one output,
// into a target of its own, with that attachment's state, must give the same pixels, whatever path the driver takes for several. Then the
// time of 1500 draws a frame into 1, 2 and 3 attachments (not part of the result; other work on the card changes it, run it again).
//
//   clang -O2 -Wall test/gl-mrt-probe.c -framework OpenGL -o /tmp/gl-mrt-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/gl-mrt-probe
//
// RDNA4_TEST_DRIVER is the driver executable, loaded first by path (nothing has to be installed; without it the installed driver is used).
// RDNA4_MRT=0 makes the driver draw a target at a time, for comparison. The vertex shaders read one attribute they have no use for: a
// program without any gets no uniforms from the driver without #85. Exit 0: every check passed. Exit 2: the setup failed (no
// accelerated GL context, a program that does not link, a framebuffer the driver does not complete).
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { S = 256 };
static int failed, checks;
static uint32_t seed;
static uint32_t rnd(void) { seed = seed * 1664525u + 1013904223u; return seed >> 8; }
static float unit(void) { return (rnd() % 1001) / 1000.0f; }

static const char *kVs = "#version 410\nin float zero;\nuniform vec4 rect;\nuniform float z;\nout vec2 uv;\nvoid main() {\n"
                         "  int c = gl_VertexID % 6;\n"
                         "  vec2 k = vec2(c == 1 || c == 2 || c == 4 ? 1 : 0, c == 2 || c == 4 || c == 5 ? 1 : 0);\n"
                         "  uv = k;\n  gl_Position = vec4(mix(rect.xy, rect.zw, k), z + zero, 1.0);\n}\n";

static GLuint link2(const char *vs, const char *fs) {
	const char *src[2] = { vs, fs };
	GLuint p = glCreateProgram();
	for (int i = 0; i < 2; i++) {
		GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
		glShaderSource(s, 1, &src[i], NULL); glCompileShader(s); glAttachShader(p, s);
	}
	glLinkProgram(p);
	GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) { char log[1024]; glGetProgramInfoLog(p, sizeof log, NULL, log); printf("link: %s\n%s\n", log, fs); exit(2); }
	return p;
}

// Output i of a draw: the draw's colour times (i + 1) plus a gradient, its alpha shifted by i. `sampled`: mixed with texture t<i>.
static void outputLine(char *to, size_t room, const char *name, int i, int sampled) {
	char texel[64] = "vec4(0.0)";
	if (sampled)
		snprintf(texel, sizeof texel, "texture(t%d, gl_FragCoord.xy / 256.0) * 0.5", i);
	snprintf(to, room, "  %s = fract(%s + vec4(fract(colour.rgb * %d.0 + vec3(uv, 0.0) * 0.25), fract(colour.a + %d.0 * 0.13)));\n",
	         name, texel, i + 1, i);
}

// A program writing outputs 0..n-1 (only >= 0: that one alone, at location 0). `cut` in the shader: a checkerboard of 8 pixel squares
// discarded.
static GLuint writer(int n, int only, int sampled) {
	char fs[4096], line[256], name[8];
	int at = snprintf(fs, sizeof fs, "#version 410\nin vec2 uv;\nuniform vec4 colour;\nuniform int cut;\n");
	for (int i = 0; i < n; i++)
		if (only < 0 || only == i) {
			at += snprintf(fs + at, sizeof fs - at, "layout(location = %d) out vec4 o%d;\n", only < 0 ? i : 0, i);
			if (sampled)
				at += snprintf(fs + at, sizeof fs - at, "uniform sampler2D t%d;\n", i);
		}
	at += snprintf(fs + at, sizeof fs - at, "void main() {\n"
	               "  if (cut != 0 && ((int(gl_FragCoord.x) / 8 + int(gl_FragCoord.y) / 8) & 1) == 0) discard;\n");
	for (int i = 0; i < n; i++)
		if (only < 0 || only == i) {
			snprintf(name, sizeof name, "o%d", i);
			outputLine(line, sizeof line, name, i, sampled);
			at += snprintf(fs + at, sizeof fs - at, "%s", line);
		}
	snprintf(fs + at, sizeof fs - at, "}\n");
	const GLuint p = link2(kVs, fs);
	if (sampled) {
		glUseProgram(p);
		for (int i = 0; i < n; i++) {
			snprintf(name, sizeof name, "t%d", i);
			glUniform1i(glGetUniformLocation(p, name), i);
		}
	}
	return p;
}

typedef struct {
	const char *name;
	int outputs;          // the program's
	int attachments;      // of the framebuffer
	GLenum format[8];
	int draws;
	uint32_t seed;
	int flat;             // every quad at one depth: GL_LESS keeps the first at a pixel
	int cut;
	int blend;            // 0 none, 1 one equation, 2 colour and alpha apart
	int blendOnly;        // >= 0: blending on that attachment only
	GLenum depthFunc;     // 0: GL_LESS
	int noDepthWrite;
	int masks;            // attachment 1 writes red and blue only, attachment 2 nothing
	int hole;             // draw buffers {0, NONE, 2}
	int scissor;
	int mixedCounts;      // draws with 1, 2 and 3 outputs in turn
} Case;

typedef struct { GLuint fbo, depth, tex[8]; } Target;

static Target target(int n, const GLenum *format) {
	Target t = { 0 };
	glGenFramebuffers(1, &t.fbo); glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
	for (int i = 0; i < n; i++) {
		glGenTextures(1, &t.tex[i]); glBindTexture(GL_TEXTURE_2D, t.tex[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, format[i], S, S, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, t.tex[i], 0);
	}
	glGenTextures(1, &t.depth); glBindTexture(GL_TEXTURE_2D, t.depth);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, S, S, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, t.depth, 0);
	glBindTexture(GL_TEXTURE_2D, 0);
	return t;
}

static void drop(const Target *t, int n) {
	glDeleteFramebuffers(1, &t->fbo);
	glDeleteTextures(n, t->tex);
	glDeleteTextures(1, &t->depth);
}

// The first `n` attachments drawn into (hole: not attachment 1)
static void buffers(const Target *t, int n, int hole) {
	GLenum bufs[8];
	glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
	for (int i = 0; i < n; i++)
		bufs[i] = hole && i == 1 ? GL_NONE : GL_COLOR_ATTACHMENT0 + i;
	glDrawBuffers(n, bufs);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("framebuffer incomplete\n"); exit(2); }
	glViewport(0, 0, S, S);
}

static void clearTo(const Target *t, int n, int firstColour) {
	buffers(t, n, 0);
	glDisable(GL_SCISSOR_TEST);
	glColorMask(1, 1, 1, 1);
	glDepthMask(1);
	for (int i = 0; i < n; i++) {
		const GLfloat c[4] = { 0.1f * (i + firstColour), 0.2f, 0.3f, 0.0f };
		glClearBufferfv(GL_COLOR, i, c);
	}
	const GLfloat one = 1.0f;
	glClearBufferfv(GL_DEPTH, 0, &one);
}

// The case's state; only < 0: for the draw into all attachments, else that attachment's state on draw buffer 0
static void state(const Case *c, int only) {
	glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST); glEnable(GL_DEPTH_TEST); glColorMask(1, 1, 1, 1);
	glDepthFunc(c->depthFunc ? c->depthFunc : GL_LESS);
	glDepthMask(!c->noDepthWrite);
	if (c->blend == 1)
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	else if (c->blend == 2)
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	if (c->blend && c->blendOnly < 0)
		glEnable(GL_BLEND);
	else if (c->blend && only < 0)
		glEnablei(GL_BLEND, c->blendOnly);
	else if (c->blend && only == c->blendOnly)
		glEnable(GL_BLEND);
	if (c->masks) {
		if (only < 0)
			glColorMaski(1, 1, 0, 1, 0), glColorMaski(2, 0, 0, 0, 0);
		else if (only == 1)
			glColorMask(1, 0, 1, 0);
		else if (only == 2)
			glColorMask(0, 0, 0, 0);
	}
	if (c->scissor) {
		glEnable(GL_SCISSOR_TEST);
		glScissor(40, 60, 130, 90);
	}
}

static void quad(GLuint p, int cut, int flat) {
	const float x = unit() * 1.6f - 1.0f, y = unit() * 1.6f - 1.0f, w = 0.2f + unit() * 0.8f, h = 0.2f + unit() * 0.8f;
	const float z = unit() * 1.6f - 0.8f, colour[4] = { unit(), unit(), unit(), unit() };
	glUseProgram(p);
	glUniform4f(glGetUniformLocation(p, "rect"), x, y, x + w, y + h);
	glUniform1f(glGetUniformLocation(p, "z"), flat ? 0.0f : z);
	glUniform4fv(glGetUniformLocation(p, "colour"), 1, colour);
	glUniform1i(glGetUniformLocation(p, "cut"), cut);
	glDrawArrays(GL_TRIANGLES, 0, 6);
}

static float got[S * S * 4], want[S * S * 4];

static void readBack(const Target *t, int attachment, float *into) {
	glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
	glReadBuffer(GL_COLOR_ATTACHMENT0 + attachment);
	memset(into, 0xa5, sizeof got);
	glReadPixels(0, 0, S, S, GL_RGBA, GL_FLOAT, into);
}

// `drawn`: the case draws into the attachment, so its reference may not be one colour all over (nothing drawn would match nothing drawn)
static void compare(const char *name, int attachment, int drawn) {
	int wrong = 0, first = -1, other = 0;
	for (int k = 1; k < S * S && !other; k++)
		other = memcmp(want, want + 4 * k, 16) != 0;
	if (drawn && !other) {
		checks++, failed++;
		printf("FAIL %-26s attachment %d: nothing was drawn alone\n", name, attachment);
		return;
	}
	for (int k = 0; k < S * S; k++)
		if (memcmp(got + 4 * k, want + 4 * k, 16)) {
			if (first < 0)
				first = k;
			wrong++;
		}
	checks++;
	failed += wrong != 0;
	if (wrong)
		printf("FAIL %-26s attachment %d: %d pixels differ, first at %d,%d: %.3f %.3f %.3f %.3f, drawn alone %.3f %.3f %.3f %.3f\n", name,
		       attachment, wrong, first % S, first / S, got[4 * first], got[4 * first + 1], got[4 * first + 2], got[4 * first + 3],
		       want[4 * first], want[4 * first + 1], want[4 * first + 2], want[4 * first + 3]);
	else
		printf("PASS %-26s attachment %d\n", name, attachment);
}

static void run(const Case *c) {
	GLuint several[4] = { 0 };
	if (c->mixedCounts)
		for (int n = 1; n <= 3; n++)
			several[n] = writer(n, -1, 0);
	else
		several[0] = writer(c->outputs, -1, 0);
	const Target all = target(c->attachments, c->format);
	clearTo(&all, c->attachments, 0);
	seed = c->seed;
	state(c, -1);
	buffers(&all, c->mixedCounts ? 1 : c->hole ? 3 : c->outputs, c->hole);
	for (int d = 0; d < c->draws; d++) {
		int n = 0;
		if (c->mixedCounts) {
			n = 1 + rnd() % 3;
			buffers(&all, n, 0);
		}
		quad(several[n], c->cut, c->flat);
	}
	glFinish();
	for (int i = 0; i < c->attachments; i++) {
		const Target alone = target(1, &c->format[i]);
		const int written = i < c->outputs && !(c->hole && i == 1);
		clearTo(&alone, 1, i);
		if (written) {
			const GLuint p = writer(c->outputs, i, 0);
			seed = c->seed;
			state(c, i);
			buffers(&alone, 1, 0);
			for (int d = 0; d < c->draws; d++) {
				if (c->mixedCounts) {   // a draw without this output still tests and writes depth
					const int n = 1 + rnd() % 3;
					glColorMask(i < n, i < n, i < n, i < n);
				}
				quad(p, c->cut, c->flat);
			}
			glFinish();
			glDeleteProgram(p);
		}
		readBack(&all, i, got);
		readBack(&alone, 0, want);
		compare(c->name, i, written && !(c->masks && i == 2));
		drop(&alone, 1);
	}
	const GLenum e = glGetError();
	if (e) { printf("FAIL %s: GL error 0x%x\n", c->name, e); failed++; }
	drop(&all, c->attachments);
	fflush(stdout);
}

// Three attachments drawn, then three others by a program sampling the first three: what a deferred pass reads is what the draw before wrote
static void sampled(void) {
	const GLenum f[3] = { GL_RGBA8, GL_RGBA16F, GL_RGBA8 };
	const Case c = { .name = "sampling", .outputs = 3, .attachments = 3, .format = { GL_RGBA8, GL_RGBA16F, GL_RGBA8 }, .blendOnly = -1 };
	const Target from = target(3, f), to = target(3, f);
	const GLuint first = writer(3, -1, 0), second = writer(3, -1, 1);
	clearTo(&from, 3, 0); clearTo(&to, 3, 0);
	seed = 30; state(&c, -1);
	for (int round = 0; round < 8; round++) {
		for (int k = 0; k < 3; k++) { glActiveTexture(GL_TEXTURE0 + k); glBindTexture(GL_TEXTURE_2D, 0); }
		buffers(&from, 3, 0);
		for (int d = 0; d < 4; d++)
			quad(first, 0, 0);
		for (int k = 0; k < 3; k++) { glActiveTexture(GL_TEXTURE0 + k); glBindTexture(GL_TEXTURE_2D, from.tex[k]); }
		buffers(&to, 3, 0);
		for (int d = 0; d < 4; d++)
			quad(second, 0, 0);
	}
	glFinish();
	for (int i = 0; i < 3; i++) {
		const Target a = target(1, &f[i]), b = target(1, &f[i]);
		const GLuint p = writer(3, i, 0), q = writer(3, i, 1);
		clearTo(&a, 1, i); clearTo(&b, 1, i);
		seed = 30; state(&c, i);
		for (int round = 0; round < 8; round++) {
			glActiveTexture(GL_TEXTURE0 + i); glBindTexture(GL_TEXTURE_2D, 0);
			buffers(&a, 1, 0);
			for (int d = 0; d < 4; d++)
				quad(p, 0, 0);
			glActiveTexture(GL_TEXTURE0 + i); glBindTexture(GL_TEXTURE_2D, a.tex[0]);
			buffers(&b, 1, 0);
			for (int d = 0; d < 4; d++)
				quad(q, 0, 0);
		}
		glFinish();
		readBack(&to, i, got);
		readBack(&b, 0, want);
		compare(c.name, i, 1);
		drop(&a, 1); drop(&b, 1);
	}
	for (int k = 0; k < 3; k++) { glActiveTexture(GL_TEXTURE0 + k); glBindTexture(GL_TEXTURE_2D, 0); }
	glActiveTexture(GL_TEXTURE0);
	drop(&from, 3); drop(&to, 3);
}

// Colour and alpha blended apart by a draw that writes depth under GL_LESS, against worked values and not a draw alone: the card takes two
// passes for that, and into one target the second pass fails the depth the first wrote, so the alpha stays as it was (not fixed here).
static void separateLess(void) {
	const GLenum f[3] = { GL_RGBA8, GL_RGBA16F, GL_RGBA8 };
	// colour = source * 0.5 + clear * 0.5, source rgb (uv / 4, 0) in the middle; alpha = the source's, over a clear alpha of 0
	static const float wanted[3][4] = { { 0.0627f, 0.1627f, 0.150f, 0.50f }, { 0.1161f, 0.1531f, 0.111f, 0.63f }, { 0.1434f, 0.1434f, 0.072f, 0.76f } };
	const Case c = { .name = "alpha apart, GL_LESS", .blend = 2, .blendOnly = -1 };
	const Target t = target(3, f);
	const GLuint p = writer(3, -1, 0);
	clearTo(&t, 3, 0);
	state(&c, -1);
	glUseProgram(p);
	glUniform4f(glGetUniformLocation(p, "rect"), -1, -1, 1, 1);
	glUniform1f(glGetUniformLocation(p, "z"), 0.0f);
	glUniform4f(glGetUniformLocation(p, "colour"), 0.0f, 0.0f, 0.0f, 0.5f);
	glUniform1i(glGetUniformLocation(p, "cut"), 0);
	glDrawArrays(GL_TRIANGLES, 0, 6);
	glFinish();
	for (int i = 0; i < 3; i++) {
		float px[4] = { 0 };
		glReadBuffer(GL_COLOR_ATTACHMENT0 + i);
		glReadPixels(S / 2, S / 2, 1, 1, GL_RGBA, GL_FLOAT, px);
		int ok = 1;
		for (int k = 0; k < 4; k++)
			ok &= px[k] > wanted[i][k] - 0.01f && px[k] < wanted[i][k] + 0.01f;
		checks++;
		failed += !ok;
		printf("%s %-26s attachment %d: %.3f %.3f %.3f %.3f\n", ok ? "PASS" : "FAIL", c.name, i, px[0], px[1], px[2], px[3]);
	}
	drop(&t, 3);
}

// A multisampled framebuffer of `n` colour renderbuffers and depth, its attachment i's format `f[i]`
static GLuint multisampled(int n, const GLenum *f) {
	GLuint fbo, rb[3];
	glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glGenRenderbuffers(n + 1, rb);
	for (int i = 0; i <= n; i++) {
		glBindRenderbuffer(GL_RENDERBUFFER, rb[i]);
		glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, i == n ? GL_DEPTH_COMPONENT32F : f[i], S, S);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, i == n ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0 + i, GL_RENDERBUFFER, rb[i]);
	}
	GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
	glDrawBuffers(n, bufs);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("multisampled framebuffer incomplete\n"); exit(2); }
	return fbo;
}

static void resolve(GLuint fbo, int attachment, GLenum format, float *into) {
	const Target out = target(1, &format);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo); glReadBuffer(GL_COLOR_ATTACHMENT0 + attachment);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, out.fbo);
	glDisable(GL_SCISSOR_TEST);
	glBlitFramebuffer(0, 0, S, S, 0, 0, S, S, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	glFinish();
	readBack(&out, 0, into);
	drop(&out, 1);
}

static void samples(void) {
	const GLenum f[2] = { GL_RGBA8, GL_RGBA16F };
	const Case c = { .name = "four samples", .outputs = 2, .attachments = 2, .blendOnly = -1 };
	const GLuint both = multisampled(2, f), two = writer(2, -1, 0);
	glViewport(0, 0, S, S); glClearColor(0, 0, 0, 0); glDepthMask(1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	seed = 19; state(&c, -1);
	for (int d = 0; d < 30; d++)
		quad(two, 0, 0);
	for (int i = 0; i < 2; i++) {
		const GLuint alone = multisampled(1, &f[i]), p = writer(2, i, 0);
		glViewport(0, 0, S, S); glClearColor(0, 0, 0, 0); glDepthMask(1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		seed = 19; state(&c, i);
		for (int d = 0; d < 30; d++)
			quad(p, 0, 0);
		resolve(both, i, f[i], got);
		resolve(alone, 0, f[i], want);
		compare(c.name, i, 1);
	}
}

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

// The same 1500 draws a frame (100 small depth-tested quads each) into 1, 2 and 3 attachments of 1920x1080, rounds in turn, best of 4
static void timing(void) {
	enum { W = 1920, H = 1080, kDraws = 1500, kFrames = 12, kRounds = 4 };
	const char *vs = "#version 410\nin float zero;\nuniform vec2 at;\nout vec2 uv;\nvoid main() {\n"
	                 "  int q = gl_VertexID / 6, c = gl_VertexID % 6;\n"
	                 "  vec2 corner = vec2(c == 1 || c == 2 || c == 4 ? 1 : 0, c == 2 || c == 4 || c == 5 ? 1 : 0);\n"
	                 "  vec2 p = (vec2(q % 10, q / 10) + corner) / 10.0;\n  uv = p;\n"
	                 "  gl_Position = vec4(at + p * vec2(128.0 / 1920.0, 128.0 / 1080.0), 0.5 + zero, 1.0);\n}\n";
	GLuint programs[3];
	for (int k = 0; k < 3; k++) {   // a little arithmetic a pixel, as a g-buffer shader does
		char fs[1024];
		int at = snprintf(fs, sizeof fs, "#version 410\nin vec2 uv;\n");
		for (int i = 0; i <= k; i++)
			at += snprintf(fs + at, sizeof fs - at, "layout(location = %d) out vec4 o%d;\n", i, i);
		at += snprintf(fs + at, sizeof fs - at, "void main() {\n  float v = uv.x; for (int i = 0; i < 12; i++) v = fract(v * 1.37 + uv.y);\n");
		for (int i = 0; i <= k; i++)
			at += snprintf(fs + at, sizeof fs - at, "  o%d = vec4(%d.0 / 4.0 + v * 0.0001, 0.5, 0.25, 1.0);\n", i, i + 1);
		snprintf(fs + at, sizeof fs - at, "}\n");
		programs[k] = link2(vs, fs);
	}
	GLuint fbo, depth, colour[3];
	glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glGenTextures(3, colour);
	for (int i = 0; i < 3; i++) {
		glBindTexture(GL_TEXTURE_2D, colour[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, colour[i], 0);
	}
	glGenTextures(1, &depth); glBindTexture(GL_TEXTURE_2D, depth);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, W, H, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
	glBindTexture(GL_TEXTURE_2D, 0);
	glViewport(0, 0, W, H);
	glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST); glColorMask(1, 1, 1, 1); glDepthMask(1);
	glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL);

	double best[3] = { 1e9, 1e9, 1e9 };
	int wrong = 0;
	for (int round = -1; round < kRounds; round++) {   // round -1: warm-up, not counted
		for (int k = 0; k < 3; k++) {
			const GLenum bufs[3] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2 };
			glDrawBuffers(k + 1, bufs);
			glUseProgram(programs[k]);
			const GLint where = glGetUniformLocation(programs[k], "at");
			glFinish();
			const double from = now();
			for (int f = 0; f < kFrames; f++) {
				glClearColor(0, 0, 0, 0);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
				for (int d = 0; d < kDraws; d++) {
					glUniform2f(where, -1.0f + (d % 14) * 0.133f, -1.0f + (d / 14 % 8) * 0.237f);
					glDrawArrays(GL_TRIANGLES, 0, 600);
				}
				glFlush();
			}
			glFinish();
			const double ms = (now() - from) * 1000 / kFrames;
			if (round >= 0 && ms < best[k])
				best[k] = ms;
			for (int i = 0; i <= k; i++) {
				unsigned char px[4] = { 0 };
				glReadBuffer(GL_COLOR_ATTACHMENT0 + i);
				glReadPixels(20, 20, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
				if (abs(px[0] - (i + 1) * 255 / 4) > 2 || abs(px[1] - 128) > 2 || abs(px[2] - 64) > 2)
					if (wrong++ < 3)
						printf("timed %d attachments, attachment %d: %d,%d,%d wanted %d,128,64\n", k + 1, i, px[0], px[1], px[2], (i + 1) * 255 / 4);
			}
		}
	}
	checks++;
	failed += wrong != 0;
	printf("%s the timed frames' pixels (%d wrong)\n", wrong ? "FAIL" : "PASS", wrong);
	for (int k = 0; k < 3; k++)
		printf("time %d attachment%s: %6.2f ms a frame (%.2f times one attachment)\n", k + 1, k ? "s" : " ", best[k], best[k] / best[0]);
}

int main(void) {
	const char *driver = getenv("RDNA4_TEST_DRIVER");
	if (driver && !dlopen(driver, RTLD_NOW | RTLD_GLOBAL)) { printf("load: %s\n", dlerror()); return 2; }
	const CGLPixelFormatAttribute a[] = { kCGLPFAAccelerated, kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core, 0 };
	CGLPixelFormatObj pf; GLint n; CGLContextObj ctx;
	if (CGLChoosePixelFormat(a, &pf, &n) || !pf || CGLCreateContext(pf, NULL, &ctx) || CGLSetCurrentContext(ctx)) { printf("no accelerated GL context\n"); return 2; }
	printf("renderer %s\n", (const char *)glGetString(GL_RENDERER));
	GLuint vao; glGenVertexArrays(1, &vao); glBindVertexArray(vao);

#define THREE { GL_RGBA8, GL_RGBA16F, GL_RGBA8 }
#define PLAIN8 { GL_RGBA8, GL_RGBA8, GL_RGBA8, GL_RGBA8, GL_RGBA8, GL_RGBA8, GL_RGBA8, GL_RGBA8 }
	const Case cases[] = {
		{ "opaque, a few", 3, 3, THREE, 4, 1, .blendOnly = -1 },
		{ "opaque, many", 3, 3, THREE, 200, 2, .blendOnly = -1 },
		{ "one depth, GL_LESS", 3, 3, THREE, 40, 3, .flat = 1, .blendOnly = -1 },
		{ "discard", 3, 3, THREE, 60, 4, .cut = 1, .blendOnly = -1 },
		{ "blend", 3, 3, THREE, 60, 5, .blend = 1, .blendOnly = -1, .depthFunc = GL_LEQUAL },
		{ "blend, alpha apart", 3, 3, THREE, 60, 6, .blend = 2, .blendOnly = -1, .depthFunc = GL_LEQUAL },
		{ "alpha apart, no z write", 3, 3, THREE, 60, 8, .blend = 2, .blendOnly = -1, .depthFunc = GL_LEQUAL, .noDepthWrite = 1 },
		{ "blend on attachment 1", 3, 3, THREE, 40, 9, .blend = 2, .blendOnly = 1, .depthFunc = GL_LEQUAL },
		{ "write masks", 3, 3, THREE, 40, 10, .masks = 1, .blendOnly = -1 },
		{ "two outputs of three", 2, 3, THREE, 40, 11, .blendOnly = -1 },
		{ "a hole at attachment 1", 3, 3, THREE, 40, 12, .hole = 1, .blendOnly = -1 },
		{ "1, 2 and 3 outputs", 3, 3, THREE, 120, 13, .mixedCounts = 1, .blend = 2, .blendOnly = -1, .depthFunc = GL_LEQUAL },
		{ "eight", 8, 8, PLAIN8, 30, 14, .blendOnly = -1 },
		{ "formats", 4, 4, { GL_RGBA8, GL_R11F_G11F_B10F, GL_RGB10_A2, GL_RGBA16 }, 40, 15, .blendOnly = -1 },
		{ "formats, blended", 4, 4, { GL_RGBA8, GL_R11F_G11F_B10F, GL_RGB10_A2, GL_RGBA16 }, 40, 16, .blend = 1, .blendOnly = -1, .depthFunc = GL_LEQUAL },
		{ "scissor", 3, 3, THREE, 40, 17, .scissor = 1, .blendOnly = -1 },
	};
	for (size_t i = 0; i < sizeof cases / sizeof *cases; i++)
		run(&cases[i]);
	separateLess();
	sampled();
	samples();
	timing();

	printf("%d of %d checks failed\n", failed, checks);
	return failed ? 1 : 0;
}
