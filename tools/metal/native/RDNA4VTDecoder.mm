// RDNA4VTDecoder: the driver's VideoToolbox decoder plug-in (route 4 of docs/vcn-plan.md): VideoToolbox loads it from
// /Library/Video/Plug-Ins (CMClassImplementations in its Info.plist) or registers it in a test process
// (RDNA4RegisterVideoDecoders), and it decodes on the card's VCN through RADV (RDNA4VkVideo). H.264 so far (RDNA4H264.cpp parses
// it), VP9 (RDNA4VP9.cpp) and AV1 (RDNA4AV1.cpp); motion JPEG on the card's JPEG decoder (RDNA4JPEG.cpp, RDNA4JpegDecoder.mm).
//
// VideoToolbox's decoder interface is not in the SDK: it is read from Apple's own plug-ins (AV1DecoderSW's vtable, 2026-11-29).
// A decoder is a CMBaseObject made by CMDerivedObjectCreate from {reserved, base class, decoder class}, both classes packed to 4
// bytes; the decoder class (version 1) has startSession, decodeFrame, copySupportedPropertyDictionary, setProperties,
// copySerializableProperties, canAcceptFormatDescription and finishDelayedFrames. Pictures go back to VideoToolbox through
// VTDecoderSessionEmitDecodedFrame, in decode order (VideoToolbox's client reorders them).
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "RDNA4AV1.h"
#include "RDNA4H264Decoder.h"
#include "RDNA4JpegDecoder.h"
#include "RDNA4VP9Decoder.h"
#include "RDNA4VkVideo.h"

#include <memory>
#include <vector>

#define LOG(...) VKV_LOG("vt: " __VA_ARGS__)

extern "C" {
typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;
typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const struct OpaqueCMBaseClassID *CMBaseClassID;

#pragma pack(push, 4)
struct CMBaseClass {
	uint32_t version;
	size_t derivedStorageSize;
	Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus (*invalidate)(CMBaseObjectRef);
	void (*finalize)(CMBaseObjectRef);
	CFStringRef (*copyDebugDesc)(CMBaseObjectRef);   // (+0x24; copyProperty +0x2c, setProperty +0x34, as VideoToolbox calls them)
	OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus (*notificationBarrier)(CMBaseObjectRef);
	const void *reserved[2];
};
// (Until 2026-12-01 a copyFormattingDesc slot sat before copyDebugDesc, so VideoToolbox's property queries reached
// copyDebugDesc and every session answered "not hardware"; read from VTDecompressionSessionCopyProperty, Tahoe 26.6.2.)
static_assert(offsetof(CMBaseClass, copyProperty) == 0x2c && offsetof(CMBaseClass, setProperty) == 0x34, "VideoToolbox's offsets");
struct VTVideoDecoderClass {
	uint32_t version;
	OSStatus (*startSession)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
	OSStatus (*decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *);
	OSStatus (*copySupportedPropertyDictionary)(VTVideoDecoderRef, CFDictionaryRef *);
	OSStatus (*setProperties)(VTVideoDecoderRef, CFDictionaryRef);
	OSStatus (*copySerializableProperties)(VTVideoDecoderRef, CFAllocatorRef, CFDictionaryRef *);
	Boolean (*canAcceptFormatDescription)(VTVideoDecoderRef, CMFormatDescriptionRef);
	OSStatus (*finishDelayedFrames)(VTVideoDecoderRef);
	const void *reserved[5];
};
#pragma pack(pop)
struct CMBaseVTable {
	const void *reserved;
	const CMBaseClass *baseClass;
	const VTVideoDecoderClass *derivedClass;
};

CMBaseClassID VTVideoDecoderGetClassID(void);
CMBaseObjectRef VTVideoDecoderGetCMBaseObject(VTVideoDecoderRef);
OSStatus CMDerivedObjectCreate(CFAllocatorRef, const CMBaseVTable *, CMBaseClassID, CMBaseObjectRef *);
void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession, CFDictionaryRef);
CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(VTVideoDecoderSession);
OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession, VTVideoDecoderFrame, OSStatus, VTDecodeInfoFlags, CVImageBufferRef);
OSStatus VTRegisterVideoDecoderWithInfo(CMVideoCodecType, CFDictionaryRef,
                                        OSStatus (*)(FourCharCode, CFAllocatorRef, VTVideoDecoderRef *));
