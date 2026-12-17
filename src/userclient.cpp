//
//  userclient.cpp
//  AMDRadeonRDNA4
//
//  See userclient.hpp. The selectors, their scalar/struct shapes and the
//  dispatch struct are in include/rdna4compute.h; IOUserClient's own
//  externalMethod checks the counts and sizes against kMethods before any
//  of the handlers below runs.
//

#include <sys/proc.h>
#include "userclient.hpp"
#include "klog.hpp"
#include "compute.hpp"
#include "pvgpu.hpp"
#include "translator.hpp"
#include "rdna4mtlc.h"

#include <IOKit/IOLib.h>
#include <sys/kauth.h>

OSDefineMetaClassAndStructors(RDNA4ComputeService, IOService)
OSDefineMetaClassAndStructors(RDNA4ComputeClient, IOUserClient)
OSDefineMetaClassAndStructors(IOAccelRDNA4ComputeClient, RDNA4ComputeClient)

static IOPMPowerState kComputePowerStates[2] = {
	/* IOKit ordinals run from the lowest power state to the highest. */
	{ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ 1, kIOPMDeviceUsable | kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

IOReturn RDNA4ComputeService::setPowerState(unsigned long powerStateOrdinal,
                                             IOService *) {
	uint64_t nowNs = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
	rdna4Log("AMDRadeonRDNA4: power: setPowerState ordinal %lu at %llu ns\n",
	      powerStateOrdinal, nowNs);
	if (!compute)
		return kIOPMAckImplied;
	if (powerStateOrdinal == 0) {
		compute->powerSleepRequest();    // P7: before powerWillSleep takes rtLock, so a client wait holding it ends with Aborted
		compute->powerWillSleep();
	}
	else if (powerStateOrdinal == 1)
		compute->powerDidWake();
	return kIOPMAckImplied;
}

bool RDNA4ComputeService::registerPowerManagement(IOService *provider) {
	PMinit();
	joinPMtree(provider);
	return registerPowerDriver(this, kComputePowerStates, 2) == kIOReturnSuccess;
}

// Who may open (docs/w13-client-access.md): root, with every selector. With rdna4-client-policy=local also the user logged in at the
// console (the native Metal device's apps, docs/native-metal-spike.md), only in a GPU address space of its own (start: rtClientIsolated) and
// only with the selectors a graphics client needs (kLocalSelectors): without the VM a kernel runs in VMID0 and reaches all of VRAM. So is
// WindowServer (_windowserver, uid 88: not the console user), for the native desktop.
// The default since 2026-11-21 (the accelerated desktop's apps need it); rdna4-client-policy=root: root only.
bool localClientsAllowed() {
	char policy[8] = {};
	return !PE_parse_boot_argn("rdna4-client-policy", policy, sizeof(policy)) || !strncmp(policy, "local", sizeof(policy));
}

bool RDNA4ComputeClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type,
                                      OSDictionary *properties) {
	if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties))
		return false;
	privileged = clientHasPrivilege(securityToken, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
	if (!privileged && !(localClientsAllowed() && (clientHasPrivilege(securityToken, kIOClientPrivilegeLocalUser) == kIOReturnSuccess ||
	                                                kauth_getuid() == 88)))
		return false;
	gate = IOLockAlloc();
	task = owningTask;
	char name[32] = {};
	proc_selfname(name, sizeof(name));
	isWindowServer = (strcmp(name, "WindowServer") == 0);

	return gate != nullptr;
}

void RDNA4ComputeClient::free() {
	if (gate)
		IOLockFree(gate);
	IOUserClient::free();
}

RDNA4ComputeService *gComputeService;

