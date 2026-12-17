// texture-null-offset-probe: is_null_texture and samples with a run-time texel offset (Weather's wind map: MPS's Lanczos scale and its
// wind shaders), on the default Metal device (the installed driver).
//   clang -arch x86_64 -mmacosx-version-min=14.0 -fobjc-arc -framework Metal -framework MetalPerformanceShaders -framework Foundation \
//         test/texture-null-offset-probe.m -o texture-null-offset-probe
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>

static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
	"kernel void nulls(texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]], device uint *out [[buffer(0)]]) {\n"
	"  out[0] = is_null_texture(a) ? 1 : 0; out[1] = is_null_texture(b) ? 1 : 0; }\n"
	// each thread: the texel at a coordinate, offset by (dx, dy) read from a buffer, and by the same offset as constants
	// (the sampler from the host: normalized coordinates, or pixel ones with the coordinates scaled by the texture's size)
	"kernel void runtime(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], device const int2 *o [[buffer(0)]], device float4 *out [[buffer(1)]],\n"
	"                    constant float2 &scale [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
	"  float2 c = float2(0.3 + 0.05 * (i % 8), 0.2 + 0.07 * (i / 8)) * scale; out[i] = t.sample(s, c, o[i % 9]); }\n"
	"kernel void fixed(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], device float4 *out [[buffer(0)]], constant float2 &scale [[buffer(2)]],\n"
	"                  uint i [[thread_position_in_grid]]) {\n"
	"  float2 c = float2(0.3 + 0.05 * (i % 8), 0.2 + 0.07 * (i / 8)) * scale; float4 r;\n"
	"  switch (i % 9) { case 0: r = t.sample(s, c, int2(-3, 0)); break; case 1: r = t.sample(s, c, int2(-2, 1)); break;\n"
	"  case 2: r = t.sample(s, c, int2(-1, -2)); break; case 3: r = t.sample(s, c, int2(0, 0)); break; case 4: r = t.sample(s, c, int2(1, 3)); break;\n"
	"  case 5: r = t.sample(s, c, int2(2, -1)); break; case 6: r = t.sample(s, c, int2(3, 2)); break; case 7: r = t.sample(s, c, int2(4, -4)); break;\n"
	"  default: r = t.sample(s, c, int2(-4, 4)); break; } out[i] = r; }\n";