extern const CFStringRef kVTVideoDecoder_IsHardwareAccelerated;
}

namespace {

// A codec's part of a decoder: its stream's start (from the format description), one sample at a time into a surface.
class Codec {
public:
	virtual ~Codec() = default;
	virtual bool start(CMVideoFormatDescriptionRef format) = 0;
	// `shown`: whether the sample had a picture to show (a VP9 sample may hold only a hidden frame).
	virtual OSStatus decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown) = 0;
	virtual void size(uint32_t &w, uint32_t &h) const = 0;
	virtual OSType pixelFormat() const { return kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange; }
	// A sample, before a surface is taken for it: a JPEG image's sampling decides its pixel format.
	virtual void look(const uint8_t *, size_t) {}
	// After a sample changed the stream's size (size() then differs from the surfaces'): its picture into `surface` again.
	virtual bool showAgain(IOSurfaceRef) { return false; }
};

// ---- H.264 -----------------------------------------------------------------------------------------------------------------

class H264 : public Codec {
public:
	// The stream's parameter sets, from the avcC of the format description: false if it is not one this decodes.
	bool start(CMVideoFormatDescriptionRef format) override {
		CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
		CFDataRef avcC = atoms ? (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("avcC")) : nullptr;
		if (!avcC || CFGetTypeID(avcC) != CFDataGetTypeID() || CFDataGetLength(avcC) < 7) {
			LOG("h264: no avcC");
			return false;
		}
		const uint8_t *c = CFDataGetBytePtr(avcC);
		const size_t n = size_t(CFDataGetLength(avcC));
		lengthSize_ = (c[4] & 3) + 1;
		size_t at = 6;
		for (int kind = 0; kind < 2; kind++) {   // SPSs, then PPSs (ISO/IEC 14496-15 5.3.3.1)
			if (at >= n)
				return false;
			const uint32_t count = kind ? c[at] : c[5] & 0x1f;
			at += kind ? 1 : 0;
			for (uint32_t i = 0; i < count; i++) {
				if (at + 2 > n)
					return false;
				const size_t size = size_t(c[at]) << 8 | c[at + 1];
				at += 2;
				if (at + size > n || !decoder_.parameterSet(c + at, size))
					return false;
				at += size;
			}
		}
		uint32_t w, h;
		return decoder_.ready(w, h);
	}

	// One access unit (length-prefixed NAL units) into `surface`.
	OSStatus decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown) override {
		shown = true;
		std::vector<const uint8_t *> nals;
		std::vector<size_t> sizes;
		for (size_t at = 0; at + lengthSize_ <= n;) {
			size_t size = 0;
			for (uint32_t i = 0; i < lengthSize_; i++)
				size = size << 8 | p[at + i];
			at += lengthSize_;
			if (!size || at + size > n)
				break;
			nals.push_back(p + at);
			sizes.push_back(size);
			at += size;
		}
		switch (decoder_.decode(nals.data(), sizes.data(), nals.size(), surface)) {
		case h264::Decoder::ok: return noErr;
		case h264::Decoder::badData: return kVTVideoDecoderBadDataErr;
		case h264::Decoder::unsupported: return kVTVideoDecoderUnsupportedDataFormatErr;
		case h264::Decoder::failed: break;
		}
		return kVTVideoDecoderMalfunctionErr;
	}

	// The output size VideoToolbox's pixel buffers need (the cropped picture).
	void size(uint32_t &w, uint32_t &h) const override { decoder_.ready(w, h); }
	bool showAgain(IOSurfaceRef surface) override { return decoder_.showAgain(surface); }

private:
	uint32_t lengthSize_ = 4;
	h264::Decoder decoder_;
};

// ---- VP9 -------------------------------------------------------------------------------------------------------------------