// Through the paravirtual accelerator: an app's sandbox lets it open an IOAccelerator's clients only ((iokit-connection "IOAccelerator"),
// WebKit's GPU process: Safari on the native device was refused ours, 2026-11-20). The client is the runtime's all the same.
IOReturn rdna4AcceleratorClient(IOService *accel, task_t task, void *security, IOUserClient **handler) {
	if (!gComputeService || !gComputeService->compute)
		return kIOReturnNotReady;
	auto *client = OSTypeAlloc(RDNA4ComputeClient);
	if (!client)
		return kIOReturnNoMemory;
	if (!client->initWithTask(task, security, RDNA4_NATIVE_UC_TYPE, nullptr) || !client->attach(accel)) {
		static_cast<OSObject *>(client)->release();   // (RDNA4ComputeClient::release is the client's own close)
		return kIOReturnNotPermitted;
	}
	if (!client->start(accel)) {
		client->detach(accel);
		static_cast<OSObject *>(client)->release();
		return kIOReturnNotPermitted;
	}
	*handler = client;
	return kIOReturnSuccess;
}

bool RDNA4ComputeClient::start(IOService *provider) {
	auto *svc = OSDynamicCast(RDNA4ComputeService, provider) ?: gComputeService;   // (the accelerator: rdna4AcceleratorClient)
	rdna4Step("user client: start");
	if (!svc || !svc->compute || !IOUserClient::start(provider))
		return false;
	compute = svc->compute;
	if (compute->rtOpen(this) != kIOReturnSuccess)
		return false;
	if (!privileged && !compute->rtClientIsolated(this)) {   // a local client in VMID0 would reach all of VRAM
		rdna4Log("AMDRadeonRDNA4: user client: a client that is not root, without an address space of its own (rdna4-vm=1): refused\n");
		compute->rtRelease(this);
		compute = nullptr;
		return false;
	}
	return true;
}

// Once, after the calls in flight: they use the client's buffers, and compute stays set for them.
void RDNA4ComputeClient::release() {
	IOLockLock(gate);
	if (closed) {
		IOLockUnlock(gate);
		return;
	}

	closed = true;
	while (calls)
		IOLockSleep(gate, &calls, THREAD_UNINT);
	IOLockUnlock(gate);

#ifdef AMDRadeonRDNA4_PVGPU
	pvPresentSourcesOf(this);
#endif
	if (compute)
		compute->rtRelease(this);
}

IOReturn RDNA4ComputeClient::clientClose() {
	release();
	terminate();

	return kIOReturnSuccess;
}

IOReturn RDNA4ComputeClient::clientDied() {
	release();

	return IOUserClient::clientDied();
}

const IOExternalMethodDispatch RDNA4ComputeClient::kMethods[kRDNA4MethodCount] = {
	// function    scalars in  struct in                   scalars out  struct out
	{ sInfo,       0,          0,                          9,           0 },
	{ sAlloc,      1,          0,                          2,           0 },
	{ sFree,       1,          0,                          0,           0 },
	{ sWrite,      4,          0,                          0,           0 },
	{ sRead,       4,          0,                          0,           0 },
	{ sLoad,       2,          kIOUCVariableStructureSize, 9,           0 },
	{ sUnload,     1,          0,                          0,           0 },
	{ sDispatch,   0,          sizeof(RDNA4Dispatch),      1,           0 },
	{ sWaitVBlank, 1,          0,                          2,           0 },
	{ sPresent,    2,          0,                          2,           0 },
	{ sRestore,    0,          0,                          0,           0 },
	{ sAllocHost,  2,          0,                          3,           0 },
	{ sSensors,    0,          0,                          0,           sizeof(RDNA4Sensors) },
	{ sSleepTest,  1,          0,                          0,           0 },
	{ sQuiesce,    0,          0,                          0,           0 },
	{ sPresentAsync, 2,        0,                          1,           0 },
	{ sWaitPresent,  2,        0,                          1,           0 },
	{ sSubmitIb,   3,          0,                          1,           0 },
	{ sWaitFence,  2,          0,                          1,           0 },
	{ sSensorsEx,  0,          0,                          0,           sizeof(RDNA4SensorsEx) },
	{ sSubmitGfxIb, 3,         0,                          1,           0 },
	{ sWaitGfxFence, 2,        0,                          1,           0 },
	{ sImportHost, 3,          0,                          2,           0 },
	{ sTranslate,  5,          0,                          2,           0 },
	{ sPresentSource, 2,       0,                          0,           0 },
	{ sShareSource, 4,         0,                          0,           0 },
	{ sMapSource,  2,          0,                          4,           0 },
	{ sSourceToken, 2,         0,                          1,           0 },
	{ sAllocFlags, 2,          0,                          2,           0 },
	{ sSubmitSdmaCopy, 0,      sizeof(RDNA4SdmaCopyBatch), 1,          0 },
	{ sWaitSdmaFence, 2,       0,                          1,           0 },
	{ sTimelineSignal, 2,      0,                          0,           0 },
	{ sTimelineWait, 3,        0,                          1,           0 },
};
static_assert(kRDNA4MethodCount == 33, "kMethods has one entry per selector");

