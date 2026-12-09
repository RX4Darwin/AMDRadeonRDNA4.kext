//
//  fsr4common.h
//  AMDRadeonRDNA4
//
//  The test fsr4probe.cpp (Vulkan) and fsr4probe12.cpp (D3D12) run: a moving 3D scene, upscaled by AMD's FSR, compared
//  with the scene supersampled at the output size, and timed. Each program supplies a Backend for its API.
//
//  The scene, ray cast on the CPU so its depth and motion vectors are exact: a camera moving sideways and forwards over
//  a checkered ground, two rows of thin poles joined by thin wires (thinner than a render pixel a few metres away: what
//  upscalers find hardest), and three striped spheres moving across it. Rendered one sample a pixel, as a game without
//  anti-aliasing does, with FSR's jitter.
//
//  Quality: 96 frames at 960x540 -> 1920x1080 (AMD's "performance" ratio); from frame 48 on, every 8th output is compared
//  with a 4x4-supersampled render of the same frame (PSNR on sRGB values, whole frame and around the poles), beside a
//  bilinear stretch of the input. Timing at 1080p performance, 4K performance and 4K quality: 60 submits of 8 dispatches each
//  (the GPU kept busy, as a game keeps it, so its clock comes up; waiting after every dispatch let it drop), GPU time a
//  dispatch from timestamps, median of the last 48 submits.
//
//    <probe> [version index | -] [q|t]     (no index: the newest version; q: quality only, t: timing only)
//
#pragma once
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <thread>
#include <vector>
#include "api/include/ffx_api.h"
#include "upscalers/include/ffx_upscale.h"

#define FFX(call) do { ffxReturnCode_t r_ = (call); if (r_) { printf("%s -> FFX error %u\n", #call, r_); exit(1); } } while (0)

struct Mode { const char *name; int rw, rh, dw, dh; };

// What a probe supplies: images of a mode's sizes, the frame's inputs uploaded, one FSR dispatch timed, the output read back.
struct Backend {
	virtual void *versionDevice() = 0;                  // what ffxQueryDescGetVersions takes
	virtual ffxApiHeader *backendDesc() = 0;            // the ffxCreateBackend*Desc
	virtual void makeImages(const Mode &m) = 0;         // (the previous mode's freed)
	virtual void upload(const float *rgba, const float *depth, const float *mv) = 0;   // used by the next frame
	// One submit: the uploaded inputs copied in if `fresh`, `repeat` dispatches of `dd`, the output read back if `readback`;
	// the GPU ms a dispatch.
	virtual double frame(PfnFfxDispatch dispatch, ffxContext *ctx, ffxDispatchDescUpscale dd, bool fresh, bool readback, int repeat = 1) = 0;
	virtual const float *output(size_t *pitchFloats) = 0;
	virtual ~Backend() {}
};

// ---- the scene ----

struct V3 { double x, y, z; };
static V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static V3 operator*(V3 a, double s) { return { a.x * s, a.y * s, a.z * s }; }
static double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 norm(V3 a) { return a * (1 / sqrt(dot(a, a))); }

static const double kNear = 0.1, kFar = 100, kFovY = 50 * M_PI / 180;

struct Camera { V3 pos, right, up, fwd; double tanY, aspect; };
static Camera camera(int frame, double aspect) {
	Camera c;
	c.pos = { 0.03 * frame - 1.5, 1.6, 0.02 * frame };            // sideways and forwards: parallax between near and far
	const double pitch = -10 * M_PI / 180;
	c.fwd = { 0, sin(pitch), cos(pitch) };
	c.right = { 1, 0, 0 };
	c.up = { 0, cos(pitch), -sin(pitch) };
	c.tanY = tan(kFovY / 2);
	c.aspect = aspect;
	return c;
}
static V3 rayDir(const Camera &c, double sx, double sy, int w, int h) {   // through screen point (sx, sy) in pixels
	return norm(c.fwd + c.right * ((sx / w * 2 - 1) * c.tanY * c.aspect) + c.up * ((1 - sy / h * 2) * c.tanY));
}
static void project(const Camera &c, V3 p, int w, int h, double *sx, double *sy, double *z) {
	const V3 d = p - c.pos;
	*z = dot(d, c.fwd);
	*sx = (dot(d, c.right) / *z / (c.tanY * c.aspect) * 0.5 + 0.5) * w;
	*sy = (0.5 - dot(d, c.up) / *z / c.tanY * 0.5) * h;
}