int main(void) { @autoreleasepool {
	id<MTLDevice> d = MTLCreateSystemDefaultDevice();
	printf("device %s\n", d.name.UTF8String);
	NSError *e = nil;
	id<MTLLibrary> lib = [d newLibraryWithSource:source options:nil error:&e];
	if (!lib) { printf("library: %s\n", e.description.UTF8String); return 1; }
	id<MTLCommandQueue> q = [d newCommandQueue];
	int failed = 0, cases = 0;

	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:37 height:29 mipmapped:NO];
	td.usage = MTLTextureUsageShaderRead;
	id<MTLTexture> tex = [d newTextureWithDescriptor:td];
	float *px = malloc(37 * 29 * 16);
	for (int i = 0; i < 37 * 29 * 4; i++) px[i] = (float)((i * 7919) % 1000) / 1000.0f;
	[tex replaceRegion:MTLRegionMake2D(0, 0, 37, 29) mipmapLevel:0 withBytes:px bytesPerRow:37 * 16];

	// is_null_texture: slot 0 bound, slot 1 not
	{
		id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"nulls"] error:&e];
		id<MTLBuffer> out = [d newBufferWithLength:8 options:MTLResourceStorageModeShared];
		memset(out.contents, 0xee, 8);
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
		[ce setComputePipelineState:p]; [ce setTexture:tex atIndex:0]; [ce setBuffer:out offset:0 atIndex:0];
		[ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
		const uint32_t *o = out.contents;
		cases++; if (!p || o[0] != 0 || o[1] != 1) failed++;
		printf("%s is_null_texture: bound %u, unbound %u (want 0, 1)%s\n", p && o[0] == 0 && o[1] == 1 ? "ok  " : "FAIL", o[0], o[1], p ? "" : " no pipeline");
	}
	// run-time offsets against constant ones, through a sampler of normalized coordinates and one of pixel coordinates
	for (int pixels = 0; pixels < 2; pixels++) {
		enum { n = 64 };
		const int32_t offs[9][2] = {{-3, 0}, {-2, 1}, {-1, -2}, {0, 0}, {1, 3}, {2, -1}, {3, 2}, {4, -4}, {-4, 4}};
		const float scale[2] = {pixels ? 37.0f : 1.0f, pixels ? 29.0f : 1.0f};
		MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
		sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
		sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
		sd.normalizedCoordinates = !pixels;
		id<MTLSamplerState> ss = [d newSamplerStateWithDescriptor:sd];
		id<MTLComputePipelineState> pr = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"runtime"] error:&e];
		id<MTLComputePipelineState> pc = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fixed"] error:&e];
		id<MTLBuffer> ob = [d newBufferWithBytes:offs length:sizeof offs options:MTLResourceStorageModeShared];
		id<MTLBuffer> rr = [d newBufferWithLength:n * 16 options:MTLResourceStorageModeShared], rc = [d newBufferWithLength:n * 16 options:MTLResourceStorageModeShared];
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
		[ce setComputePipelineState:pr]; [ce setTexture:tex atIndex:0]; [ce setSamplerState:ss atIndex:0];
		[ce setBuffer:ob offset:0 atIndex:0]; [ce setBuffer:rr offset:0 atIndex:1]; [ce setBytes:scale length:sizeof scale atIndex:2];
		[ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(n, 1, 1)];
		[ce setComputePipelineState:pc]; [ce setBuffer:rc offset:0 atIndex:0];
		[ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(n, 1, 1)];
		[ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
		const float *a = rr.contents, *c = rc.contents;
		float worst = 0;
		for (int i = 0; i < n * 4; i++) worst = fmaxf(worst, fabsf(a[i] - c[i]));
		cases++; if (!pr || !pc || worst > 1e-3f) failed++;
		printf("%s run-time offsets, %s coordinates: %d samples, largest difference from constant offsets %.6f%s\n", pr && pc && worst <= 1e-3f ? "ok  " : "FAIL",
		       pixels ? "pixel" : "normalized", n, worst, pr && pc ? "" : " no pipeline");
	}
	// MPS's Lanczos scale (run-time offsets inside): a constant image stays constant, a horizontal ramp stays a ramp
	{
		MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:16 mipmapped:NO];
		sd.usage = MTLTextureUsageShaderRead;
		MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:160 height:40 mipmapped:NO];
		dd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
		id<MTLTexture> src = [d newTextureWithDescriptor:sd], dst = [d newTextureWithDescriptor:dd];
		uint8_t sp[64 * 16 * 4];
		for (int y = 0; y < 16; y++) for (int x = 0; x < 64; x++) { uint8_t *q4 = sp + (y * 64 + x) * 4; q4[0] = (uint8_t)(x * 4); q4[1] = 128; q4[2] = 200; q4[3] = 255; }
		[src replaceRegion:MTLRegionMake2D(0, 0, 64, 16) mipmapLevel:0 withBytes:sp bytesPerRow:256];
		MPSImageLanczosScale *l = [[MPSImageLanczosScale alloc] initWithDevice:d];
		l.edgeMode = MPSImageEdgeModeClamp;   // (the default reads zeros past the edges: a dark border)
		id<MTLCommandBuffer> cb = [q commandBuffer];
		[l encodeToCommandBuffer:cb sourceTexture:src destinationTexture:dst];
		[cb commit]; [cb waitUntilCompleted];
		uint8_t dp[160 * 40 * 4];
		[dst getBytes:dp bytesPerRow:640 fromRegion:MTLRegionMake2D(0, 0, 160, 40) mipmapLevel:0];
		int badConst = 0, badRamp = 0, lastX = -1;
		for (int y = 0; y < 40; y++) for (int x = 0; x < 160; x++) {
			const uint8_t *q4 = dp + (y * 160 + x) * 4;
			if (abs(q4[1] - 128) > 2 || abs(q4[2] - 200) > 2 || q4[3] < 253) badConst++;
			const float want = ((x + 0.5f) * 64 / 160 - 0.5f) * 4;   // the ramp at this pixel's centre
			if (x > 8 && x < 151 && fabsf(q4[0] - want) > 6) badRamp++;
		}
		(void)lastX;
		if (getenv("PROBE_DUMP"))
			for (int y = 0; y < 40; y += 3) {
				printf("  y %2d:", y);
				for (int x = 0; x < 160; x += 2) putchar(dp[(y * 160 + x) * 4 + 3] < 128 ? '.' : '#');
				printf("  r@x40 %u\n", dp[(y * 160 + 40) * 4]);
			}
		cases++; if (badConst || badRamp || cb.error) failed++;
		printf("%s MPS Lanczos 64x16 -> 160x40: %d pixels off the constant channels, %d off the ramp%s\n", !badConst && !badRamp && !cb.error ? "ok  " : "FAIL",
		       badConst, badRamp, cb.error ? " (command buffer error)" : "");
	}
	printf("%d of %d cases failed\n", failed, cases);
	return failed != 0;
} }