// What a client that is not root may call: its own buffers, programs and submissions. Not the display (present, restore, vblank), the
// sensors, the sleep test or the quiesce.
static constexpr uint64_t kLocalSelectors = 1ull << kRDNA4MethodInfo | 1ull << kRDNA4MethodAlloc | 1ull << kRDNA4MethodAllocFlags | 1ull << kRDNA4MethodFree |
                                            1ull << kRDNA4MethodWrite | 1ull << kRDNA4MethodRead | 1ull << kRDNA4MethodLoad |
                                            1ull << kRDNA4MethodUnload | 1ull << kRDNA4MethodDispatch | 1ull << kRDNA4MethodAllocHost |
                                            1ull << kRDNA4MethodSubmitIb | 1ull << kRDNA4MethodWaitFence |
                                            1ull << kRDNA4MethodSubmitGfxIb | 1ull << kRDNA4MethodWaitGfxFence | 1ull << kRDNA4MethodImportHost |
                                            1ull << kRDNA4MethodTranslate | 1ull << kRDNA4MethodPresentSource | 1ull << kRDNA4MethodShareSource |
                                            1ull << kRDNA4MethodMapSource | 1ull << kRDNA4MethodSourceToken |
                                            1ull << kRDNA4MethodSubmitSdmaCopy | 1ull << kRDNA4MethodWaitSdmaFence |
                                            1ull << kRDNA4MethodTimelineSignal | 1ull << kRDNA4MethodTimelineWait;

IOReturn RDNA4ComputeClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *, OSObject *, void *) {
	if (selector >= kRDNA4MethodCount || !compute)
		return kIOReturnUnsupported;
	if (!privileged && !(kLocalSelectors >> selector & 1))
		return kIOReturnNotPrivileged;
	// During a system sleep and the wake's bring-up: held, not refused. WindowServer's Metal device took a refused allocation as
	// a failed pipeline and aborted at every sleep (2026-11-22); with the clients kept across it (sleepKept) the call goes on after.
	compute->waitAwake();

	IOLockLock(gate);
	if (closed) {
		IOLockUnlock(gate);
		return kIOReturnNotOpen;
	}
	calls++;
	IOLockUnlock(gate);

	const IOReturn r = IOUserClient::externalMethod(selector, args,
	                                                const_cast<IOExternalMethodDispatch *>(&kMethods[selector]),
	                                                this, nullptr);

	IOLockLock(gate);
	if (!--calls && closed)
		IOLockWakeup(gate, &calls, false);
	IOLockUnlock(gate);

	return r;
}

static RDNA4ComputeClient *self(OSObject *t) { return static_cast<RDNA4ComputeClient *>(t); }

IOReturn RDNA4ComputeClient::sInfo(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtInfo(t, a->scalarOutput);
}

IOReturn RDNA4ComputeClient::sSensors(OSObject *t, void *, IOExternalMethodArguments *a) {
	if (!a->structureOutput || a->structureOutputSize != sizeof(RDNA4Sensors))
		return kIOReturnBadArgument;
	return self(t)->compute->rtSensors(t, *static_cast<RDNA4Sensors *>(a->structureOutput));
}

IOReturn RDNA4ComputeClient::sSensorsEx(OSObject *t, void *, IOExternalMethodArguments *a) {
	if (!a->structureOutput || a->structureOutputSize != sizeof(RDNA4SensorsEx))
		return kIOReturnBadArgument;
	return self(t)->compute->rtSensorsEx(t, *static_cast<RDNA4SensorsEx *>(a->structureOutput));
}

IOReturn RDNA4ComputeClient::sSleepTest(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtSleepTest(t, static_cast<uint32_t>(a->scalarInput[0]));
}

