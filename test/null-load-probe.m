// Loads through a null pointer in render shaders, and a shader too long for its slot.
//
// !! "draw" runs a vertex and a fragment shader that load through a null pointer. A translator without the null-load guard makes that
// !! stall the gfx queue until the Mac is powered off. The probe draws only after the driver's own translator, run again on the very AIR
// !! the driver translated, says it guarded both shaders; do not remove that check.
//
//   clang -fobjc-arc -O2 test/null-load-probe.m -framework Foundation -framework Metal -framework IOKit -o /tmp/null-load-probe
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/null-load-probe          # nothing loads through null
//   RDNA4_TEST_DRIVER=<bundle>/Contents/MacOS/AMDRadeonRDNA4MTLDriver /tmp/null-load-probe draw     # the two null loads, on the card
//
// RDNA4_TEST_DRIVER names the driver executable to load by path (the bundle's air2amdgpu in Contents/Helpers is its translator);
// without it the probe runs on Metal's default device.
//
// Without "draw": a vertex shader longer than its 130048 byte slot gives a pipeline whose draws are left out, not an error (safe on any
// driver: an older one fails the pipeline), a shader whose local array would need scratch with the guard draws what it computes, and the
// translator reports both null-load shaders guarded.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <sys/stat.h>
#include <unistd.h>

@protocol ProbeDevice <MTLDevice>
- (instancetype)initNativeWithAcceleratorPort:(io_service_t)service;
@end

// The device the probe runs on: the driver executable RDNA4_TEST_DRIVER names, loaded by path (nothing has to be installed), else Metal's
// default device (the installed driver, or one a shim loaded first).
static id<MTLDevice> openDevice(void)
{
	const char *path = getenv("RDNA4_TEST_DRIVER");
	if (!path)
		return MTLCreateSystemDefaultDevice();
	if (!dlopen(path, RTLD_NOW | RTLD_LOCAL)) {
		fprintf(stderr, "load: %s\n", dlerror());
		return nil;
	}
	Class cls = NSClassFromString(@"RDNA4MTLDevice");
	const char *loadedImage = cls ? class_getImageName(cls) : NULL;
	struct stat requested, loaded;
	if (!loadedImage || stat(path, &requested) || stat(loadedImage, &loaded) || requested.st_dev != loaded.st_dev ||
	    requested.st_ino != loaded.st_ino) {
		fprintf(stderr, "the device class did not come from the requested executable\n");
		return nil;
	}
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA4Accelerator"));
	if (!service) {
		fprintf(stderr, "no RDNA4 accelerator service\n");
		return nil;
	}
	id<MTLDevice> device = [(id<ProbeDevice>)[cls alloc] initNativeWithAcceleratorPort:service];
	IOObjectRelease(service);
	return device;
}

static int failed;
static void check(int ok, NSString *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what.UTF8String); failed += !ok; }

// vnull reads its matrix, fnull its colour, through a pointer kept in a bound buffer
static NSString *const kSource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct M { constant float4x4 *m; };\n"
     "struct C { constant float4 *c; };\n"
     "static float4 corner(uint i) { return float4(i == 1 || i == 3 ? 1 : -1, i >= 2 ? 1 : -1, 0, 1); }\n"
     "vertex float4 vnull(uint i [[vertex_id]], constant M &u [[buffer(0)]]) { return u.m[0] * corner(i); }\n"
     "vertex float4 vquad(uint i [[vertex_id]]) { return corner(i); }\n"
     "fragment float4 fgreen() { return float4(0, 1, 0, 1); }\n"
     "fragment float4 fnull(constant C &u [[buffer(0)]]) { return u.c[0]; }\n";

// A vertex function of `lines` lines that cannot be folded away; 2600 come out well over 130048 bytes of code
static NSString *longSource(int lines)
{
	NSMutableString *s = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\n"
	    "vertex float4 vlong(uint i [[vertex_id]], constant float *k [[buffer(0)]]) {\n  float x = i * 0.001f;\n"];
	for (int n = 0; n < lines; n++)
		[s appendFormat:@"  x = fma(sin(x * k[%d] + %d.25f), k[%d], x * 0.37f + cos(x + k[%d]));\n", n % 64, n % 7, (n + 3) % 64, (n + 11) % 64];
	[s appendString:@"  return float4(i == 1 || i == 3 ? 1 : -1, i >= 2 ? 1 : -1, 0, 1 + 0.000001f * x);\n}\n"
	     "fragment float4 fgreen2() { return float4(0, 1, 0, 1); }\n"];
	return s;
}

