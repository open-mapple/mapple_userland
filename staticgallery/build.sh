#!/bin/bash
# Builds staticgallery.dylib for the phone (arm64, ad-hoc signed), for /usr/lib/mapple, where the kernel puts it into
# PosterBoard (mp_gallery, on unless 0). Usage: staticgallery/build.sh OUT_DIR
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT=$1
mkdir -p "$OUT"
xcrun --sdk iphoneos clang -target arm64-apple-ios16.0 -O2 -Wall -Wextra -Werror -dynamiclib -lobjc \
	-install_name /usr/lib/mapple/staticgallery.dylib -o "$OUT/staticgallery.dylib" "$HERE/staticgallery.c"
codesign -s - -f "$OUT/staticgallery.dylib"