static V3 sphereCenter(int i, int frame) {
	const double t = frame * 0.05 + i * 2.1;
	return { -2 + 2.0 * i + sin(t) * 1.2, 0.7, 7 + 3.0 * i + cos(t * 0.7) };
}
static const double kSphereR = 0.7, kPoleR = 0.02, kWireR = 0.008;

struct Hit { double t; V3 rgb, vel; bool pole; };

// The closest thing along the ray: its colour, its velocity a frame (for motion vectors), whether it is a pole or wire.
static Hit trace(V3 o, V3 d, int frame) {
	Hit h = { 1e30, { 0, 0, 0 }, { 0, 0, 0 }, false };
	const V3 sun = norm({ 0.4, 0.8, -0.3 });
	if (d.y < 0) {   // ground
		const double t = -o.y / d.y;
		const V3 p = o + d * t;
		const bool c = ((int)floor(p.x / 0.25) + (int)floor(p.z / 0.25)) & 1;
		const double line = fmod(fabs(p.z), 2.0) < 0.05 ? 0.4 : 1;   // a thin darker line every 2 m
		h = { t, c ? V3 { 0.75 * line, 0.72 * line, 0.62 * line } : V3 { 0.12 * line, 0.14 * line, 0.18 * line }, { 0, 0, 0 }, false };
	}
	for (int i = 0; i < 3; i++) {   // spheres, latitude stripes
		const V3 c = sphereCenter(i, frame), oc = o - c;
		const double b = dot(oc, d), disc = b * b - (dot(oc, oc) - kSphereR * kSphereR);
		if (disc < 0) continue;
		const double t = -b - sqrt(disc);
		if (t <= 0 || t >= h.t) continue;
		const V3 n = norm(o + d * t - c);
		const double diff = 0.25 + 0.75 * std::max(0.0, dot(n, sun));
		const bool stripe = (int)floor((n.y + 1) * 6) & 1;
		const V3 base = i == 0 ? V3 { 0.9, 0.2, 0.15 } : i == 1 ? V3 { 0.2, 0.7, 0.25 } : V3 { 0.2, 0.35, 0.9 };
		h = { t, base * (diff * (stripe ? 1 : 0.35)), sphereCenter(i, frame) - sphereCenter(i, frame - 1), false };
	}
	for (int side = -1; side <= 1; side += 2) {
		const double px = side * 3.0;
		for (int k = 0; k < 10; k++) {   // poles: vertical cylinders, 0 to 2.5 m
			const double pz = 4 + 3.0 * k, dx = o.x - px, dz = o.z - pz;
			const double a = d.x * d.x + d.z * d.z, b = dx * d.x + dz * d.z, cc = dx * dx + dz * dz - kPoleR * kPoleR;
			const double disc = b * b - a * cc;
			if (disc < 0 || a == 0) continue;
			const double t = (-b - sqrt(disc)) / a, y = o.y + d.y * t;
			if (t > 0 && t < h.t && y > 0 && y < 2.5) h = { t, { 0.95, 0.95, 0.9 }, { 0, 0, 0 }, true };
		}
		for (int k = 0; k < 2; k++) {   // wires along z at 1 m and 2 m
			const double wy = 1.0 + k, dx = o.x - px, dy = o.y - wy;
			const double a = d.x * d.x + d.y * d.y, b = dx * d.x + dy * d.y, cc = dx * dx + dy * dy - kWireR * kWireR;
			const double disc = b * b - a * cc;
			if (disc < 0 || a == 0) continue;
			const double t = (-b - sqrt(disc)) / a, z = o.z + d.z * t;
			if (t > 0 && t < h.t && z > 4 && z < 31) h = { t, { 0.05, 0.05, 0.05 }, { 0, 0, 0 }, true };
		}
	}
	if (h.t == 1e30) {   // sky
		const double s = std::max(0.0, d.y);
		h.rgb = { 0.55 - 0.3 * s, 0.7 - 0.25 * s, 0.95 };
	}
	return h;
}

template <class F> static void parallelRows(int rows, F fn) {
	const int n = (int)std::max(1u, std::thread::hardware_concurrency());
	std::vector<std::thread> ts;
	for (int k = 0; k < n; k++) ts.emplace_back([&, k] { for (int y = k; y < rows; y += n) fn(y); });
	for (auto &t : ts) t.join();
}