class VP9 : public Codec {
public:
	// Profile 0 (8 bits) or 2 (10 bits), 4:2:0, from the vpcC (ISO/IEC 14496 VP codec configuration: version and flags, then
	// profile, level, bitDepth << 4 | chromaSubsampling << 1 | videoFullRangeFlag).
	bool start(CMVideoFormatDescriptionRef format) override {
		const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format);
		width_ = uint32_t(d.width);
		height_ = uint32_t(d.height);
		CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
		CFDataRef vpcC = atoms ? (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("vpcC")) : nullptr;
		uint32_t profile = 0, depth = 8, chroma = 1;
		if (vpcC && CFGetTypeID(vpcC) == CFDataGetTypeID() && CFDataGetLength(vpcC) >= 7) {
			const uint8_t *c = CFDataGetBytePtr(vpcC);
			profile = c[4];
			depth = c[6] >> 4;
			chroma = c[6] >> 1 & 7;
		}
		if (!(profile == 0 && depth == 8) && !(profile == 2 && depth == 10)) {
			LOG("vp9: profile %u, %u bits: not decoded here", profile, depth);
			return false;
		}
		if (chroma > 1) {   // (0, 1: 4:2:0)
			LOG("vp9: chroma subsampling %u: not decoded here", chroma);
			return false;
		}
		tenBits_ = depth == 10;
		decoder_ = std::make_unique<vp9::Decoder>(width_, height_, tenBits_);
		return width_ && height_;
	}

	OSStatus decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown) override {
		switch (decoder_->decode(p, n, surface, shown)) {
		case vp9::Decoder::ok: return noErr;
		case vp9::Decoder::badData: return kVTVideoDecoderBadDataErr;
		case vp9::Decoder::unsupported: return kVTVideoDecoderUnsupportedDataFormatErr;
		case vp9::Decoder::failed: break;
		}
		return kVTVideoDecoderMalfunctionErr;
	}

	void size(uint32_t &w, uint32_t &h) const override { decoder_->size(w, h); }
	bool showAgain(IOSurfaceRef surface) override { return decoder_->showAgain(surface); }
	OSType pixelFormat() const override {
		return tenBits_ ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	}

private:
	std::unique_ptr<vp9::Decoder> decoder_;
	uint32_t width_ = 0, height_ = 0;   // (the format description's)
	bool tenBits_ = false;
};

// ---- JPEG --------------------------------------------------------------------------------------------------------------------

// Motion JPEG ('jpeg': one image a sample) on the card's JPEG decoder, which decodes baseline images; others are refused here and
// VideoToolbox's session reports the error. The surface's format follows the images' sampling (rdna4jpeg::pixelFormat).
class JPEG : public Codec {
public:
	bool start(CMVideoFormatDescriptionRef format) override {
		const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format);
		width_ = uint32_t(d.width);
		height_ = uint32_t(d.height);
		if (width_ < 64 || height_ < 64 || width_ > 16384 || height_ > 16384) {   // (the decoder's limits, Mesa's ac_video.c)
			LOG("jpeg: %ux%u: not decoded here", width_, height_);
			return false;
		}
		decoder_ = rdna4jpeg::Decoder::make();
		return decoder_ != nullptr;
	}

	void look(const uint8_t *p, size_t n) override {
		parsed_ = jpeg::parse(p, n, image_);
		if (parsed_)
			format_ = rdna4jpeg::pixelFormat(image_.sampling);
	}

	OSStatus decode(const uint8_t *, size_t, IOSurfaceRef surface, bool &shown) override {
		shown = true;
		if (!parsed_) {
			LOG("jpeg: not one for the card: %{public}s", image_.why);
			return kVTVideoDecoderUnsupportedDataFormatErr;
		}
		if (image_.width != width_ || image_.height != height_) {
			LOG("jpeg: an image of %ux%u in a %ux%u stream", image_.width, image_.height, width_, height_);
			return kVTVideoDecoderUnsupportedDataFormatErr;
		}
		return decoder_->decode(image_, surface) ? noErr : kVTVideoDecoderMalfunctionErr;
	}

	void size(uint32_t &w, uint32_t &h) const override {
		w = width_;
		h = height_;
	}
	OSType pixelFormat() const override { return format_; }

