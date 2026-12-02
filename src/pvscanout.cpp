/*
 * pvscanout.cpp
 * AMDRadeonRDNA4
 *
 * See pvscanout.hpp. The copy runs on the CPU, the IOSurface's memory into
 * a write-combined mapping of the head's scanout, in the host's FIFO
 * thread: SubmitTransaction completes with the batch's stamp after it.
 */

#include "pvscanout.hpp"
#include "klog.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <sys/sysctl.h>

#define VLOG(fmt, ...) \
	rdna4Log("AMDRadeonRDNA4: pvgpu: scanout: " fmt "\n", ##__VA_ARGS__)

namespace
{

constexpr uint32_t kMaxPorts = 8;
constexpr uint32_t kLoggedFrames = 4;
constexpr uint32_t kSampleEvery = 300;   /* frames between two lines of samples */
constexpr uint32_t kFirstSample = 30;    /* and one early, before the screen settles */

/* A head's scanout as mapped, kept while its surface stays where it is. */
struct Mapping {
	PvScanout::Head head;
	IOMemoryDescriptor *desc;
	IOMemoryMap *map;
	uint32_t frames;
	uint32_t failures;
	uint64_t copyNs;   /* the copies' time since the last line of samples */
};

Mapping gMap[kMaxPorts];

/* gMap's mappings made and dropped under it: shot (any thread) and present (the host's FIFO thread) both map a port anew when its
 * head moved, and each reads through a mapping it retained, which the other may have replaced meanwhile. */
IOLock *gMapLock;

/* -1 not known yet, 0 the framebuffers are macOS's displays, 1 the paravirtual pipes are */
int gHeads = -1;

SYSCTL_INT(_debug, OID_AUTO, rdna4_pvheads, CTLFLAG_RD | CTLFLAG_LOCKED, &gHeads, 0,
	   "AMDRadeonRDNA4: the heads are the paravirtual displays (-1 not known yet)");

/* debug.rdna4_pvshot: what port rdna4_pvshotport's monitor shows, at half size: {u32 width, u32 height}, then BGRA rows. screencapture
 * gives a stale picture while the heads are the paravirtual displays; this reads the scanout itself. */
int gShotPort;

SYSCTL_INT(_debug, OID_AUTO, rdna4_pvshotport, CTLFLAG_RW | CTLFLAG_LOCKED, &gShotPort, 0,
	   "AMDRadeonRDNA4: the port debug.rdna4_pvshot reads");

IOMemoryMap *retainScanout(uint32_t port, PvScanout::Head &head, bool lit);

int shot SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const uint32_t port = static_cast<uint32_t>(gShotPort);

	if (!rdna4Root())
		return EPERM;

	if (port >= kMaxPorts)
		return ENOENT;

	// A head no frame was copied into by the CPU (the card copies them), or one that changed its surface since: mapped now, to read
	// what is in it
	PvScanout::Head h;
	const bool lit = PvScanout::head(port, h);
	IOMemoryMap *map = retainScanout(port, h, lit);

	if (!map)
		return ENOENT;

	const uint32_t size[2] = { h.width / 2, h.height / 2 };
	const uint8_t *src = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
	auto *row = static_cast<uint32_t *>(IOMalloc(size[0] * 4));

	if (!row) {
		map->release();
		return ENOMEM;
	}

	int err = SYSCTL_OUT(req, size, sizeof(size));

	for (uint32_t y = 0; y < size[1] && !err; y++) {
		const volatile uint32_t *line = reinterpret_cast<const volatile uint32_t *>(src + static_cast<uint64_t>(2 * y) * h.pitch);

		for (uint32_t x = 0; x < size[0]; x++)
			row[x] = line[2 * x];

		err = SYSCTL_OUT(req, row, size[0] * 4);
	}

	IOFree(row, size[0] * 4);
	map->release();

	return err;
}

SYSCTL_PROC(_debug, OID_AUTO, rdna4_pvshot, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, shot, "S",
	    "AMDRadeonRDNA4: the monitor's picture at half size");

void unmap(Mapping &m)
{
	OSSafeReleaseNULL(m.map);
	OSSafeReleaseNULL(m.desc);
}

/* The mapping of head `port`'s scanout now, made again when it moved. */
uint8_t *scanout(uint32_t port, PvScanout::Head &head)
{
	Mapping &m = gMap[port];
	const uint64_t bytes = static_cast<uint64_t>(head.pitch) * head.height;

	if (m.map && !memcmp(&m.head, &head, sizeof(head)))
		return reinterpret_cast<uint8_t *>(m.map->getVirtualAddress());

	unmap(m);
	m.head = head;
	m.desc = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(head.phys), bytes, kIODirectionInOut);
	if (m.desc)
		m.map = m.desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);

	if (!m.map) {
		VLOG("port %u: cannot map the scanout at 0x%llx (%llu bytes)", port, head.phys, bytes);
		unmap(m);
		return nullptr;
	}

	VLOG("port %u: scanout 0x%llx, %ux%u, pitch %u", port, head.phys, head.width, head.height, head.pitch);

	return reinterpret_cast<uint8_t *>(m.map->getVirtualAddress());
}