// A frame as the game renders it: one sample a pixel at the jittered camera (pixel i shows the screen point i + 0.5 - j,
// FSR's convention), D3D-style depth (0 near, 1 far), motion vectors without jitter in UV units (dispatch scale = render
// size) pointing to where the point was a frame earlier.
static void renderFrame(int frame, int w, int h, float jx, float jy, float *rgba, float *depth, float *mv) {
	const Camera c = camera(frame, (double)w / h), prev = camera(frame - 1, (double)w / h);
	parallelRows(h, [&](int y) {
		for (int x = 0; x < w; x++) {
			const double sx = x + 0.5 - jx, sy = y + 0.5 - jy;
			const V3 d = rayDir(c, sx, sy, w, h);
			const Hit hit = trace(c.pos, d, frame);
			const size_t i = (size_t)y * w + x;
			rgba[i * 4] = (float)hit.rgb.x; rgba[i * 4 + 1] = (float)hit.rgb.y; rgba[i * 4 + 2] = (float)hit.rgb.z; rgba[i * 4 + 3] = 1;
			if (hit.t == 1e30) {   // sky: at infinity, moves only when the camera turns (it does not)
				depth[i] = 1; mv[i * 2] = mv[i * 2 + 1] = 0;
				continue;
			}
			const V3 p = c.pos + d * hit.t;
			double z, px, py, pz;
			project(c, p, w, h, &px, &py, &z);
			depth[i] = (float)std::min(1.0, kFar / (kFar - kNear) * (1 - kNear / z));
			project(prev, p - hit.vel, w, h, &px, &py, &pz);
			mv[i * 2] = (float)((px - sx) / w);
			mv[i * 2 + 1] = (float)((py - sy) / h);
		}
	});
}

// The same frame without jitter, 4x4 samples a pixel: what the upscaler's output should look like; and which pixels a
// pole or wire touches.
static void renderReference(int frame, int w, int h, float *rgb, unsigned char *pole) {
	const Camera c = camera(frame, (double)w / h);
	parallelRows(h, [&](int y) {
		for (int x = 0; x < w; x++) {
			V3 sum = { 0, 0, 0 };
			bool anyPole = false;
			for (int s = 0; s < 16; s++) {
				const Hit hit = trace(c.pos, rayDir(c, x + (s % 4 + 0.5) / 4, y + (s / 4 + 0.5) / 4, w, h), frame);
				sum = sum + hit.rgb * (1.0 / 16);
				anyPole |= hit.pole;
			}
			const size_t i = (size_t)y * w + x;
			rgb[i * 3] = (float)sum.x; rgb[i * 3 + 1] = (float)sum.y; rgb[i * 3 + 2] = (float)sum.z;
			pole[i] = anyPole;
		}
	});
}

// ---- FSR ----

static void message(uint32_t type, const wchar_t *msg) { printf("ffx %s: %ls\n", type ? "warning" : "error", msg); }

struct Ffx {
	PfnFfxCreateContext create;
	PfnFfxQuery query;
	PfnFfxDispatch dispatch;
	PfnFfxDestroyContext destroy;
	ffxContext ctx;
	int32_t phases;
	uint64_t versionId;   // 0: the newest
};

// The FSR DLL: its entry points, the upscaler versions it offers for `device` (printed), the one `pick` names.
static Ffx ffxLoad(const char *dll, void *device, const char *pick) {
	Ffx f {};
	HMODULE m = LoadLibraryA(dll);
	if (!m) { printf("no %s (error %lu)\n", dll, GetLastError()); exit(1); }
	f.create = (PfnFfxCreateContext)(void *)GetProcAddress(m, "ffxCreateContext");
	f.query = (PfnFfxQuery)(void *)GetProcAddress(m, "ffxQuery");
	f.dispatch = (PfnFfxDispatch)(void *)GetProcAddress(m, "ffxDispatch");
	f.destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(m, "ffxDestroyContext");
	if (!f.create || !f.query || !f.dispatch || !f.destroy) { printf("%s lacks the API\n", dll); exit(1); }
	uint64_t count = 0;
	ffxQueryDescGetVersions qv = { { FFX_API_QUERY_DESC_TYPE_GET_VERSIONS }, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, device, &count };
	FFX(f.query(0, &qv.header));
	uint64_t ids[16]; const char *names[16]; if (count > 16) count = 16;
	qv.versionIds = ids; qv.versionNames = names;
	FFX(f.query(0, &qv.header));
	printf("upscaler versions offered (%llu):", (unsigned long long)count);
	for (uint64_t i = 0; i < count; i++) printf(" [%llu] %s", (unsigned long long)i, names[i]);
	printf("\n");
	if (pick && strcmp(pick, "-")) {
		const unsigned long k = strtoul(pick, 0, 10);
		if (k >= count) { printf("no version %lu\n", k); exit(1); }
		f.versionId = ids[k];
	}
	return f;
}