private:
	std::unique_ptr<rdna4jpeg::Decoder> decoder_;
	jpeg::Image image_;
	bool parsed_ = false;
	OSType format_ = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
	uint32_t width_ = 0, height_ = 0;
};

// ---- AV1 -------------------------------------------------------------------------------------------------------------------

constexpr uint32_t kAV1Slots = 9;   // the eight reference frames and the frame being decoded

class AV1 : public Codec {
public:
	// Main profile (4:2:0, 8 or 10 bits), from the av1C (AV1 codec configuration: marker and version, seq_profile and level,
	// tier | high_bitdepth | twelve_bit | monochrome | subsampling_x | subsampling_y | chroma_sample_position, then the sequence
	// header OBU).
	bool start(CMVideoFormatDescriptionRef format) override {
		const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format);
		width_ = uint32_t(d.width);
		height_ = uint32_t(d.height);
		CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
		CFDataRef av1C = atoms ? (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("av1C")) : nullptr;
		if (!av1C || CFGetTypeID(av1C) != CFDataGetTypeID() || CFDataGetLength(av1C) < 4) {
			LOG("av1: no av1C");
			return false;
		}
		const uint8_t *c = CFDataGetBytePtr(av1C);
		const uint32_t profile = c[1] >> 5;
		const bool high = c[2] >> 6 & 1, mono = c[2] >> 4 & 1, subX = c[2] >> 3 & 1, subY = c[2] >> 2 & 1;
		if (profile != 0 || mono || !subX || !subY) {
			LOG("av1: profile %u%s: not decoded here", profile, mono ? ", monochrome" : "");
			return false;
		}
		tenBits_ = high;
		std::vector<av1::Frame> none;
		if (CFDataGetLength(av1C) > 4 && !parser_.parse(c + 4, size_t(CFDataGetLength(av1C)) - 4, none))
			LOG("av1: the av1C's sequence header not parsed");
		for (int32_t &slot : names_)
			slot = -1;
		return width_ && height_;
	}

	OSStatus decode(const uint8_t *p, size_t n, IOSurfaceRef surface, bool &shown) override {
		shown = false;
		std::vector<av1::Frame> frames;
		if (!parser_.parse(p, n, frames)) {
			LOG("av1: temporal unit not parsed");
			return kVTVideoDecoderBadDataErr;
		}
		const av1::Sequence &seq = parser_.sequence();
		if (parser_.sequenceChanged() && session_.session && !setParameters()) {
			LOG("av1: the new sequence header does not fit the session: made again at the key frame");   // (a larger size)
			vkv::destroy(session_);
		}
		for (const av1::Frame &f : frames) {
			if (f.showExisting) {   // a reference shown again (a key frame shown so refreshes them all)
				const int32_t slot = names_[f.showIdx];
				if (slot < 0 || !session_.session || !vkv::copyOut(session_, surface, 0, 0, width_, height_, slot))
					return kVTVideoDecoderBadDataErr;
				if (f.pic.refresh_frame_flags)
					for (int32_t &name : names_)
						name = slot;
				shownSlot_ = slot;
				shown = true;
				continue;
			}
			if ((f.width != width_ || f.height != height_ || !session_.session) && f.pic.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY &&
			    f.pic.refresh_frame_flags == 0xff) {
				// A key frame that refreshes every reference: the session made again at its size (an inter frame at another size
				// would need reference scaling: still refused below).
				if (f.width != width_ || f.height != height_)
					LOG("av1: size changed from %ux%u to %ux%u at a key frame", width_, height_, f.width, f.height);
				vkv::destroy(session_);
				width_ = f.width;
				height_ = f.height;
				for (int32_t &name : names_)
					name = -1;
				shownSlot_ = -1;
			}
			if (f.width != width_ || f.height != height_ || (seq.color.BitDepth == 10) != tenBits_ || f.pic.flags.use_superres) {
				LOG("av1: a %ux%u %u-bit frame%s in a %ux%u session: not decoded", f.width, f.height, seq.color.BitDepth,
				    f.pic.flags.use_superres ? " (superres)" : "", width_, height_);
				return kVTVideoDecoderUnsupportedDataFormatErr;
			}
			if (!session_.session && !setUp())
				return kVTVideoDecoderMalfunctionErr;
			int32_t slot = -1;   // one no reference name holds
			for (int32_t i = 0; i < int32_t(kAV1Slots) && slot < 0; i++) {
				bool held = false;
				for (int32_t name : names_)
					held |= name == i;
				if (!held)
					slot = i;
			}
			VkVideoDecodeAV1PictureInfoKHR info { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR };
			vkv::Slot refs[7];
			uint32_t refCount = 0;
			for (int i = 0; i < 7; i++) {
				info.referenceNameSlotIndices[i] = f.intra ? -1 : names_[f.refFrameIdx[i]];
				if (f.intra)
					continue;
				if (info.referenceNameSlotIndices[i] < 0) {
					LOG("av1: reference %d missing", f.refFrameIdx[i]);
					return kVTVideoDecoderBadDataErr;
				}
				bool seen = false;
				for (uint32_t j = 0; j < refCount; j++)
					seen |= refs[j].index == info.referenceNameSlotIndices[i];
				if (!seen) {
					refs[refCount] = { info.referenceNameSlotIndices[i], &slotInfo_[info.referenceNameSlotIndices[i]].vk };
					refCount++;
				}
			}
			// The frame's header as Vulkan's structures: copies, pointing at each other.
			StdVideoDecodeAV1PictureInfo pic = f.pic;
			StdVideoAV1TileInfo tiles = f.tileInfo;
			StdVideoAV1Quantization quantization = f.quantization;
			StdVideoAV1Segmentation segmentation = f.segmentation;
			StdVideoAV1LoopFilter loopFilter = f.loopFilter;
			StdVideoAV1CDEF cdef = f.cdef;
			StdVideoAV1LoopRestoration restoration = f.loopRestoration;
			StdVideoAV1GlobalMotion motion = f.globalMotion;
			tiles.pMiColStarts = f.miColStarts;
			tiles.pMiRowStarts = f.miRowStarts;
			tiles.pWidthInSbsMinus1 = f.widthInSbsMinus1;
			tiles.pHeightInSbsMinus1 = f.heightInSbsMinus1;
			pic.pTileInfo = &tiles;
			pic.pQuantization = &quantization;
			pic.pSegmentation = &segmentation;
			pic.pLoopFilter = &loopFilter;
			pic.pCDEF = &cdef;
			pic.pLoopRestoration = &restoration;
			pic.pGlobalMotion = &motion;
			StdVideoAV1FilmGrain grain = f.filmGrain;   // (VCN adds it to the shown picture, not the references)
			pic.pFilmGrain = pic.flags.apply_grain ? &grain : nullptr;
			info.pStdPictureInfo = &pic;
			info.frameHeaderOffset = f.headerOffset;
			info.tileCount = uint32_t(f.tileOffsets.size());
			info.pTileOffsets = f.tileOffsets.data();
			info.pTileSizes = f.tileSizes.data();
			SlotInfo &setup = slotInfo_[slot];
			setup.std = {};
			setup.std.flags.disable_frame_end_update_cdf = f.pic.flags.disable_frame_end_update_cdf;
			setup.std.flags.segmentation_enabled = f.pic.flags.segmentation_enabled;
			setup.std.frame_type = f.pic.frame_type;
			setup.std.RefFrameSignBias = f.signBiasMask;
			setup.std.OrderHint = f.pic.OrderHint;
			memcpy(setup.std.SavedOrderHints, f.pic.OrderHints, sizeof(setup.std.SavedOrderHints));
			if (!vkv::decode(session_, p, n, &info, { slot, &setup.vk }, refs, refCount)) {
				LOG("av1: frame not decoded");
				return kVTVideoDecoderMalfunctionErr;
			}
			for (int i = 0; i < 8; i++)
				if (f.pic.refresh_frame_flags >> i & 1)
					names_[i] = slot;
			if (f.showFrame) {
				if (!vkv::copyOut(session_, surface, 0, 0, width_, height_))
					return kVTVideoDecoderMalfunctionErr;
				shownSlot_ = slot;
				shown = true;
			}
		}
		return noErr;
	}

	void size(uint32_t &w, uint32_t &h) const override {
		w = width_;
		h = height_;
	}
	bool showAgain(IOSurfaceRef surface) override {
		return shownSlot_ >= 0 && session_.session && vkv::copyOut(session_, surface, 0, 0, width_, height_, shownSlot_);
	}
	OSType pixelFormat() const override {
		return tenBits_ ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	}
	~AV1() override { vkv::destroy(session_); }

