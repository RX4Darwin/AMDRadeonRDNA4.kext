// RDNA4JpegDecoder (RDNA4JpegDecoder.h). The decode command is Mesa's (src/amd/common/ac_vcn_dec.c, vcn_jpeg_build_decode_cmd,
// RDECODE_JPEG_VER_3 as VCN 5.0.0 takes it: no cropping, no colour conversion; MIT licence, docs/licenses.md); the rest is the
// driver's.
#include "RDNA4JpegDecoder.h"

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <os/log.h>

#include <mutex>
#include <unistd.h>
#include <string.h>
#include <vector>

#include "../../../userspace/vulkan/navi48_native_abi.h"

#define LOG(...) os_log_error(log(), "rdna4va: jpeg: " __VA_ARGS__)

namespace rdna4jpeg {

namespace {

os_log_t log() {
	static os_log_t l = os_log_create("org.rdna4.va", "jpeg");
	return l;
}

constexpr uint64_t kMaxBuffer = 64ull << 20;   // the kext's largest system-memory buffer (N48N kSystemMaxBuffer)

// The process's connection: one of the kext's three, held while any decoder lives. Decodes take turns (one JPEG engine).
struct Device {
	std::mutex lock;
	io_connect_t conn = 0;
	uint32_t ctx = 0, users = 0, generation = 1;   // (a new connection, a new generation: buffers of older ones are gone)
	uint64_t nextVa = 0x400000000ull;
} dev;

kern_return_t call(uint32_t selector, const uint64_t *in, uint32_t nIn, const void *structIn, size_t structInSize, uint64_t *out,
                   uint32_t nOut, void *structOut = nullptr, size_t structOutSize = 0) {
	return IOConnectCallMethod(dev.conn, selector, in, nIn, structIn, structInSize, out, nOut ? &nOut : nullptr, structOut,
	                           structOutSize ? &structOutSize : nullptr);
}

// The connection opened (the accelerator's, as RADV opens it in a sandboxed process, else the compute service's), greeted, a
// context made; false if the kext has no JPEG queue. dev.lock held.
bool openLocked() {
	for (int i = 0; i < 2 && !dev.conn; i++) {
		io_service_t s = IOServiceGetMatchingService(MACH_PORT_NULL, i ? IOServiceMatching("RDNA4ComputeService")
		                                                                : IOServiceNameMatching("RDNA4Accelerator"));
		if (!s)
			continue;
		if (IOServiceOpen(s, mach_task_self(), N48N_UC_TYPE, &dev.conn) != KERN_SUCCESS)
			dev.conn = 0;
		IOObjectRelease(s);
	}
	if (!dev.conn) {
		LOG("no connection to the card (none free, or the kext is not running)");
		return false;
	}
	const uint64_t hello[2] = { N48N_ABI_VERSION, 0 };
	uint64_t greeting[4] = {};
	n48n_info info {};
	const n48n_ctx alloc { N48N_CTX_OP_ALLOC, 0, 0, 0 };
	n48n_ctx reply {};
	if (call(N48N_SEL_HELLO, hello, 2, nullptr, 0, greeting, 4) || call(N48N_SEL_QUERYINFO, nullptr, 0, nullptr, 0, nullptr, 0, &info, sizeof(info)) ||
	    !(info.flags & N48N_INFO_JPEG) || call(N48N_SEL_CTX, nullptr, 0, &alloc, sizeof(alloc), nullptr, 0, &reply, sizeof(reply))) {
		LOG("the card has no JPEG queue (flags 0x%x, ABI minor %u)", info.flags, info.reserved[2]);
		IOServiceClose(dev.conn);
		dev.conn = 0;
		return false;
	}
	dev.ctx = reply.op;
	LOG("connection open: address space %u", info.vmid);
	return true;
}

uint64_t align(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

// After work the kext counted lost: the connection is finished (N48N aborts every later call), so it is made again.
void reopenLocked() {
	IOServiceClose(dev.conn);
	dev.conn = 0;
	dev.generation++;
	if (!openLocked())
		LOG("the connection could not be made again: JPEG decoding is off in this process");
}

// The picture's layout in its buffer: each plane's offset and the pitch the decoder is given (bytes for NV12's and the
// planar layouts' planes; luma samples for YUYV, two bytes each), rows of a 16-line-aligned height.
struct Layout { uint32_t pitch, rowBytes, planes; uint64_t offset[3], bytes; };

Layout layout(const jpeg::Image &image) {
	const uint32_t w = uint32_t(align(image.width, 16)), h = uint32_t(align(image.height, 16));
	Layout l {};
	l.pitch = uint32_t(align(w, 256));
	l.rowBytes = image.sampling == jpeg::Sampling::k422 ? 2 * l.pitch : l.pitch;
	const uint64_t plane = uint64_t(l.rowBytes) * h;
	switch (image.sampling) {
	case jpeg::Sampling::k420: l.planes = 2, l.offset[1] = plane, l.bytes = plane + plane / 2;
		break;
	case jpeg::Sampling::k444: l.planes = 3, l.offset[1] = plane, l.offset[2] = 2 * plane, l.bytes = 3 * plane; break;
	default: l.planes = 1, l.bytes = plane; break;
	}
	return l;
}

// vcn_jpeg_build_decode_cmd, RDECODE_JPEG_VER_3 without crop or format conversion: register writes (type 0) and waits
// (condition 3, type 3) in the decoder's internal numbering. The waits pass at once on the card (docs/jpeg-plan.md); they are
// kept as Mesa has them.
std::vector<uint32_t> decodeCommand(uint64_t stream, uint32_t streamBytes, uint64_t picture, const Layout &l) {
	std::vector<uint32_t> c;
	auto set = [&](uint32_t reg, uint32_t value, uint32_t cond = 0, uint32_t type = 0) {
		c.push_back((reg & 0x3ffff) | (cond & 0xf) << 24 | (type & 0xf) << 28);
		c.push_back(value);
	};
	enum : uint32_t {
		Cntl = 0x4000, RbBase = 0x4001, RbWptr = 0x4002, RbRptr = 0x4003, RbSize = 0x4004, IntEn = 0x400a, TierCntl2 = 0x400e,
		RoiStart = 0x401b, RoiStride = 0x401c, OutbufCntl = 0x4040, OutbufWptr = 0x4041, OutbufRptr = 0x4042, Pitch = 0x4043,
		UvPitch = 0x4044, YTiling = 0x4048, UvTiling = 0x4049, AddrMode = 0x404b, SoftRst = 0x4051, FcSpsInfo = 0x4052,
		CondRdTimer = 0x408e, RefData = 0x408f, ReadLo = 0x40b2, ReadHi = 0x40b3, WriteLo = 0x40b4, WriteHi = 0x40b5,
		LumaBase = 0x41c0, ChromaBase = 0x41c1, ChromaVBase = 0x41c2,
	};
	set(SoftRst, 1);                                  // soft reset, asserted and released in the SCLK domain
	set(CondRdTimer, 0x01400200);
	set(RefData, 1u << 16);
	set(SoftRst, 1u << 16, 3, 3);
	set(SoftRst, 0);
	set(RefData, 0);
	set(SoftRst, 1u << 16, 3, 3);
	set(ReadHi, uint32_t(stream >> 32)), set(ReadLo, uint32_t(stream));
	set(RbBase, 0), set(RbSize, 0xfffffff0), set(RbWptr, streamBytes >> 2);
	set(Pitch, l.pitch >> 4), set(UvPitch, l.planes > 1 ? l.pitch >> 4 : 0);
	set(AddrMode, 0), set(YTiling, 0), set(UvTiling, 0);   // linear
	set(WriteHi, uint32_t(picture >> 32)), set(WriteLo, uint32_t(picture));
	set(LumaBase, uint32_t(l.offset[0])), set(ChromaBase, uint32_t(l.offset[1])), set(ChromaVBase, uint32_t(l.offset[2]));
	set(RoiStart, 0), set(RoiStride, 1u << 16 | 1);
	set(FcSpsInfo, 1 | 1u << 5 | 255u << 8);
	set(TierCntl2, 0);
	set(OutbufRptr, 0);
	set(OutbufCntl, (0x1587 & ~0x180u) | 1u << 7 | 1u << 6);
	set(IntEn, 0xfffffffe);
	set(Cntl, 0x6);                                   // start
	set(RefData, streamBytes >> 2);                   // the whole stream fetched
	set(CondRdTimer, 0x01400200);
	set(RbRptr, 0xffffffff, 3, 3);
	set(RefData, 0xffffffff);                         // the output idle
	set(OutbufWptr, 1, 3, 3);
	set(Cntl, 0x4);                                   // stop (needed: without it the decoder wrote nothing, card 2026-11-29)
	return c;
}

} // namespace

OSType pixelFormat(jpeg::Sampling s) {
	return s == jpeg::Sampling::k422 ? kCVPixelFormatType_422YpCbCr8FullRange
	     : s == jpeg::Sampling::k444 ? kCVPixelFormatType_444YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

std::unique_ptr<Decoder> Decoder::make() {
	std::lock_guard<std::mutex> g(dev.lock);
	if (!dev.users && !openLocked())
		return nullptr;
	dev.users++;
	return std::unique_ptr<Decoder>(new Decoder);
}

Decoder::~Decoder() {
	std::lock_guard<std::mutex> g(dev.lock);
	for (Buffer *b : { &ib_, &stream_, &picture_ })
		if (b->handle && b->generation == dev.generation && dev.conn) {
			IOConnectUnmapMemory64(dev.conn, b->handle, mach_task_self(), mach_vm_address_t(b->cpu));
			const uint64_t h = b->handle;
			call(N48N_SEL_BOFREE, &h, 1, nullptr, 0, nullptr, 0);   // (the kext unmaps it from the GPU's address space too)
		}
	if (!--dev.users && dev.conn) {
		IOServiceClose(dev.conn);
		dev.conn = 0;
	}
}

// `b` at least `bytes` long: system memory, mapped for the card (readable, writable, executable: a command buffer must be)
// and for the CPU. dev.lock held.
bool Decoder::reserve(Buffer &b, uint64_t bytes) {
	if (b.handle && b.generation != dev.generation)
		b = Buffer {};
	if (!dev.conn)
		return false;
	if (b.bytes >= bytes)
		return true;
	if (b.handle) {
		IOConnectUnmapMemory64(dev.conn, b.handle, mach_task_self(), mach_vm_address_t(b.cpu));
		const uint64_t h = b.handle;
		call(N48N_SEL_BOFREE, &h, 1, nullptr, 0, nullptr, 0);
		b = Buffer {};
	}
	bytes = align(bytes, 64 << 10);
	const n48n_gem_create_in in { bytes, 4096, N48N_GEM_DOMAIN_GTT, 0 };
	uint64_t out[4] = {};
	if (call(N48N_SEL_BOCREATE, nullptr, 0, &in, sizeof(in), out, 4))
		return false;
	b.handle = uint32_t(out[0]);
	n48n_gem_va v {};
	v.handle = b.handle, v.operation = N48N_VA_OP_MAP, v.va_address = dev.nextVa, v.map_size = bytes;
	v.flags = N48N_VM_PAGE_READABLE | N48N_VM_PAGE_WRITEABLE | N48N_VM_PAGE_EXECUTABLE;
	mach_vm_address_t cpu = 0;
	mach_vm_size_t size = 0;
	if (call(N48N_SEL_GEMVA, nullptr, 0, &v, sizeof(v), nullptr, 0) ||
	    IOConnectMapMemory64(dev.conn, b.handle, mach_task_self(), &cpu, &size, kIOMapAnywhere) || size < bytes) {
		const uint64_t h = b.handle;
		call(N48N_SEL_BOFREE, &h, 1, nullptr, 0, nullptr, 0);
		b = Buffer {};
		return false;
	}
	// ponytail: addresses are never given back; a session's few buffers out of 128 TiB.
	b.va = dev.nextVa, b.bytes = bytes, b.cpu = reinterpret_cast<uint8_t *>(cpu), b.generation = dev.generation;
	dev.nextVa += align(bytes, 2 << 20);
	return true;
}

// Milliseconds since `t` (mach_absolute_time).
static double msSince(uint64_t t) {
	static mach_timebase_info_data_t tb;
	if (!tb.denom)
		mach_timebase_info(&tb);
	return double(mach_absolute_time() - t) * tb.numer / tb.denom / 1e6;
}

bool Decoder::decode(const jpeg::Image &image, IOSurfaceRef out) {
	const uint64_t t0 = mach_absolute_time();
	const Layout l = layout(image);
	const uint32_t streamBytes = uint32_t(align(image.stream.size(), 128));   // (the decoder's size alignment; padded with zeros)
	if (l.bytes > kMaxBuffer || streamBytes > kMaxBuffer)
		return false;
	std::lock_guard<std::mutex> g(dev.lock);
	if (!reserve(ib_, 4096) || !reserve(stream_, streamBytes) || !reserve(picture_, l.bytes)) {
		LOG("no memory for a %ux%u picture", image.width, image.height);
		return false;
	}
	memcpy(stream_.cpu, image.stream.data(), image.stream.size());
	memset(stream_.cpu + image.stream.size(), 0, streamBytes - image.stream.size());
	const std::vector<uint32_t> cmd = decodeCommand(stream_.va, streamBytes, picture_.va, l);
	memcpy(ib_.cpu, cmd.data(), cmd.size() * 4);
	const double copiedIn = msSince(t0);
	const uint64_t t1 = mach_absolute_time();

	struct { n48n_cs_in h; n48n_cs_ib ib; } cs {};
	cs.h = { N48N_ABI_VERSION, dev.ctx, 1, 0, 0, 0, 0 };
	cs.ib = { 0, 0, ib_.va, uint32_t(cmd.size() * 4), N48N_HW_IP_VCN_JPEG, 0, 0 };
	uint64_t seq = 0;
	kern_return_t r = kIOReturnBusy;
	for (int i = 0; i < 2000 && r == kIOReturnBusy; i++)   // (busy: another process's picture is being decoded; one at a time)
		if ((r = call(N48N_SEL_SUBMIT, nullptr, 0, &cs, sizeof(cs), &seq, 1)) == kIOReturnBusy)
			usleep(1000);
	if (r) {
		LOG("submit refused: 0x%x", r);
		if (r == kIOReturnAborted)
			reopenLocked();
		return false;
	}
	const double submitted = msSince(t1);
	const uint64_t t2 = mach_absolute_time();
	// Polled, the sleeping done here: a wait with a timeout sleeps in the kext with its runtime lock held (n48nkext.cpp,
	// N48nBackend::pause), and every other client's call, WindowServer's included, waits behind it (card, 2026-11-29: the
	// desktop stalled while pictures the kext never saw finish were waited for). Timeout 0 returns at once and still
	// notices work the kext counts lost (after its 10 s).
	uint64_t wait[3] = { seq, 0, dev.ctx }, state[3] = { 1, 0, 0 };
	for (int ms = 0; ms < 12000 && state[0]; ms++) {
		if (kern_return_t r = call(N48N_SEL_WAITSEQ, wait, 3, nullptr, 0, state, 3)) {
			LOG("a %ux%u picture not decoded: 0x%x", image.width, image.height, r);
			if (r == kIOReturnTimeout || r == kIOReturnAborted)
				reopenLocked();
			return false;
		}
		if (state[0])
			usleep(1000);
	}
	if (state[0]) {
		LOG("a %ux%u picture not decoded in 12 s", image.width, image.height);
		return false;
	}

	const double decoded = msSince(t2);
	const uint64_t t3 = mach_absolute_time();
	if (IOSurfaceLock(out, 0, nullptr) != kIOReturnSuccess)
		return false;
	const uint32_t w = image.width, h = image.height;
	auto row = [&](size_t plane, uint32_t y) { return static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(out, plane)) + y * IOSurfaceGetBytesPerRowOfPlane(out, plane); };
	const uint8_t *pic = picture_.cpu;
	switch (image.sampling) {
	case jpeg::Sampling::k422:   // YUYV as 'yuvf': rows as they are
		for (uint32_t y = 0; y < h; y++)
			memcpy(static_cast<uint8_t *>(IOSurfaceGetBaseAddress(out)) + y * IOSurfaceGetBytesPerRow(out), pic + uint64_t(y) * l.rowBytes, align(w, 2) * 2);
		break;
	case jpeg::Sampling::k444:   // three planes as '444f': Y, then Cb and Cr interleaved
		for (uint32_t y = 0; y < h; y++) {
			memcpy(row(0, y), pic + uint64_t(y) * l.pitch, w);
			uint8_t *uv = row(1, y);
			const uint8_t *u = pic + l.offset[1] + uint64_t(y) * l.pitch, *v = pic + l.offset[2] + uint64_t(y) * l.pitch;
			for (uint32_t x = 0; x < w; x++)
				uv[2 * x] = u[x], uv[2 * x + 1] = v[x];
		}
		break;
	default:   // NV12 as '420f'; greyscale with neutral chroma
		for (uint32_t y = 0; y < h; y++)
			memcpy(row(0, y), pic + uint64_t(y) * l.pitch, w);
		for (uint32_t y = 0; y < (h + 1) / 2; y++) {
			if (image.sampling == jpeg::Sampling::k400)
				memset(row(1, y), 128, align(w, 2));
			else
				memcpy(row(1, y), pic + l.offset[1] + uint64_t(y) * l.pitch, align(w, 2));
		}
		break;
	}
	IOSurfaceUnlock(out, 0, nullptr);
	static int timed;
	if (timed++ < 8)   // (the first pictures of a process: where a picture's time goes)
		LOG("%ux%u: buffers and copy in %.2f ms, submit %.2f ms, card %.2f ms (polled each 1 ms), copy out %.2f ms", image.width,
		    image.height, copiedIn, submitted, decoded, msSince(t3));
	return true;
}

} // namespace rdna4jpeg
