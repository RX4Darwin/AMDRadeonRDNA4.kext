/*
 * pvscanout.hpp
 * AMDRadeonRDNA4
 *
 * The real heads as the paravirtual GPU's displays (PVGPU builds,
 * rdna4-pvgpu-disp bit 2): WindowServer composites them with Metal and
 * presents through the paravirtual display pipes, which only IOPresentment
 * drives, and IOPresentment takes a display pipe for every display
 * (docs/m0-pvgpu.md). So in such a boot the framebuffers report no display
 * and macOS sees only the pipes; each pipe's frames, SubmitTransaction's
 * IOSurface, are copied into its head's scanout surface.
 *
 * Port 0 is the boot head, ports 1.. the extra heads (rdna4-heads).
 */

#ifndef PvScanout_hpp
#define PvScanout_hpp

#include <stddef.h>
#include <stdint.h>

class IOService;

namespace PvScanout
{

/* A head's scanout surface: 32 bits per pixel. */
struct Head {
	uint64_t phys;          /* physical address (the VRAM aperture) */
	uint32_t pitch;         /* bytes per row */
	uint32_t width, height;
};

/* At plugin start: debug.rdna4_pvheads, -1 until decided() (rdna4-iop switches IOPresentment by it). */
void start();

/* Whether the heads are the paravirtual displays: told once the boot head's framebuffer is attached. */
void decided(bool on);

/* Whether the heads are the paravirtual displays this boot (plugin.cpp). */
bool enabled();

/* Whether framebuffer `fb` is one of ours with a monitor: the boot head's, or an extra head's that is connected (or lit once the
 * display clocks are up). What our accelerator shows WindowServer (rdna4accel.cpp). */
bool framebufferLit(IOService *fb);

/* Whether framebuffer `fb` is the boot head's or an extra head's, with a monitor or not. */
bool ours(IOService *fb);

/* The port of framebuffer `fb` (0 the boot head's, 1.. the extra heads' as count() numbers them), -1 when it is no head's. */
int portOf(IOService *fb);

/*
 * Whether every head knows what it has: none waits for the display clocks, and none has a monitor on its pin that it has not taken yet.
 * The order of the framebuffers with a display (rdna4accel.cpp) is fixed when the display machine starts, and WindowServer's display IDs
 * with it.
 */
bool settled();

/* Whether decided() has been told yet. */
bool known();

/*
 * The heads with a display (plugin.cpp): the boot head and the extra heads
 * that are lit or wait to be. Fixed at the first call, which numbers the
 * ports: the paravirtual GPU has one display a port.
 */
uint32_t count();

/* The mode head `port` is lit in, or will be once it can (plugin.cpp). */
bool mode(uint32_t port, uint32_t &width, uint32_t &height);

/* The refresh rate of the mode head `port` runs, in mHz (plugin.cpp); 0 when it is not known (the boot display on its own pipe). */
uint32_t refreshMilliHz(uint32_t port);

/* The EDID of what is on head `port` (plugin.cpp); false when there is none. */
bool edid(uint32_t port, const uint8_t *&data, size_t &len);

/* A mode a port's paravirtual display is offered: its size and refresh. */
struct Mode {
	uint32_t width, height, milliHz;
};

/*
 * The modes head `port`'s paravirtual display is offered (plugin.cpp): those
 * of its monitor's EDID the head's pipe can run, each size once at the
 * refresh nearest 60 Hz, the one it is lit in first; 0 when the head has
 * only the one it is in.
 */
uint32_t modes(uint32_t port, Mode *out, uint32_t cap);

/*
 * The largest mode head `port`'s pipe runs (plugin.cpp): what a frame larger
 * than any of them, of a scaled mode, is scaled down to.
 */
bool largest(uint32_t port, uint32_t &width, uint32_t &height);

/* Our accelerator serves WindowServer: the heads' framebuffers also offer the "looks like" frames above their largest mode (plugin.cpp). */
void offerScaled();

/* The frame size of the scaled mode head `port`'s framebuffer is in; false in a mode the head runs itself (plugin.cpp). */
bool scaledFrame(uint32_t port, uint32_t &width, uint32_t &height);

/*
 * Head `port` switched to its mode of `width` x `height` (plugin.cpp): what
 * macOS presents in after the mode was chosen in the Displays settings.
 */
bool setMode(uint32_t port, uint32_t width, uint32_t height);

/*
 * Whether head `port` runs another mode of `width` x `height` than the one
 * macOS was given for that size (plugin.cpp): the boot display the GOP lit at
 * 3840x2160@30 while macOS was told 60 Hz. setMode then switches it.
 */
bool wantsMode(uint32_t port, uint32_t width, uint32_t height);

/* The scanout of head `port` (plugin.cpp); false while it is not lit. */
bool fixedFrontBuffer(uint32_t port);
bool head(uint32_t port, Head &out);

/*
 * The scanout of head `port` turned by rdna4-rot180 (`degrees`: 0 or 180): the display host hands it to the runtime before it
 * flips (pvgpu.cpp), because the write a boot makes is latched away by the mode set that follows it. False when the head is not
 * turned (plugin.cpp, device.cpp).
 */
bool panelRotation(uint32_t port, uint32_t &degrees);

/*
 * SubmitTransaction {u32 port, u32 surface, u32 task}: the surface, an
 * IOSurface ID, into head `port`'s scanout (pvscanout.cpp).
 */
bool present(uint32_t port, uint32_t surface, uint32_t task);

/*
 * At most `height` rows of at most `width` 4-byte pixels of IOSurface `sid`
 * into `dst`, `pitch` bytes a row: as much as both have (the host,
 * pvgpu.cpp).
 */
bool copySurface(uint32_t sid, uint8_t *dst, uint32_t pitch, uint32_t width, uint32_t height);

/*
 * The hardware cursor of head `port` (the host, pvgpu.cpp): whether it has
 * one (rdna4-pvcursor=1 or rdna4-cursor=1, the head lit), its image
 * (straight ARGB8888, `pitch` pixels a row, at most 64x64) and where its hot
 * spot is, in the head's pixels.
 */
bool cursorReady(uint32_t port);
bool cursorImage(uint32_t port, const uint32_t *argb, uint32_t width, uint32_t height, uint32_t pitch, uint32_t hotX, uint32_t hotY);
bool cursorMove(uint32_t port, int32_t x, int32_t y, bool visible);
/* cursorImage of the part of a larger image that is not transparent (with its hot spot). */
bool cursorArgb(uint32_t port, const uint32_t *argb, uint32_t width, uint32_t height, uint32_t pitch, uint32_t hotX, uint32_t hotY);

} /* namespace PvScanout */

#endif /* PvScanout_hpp */