private:
	struct SlotInfo {   // a DPB slot's picture, as its references see it
		StdVideoDecodeAV1ReferenceInfo std {};
		VkVideoDecodeAV1DpbSlotInfoKHR vk { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR, nullptr, &std };
		SlotInfo() = default;
		SlotInfo(const SlotInfo &) = delete;
	};

	bool setUp() {
		profile_.av1 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR, nullptr, STD_VIDEO_AV1_PROFILE_MAIN, VK_TRUE };   // (film grain)
		VkVideoDecodeAV1CapabilitiesKHR caps { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR };
		return vkv::queryProfile(profile_.p, &profile_.av1, VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, tenBits_, &caps) &&
		       vkv::create(session_, profile_.p, width_, height_, kAV1Slots, true) && setParameters();
	}
	bool setParameters() {
		if (!parser_.sequence().valid) {
			LOG("av1: no sequence header");
			return false;
		}
		VkVideoDecodeAV1SessionParametersCreateInfoKHR ci { VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR, nullptr,
			                                                &parser_.sequence().std };
		return vkv::setParameters(session_, &ci);
	}

	struct {
		VkVideoDecodeAV1ProfileInfoKHR av1 {};
		vkv::Profile p;
	} profile_;
	vkv::Session session_;
	av1::Parser parser_;
	SlotInfo slotInfo_[kAV1Slots];
	int32_t names_[8];   // the eight reference frames' DPB slots (-1: none yet)
	int32_t shownSlot_ = -1;   // the last picture shown
	uint32_t width_ = 0, height_ = 0;
	bool tenBits_ = false;
};

