#!/bin/bash
# Builds bluetool.dylib for the phone (arm64, ad-hoc signed) after its test on the Mac. It goes to /usr/lib/mapple/; the
# kernel puts it into BlueTool with mp_bluetool=1. Usage: bluetool/build.sh OUT_DIR
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT=$1
mkdir -p "$OUT"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
cc -Wall -Wextra -DBLUETOOL_TEST "$HERE/bluetool_test.c" -o "$T/bluetool_test"
"$T/bluetool_test"
xcrun --sdk iphoneos clang -target arm64-apple-ios16.0 -O2 -Wall -Wextra -Werror -dynamiclib \
	-install_name /usr/lib/mapple/bluetool.dylib -o "$OUT/bluetool.dylib" "$HERE/bluetool.c"
codesign -s - -f "$OUT/bluetool.dylib"