// A local array filled and read by loops. LLVM unrolls both and keeps the array in registers; with the guard's instructions on the three
// loads the first loop is past what it unrolls, and the array would go to scratch (as in vkQuake's MD5 vertex shader). Reads no null.
static NSString *const kArraySource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct V { float4 position [[position]]; float4 colour; };\n"
     "vertex V varray(uint v [[vertex_id]], const device float4 *j [[buffer(0)]]) {\n"
     "  float4 t[20];\n"
     "  for (uint i = 0; i < 20; i++) {\n"
     "    float4 q = 0;\n"
     "    q += j[uint(j[v].w) + i];\n"
     "    q += j[uint(j[v + 1].w) + i];\n"
     "    q += j[uint(j[v + 2].w) + i];\n"
     "    t[i] = q;\n"
     "  }\n"
     "  float4 p = 0;\n"
     "  for (uint i = 0; i < 20; i++)\n"
     "    p = p * t[(i * 7) % 20] + t[i];\n"
     "  V o;\n"
     "  o.position = float4(v == 1 || v == 3 ? 1 : -1, v >= 2 ? 1 : -1, 0, 1);\n"
     "  o.colour = float4(p.xyz, 1);\n"
     "  return o;\n"
     "}\n"
     "fragment float4 fvary(V in [[stage_in]]) { return in.colour; }\n";

static id<MTLRenderPipelineState> pipeline(id<MTLDevice> device, id<MTLLibrary> lib, NSString *vertex, NSString *fragment)
{
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.vertexFunction = [lib newFunctionWithName:vertex];
	d.fragmentFunction = [lib newFunctionWithName:fragment];
	d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	NSError *error = nil;
	id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:d error:&error];
	if (!state)
		printf("     %s / %s: %s\n", vertex.UTF8String, fragment.UTF8String, error.localizedDescription.UTF8String);
	return state;
}