// ---- The VideoToolbox decoder object ----------------------------------------------------------------------------------------

struct Decoder {
	FourCharCode codecType = 0;
	VTVideoDecoderSession session = nullptr;
	vkv::Lease vkLease;   // held for the session's lifetime, released when all decoders close
	std::unique_ptr<Codec> codec;
	OSType format = 0;   // the surfaces' pixel format VideoToolbox was last given
	uint32_t width = 0, height = 0;   // and their size
};

Decoder *state(CMBaseObjectRef o) { return *static_cast<Decoder **>(CMBaseObjectGetDerivedStorage(o)); }
Decoder *state(VTVideoDecoderRef d) { return state(VTVideoDecoderGetCMBaseObject(d)); }

OSStatus invalidate(CMBaseObjectRef o) {
	if (Decoder *d = state(o)) {
		d->codec.reset();
		d->vkLease.reset();
	}
	return noErr;
}

void finalize(CMBaseObjectRef o) {
	Decoder **storage = static_cast<Decoder **>(CMBaseObjectGetDerivedStorage(o));
	delete *storage;
	*storage = nullptr;
}

CFStringRef copyDebugDesc(CMBaseObjectRef) { return CFSTR("<RDNA4 video decoder (VCN, RADV)>"); }

OSStatus copyProperty(CMBaseObjectRef, CFStringRef key, CFAllocatorRef, void *value) {
	if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
		*static_cast<CFTypeRef *>(value) = CFRetain(kCFBooleanTrue);
		return noErr;
	}
	return kVTPropertyNotSupportedErr;
}