IOReturn RDNA4ComputeClient::sQuiesce(OSObject *t, void *, IOExternalMethodArguments *) {
	return self(t)->compute->rtQuiesce(t);
}

IOReturn RDNA4ComputeClient::sAlloc(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtAlloc(t, a->scalarInput[0], a->scalarOutput[0], a->scalarOutput[1]);
}

IOReturn RDNA4ComputeClient::sAllocFlags(OSObject *t, void *, IOExternalMethodArguments *a) {
	const uint64_t flags = a->scalarInput[1];
	if (flags & ~static_cast<uint64_t>(RDNA4_VRAM_DCC))
		return kIOReturnBadArgument;
	return self(t)->compute->rtAlloc(t, a->scalarInput[0], a->scalarOutput[0], a->scalarOutput[1], (flags & RDNA4_VRAM_DCC) != 0);
}

IOReturn RDNA4ComputeClient::sFree(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtFree(t, a->scalarInput[0]);
}

IOReturn RDNA4ComputeClient::sWrite(OSObject *t, void *, IOExternalMethodArguments *a) {
	const uint64_t *in = a->scalarInput;
	return self(t)->compute->rtCopy(t, in[0], in[1], self(t)->task, in[2], in[3], true);
}

IOReturn RDNA4ComputeClient::sRead(OSObject *t, void *, IOExternalMethodArguments *a) {
	const uint64_t *in = a->scalarInput;
	return self(t)->compute->rtCopy(t, in[0], in[1], self(t)->task, in[2], in[3], false);
}

IOReturn RDNA4ComputeClient::sLoad(OSObject *t, void *, IOExternalMethodArguments *a) {
	// The kernel name: 1..RDNA4_MAX_NAME bytes, NUL-terminated.
	const uint32_t n = a->structureInputSize;
	const auto *s = static_cast<const char *>(a->structureInput);
	if (!s || !n || n > RDNA4_MAX_NAME || s[n - 1] != 0)
		return kIOReturnBadArgument;
	char name[RDNA4_MAX_NAME];
	memcpy(name, s, n);
	return self(t)->compute->rtLoad(t, self(t)->task, a->scalarInput[0], a->scalarInput[1], name,
	                                a->scalarOutput);
}

IOReturn RDNA4ComputeClient::sUnload(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtUnload(t, a->scalarInput[0]);
}

IOReturn RDNA4ComputeClient::sDispatch(OSObject *t, void *, IOExternalMethodArguments *a) {
	if (!a->structureInput || a->structureInputSize != sizeof(RDNA4Dispatch))
		return kIOReturnBadArgument;
	auto *client = self(t);
	const IOReturn kr = client->compute->rtDispatch(t, *static_cast<const RDNA4Dispatch *>(a->structureInput),
	                                                a->scalarOutput[0]);
	if (kr == kIOReturnSuccess && !client->isWindowServer)
		client->compute->noteClientWork(true);
	return kr;
}

IOReturn RDNA4ComputeClient::sWaitVBlank(OSObject *t, void *, IOExternalMethodArguments *a) {
	uint64_t count = 0, timeNs = 0;
	if (!self(t)->compute->ihWaitVblank(Pipe::kNone, static_cast<uint32_t>(a->scalarInput[0]), count,
	                                    timeNs))
		return kIOReturnTimeout;
	a->scalarOutput[0] = count;
	a->scalarOutput[1] = timeNs;
	return kIOReturnSuccess;
}

IOReturn RDNA4ComputeClient::sPresent(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtPresent(t, a->scalarInput[0], a->scalarInput[1],
	                                   a->scalarOutput[0], a->scalarOutput[1]);
}

IOReturn RDNA4ComputeClient::sRestore(OSObject *t, void *, IOExternalMethodArguments *) {
	return self(t)->compute->rtRestore(t);
}

IOReturn RDNA4ComputeClient::sAllocHost(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtAllocHost(t, self(t)->task, a->scalarInput[0],
	                                     a->scalarInput[1], a->scalarOutput[0],
	                                     a->scalarOutput[1], a->scalarOutput[2]);
}

