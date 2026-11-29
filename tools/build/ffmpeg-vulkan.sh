#!/usr/bin/env bash
# Build a small ffmpeg for the card's machines (x86_64, macOS 11 and later) from the lib/FFmpeg submodule: H.264, H.265,
# VP9 and AV1 decode, on the CPU or through Vulkan Video (-hwaccel vulkan), H.264, H.265 and AV1 encode through Vulkan Video,
# and raw output. It is the test tool for the
# video engine (docs/vcn-plan.md): the same clip decoded both ways must give the same frames. ffmpeg opens the Vulkan
# loader itself when it runs (libvulkan.dylib beside it or on DYLD_LIBRARY_PATH: `make vkcube` builds Khronos's),
# so only the headers are needed here, from lib/Mesa.
#
#   tools/build/ffmpeg-vulkan.sh <work directory>      -> <work directory>/ffmpeg
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
W=${1:?usage: ffmpeg-vulkan.sh <work directory>}
src=$root/lib/FFmpeg
[ -e "$src/configure" ] || git -C "$root" submodule update --init --depth 1 lib/FFmpeg
mkdir -p "$W" && cd "$W"
[ -f config.h ] || "$src/configure" --arch=x86_64 --target-os=darwin --enable-cross-compile \
	--cc="clang -arch x86_64 -mmacosx-version-min=11.0" --extra-cflags="-I$root/lib/Mesa/include" \
	--extra-ldflags="-arch x86_64 -mmacosx-version-min=11.0" \
	--disable-everything --disable-autodetect --disable-doc --disable-ffplay --disable-ffprobe --disable-network \
	--enable-vulkan --enable-hwaccel=h264_vulkan,hevc_vulkan,vp9_vulkan,av1_vulkan --enable-decoder=h264,hevc,vp9,av1,rawvideo \
	--enable-parser=h264,hevc,vp9,av1 --enable-bsf=vp9_superframe_split \
	--enable-demuxer=h264,hevc,mov,matroska,ivf,rawvideo --enable-muxer=rawvideo,h264,hevc,ivf --enable-encoder=rawvideo,h264_vulkan,hevc_vulkan,av1_vulkan --enable-protocol=file,pipe \
	--enable-filter=scale,format,null,copy,hwdownload,hwupload
make -j"$(sysctl -n hw.ncpu)" ffmpeg >/dev/null
echo "built $W/ffmpeg"