static void ffxMake(Ffx &f, ffxApiHeader *backend, const Mode &m) {
	ffxOverrideVersion ov = { { FFX_API_DESC_TYPE_OVERRIDE_VERSION, backend }, f.versionId };
	ffxCreateContextDescUpscale cd = { { FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, f.versionId ? &ov.header : backend },
	                                   FFX_UPSCALE_ENABLE_DEBUG_CHECKING, { (uint32_t)m.rw, (uint32_t)m.rh }, { (uint32_t)m.dw, (uint32_t)m.dh }, message };
	f.ctx = 0;
	FFX(f.create(&f.ctx, &cd.header, 0));
	ffxQueryDescUpscaleGetJitterPhaseCount qp = { { FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT }, (uint32_t)m.rw, (uint32_t)m.dw, &f.phases };
	FFX(f.query(&f.ctx, &qp.header));
}

static const char *ffxProvider(Ffx &f) {
	ffxQueryGetProviderVersion pv = { { FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION } };
	FFX(f.query(&f.ctx, &pv.header));
	return pv.versionName ? pv.versionName : "?";
}

// The frame's jitter and the dispatch description but its resources and command list.
static ffxDispatchDescUpscale dispatchDesc(Ffx &f, const Mode &m, int frame, float *jx, float *jy) {
	ffxQueryDescUpscaleGetJitterOffset qj = { { FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET }, frame, f.phases, jx, jy };
	FFX(f.query(&f.ctx, &qj.header));
	ffxDispatchDescUpscale dd {};
	dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	dd.jitterOffset = { *jx, *jy };
	dd.motionVectorScale = { (float)m.rw, (float)m.rh };
	dd.renderSize = { (uint32_t)m.rw, (uint32_t)m.rh };
	dd.upscaleSize = { (uint32_t)m.dw, (uint32_t)m.dh };
	dd.frameTimeDelta = 16.7f;
	dd.preExposure = 1;
	dd.reset = frame == 0;
	dd.cameraNear = (float)kNear; dd.cameraFar = (float)kFar; dd.cameraFovAngleVertical = (float)kFovY; dd.viewSpaceToMetersFactor = 1;
	return dd;
}

// ---- the test ----

static double srgb(double v) { v = v < 0 ? 0 : v > 1 ? 1 : v; return v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055; }
static double psnr(double se, double n) { return 10 * log10(n / std::max(se, 1e-12)); }

static void savePfm(const char *path, const float *rgb, int w, int h, size_t pitch, int stride) {   // PFM: bottom row first
	FILE *pf = fopen(path, "wb");
	if (!pf) return;
	fprintf(pf, "PF\n%d %d\n-1.0\n", w, h);
	for (int y = h - 1; y >= 0; y--)
		for (int x = 0; x < w; x++) fwrite(rgb + y * pitch + (size_t)x * stride, 4, 3, pf);
	fclose(pf);
}

