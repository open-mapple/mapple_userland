#!/bin/bash
# Builds staticgallery.dylib and its filter plist for the phone (arm64, ad-hoc signed). Both go to
# /var/jb/usr/lib/TweakInject, where the tweak loader (mp_inject=1) finds them. Usage: staticgallery/build.sh OUT_DIR
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT=$1
mkdir -p "$OUT"
xcrun --sdk iphoneos clang -target arm64-apple-ios16.0 -O2 -Wall -Wextra -Werror -dynamiclib -lobjc \
	-install_name /var/jb/usr/lib/TweakInject/staticgallery.dylib -o "$OUT/staticgallery.dylib" "$HERE/staticgallery.c"
codesign -s - -f "$OUT/staticgallery.dylib"
cp "$HERE/staticgallery.plist" "$OUT/"