// The surfaces VideoToolbox's pool makes for the codec's pictures.
OSStatus setAttributes(Decoder *d) {
	uint32_t w, h;
	d->codec->size(w, h);
	d->format = d->codec->pixelFormat();
	d->width = w;
	d->height = h;
	NSDictionary *attributes = @{
		(id)kCVPixelBufferPixelFormatTypeKey : @(d->format),
		(id)kCVPixelBufferWidthKey : @(w),
		(id)kCVPixelBufferHeightKey : @(h),
		(id)kCVPixelBufferIOSurfacePropertiesKey : @{},
	};
	return VTDecoderSessionSetPixelBufferAttributes(d->session, (__bridge CFDictionaryRef)attributes);
}

OSStatus startSession(VTVideoDecoderRef decoder, VTVideoDecoderSession session, CMVideoFormatDescriptionRef format) {
	Decoder *d = state(decoder);
	if (!d)
		return kVTVideoDecoderNotAvailableNowErr;
	d->codec.reset();
	d->vkLease.reset();
	if (d->codecType != kCMVideoCodecType_JPEG && !(d->vkLease = vkv::Lease::acquire()))   // (JPEG needs no RADV)
		return kVTVideoDecoderNotAvailableNowErr;
	d->session = session;
	if (d->codecType == kCMVideoCodecType_H264)
		d->codec = std::make_unique<H264>();
	else if (d->codecType == kCMVideoCodecType_VP9)
		d->codec = std::make_unique<VP9>();
	else if (d->codecType == kCMVideoCodecType_AV1)
		d->codec = std::make_unique<AV1>();
	else if (d->codecType == kCMVideoCodecType_JPEG)
		d->codec = std::make_unique<JPEG>();
	if (!d->codec || !d->codec->start(format)) {
		d->codec.reset();
		d->vkLease.reset();
		return kVTVideoDecoderUnsupportedDataFormatErr;
	}
	uint32_t w, h;
	d->codec->size(w, h);
	LOG("session %c%c%c%c %ux%u", char(d->codecType >> 24), char(d->codecType >> 16), char(d->codecType >> 8), char(d->codecType), w, h);
	return setAttributes(d);
}

OSStatus decodeFrame(VTVideoDecoderRef decoder, VTVideoDecoderFrame frame, CMSampleBufferRef sample, VTDecodeFrameFlags,
                     VTDecodeInfoFlags *info) {
	Decoder *d = state(decoder);
	if (info)
		*info = 0;   // (synchronous: the picture is emitted before this returns)
	if (!d || !d->codec)
		return kVTInvalidSessionErr;
	OSStatus status = kVTVideoDecoderBadDataErr;
	bool shown = false;
	CVPixelBufferRef out = nullptr;
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
	const size_t n = block ? CMBlockBufferGetDataLength(block) : 0;
	if (n) {
		std::vector<uint8_t> bytes(n);
		if (CMBlockBufferCopyDataBytes(block, 0, n, bytes.data()) == noErr) {
			d->codec->look(bytes.data(), n);
			if (d->codec->pixelFormat() != d->format)
				setAttributes(d);
			CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(d->session);
			if (pool && CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &out) == kCVReturnSuccess && CVPixelBufferGetIOSurface(out))
				status = d->codec->decode(bytes.data(), n, CVPixelBufferGetIOSurface(out), shown);
			else
				status = kVTAllocationFailedErr;
			uint32_t w, h;
			d->codec->size(w, h);
			if (!status && shown && (w != d->width || h != d->height)) {   // the stream changed size: a surface of the new size
				LOG("size changed from %ux%u to %ux%u", d->width, d->height, w, h);
				CFRelease(out);
				out = nullptr;
				setAttributes(d);
				pool = VTDecoderSessionGetPixelBufferPool(d->session);
				if (pool && CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &out) == kCVReturnSuccess && CVPixelBufferGetIOSurface(out))
					status = d->codec->showAgain(CVPixelBufferGetIOSurface(out)) ? noErr : kVTVideoDecoderMalfunctionErr;
				else
					status = kVTAllocationFailedErr;
			}
		}
	}
	if (status)
		LOG("frame not decoded (%d)", int(status));
	if (status || !shown) {   // (nothing to show: a hidden VP9 or AV1 frame alone, reported as dropped)
		if (out)
			CFRelease(out);
		out = nullptr;
	}
	VTDecoderSessionEmitDecodedFrame(d->session, frame, status, status || shown ? 0 : kVTDecodeInfo_FrameDropped, out);
	if (out)
		CFRelease(out);
	return noErr;
}

