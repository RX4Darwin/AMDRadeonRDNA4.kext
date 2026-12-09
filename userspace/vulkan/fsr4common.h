//
//  fsr4common.h
//  AMDRadeonRDNA4
//
//  What fsr4probe.cpp (Vulkan) and fsr4probe12.cpp (D3D12) share: the scene, the FSR API calls up to a made context,
//  and the check of the last output. See fsr4probe.cpp.
//
#pragma once
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "api/include/ffx_api.h"
#include "upscalers/include/ffx_upscale.h"

enum { RW = 960, RH = 540, DW = 1920, DH = 1080, FRAMES = 32 };

#define FFX(call) do { ffxReturnCode_t r_ = (call); if (r_) { printf("%s -> FFX error %u\n", #call, r_); exit(1); } } while (0)

// The scene, in output pixels: a 3-pixel checkerboard (1.5 render pixels: aliased in any single frame) in red, a zone
// plate in green, and a disc's hard edge in blue. Linear values in [0, 1].
static void scene(double x, double y, float *rgb) {
	rgb[0] = ((int)floor(x / 3) + (int)floor(y / 3)) & 1 ? 0.9f : 0.1f;
	const double dx = x - DW / 2.0, dy = y - DH / 2.0;
	rgb[1] = (float)(0.5 + 0.5 * cos((dx * dx + dy * dy) * 0.0009));
	rgb[2] = dx * dx + dy * dy < 300.0 * 300.0 ? 0.8f : 0.2f;
}

// One render-size RGBA frame of the scene, its camera jittered by (jx, jy) render pixels: pixel i shows the scene at
// i + 0.5 - jx (FSR's convention).
static void renderFrame(float *rgba, float jx, float jy) {
	for (int y = 0; y < RH; y++)
		for (int x = 0; x < RW; x++) {
			float *p = rgba + ((size_t)y * RW + x) * 4;
			scene((x + 0.5 - jx) * DW / RW, (y + 0.5 - jy) * DH / RH, p);
			p[3] = 1;
		}
}

static void message(uint32_t type, const wchar_t *msg) { printf("ffx %s: %ls\n", type ? "warning" : "error", msg); }

struct Ffx {
	PfnFfxCreateContext create;
	PfnFfxQuery query;
	PfnFfxDispatch dispatch;
	PfnFfxDestroyContext destroy;
	PfnFfxConfigure configure;
	ffxContext ctx;
	int32_t phases;
};

// Loads the FSR loader DLL, lists the upscaler versions for `device`, and makes a context with `backend` (the version
// given as the program's argument, else the newest).
static Ffx ffxStart(const char *dll, void *device, ffxApiHeader *backend, int argc, char **argv) {
	Ffx f {};
	HMODULE m = LoadLibraryA(dll);
	if (!m) { printf("no %s (error %lu)\n", dll, GetLastError()); exit(1); }
	f.create = (PfnFfxCreateContext)(void *)GetProcAddress(m, "ffxCreateContext");
	f.query = (PfnFfxQuery)(void *)GetProcAddress(m, "ffxQuery");
	f.dispatch = (PfnFfxDispatch)(void *)GetProcAddress(m, "ffxDispatch");
	f.destroy = (PfnFfxDestroyContext)(void *)GetProcAddress(m, "ffxDestroyContext");
	f.configure = (PfnFfxConfigure)(void *)GetProcAddress(m, "ffxConfigure");
	if (!f.create || !f.query || !f.dispatch || !f.destroy || !f.configure) { printf("%s lacks the API\n", dll); exit(1); }

	uint64_t count = 0;
	ffxQueryDescGetVersions qv = { { FFX_API_QUERY_DESC_TYPE_GET_VERSIONS }, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, device, &count };
	FFX(f.query(0, &qv.header));
	uint64_t ids[16]; const char *names[16]; if (count > 16) count = 16;
	qv.versionIds = ids; qv.versionNames = names;
	FFX(f.query(0, &qv.header));
	printf("upscaler versions offered (%llu):", (unsigned long long)count);
	for (uint64_t i = 0; i < count; i++) printf(" [%llu] %s", (unsigned long long)i, names[i]);
	printf("\n");

	ffxOverrideVersion ov = { { FFX_API_DESC_TYPE_OVERRIDE_VERSION, backend } };
	ffxCreateContextDescUpscale cd = { { FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, backend },
	                                   FFX_UPSCALE_ENABLE_DEBUG_CHECKING, { RW, RH }, { DW, DH }, message };
	if (argc > 1) {
		const unsigned long pick = strtoul(argv[1], 0, 10);
		if (pick >= count) { printf("no version %lu\n", pick); exit(1); }
		ov.versionId = ids[pick]; cd.header.pNext = &ov.header;
	}
	FFX(f.create(&f.ctx, &cd.header, 0));
	ffxQueryGetProviderVersion pv = { { FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION } };
	FFX(f.query(&f.ctx, &pv.header));
	printf("context made: provider %s (id 0x%llx)\n", pv.versionName ? pv.versionName : "?", (unsigned long long)pv.versionId);
	ffxConfigureDescGlobalDebug dbg = { { FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG }, FFX_API_EFFECT_ID_UPSCALE, message,
	                                    FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE };
	if (f.configure(&f.ctx, &dbg.header)) printf("(no debug messages from this provider)\n");
	ffxQueryDescUpscaleGetJitterPhaseCount qp = { { FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT }, RW, DW, &f.phases };
	FFX(f.query(&f.ctx, &qp.header));
	return f;
}