// A quad into a 64x64 target cleared to blue: its middle pixel, and whether the command buffer completed
static BOOL draw(id<MTLDevice> device, id<MTLRenderPipelineState> state, id<MTLBuffer> vertexBuffer, id<MTLBuffer> fragmentBuffer, uint32_t *middle)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> t = [device newTextureWithDescriptor:td];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
	rp.colorAttachments[0].texture = t;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	id<MTLCommandBuffer> cb = [[device newCommandQueue] commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
	[e setRenderPipelineState:state];
	if (vertexBuffer)
		[e setVertexBuffer:vertexBuffer offset:0 atIndex:0];
	if (fragmentBuffer)
		[e setFragmentBuffer:fragmentBuffer offset:0 atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	[t getBytes:middle bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(32, 32, 1, 1) mipmapLevel:0];
	return cb.status == MTLCommandBufferStatusCompleted;
}

// Whether `helper` guards `name`, asked of the AIR the driver translated in this process (kept in the temporary directory because of
// RDNA4_KEEP_AIR): it is translated once more with RDNA4_AIR2AMDGPU_GUARDLOG, which runs nothing on the card.
static BOOL guarded(NSString *helper, NSString *name)
{
	NSString *dir = NSTemporaryDirectory(), *air = nil;
	NSString *prefix = [NSString stringWithFormat:@"rdna4mtl-%d-%@-", getpid(), name];
	for (NSString *file in [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil])
		if ([file hasPrefix:prefix] && [file containsString:@".bc."])
			air = [dir stringByAppendingPathComponent:file];
	if (!air)
		return NO;
	NSString *out = [air stringByAppendingString:@".out"];
	NSTask *task = [NSTask new];
	task.executableURL = [NSURL fileURLWithPath:helper];
	task.arguments = @[ air, name, out ];
	NSMutableDictionary *env = [NSProcessInfo.processInfo.environment mutableCopy];
	env[@"RDNA4_AIR2AMDGPU_GUARDLOG"] = @"1";
	[env removeObjectForKey:@"DYLD_INSERT_LIBRARIES"];
	task.environment = env;
	NSPipe *said = [NSPipe pipe];
	task.standardOutput = said;
	task.standardError = said;
	if (![task launchAndReturnError:nil])
		return NO;
	NSString *text = [[NSString alloc] initWithData:[said.fileHandleForReading readDataToEndOfFile] encoding:NSUTF8StringEncoding];
	[task waitUntilExit];
	[NSFileManager.defaultManager removeItemAtPath:out error:nil];
	return !task.terminationStatus && [text containsString:@": guarded\n"] && ![text containsString:@"compiled again without"];
}

// the AIR kept for the check above
static void removeKeptAir(void)
{
	NSString *dir = NSTemporaryDirectory(), *prefix = [NSString stringWithFormat:@"rdna4mtl-%d-", getpid()];
	for (NSString *file in [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil])
		if ([file hasPrefix:prefix])
			[NSFileManager.defaultManager removeItemAtPath:[dir stringByAppendingPathComponent:file] error:nil];
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		const BOOL wantDraw = argc > 1 && !strcmp(argv[1], "draw");
		setenv("RDNA4_KEEP_AIR", "1", 1);
		atexit(removeKeptAir);
		id<MTLDevice> device = openDevice();
		if (!device) {
			fprintf(stderr, "no device\n");
			return 2;
		}
		const char *image = class_getImageName(object_getClass(device));
		NSString *helper = [[[@(image ?: "") stringByDeletingLastPathComponent] stringByDeletingLastPathComponent]
		    stringByAppendingPathComponent:@"Helpers/air2amdgpu"];
		printf("device %s\ntranslator %s\n", device.name.UTF8String, helper.UTF8String);

		// A shader that does not fit its slot
		NSError *error = nil;
		id<MTLLibrary> longLib = [device newLibraryWithSource:longSource(2600) options:nil error:&error];
		if (!longLib) {
			fprintf(stderr, "library: %s\n", error.localizedDescription.UTF8String);
			return 2;
		}
		id<MTLRenderPipelineState> tooLong = pipeline(device, longLib, @"vlong", @"fgreen2");
		check(tooLong != nil, @"a vertex shader longer than its slot gives a pipeline");
		if (tooLong) {
			uint32_t middle = 0;
			const float k[64] = { 0 };
			id<MTLBuffer> constants = [device newBufferWithBytes:k length:sizeof k options:MTLResourceStorageModeShared];
			check(draw(device, tooLong, constants, nil, &middle) && middle == 0xff0000ffu,
			      [NSString stringWithFormat:@"its draw completes and is left out (pixel 0x%08x, cleared 0xff0000ff)", middle]);
		}

		// A shader that needs scratch only with the guard on: compiled without it, not refused, and it computes what the CPU does
		id<MTLLibrary> arrayLib = [device newLibraryWithSource:kArraySource options:nil error:&error];
		if (!arrayLib) {
			fprintf(stderr, "library: %s\n", error.localizedDescription.UTF8String);
			return 2;
		}
		id<MTLRenderPipelineState> array = pipeline(device, arrayLib, @"varray", @"fvary");
		check(array != nil, @"a vertex shader whose local array would need scratch with the guard gives a pipeline");
		if (array) {
			float values[32][4] = { { 0 } }, t[20][3], p[3] = { 0 };
			for (int i = 0; i < 20; i++) {
				values[i][0] = 0.1f * (i % 3), values[i][1] = 0.12f * (i % 2), values[i][2] = 0.05f * (i % 5);
				for (int c = 0; c < 3; c++)
					t[i][c] = 3 * values[i][c];
			}
			for (int i = 0; i < 20; i++)
				for (int c = 0; c < 3; c++)
					p[c] = p[c] * t[(i * 7) % 20][c] + t[i][c];
			uint32_t middle = 0;
			id<MTLBuffer> buffer = [device newBufferWithBytes:values length:sizeof values options:MTLResourceStorageModeShared];
			BOOL right = draw(device, array, buffer, nil, &middle);
			for (int c = 0; c < 3; c++)   // (the pixel is BGRA: red in bits 16-23)
				right = right && fabsf((float)((middle >> (16 - 8 * c)) & 0xff) - 255 * fminf(p[c], 1)) <= 2;
			check(right, [NSString stringWithFormat:@"its draw gives the colour the CPU computes (pixel 0x%08x, wanted %.0f %.0f %.0f)",
			                                       middle, 255 * fminf(p[0], 1), 255 * fminf(p[1], 1), 255 * fminf(p[2], 1)]);
			printf("     (the translator %s this one)\n", guarded(helper, @"varray") ? "guards" : "does not guard");
		}

		// The two shaders that load through a pointer: built, and the translator asked whether it guards them
		id<MTLLibrary> lib = [device newLibraryWithSource:kSource options:nil error:&error];
		if (!lib) {
			fprintf(stderr, "library: %s\n", error.localizedDescription.UTF8String);
			return 2;
		}
		id<MTLRenderPipelineState> vertexLoad = pipeline(device, lib, @"vnull", @"fgreen");
		id<MTLRenderPipelineState> fragmentLoad = pipeline(device, lib, @"vquad", @"fnull");
		check(vertexLoad && fragmentLoad, @"the pipelines with the loads are made");
		const BOOL otherTranslator = getenv("RDNA4_AIR2AMDGPU") || getenv("RDNA4_AIR2AMDGPU_NOGUARD") || getenv("RDNA4_AIR2AMDGPU_FRAGCAP");
		const BOOL vertexGuarded = !otherTranslator && guarded(helper, @"vnull");
		const BOOL fragmentGuarded = !otherTranslator && guarded(helper, @"fnull");
		check(vertexGuarded, @"the translator guards the vertex shader's load");
		check(fragmentGuarded, @"the translator guards the fragment shader's load");

		if (wantDraw && (!vertexLoad || !fragmentLoad || !vertexGuarded || !fragmentGuarded)) {
			printf("NOT drawing the null loads: the guard is not confirmed, and without it they hang the card\n");
		} else if (wantDraw) {
			fflush(stdout);
			const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 }, green[4] = { 0, 1, 0, 1 };
			// reached by address only: kept alive to the end of the block
			__attribute__((objc_precise_lifetime)) id<MTLBuffer> matrix = [device newBufferWithBytes:identity length:sizeof identity options:MTLResourceStorageModeShared];
			__attribute__((objc_precise_lifetime)) id<MTLBuffer> colour = [device newBufferWithBytes:green length:sizeof green options:MTLResourceStorageModeShared];
			const uint64_t pointers[3] = { matrix.gpuAddress, colour.gpuAddress, 0 };
			id<MTLBuffer> toMatrix = [device newBufferWithBytes:&pointers[0] length:8 options:MTLResourceStorageModeShared];
			id<MTLBuffer> toColour = [device newBufferWithBytes:&pointers[1] length:8 options:MTLResourceStorageModeShared];
			id<MTLBuffer> toNull = [device newBufferWithBytes:&pointers[2] length:8 options:MTLResourceStorageModeShared];
			uint32_t middle = 0;
			BOOL done = draw(device, vertexLoad, toMatrix, nil, &middle);
			check(done && middle == 0xff00ff00u, [NSString stringWithFormat:@"vertex, valid pointer: the quad is green (0x%08x)", middle]);
			done = draw(device, vertexLoad, toNull, nil, &middle);
			check(done && middle == 0xff0000ffu, [NSString stringWithFormat:@"vertex, null pointer: finishes, a zero matrix draws nothing (0x%08x)", middle]);
			done = draw(device, fragmentLoad, nil, toColour, &middle);
			check(done && middle == 0xff00ff00u, [NSString stringWithFormat:@"fragment, valid pointer: green (0x%08x)", middle]);
			done = draw(device, fragmentLoad, nil, toNull, &middle);
			check(done && middle == 0x00000000u, [NSString stringWithFormat:@"fragment, null pointer: finishes with zeros (0x%08x)", middle]);
		}
		printf("%s\n", failed ? "FAIL" : "PASS");
		return failed != 0;
	}
}