IOReturn RDNA4ComputeClient::sPresentAsync(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtPresentAsync(t, a->scalarInput[0], a->scalarInput[1],
	                                       a->scalarOutput[0]);
}

IOReturn RDNA4ComputeClient::sWaitPresent(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtWaitPresent(t, a->scalarInput[0],
	                                      static_cast<uint32_t>(a->scalarInput[1]),
	                                      a->scalarOutput[0]);
}

IOReturn RDNA4ComputeClient::sSubmitIb(OSObject *t, void *, IOExternalMethodArguments *a) {
	auto *client = self(t);
	const IOReturn kr = client->compute->rtSubmitIb(t, a->scalarInput[0], a->scalarInput[1],
	                                                a->scalarInput[2], a->scalarOutput[0]);
	if (kr == kIOReturnSuccess && !client->isWindowServer)
		client->compute->noteClientWork(true);
	return kr;
}

IOReturn RDNA4ComputeClient::sWaitFence(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtWaitFence(t, static_cast<uint32_t>(a->scalarInput[0]),
	                                     static_cast<uint32_t>(a->scalarInput[1]),
	                                     a->scalarOutput[0]);
}

IOReturn RDNA4ComputeClient::sSubmitGfxIb(OSObject *t, void *, IOExternalMethodArguments *a) {
	// Consume only the negotiated PM hint. The runtime still rejects every other flag.
	auto *client = self(t);
	const IOReturn kr = client->compute->rtSubmitGfxIb(t, a->scalarInput[0], a->scalarInput[1],
	                                                   a->scalarInput[2] & ~RDNA4_GFX_IB_COMPUTE, a->scalarOutput[0]);
	if (kr == kIOReturnSuccess && !client->isWindowServer)
		client->compute->noteClientWork((a->scalarInput[2] & RDNA4_GFX_IB_COMPUTE) != 0);
	return kr;
}

// What the displays show comes from the caller's VRAM: WindowServer only (another process could put its own pixels on the screen so).
IOReturn RDNA4ComputeClient::sPresentSource(OSObject *t, void *, IOExternalMethodArguments *a) {
#ifdef AMDRadeonRDNA4_PVGPU
	char name[32] = {};
	proc_selfname(name, sizeof(name));
	if (strcmp(name, "WindowServer"))
		return kIOReturnNotPrivileged;
	return pvPresentSource(t, static_cast<uint32_t>(a->scalarInput[0]), a->scalarInput[1]);
#else
	(void)t, (void)a;
	return kIOReturnUnsupported;
#endif
}

// An app's drawable kept in its VRAM, for WindowServer to read there (pvShareSource checks the caller has the surface).
IOReturn RDNA4ComputeClient::sShareSource(OSObject *t, void *, IOExternalMethodArguments *a) {
#ifdef AMDRadeonRDNA4_PVGPU
	return pvShareSource(t, static_cast<uint32_t>(a->scalarInput[0]), a->scalarInput[1], a->scalarInput[2],
	                     static_cast<uint32_t>(a->scalarInput[3]));
#else
	(void)t, (void)a;
	return kIOReturnUnsupported;
#endif
}

// Another process's drawable mapped for reading: WindowServer only (it composites the apps' windows).
static bool callerIsWindowServer() {
	char name[32] = {};
	proc_selfname(name, sizeof(name));
	return !strcmp(name, "WindowServer");
}

IOReturn RDNA4ComputeClient::sMapSource(OSObject *t, void *, IOExternalMethodArguments *a) {
#ifdef AMDRadeonRDNA4_PVGPU
	if (!callerIsWindowServer())
		return kIOReturnNotPrivileged;
	return pvMapSource(t, static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]), a->scalarOutput[0],
	                   a->scalarOutput[1], a->scalarOutput[2], a->scalarOutput[3]);
#else
	(void)t, (void)a;
	return kIOReturnUnsupported;
#endif
}

IOReturn RDNA4ComputeClient::sSourceToken(OSObject *t, void *, IOExternalMethodArguments *a) {
#ifdef AMDRadeonRDNA4_PVGPU
	if (!callerIsWindowServer())
		return kIOReturnNotPrivileged;
	a->scalarOutput[0] = pvSourceToken(t, static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]));
	return kIOReturnSuccess;