static void ffxJitter(Ffx &f, int frame, float *jx, float *jy) {
	ffxQueryDescUpscaleGetJitterOffset qj = { { FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET }, frame, f.phases, jx, jy };
	FFX(f.query(&f.ctx, &qj.header));
}

// The dispatch description but its resources and command list, the same every frame.
static ffxDispatchDescUpscale dispatchDesc() {
	ffxDispatchDescUpscale dd {};
	dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	dd.motionVectorScale = { (float)RW, (float)RH };
	dd.renderSize = { RW, RH };
	dd.upscaleSize = { DW, DH };
	dd.frameTimeDelta = 16.7f;
	dd.preExposure = 1;
	dd.cameraNear = 0.1f; dd.cameraFar = 100; dd.cameraFovAngleVertical = 1; dd.viewSpaceToMetersFactor = 1;
	return dd;
}

// The last output (RGBA float rows `pitch` floats apart) against the scene averaged over 4x4 points in each output pixel,
// beside the last input stretched bilinearly; GPU times; the output saved as fsr4probe-out.pfm for a look.
static void report(const float *out, size_t pitch, const float *input, const double *gpuMs) {
	double se[3] = {}, seB = 0, outMin = 1e9, outMax = -1e9;
	for (int y = 0; y < DH; y++)
		for (int x = 0; x < DW; x++) {
			float ref[3] = {}, s[3];
			for (int sy = 0; sy < 4; sy++)
				for (int sx = 0; sx < 4; sx++) {
					scene(x + (sx + 0.5) / 4, y + (sy + 0.5) / 4, s);
					for (int c = 0; c < 3; c++) ref[c] += s[c] / 16;
				}
			const double u = (x + 0.5) * RW / DW - 0.5, v = (y + 0.5) * RH / DH - 0.5;
			const int x0 = u < 0 ? 0 : (int)u, y0 = v < 0 ? 0 : (int)v, x1 = x0 + 1 < RW ? x0 + 1 : x0, y1 = y0 + 1 < RH ? y0 + 1 : y0;
			const double fx = u - x0 < 0 ? 0 : u - x0, fy = v - y0 < 0 ? 0 : v - y0;
			for (int c = 0; c < 3; c++) {
				const double o = out[y * pitch + x * 4 + c];
				const double b = (1 - fy) * ((1 - fx) * input[((size_t)y0 * RW + x0) * 4 + c] + fx * input[((size_t)y0 * RW + x1) * 4 + c]) +
				                 fy * ((1 - fx) * input[((size_t)y1 * RW + x0) * 4 + c] + fx * input[((size_t)y1 * RW + x1) * 4 + c]);
				se[c] += (o - ref[c]) * (o - ref[c]); seB += (b - ref[c]) * (b - ref[c]);
				outMin = o < outMin ? o : outMin; outMax = o > outMax ? o : outMax;
			}
		}
	const double n = (double)DW * DH;
	printf("output values %.3f..%.3f; PSNR against the supersampled scene: upscaler %.2f dB (checkerboard %.1f, zone plate %.1f, "
	       "disc %.1f), bilinear %.2f dB\n", outMin, outMax, 10 * log10(3 * n / (se[0] + se[1] + se[2])), 10 * log10(n / se[0]),
	       10 * log10(n / se[1]), 10 * log10(n / se[2]), 10 * log10(3 * n / seB));
	double sum = 0; for (int f = 4; f < FRAMES; f++) sum += gpuMs[f];
	printf("GPU time per dispatch: first %.3f ms, frames 4..%d average %.3f ms\n", gpuMs[0], FRAMES - 1, sum / (FRAMES - 4));
	FILE *pf = fopen("fsr4probe-out.pfm", "wb");  // PFM: bottom row first
	if (pf) {
		fprintf(pf, "PF\n%d %d\n-1.0\n", DW, DH);
		for (int y = DH - 1; y >= 0; y--)
			for (int x = 0; x < DW; x++) fwrite(out + y * pitch + x * 4, 4, 3, pf);
		fclose(pf);
	}
}