static void quality(Backend &b, Ffx &f) {
	const Mode m = { "1080p performance", 960, 540, 1920, 1080 };
	enum { N = 96, FIRST = 48, STEP = 8 };
	b.makeImages(m);
	ffxMake(f, b.backendDesc(), m);
	printf("quality, %s (%dx%d -> %dx%d), provider %s\n", m.name, m.rw, m.rh, m.dw, m.dh, ffxProvider(f));
	std::vector<float> rgba((size_t)m.rw * m.rh * 4), depth((size_t)m.rw * m.rh), mv((size_t)m.rw * m.rh * 2), ref((size_t)m.dw * m.dh * 3);
	std::vector<unsigned char> pole((size_t)m.dw * m.dh);
	double se = 0, seB = 0, seP = 0, seBP = 0, n = 0, nP = 0;
	for (int fr = 0; fr < N; fr++) {
		float jx, jy;
		const ffxDispatchDescUpscale dd = dispatchDesc(f, m, fr, &jx, &jy);
		renderFrame(fr, m.rw, m.rh, jx, jy, rgba.data(), depth.data(), mv.data());
		b.upload(rgba.data(), depth.data(), mv.data());
		const bool eval = fr >= FIRST && (fr - FIRST) % STEP == STEP - 1;
		b.frame(f.dispatch, &f.ctx, dd, true, eval);
		if (!eval) continue;
		renderReference(fr, m.dw, m.dh, ref.data(), pole.data());
		size_t pitch; const float *out = b.output(&pitch);
		for (int y = 0; y < m.dh; y++)
			for (int x = 0; x < m.dw; x++) {
				// bilinear: the output pixel's centre in render pixels, shifted by the frame's jitter (pixel i shows i + 0.5 - j)
				const double u = (x + 0.5) * m.rw / m.dw - 0.5 + jx, v = (y + 0.5) * m.rh / m.dh - 0.5 + jy;
				const int x0 = std::clamp((int)floor(u), 0, m.rw - 1), y0 = std::clamp((int)floor(v), 0, m.rh - 1);
				const int x1 = std::min(x0 + 1, m.rw - 1), y1 = std::min(y0 + 1, m.rh - 1);
				const double fx = std::clamp(u - floor(u), 0.0, 1.0), fy = std::clamp(v - floor(v), 0.0, 1.0);
				const size_t i = (size_t)y * m.dw + x;
				for (int c = 0; c < 3; c++) {
					auto in = [&](int xx, int yy) { return (double)rgba[((size_t)yy * m.rw + xx) * 4 + c]; };
					const double bl = (1 - fy) * ((1 - fx) * in(x0, y0) + fx * in(x1, y0)) + fy * ((1 - fx) * in(x0, y1) + fx * in(x1, y1));
					const double r = srgb(ref[i * 3 + c]), o = srgb(out[y * pitch + x * 4 + c]);
					const double e = (o - r) * (o - r), eb = (srgb(bl) - r) * (srgb(bl) - r);
					se += e; seB += eb;
					if (pole[i]) { seP += e; seBP += eb; }
				}
				n += 3; nP += pole[i] * 3;
			}
		if (fr + STEP >= N) {
			savePfm("fsr4probe-out.pfm", out, m.dw, m.dh, pitch, 4);
			savePfm("fsr4probe-ref.pfm", ref.data(), m.dw, m.dh, (size_t)m.dw * 3, 3);
		}
	}
	printf("PSNR (sRGB, frames %d..%d every %d): upscaler %.2f dB, poles and wires %.2f dB; bilinear %.2f dB, poles and wires %.2f dB\n",
	       FIRST + STEP - 1, N - 1, STEP, psnr(se, n), psnr(seP, nP), psnr(seB, n), psnr(seBP, nP));
	FFX(f.destroy(&f.ctx, 0));
}

static void timing(Backend &b, Ffx &f) {
	const Mode modes[] = { { "1080p performance", 960, 540, 1920, 1080 }, { "4K performance", 1920, 1080, 3840, 2160 },
	                       { "4K quality", 2560, 1440, 3840, 2160 } };
	enum { N = 60, WARM = 12, REPEAT = 8 };
	for (const Mode &m : modes) {
		b.makeImages(m);
		ffxMake(f, b.backendDesc(), m);
		std::vector<float> rgba((size_t)m.rw * m.rh * 4), depth((size_t)m.rw * m.rh), mv((size_t)m.rw * m.rh * 2);
		renderFrame(10, m.rw, m.rh, 0, 0, rgba.data(), depth.data(), mv.data());
		b.upload(rgba.data(), depth.data(), mv.data());
		std::vector<double> ms;
		for (int fr = 0; fr < N; fr++) {
			float jx, jy;
			const double t = b.frame(f.dispatch, &f.ctx, dispatchDesc(f, m, fr, &jx, &jy), fr == 0, false, REPEAT);
			if (fr >= WARM) ms.push_back(t);
		}
		std::sort(ms.begin(), ms.end());
		printf("timing, %s (%dx%d -> %dx%d), provider %s: median %.3f ms, fastest %.3f, slowest %.3f\n", m.name, m.rw, m.rh, m.dw, m.dh,
		       ffxProvider(f), ms[ms.size() / 2], ms.front(), ms.back());
		FFX(f.destroy(&f.ctx, 0));
	}
}

static int runTest(Backend &b, const char *dll, int argc, char **argv) {
	Ffx f = ffxLoad(dll, b.versionDevice(), argc > 1 ? argv[1] : nullptr);
	const char *what = argc > 2 ? argv[2] : "qt";
	if (strchr(what, 'q')) quality(b, f);
	if (strchr(what, 't')) timing(b, f);
	return 0;
}