#else
	(void)t, (void)a;
	return kIOReturnUnsupported;
#endif
}

// The caller's AIR copied in, translated by the helper (translateForClient), the result copied out to the caller's room.
IOReturn RDNA4ComputeClient::sTranslate(OSObject *, void *, IOExternalMethodArguments *a) {
#ifdef AMDRadeonRDNA4_PVGPU
	const uint64_t *in = a->scalarInput;
	char name[RDNA4_MTLC_NAME] = {};
	size_t got = 0;
	if (!in[1] || in[1] > RDNA4_MTLC_MAX_LIB || copyinstr(static_cast<user_addr_t>(in[2]), name, sizeof(name), &got))
		return kIOReturnBadArgument;
	auto *lib = static_cast<uint8_t *>(IOMalloc(in[1]));
	if (!lib)
		return kIOReturnNoMemory;
	uint8_t *out = nullptr;
	uint32_t outLen = 0, buffers = 0;
	IOReturn r = copyin(static_cast<user_addr_t>(in[0]), lib, in[1]) ? kIOReturnBadArgument
	           : translateForClient(lib, static_cast<uint32_t>(in[1]), name, out, outLen, buffers);
	IOFree(lib, in[1]);
	if (r == kIOReturnSuccess && (outLen > in[4] || copyout(out, static_cast<user_addr_t>(in[3]), outLen)))
		r = kIOReturnNoSpace;
	if (out)
		IOFree(out, outLen);
	a->scalarOutput[0] = r == kIOReturnSuccess ? outLen : 0;
	a->scalarOutput[1] = buffers;
	return r;
#else
	(void)a;
	return kIOReturnUnsupported;
#endif
}

IOReturn RDNA4ComputeClient::sImportHost(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtImportHost(t, self(t)->task, a->scalarInput[0], a->scalarInput[1], a->scalarInput[2], a->scalarOutput[0],
	                                      a->scalarOutput[1]);
}

IOReturn RDNA4ComputeClient::sWaitGfxFence(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtWaitGfxFence(t, static_cast<uint32_t>(a->scalarInput[0]),
	                                        static_cast<uint32_t>(a->scalarInput[1]),
	                                        a->scalarOutput[0]);
}

IOReturn RDNA4ComputeClient::sSubmitSdmaCopy(OSObject *t, void *, IOExternalMethodArguments *a) {
	if (!a->structureInput || a->structureInputSize != sizeof(RDNA4SdmaCopyBatch))
		return kIOReturnBadArgument;
	uint64_t fence = 0;
	const IOReturn kr = self(t)->compute->rtSubmitSdmaCopy(t, *static_cast<const RDNA4SdmaCopyBatch *>(a->structureInput), fence);
	if (kr == kIOReturnSuccess)
		a->scalarOutput[0] = fence;
	return kr;
}

IOReturn RDNA4ComputeClient::sWaitSdmaFence(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtWaitSdmaFence(t, static_cast<uint32_t>(a->scalarInput[0]),
	                                         static_cast<uint32_t>(a->scalarInput[1]),
	                                         a->scalarOutput[0]);
}

IOReturn RDNA4ComputeClient::sTimelineSignal(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtTimelineSignal(t, static_cast<uint32_t>(a->scalarInput[0]), a->scalarInput[1]);
}

IOReturn RDNA4ComputeClient::sTimelineWait(OSObject *t, void *, IOExternalMethodArguments *a) {
	return self(t)->compute->rtTimelineWait(t, static_cast<uint32_t>(a->scalarInput[0]), a->scalarInput[1],
	                                        static_cast<uint32_t>(a->scalarInput[2]), a->scalarOutput[0]);
}

IOReturn RDNA4ComputeClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                 IOMemoryDescriptor **memory) {
	if (type != RDNA4_MEM_SEQNO_RO_PAGE)
		return kIOReturnUnsupported;
	if (!compute || !gate || closed || !memory)
		return kIOReturnNotReady;
	IOLockLock(gate);
	const bool shut = closed;
	IOLockUnlock(gate);
	if (shut)
		return kIOReturnNotOpen;
	return compute->rtFenceMemory(this, options, memory);
}
