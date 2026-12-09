// Metal's side of gl-level-table-probe: draws that sample at explicit LODs between draws that write the whole of their table page, over
// the level tables (textures past 15, texture handles), draws that read every level's T# for a level count, and draws with no textures.
// Thousands of draws, each its own tile, its colour worked out here.
//
//   clang -O2 -Wall -fobjc-arc test/level-table-probe.m -framework Metal -framework Foundation -framework IOKit -o /tmp/level-table-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/level-table-probe
//
// RDNA4_TEST_DRIVER is the driver executable, loaded by path, its device made directly (nothing has to be installed; without it the
// system's default device). The hash is of every pixel read back. Exit 0: every draw is right. Exit 2: the setup failed.
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>

enum { TILE = 8, COLS = 64, TILES = COLS * COLS, SIDE = TILE * COLS, TEX = 12, ROUNDS = 4, KINDS = 6 };
static const int levelsOf[TEX] = { 7, 7, 7, 3, 7, 1, 7, 2, 7, 5, 7, 4 };
static uint32_t seed = 777;
static uint32_t rnd(uint32_t n) { seed = seed * 1103515245u + 12345u; return (seed >> 16) % n; }

static NSString *const source = @R"(
#include <metal_stdlib>
using namespace metal;
constexpr sampler s(filter::nearest, mip_filter::nearest);
struct V { float4 p [[position]]; float4 c; };
static float4 corner(uint id) { return float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1); }
vertex V vsPlain(uint id [[vertex_id]]) { V v; v.p = corner(id); v.c = float4(0.2, 0.4, 0.6, 1); return v; }
vertex V vsLod(uint id [[vertex_id]], texture2d<float> t [[texture(0)]], constant float &lod [[buffer(1)]]) {
	V v; v.p = corner(id); v.c = t.sample(s, float2(0.5), level(lod)); return v; }
fragment float4 fsLod(V in [[stage_in]], texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(5)]], constant float &lod [[buffer(0)]]) {
	return (a.sample(s, float2(0.5), level(lod)) + b.sample(s, float2(0.5), level(lod))) * 0.5; }
fragment float4 fsHigh(V in [[stage_in]], texture2d<float> h [[texture(20)]]) { return (in.c + h.sample(s, float2(0.5))) * 0.5; }
fragment float4 fsArray(V in [[stage_in]], array<texture2d<float>, 4> arr [[texture(14)]], constant int &pick [[buffer(1)]]) {
	return (in.c + arr[pick].sample(s, float2(0.5))) * 0.5; }
fragment float4 fsQuery(V in [[stage_in]], texture2d<float> a [[texture(2)]]) { return float4(float(a.get_num_mip_levels()) / 8.0, 0, 0, 1); }
fragment float4 fsSolid(V in [[stage_in]]) { return in.c; }
)";

static void sample(const int *bound, int slot, int lod, double *c) {
	const int t = bound[slot];
	if (t < 0) { c[0] = c[1] = c[2] = 0; return; }
	const int l = lod < levelsOf[t] ? lod : levelsOf[t] - 1;
	c[0] = 20 * t + 10, c[1] = 30 * l + 20, c[2] = 200 - 10 * t;
}