/* Head `port`'s mapping retained for the caller, who releases it after reading through it: made again first for `head` when `lit`,
 * else the one there is (`head` then its head). Null without one. */
IOMemoryMap *retainScanout(uint32_t port, PvScanout::Head &head, bool lit)
{
	Mapping &m = gMap[port];
	IOMemoryMap *map = nullptr;

	if (!gMapLock)
		return nullptr;

	IOLockLock(gMapLock);

	if (lit)
		(void)scanout(port, head);

	if (m.map) {
		map = m.map;
		map->retain();
		head = m.head;
	}

	IOLockUnlock(gMapLock);

	return map;
}

/* How many frames a port has had, and some pixels of the last one: the corners' insides and the centre. */
void logSamples(uint32_t port, const uint8_t *dst, const PvScanout::Head &h)
{
	const uint32_t xs[] = { 16, h.width - 16, h.width / 2, 16, h.width - 16 };
	const uint32_t ys[] = { 16, 16, h.height / 2, h.height - 16, h.height - 16 };
	uint32_t px[5];

	for (int i = 0; i < 5; i++)
		px[i] = *reinterpret_cast<const volatile uint32_t *>(dst + static_cast<size_t>(ys[i]) * h.pitch + 4ull * xs[i]);

	VLOG("port %u: %u frames, %u failed, %llu us a copy; pixels %08x %08x centre %08x %08x %08x", port, gMap[port].frames, gMap[port].failures,
	     gMap[port].copyNs / kSampleEvery / 1000, px[0], px[1], px[2], px[3], px[4]);
	gMap[port].copyNs = 0;
}

uint64_t nowNs()
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);

	return ns;
}

} /* namespace */

void PvScanout::start()
{
	gMapLock = IOLockAlloc();   /* for the boot, as the sysctls */
	sysctl_register_oid(&sysctl__debug_rdna4_pvheads);
	sysctl_register_oid(&sysctl__debug_rdna4_pvshotport);
	sysctl_register_oid(&sysctl__debug_rdna4_pvshot);
}

void PvScanout::decided(bool on)
{
	gHeads = on;
}

bool PvScanout::known()
{
	return gHeads >= 0;
}

bool PvScanout::present(uint32_t port, uint32_t surface, uint32_t task)
{
	PvScanout::Head h;
	IOMemoryMap *map;
	uint8_t *dst;
	uint64_t from;
	uint32_t id;
	bool ok;

	if (port >= kMaxPorts || !PvScanout::head(port, h))
		return false;

	map = retainScanout(port, h, true);
	if (!map)
		return false;

	dst = reinterpret_cast<uint8_t *>(map->getVirtualAddress());

	Mapping &m = gMap[port];

	id = surface;
	from = nowNs();
	ok = PvScanout::copySurface(id, dst, h.pitch, h.width, h.height);
	m.copyNs += nowNs() - from;

	if (m.frames < kLoggedFrames || (!ok && m.failures < kLoggedFrames))
		VLOG("port %u: frame %u: IOSurface %u (task %u) %s", port, m.frames, id, task, ok ? "copied" : "NOT copied");

	if (ok && (m.frames % kSampleEvery == 0 || m.frames == kFirstSample))
		logSamples(port, dst, h);

	if (ok)
		m.frames++;
	else
		m.failures++;

	map->release();

	return ok;
}