OSStatus copySupportedPropertyDictionary(VTVideoDecoderRef, CFDictionaryRef *out) {
	NSDictionary *d = @{
		(id)kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder :
			@{ (id)kVTPropertyTypeKey : (id)kVTPropertyType_Boolean, (id)kVTPropertyReadWriteStatusKey : (id)kVTPropertyReadWriteStatus_ReadOnly },
	};
	*out = (CFDictionaryRef)CFBridgingRetain(d);
	return noErr;
}

Boolean canAcceptFormatDescription(VTVideoDecoderRef, CMFormatDescriptionRef) {
	return false;   // (a new format: VideoToolbox starts a new session)
}

OSStatus finishDelayedFrames(VTVideoDecoderRef) { return noErr; }

// Each class 4 bytes past an 8-byte boundary, as Apple's are: its function pointers then fall on 8-byte boundaries (the classes are
// packed to 4 after a 32-bit version).
#pragma pack(push, 4)
struct alignas(8) Classes {
	uint32_t pad0;
	CMBaseClass base;
	uint32_t pad1;
	VTVideoDecoderClass decoder;
};
#pragma pack(pop)
static_assert(offsetof(Classes, base) % 8 == 4 && offsetof(Classes, decoder) % 8 == 4, "the classes' pointers 8-aligned");
const Classes kClasses = {
	0,
	{ 1, sizeof(Decoder *), nullptr, invalidate, finalize, copyDebugDesc, copyProperty, nullptr, nullptr, {} },
	0,
	{ 1, startSession, decodeFrame, copySupportedPropertyDictionary, nullptr, nullptr, canAcceptFormatDescription, finishDelayedFrames, {} },
};
const CMBaseVTable kVTable = { nullptr, &kClasses.base, &kClasses.decoder };

} // namespace

// The factory VideoToolbox calls (CMFactoryFunction in the Info.plist).
extern "C" __attribute__((visibility("default"))) OSStatus RDNA4VideoDecoder_CreateInstance(FourCharCode codecType, CFAllocatorRef allocator,
                                                                                            VTVideoDecoderRef *out) {
	CMBaseObjectRef object = nullptr;
	if (OSStatus r = CMDerivedObjectCreate(allocator, &kVTable, VTVideoDecoderGetClassID(), &object))
		return r;
	Decoder *d = new Decoder;
	d->codecType = codecType;
	*static_cast<Decoder **>(CMBaseObjectGetDerivedStorage(object)) = d;
	*out = reinterpret_cast<VTVideoDecoderRef>(object);
	return noErr;
}

// One decoder registered in this process as a hardware decoder (the Metal driver's rdna4RegisterVideoDecoders, RDNA4VA.mm).
extern "C" __attribute__((visibility("default"))) OSStatus RDNA4RegisterVideoDecoder(FourCharCode codec) {
	NSDictionary *info = @{ (__bridge id)kVTVideoDecoder_IsHardwareAccelerated : @YES };
	return VTRegisterVideoDecoderWithInfo(codec, (__bridge CFDictionaryRef)info, RDNA4VideoDecoder_CreateInstance);
}

// For a test process: the decoders registered in it, as hardware decoders (as the Info.plist does system-wide).
extern "C" __attribute__((visibility("default"))) OSStatus RDNA4RegisterVideoDecoders(void) {
	NSDictionary *info = @{ (__bridge id)kVTVideoDecoder_IsHardwareAccelerated : @YES };
	for (CMVideoCodecType codec : { kCMVideoCodecType_H264, kCMVideoCodecType_VP9, kCMVideoCodecType_AV1, kCMVideoCodecType_JPEG })
		if (OSStatus r = VTRegisterVideoDecoderWithInfo(codec, (__bridge CFDictionaryRef)info, RDNA4VideoDecoder_CreateInstance))
			return r;
	return noErr;
}