int main(void) {
	@autoreleasepool {
		const char *driver = getenv("RDNA4_TEST_DRIVER");
		if (driver && !dlopen(driver, RTLD_NOW | RTLD_LOCAL)) { printf("load: %s\n", dlerror()); return 2; }
		id<MTLDevice> dev = nil;
		if (driver) {   // the loaded executable's own device
			io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
			dev = ((id (*)(id, SEL, io_service_t))objc_msgSend)([NSClassFromString(@"RDNA4MTLDevice") alloc], NSSelectorFromString(@"initNativeWithAcceleratorPort:"), service);
			IOObjectRelease(service);
		} else
			dev = MTLCreateSystemDefaultDevice();
		if (!dev) { printf("no device\n"); return 2; }
		printf("device class from: %s\n", class_getImageName([dev class]));
		NSError *e = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&e];
		if (!lib) { printf("compile: %s\n", e.localizedDescription.UTF8String); return 2; }
		// 0 explicit LODs; 1 vertex LOD beside texture 20; 2 vertex LOD beside handles; 3 level count; 4 texture 20 alone; 5 nothing
		NSString *const names[KINDS][2] = { { @"vsPlain", @"fsLod" }, { @"vsLod", @"fsHigh" }, { @"vsLod", @"fsArray" },
		                                    { @"vsPlain", @"fsQuery" }, { @"vsPlain", @"fsHigh" }, { @"vsPlain", @"fsSolid" } };
		id<MTLRenderPipelineState> p[KINDS];
		for (int k = 0; k < KINDS; k++) {
			MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
			d.vertexFunction = [lib newFunctionWithName:names[k][0]];
			d.fragmentFunction = [lib newFunctionWithName:names[k][1]];
			d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
			p[k] = [dev newRenderPipelineStateWithDescriptor:d error:&e];
			if (!p[k]) { printf("pipeline %d: %s\n", k, e.localizedDescription.UTF8String); return 2; }
		}
		id<MTLTexture> tex[TEX];
		for (int t = 0; t < TEX; t++) {
			MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
			d.mipmapLevelCount = levelsOf[t];
			d.storageMode = MTLStorageModeManaged;
			tex[t] = [dev newTextureWithDescriptor:d];
			for (int l = 0; l < levelsOf[t]; l++) {
				const int side = 64 >> l;
				NSMutableData *px = [NSMutableData dataWithLength:(NSUInteger)side * side * 4];
				unsigned char *b = px.mutableBytes;
				for (int i = 0; i < side * side; i++)
					b[4 * i] = 20 * t + 10, b[4 * i + 1] = 30 * l + 20, b[4 * i + 2] = 200 - 10 * t, b[4 * i + 3] = 255;
				[tex[t] replaceRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:l withBytes:b bytesPerRow:side * 4];
			}
		}
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget;
		td.storageMode = MTLStorageModePrivate;
		id<MTLTexture> target = [dev newTextureWithDescriptor:td];
		id<MTLBuffer> back = [dev newBufferWithLength:SIDE * SIDE * 4 options:MTLResourceStorageModeShared];
		id<MTLCommandQueue> q = [dev newCommandQueue];

		static double want[TILES][3];
		static int which[TILES];
		int wrong = 0, perKind[KINDS] = { 0 };
		uint64_t hash = 1469598103934665603ull;
		const int slots[] = { 0, 2, 5, 14, 15, 16, 17, 20 };
		for (int round = 0; round < ROUNDS; round++) {
			id<MTLCommandBuffer> cb = [q commandBuffer];
			MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
			pass.colorAttachments[0].texture = target;
			pass.colorAttachments[0].loadAction = MTLLoadActionClear;
			pass.colorAttachments[0].storeAction = MTLStoreActionStore;
			id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
			int fragment[32], vertex = 1;
			for (int i = 0; i < 32; i++)
				fragment[i] = -1;
			for (int i = 0; i < 8; i++)
				fragment[slots[i]] = i % TEX, [enc setFragmentTexture:tex[i % TEX] atIndex:slots[i]];
			[enc setVertexTexture:tex[vertex] atIndex:0];
			for (int d = 0; d < TILES; d++) {
				// runs of one kind, so slots are met again by the same kind and by others
				static int k;
				if (!rnd(3))
					k = (int)rnd(KINDS);
				for (int changes = (int)rnd(3); changes; changes--) {
					const int at = slots[rnd(8)];
					const int t = rnd(12) || at == 2 ? (int)rnd(TEX) : -1;
					fragment[at] = t;
					[enc setFragmentTexture:t < 0 ? nil : tex[t] atIndex:at];
				}
				if (!rnd(3))
					vertex = (int)rnd(TEX), [enc setVertexTexture:tex[vertex] atIndex:0];
				const float lod = (float)rnd(7);
				const int pick = (int)rnd(4);
				[enc setRenderPipelineState:p[k]];
				[enc setViewport:(MTLViewport){ d % COLS * TILE, d / COLS * TILE, TILE, TILE, 0, 1 }];
				[enc setVertexBytes:&lod length:sizeof lod atIndex:1];
				[enc setFragmentBytes:&lod length:sizeof lod atIndex:0];
				[enc setFragmentBytes:&pick length:sizeof pick atIndex:1];
				double x[3] = { 0 }, y[3] = { 0 }, v[3] = { 51, 102, 153 };
				const int vbound[1] = { vertex };
				if (k == 1 || k == 2)
					sample(vbound, 0, (int)lod, v);
				switch (k) {
				case 0: sample(fragment, 0, (int)lod, x); sample(fragment, 5, (int)lod, y); break;
				case 1: case 4: sample(fragment, 20, 0, x); memcpy(y, v, sizeof v); break;
				case 2: sample(fragment, 14 + pick, 0, x); memcpy(y, v, sizeof v); break;
				case 3: x[0] = y[0] = levelsOf[fragment[2]] * 255.0 / 8; break;
				case 5: memcpy(x, v, sizeof v); memcpy(y, v, sizeof v); break;
				}
				for (int c = 0; c < 3; c++)
					want[d][c] = (x[c] + y[c]) / 2;
				which[d] = k;
				[enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
			}
			[enc endEncoding];
			id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
			[blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE, 1)
			             toBuffer:back destinationOffset:0 destinationBytesPerRow:SIDE * 4 destinationBytesPerImage:SIDE * SIDE * 4];
			[blit endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			if (cb.error) { printf("command buffer: %s\n", cb.error.localizedDescription.UTF8String); return 2; }
			const unsigned char *got = back.contents;
			for (size_t i = 0; i < SIDE * SIDE * 4; i++)
				hash = (hash ^ got[i]) * 1099511628211ull;
			for (int d = 0; d < TILES; d++) {
				const unsigned char *px = got + 4 * ((d / COLS * TILE + 4) * SIDE + d % COLS * TILE + 4);
				if (abs(px[0] - (int)want[d][0]) > 2 || abs(px[1] - (int)want[d][1]) > 2 || abs(px[2] - (int)want[d][2]) > 2) {
					perKind[which[d]]++;
					if (wrong++ < 8)
						printf("FAIL round %d draw %d kind %d: %d,%d,%d wanted %.0f,%.0f,%.0f\n", round, d, which[d], px[0], px[1], px[2], want[d][0],
						       want[d][1], want[d][2]);
				}
			}
		}
		printf("%s: %d of %d draws wrong, hash %016llx (by kind:", dev.name.UTF8String, wrong, ROUNDS * TILES, hash);
		for (int k = 0; k < KINDS; k++)
			printf(" %d", perKind[k]);
		printf(")\n");
		return wrong ? 1 : 0;
	}
}
