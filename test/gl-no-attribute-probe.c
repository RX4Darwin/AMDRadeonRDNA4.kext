// OpenGL programs that read no vertex attribute, on the card: the corners come from gl_VertexID alone (Minecraft draws its clouds this way, and
// many full-screen passes do). Such a program's vertex descriptor is empty, and the driver gave Apple's GL renderer no reflection for it, so GL
// bound it no uniform and no texture. Each case draws one full-target triangle and reads the colour back: a uniform in the fragment stage, one in
// each stage, a 2D texture, and a buffer texture read in the vertex stage. One case with a vertex attribute is there as a control.
//
//   clang -O2 -Wall test/gl-no-attribute-probe.c -framework OpenGL -o /tmp/gl-no-attribute-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/gl-no-attribute-probe
//
// RDNA4_TEST_DRIVER is the driver executable, loaded first by path (nothing has to be installed; without it the installed driver is used).
// Exit 0: every case passed. Exit 2: the setup failed (no accelerated GL 4.1 context, a shader that does not build).
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum { S = 64 };
static int failed, cases;

#define CORNER "vec4 corner() { return vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); }\n"

static GLuint shader(GLenum kind, const char *body) {
	const char *src[2] = { "#version 410\n", body };
	GLuint s = glCreateShader(kind);
	glShaderSource(s, 2, src, NULL);
	glCompileShader(s);
	GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) { char log[1024]; glGetShaderInfoLog(s, sizeof log, NULL, log); printf("compile: %s\n%s\n", log, body); exit(2); }
	return s;
}

static GLuint program(const char *vs, const char *fs) {
	GLuint p = glCreateProgram();
	glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glLinkProgram(p);
	GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) { char log[1024]; glGetProgramInfoLog(p, sizeof log, NULL, log); printf("link: %s\n", log); exit(2); }
	return p;
}

// draws the triangle with program p (already in use, its uniforms set) and wants (r, g, b) in the middle
static void check(const char *name, int r, int g, int b) {
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	uint8_t px[4] = { 0 };
	glReadPixels(S / 2, S / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	const GLenum err = glGetError();
	const int ok = !err && abs(px[0] - r) < 3 && abs(px[1] - g) < 3 && abs(px[2] - b) < 3;
	printf("%s %-48s pixel %3d %3d %3d, wanted %3d %3d %3d%s\n", ok ? "ok  " : "FAIL", name, px[0], px[1], px[2], r, g, b, err ? " (GL error)" : "");
	failed += !ok;
	cases++;
}

int main(void) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	const char *driver = getenv("RDNA4_TEST_DRIVER");
	if (driver && !dlopen(driver, RTLD_NOW | RTLD_GLOBAL)) { printf("load: %s\n", dlerror()); return 2; }
	const CGLPixelFormatAttribute a[] = { kCGLPFAAccelerated, kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core, 0 };
	CGLPixelFormatObj pf; GLint n; CGLContextObj ctx;
	if (CGLChoosePixelFormat(a, &pf, &n) || !pf || CGLCreateContext(pf, NULL, &ctx) || CGLSetCurrentContext(ctx)) { printf("no accelerated GL context\n"); return 2; }

	GLuint vao; glGenVertexArrays(1, &vao); glBindVertexArray(vao);
	GLuint fbo, out;
	glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glGenTextures(1, &out); glBindTexture(GL_TEXTURE_2D, out);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, S, S, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
	glViewport(0, 0, S, S);

	GLuint p = program(CORNER "void main() { gl_Position = corner(); }\n",
	                   "uniform vec3 c; out vec4 o; void main() { o = vec4(c, 1.0); }\n");
	glUseProgram(p);
	glUniform3f(glGetUniformLocation(p, "c"), 0.2f, 0.4f, 0.6f);
	check("a uniform in the fragment stage", 51, 102, 153);

	p = program(CORNER "uniform float shift; out float v; void main() { v = shift; gl_Position = corner(); }\n",
	            "uniform float add; in float v; out vec4 o; void main() { o = vec4(v, add, v + add, 1.0); }\n");
	glUseProgram(p);
	glUniform1f(glGetUniformLocation(p, "shift"), 0.2f);
	glUniform1f(glGetUniformLocation(p, "add"), 0.6f);
	check("a uniform in each stage", 51, 153, 204);

	GLuint tex; glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
	const uint8_t texel[4] = { 220, 110, 55, 255 };
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	p = program(CORNER "void main() { gl_Position = corner(); }\n",
	            "uniform sampler2D t; out vec4 o; void main() { o = texture(t, vec2(0.5)); }\n");
	glUseProgram(p);
	glUniform1i(glGetUniformLocation(p, "t"), 0);
	check("a 2D texture", 220, 110, 55);

	GLuint buffer, view;
	const float values[4] = { 0.1f, 0.3f, 0.5f, 0.7f };
	glGenBuffers(1, &buffer); glBindBuffer(GL_TEXTURE_BUFFER, buffer); glBufferData(GL_TEXTURE_BUFFER, sizeof values, values, GL_STATIC_DRAW);
	glGenTextures(1, &view); glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_BUFFER, view); glTexBuffer(GL_TEXTURE_BUFFER, GL_R32F, buffer);
	glActiveTexture(GL_TEXTURE0);
	p = program(CORNER "uniform samplerBuffer b; out vec3 v;\n"
	            "void main() { v = vec3(texelFetch(b, 1).r, texelFetch(b, 2).r, texelFetch(b, 3).r); gl_Position = corner(); }\n",
	            "in vec3 v; out vec4 o; void main() { o = vec4(v, 1.0); }\n");
	glUseProgram(p);
	glUniform1i(glGetUniformLocation(p, "b"), 1);
	check("a buffer texture in the vertex stage", 77, 128, 179);

	// control: the same uniform with a vertex attribute, which worked before
	const float tri[6] = { -1, -1, 3, -1, -1, 3 };
	GLuint vbo; glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo); glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
	p = program("layout(location = 0) in vec2 at; void main() { gl_Position = vec4(at, 0.0, 1.0); }\n",
	            "uniform vec3 c; out vec4 o; void main() { o = vec4(c, 1.0); }\n");
	glUseProgram(p);
	glUniform3f(glGetUniformLocation(p, "c"), 0.6f, 0.4f, 0.2f);
	check("control: a uniform, with a vertex attribute", 153, 102, 51);

	printf("programs without vertex attributes: %s (%d of %d failed)\n", failed ? "FAIL" : "PASS", failed, cases);
	return failed != 0;
}
