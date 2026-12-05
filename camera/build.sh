#!/bin/bash
# Builds capture.dylib (capture.c, camera_device.c, camera_isp.c, h264_encoder.c) and videoencoder.dylib
# (videoencoder.c, h264_encoder.c) for the phone: arm64, ad-hoc signed. They go to /usr/lib/mapple/ on the root; the
# kernel puts capture.dylib into cameracaptured with mp_capd=1, videoencoder.dylib into videocodecd with mp_vcd=1.
# Usage: camera/build.sh OUT_DIR OPENH264_DIR   (OPENH264_DIR: OpenH264's source tree after
#   make OS=ios ARCH=arm64 SDK_MIN=16.0 libopenh264.a)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT=$1
OH=$2
[ -f "$OH/libopenh264.a" ] || { echo "camera/build.sh: no $OH/libopenh264.a" >&2; exit 1; }
mkdir -p "$OUT"
xcrun --sdk iphoneos clang -target arm64-apple-ios16.0 -O2 -Wall -dynamiclib \
	-install_name /usr/lib/mapple/capture.dylib \
	-framework CoreFoundation -framework CoreMedia -framework CoreVideo -lobjc -lc++ -I"$OH/codec/api" \
	-o "$OUT/capture.dylib" "$HERE/capture.c" "$HERE/camera_device.c" "$HERE/camera_isp.c" "$HERE/h264_encoder.c" \
	"$OH/libopenh264.a"
# Optional paired inputs from the pinned 8-bit Kvazaar v2.3.2 checkout.
tile_flags=()
tile_lib=()
if [[ -n ${KVZ_SRC:-} || -n ${KVZ_LIB:-} ]]; then
    [[ -f "${KVZ_SRC:?}/src/kvazaar.h" && -f "${KVZ_LIB:?}" ]]
    tile_flags=(-DMAPPLE_TILE_HEVC=1 "-I$KVZ_SRC/src")
    tile_lib=("$KVZ_LIB")
    cp "$HERE/NOTICE-Kvazaar.txt" "$OUT/NOTICE-Kvazaar.txt"
fi
xcrun --sdk iphoneos clang -target arm64-apple-ios16.0 -O2 -Wall -dynamiclib \
	-install_name /usr/lib/mapple/videoencoder.dylib \
	-framework CoreFoundation -framework CoreMedia -framework CoreVideo -lc++ -I"$OH/codec/api" \
	-o "$OUT/videoencoder.dylib" ${tile_flags[@]+"${tile_flags[@]}"} "$HERE/videoencoder.c" "$HERE/h264_encoder.c" "$OH/libopenh264.a" ${tile_lib[@]+"${tile_lib[@]}"}
codesign -s - -f "$OUT/capture.dylib" "$OUT/videoencoder.dylib"
file "$OUT/capture.dylib" "$OUT/videoencoder.dylib"
