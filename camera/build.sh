#!/bin/bash
# Builds capture.dylib (capture.c, camera_device.c, camera_isp.c) for the phone: arm64, ad-hoc signed. It goes to
# /usr/lib/mapple/ on the root; the kernel puts it into cameracaptured with mp_capd=1.
# Usage: camera/build.sh [OUT_DIR]   (default camera/out)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$HERE/out}"
mkdir -p "$OUT"
xcrun --sdk iphoneos clang -target arm64-apple-ios16.0 -O2 -Wall -dynamiclib \
	-install_name /usr/lib/mapple/capture.dylib \
	-framework CoreFoundation -framework CoreMedia -framework CoreVideo -lobjc \
	-o "$OUT/capture.dylib" "$HERE/capture.c" "$HERE/camera_device.c" "$HERE/camera_isp.c"
codesign -s - -f "$OUT/capture.dylib"
file "$OUT/capture.dylib"
