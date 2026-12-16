// RDNA4VkVideo: video decoding on the card's VCN through RADV's Vulkan Video, in this process, for the driver's video front ends
// (the VA driver's HEVC for AppleGVA, RDNA4VAHevc.mm; the VideoToolbox decoder plug-in's codecs, RDNA4VTDecoder.mm). The codec
// front end parses its stream and fills Vulkan's codec structures; this part owns the device, the session, its pictures, the
// submission and the copy into the caller's surface. One Vulkan device per process; decoding is synchronous.
#pragma once

#include <IOSurface/IOSurface.h>
#include <vulkan/vulkan.h>
#include <mutex>
#include <os/log.h>
#include <vector>

namespace vkv {

os_log_t log();
#define VKV_LOG(...) os_log_error(vkv::log(), "rdna4va: " __VA_ARGS__)

// A reference to the process's Vulkan device: the first lease opens RADV and the device, the last one released destroys them
// (with them the kext's N48N connection, so an idle VideoToolbox XPC service holds none of the kext's three).
class Lease {
public:
	Lease() = default;
	~Lease() { reset(); }
	Lease(Lease &&other) noexcept : held_(other.held_) { other.held_ = false; }
	Lease &operator=(Lease &&other) noexcept {
		if (this != &other) {
			reset();
			held_ = other.held_;
			other.held_ = false;
		}
		return *this;
	}
	Lease(const Lease &) = delete;
	Lease &operator=(const Lease &) = delete;
	static Lease acquire();
	void reset();
	explicit operator bool() const { return held_; }

private:
	explicit Lease(bool held) : held_(held) {}
	bool held_ = false;
};

// RADV opened and a device with a video decode queue and a transfer queue made (opened while a lease or session is held).
bool available();

// A codec profile as the session and its images need it: `codec` is the codec's profile structure (VkVideoDecodeH264ProfileInfoKHR,
// ...), chained by the caller, which keeps it alive as long as the profile.
struct Profile {
	VkVideoProfileInfoKHR info {};
	VkVideoProfileListInfoKHR list {};
	VkFormat format = VK_FORMAT_UNDEFINED;
	uint32_t bytes = 1;   // per sample: 1 (8 bits), 2 (10 bits in 16, as P010)
	VkVideoCapabilitiesKHR caps {};
	VkVideoEncodeCapabilitiesKHR encodeCaps {};   // (encode profiles)
	bool ok = false;
};
// `codecCaps`: the codec's capabilities structure (VkVideoDecodeH264CapabilitiesKHR, ...), filled too.
bool queryProfile(Profile &p, const void *codec, VkVideoCodecOperationFlagBitsKHR op, bool tenBits, void *codecCaps);

struct Buffer {
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	void *map = nullptr;
	VkDeviceSize size = 0;
};

// An output IOSurface the GPU writes into directly: its memory imported (VK_EXT_external_memory_host), the surface retained.
struct Target {
	IOSurfaceRef surface = nullptr;
	Buffer buffer;
	VkDeviceSize planeOffset[2] {};
};

// A video session: the DPB (one image of `slots` layers), the output image, the bitstream and readback buffers.
struct Session {
	const Profile *profile = nullptr;
	uint32_t width = 0, height = 0, slots = 0;
	uint32_t outLayers = 1, lastLayer = 0;   // the output image's layers (one a slot when pictures are kept), the last one written
	VkVideoSessionKHR session = VK_NULL_HANDLE;
	VkDeviceMemory sessionMemory[8] {};
	uint32_t sessionMemoryCount = 0;
	VkVideoSessionParametersKHR parameters = VK_NULL_HANDLE;
	VkImage dpb = VK_NULL_HANDLE, out = VK_NULL_HANDLE;
	VkDeviceMemory dpbMemory = VK_NULL_HANDLE, outMemory = VK_NULL_HANDLE;
	VkImageView dpbView = VK_NULL_HANDLE, outView = VK_NULL_HANDLE;
	Buffer bits, staging;
	Target targets[24];         // the output surfaces seen last, imported (a pool's surfaces come round again: 11 of 4K HEVC)
	uint32_t nextTarget = 0;
	VkCommandPool decodePool = VK_NULL_HANDLE, copyPool = VK_NULL_HANDLE;
	VkCommandBuffer decodeCmd = VK_NULL_HANDLE, copyCmd = VK_NULL_HANDLE;
	bool started = false;   // reset and the DPB laid out by the first decode
	bool leased = false;    // holds a Lease on the process's Vulkan device
	std::mutex lock;        // (the caller's: one picture at a time)
};

// `keepPictures`: each decoded picture kept, beside its DPB slot, in an output layer of its own, for copyOut from a slot (VP9's and
// AV1's show_existing_frame).
bool create(Session &s, const Profile &p, uint32_t width, uint32_t height, uint32_t slots, bool keepPictures = false);
void destroy(Session &s);
// The session's parameters made again from the codec's create info (VkVideoDecodeH264SessionParametersCreateInfoKHR, ...).
bool setParameters(Session &s, const void *codecCreateInfo);

// One reference or the picture being set up: its DPB slot and the codec's slot info (VkVideoDecodeH264DpbSlotInfoKHR, ...).
struct Slot {
	int32_t index;
	const void *codecInfo;
};
// Decode `size` bytes of bitstream (copied into the session's buffer) into the output image, setting up slot `setup` (index < 0:
// the picture is not kept) with `refs` as its references; `codecPicture` is the codec's picture info
// (VkVideoDecodeH264PictureInfoKHR, ...).
bool decode(Session &s, const uint8_t *bits, size_t size, const void *codecPicture, Slot setup, const Slot *refs, uint32_t refCount);
// The decoded picture into `surface` (two planes: luma, interleaved chroma; as many bytes a sample as the profile), its top left at
// (x, y), at most `width` x `height` of it (0: all). With `slot` >= 0: the picture that slot holds instead (VP9's and AV1's
// show_existing_frame show a reference again; the session must keep its pictures).
bool copyOut(Session &s, IOSurfaceRef surface, uint32_t x, uint32_t y, uint32_t width = 0, uint32_t height = 0, int32_t slot = -1);

// Encoding: the same device's video encode queue (VCN's encoder), with the copy queue uploading each source picture.
bool encodeAvailable();
// An encode profile (`op` an encode operation; `codecCaps` VkVideoEncodeH264CapabilitiesKHR, ...): p.encodeCaps filled too.
bool queryEncodeProfile(Profile &p, const void *codec, VkVideoCodecOperationFlagBitsKHR op, void *codecCaps);

// An encode session: the DPB (one image of `slots` layers), the source picture, the bitstream and upload buffers, the feedback
// query. Its size is the coded size (the caller's picture size rounded up to the encoder's granularity: `width`, `height` after
// create; the codec front end crops in its sequence header). `rateControl`: the caller's VkVideoEncodeRateControlInfoKHR chain,
// kept alive as long as the session, set with the first picture and named in every later one.
struct Encoder {
	const Profile *profile = nullptr;
	uint32_t width = 0, height = 0, slots = 0;
	VkVideoSessionKHR session = VK_NULL_HANDLE;
	VkDeviceMemory sessionMemory[8] {};
	uint32_t sessionMemoryCount = 0;
	VkVideoSessionParametersKHR parameters = VK_NULL_HANDLE;
	VkImage dpb = VK_NULL_HANDLE, src = VK_NULL_HANDLE;
	VkDeviceMemory dpbMemory = VK_NULL_HANDLE, srcMemory = VK_NULL_HANDLE;
	VkImageView dpbView = VK_NULL_HANDLE, srcView = VK_NULL_HANDLE;
	Buffer bits, upload;
	VkQueryPool feedback = VK_NULL_HANDLE;
	VkCommandPool encodePool = VK_NULL_HANDLE, copyPool = VK_NULL_HANDLE;
	VkCommandBuffer encodeCmd = VK_NULL_HANDLE, copyCmd = VK_NULL_HANDLE;
	const void *rateControl = nullptr;
	uint32_t qualityLevel = 0;
	bool started = false;
	bool leased = false;    // holds a Lease on the process's Vulkan device
};

bool create(Encoder &e, const Profile &p, uint32_t width, uint32_t height, uint32_t slots, const void *rateControl);
void destroy(Encoder &e);
// The session's parameters from the codec's create info (VkVideoEncodeH264SessionParametersCreateInfoKHR, ...).
bool setParameters(Encoder &e, const void *codecCreateInfo);
// The parameter sets as the encoder writes them (`codecGetInfo`: VkVideoEncodeH264SessionParametersGetInfoKHR, ...): NAL units
// with start codes.
bool parameterBytes(Encoder &e, const void *codecGetInfo, std::vector<uint8_t> &out);
// One picture from `surface` (two planes, NV12), its slots as decode()'s; `codecPicture` the codec's picture info
// (VkVideoEncodeH264PictureInfoKHR, ...). `out`: the bitstream the encoder wrote (the picture's NAL units, with start codes).
bool encode(Encoder &e, IOSurfaceRef surface, const void *codecPicture, Slot setup, const Slot *refs, uint32_t refCount,
            std::vector<uint8_t> &out);

} // namespace vkv
