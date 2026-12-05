#!/bin/bash
# Builds MapplePLBasicSMCTrial.dylib (arm64, ad-hoc signed) after its tests on the Mac. Usage: tools/power-smc/build.sh OUT_DIR
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT=$1
mkdir -p "$OUT"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I"$HERE" "$HERE/test_gate.c" -o "$T/test_gate"
ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 "$T/test_gate"
xcrun --sdk macosx clang -Wall -Wextra -Werror -I"$HERE" "$HERE/test_darwin.m" -framework Foundation -o "$T/test_darwin"
"$T/test_darwin"
xcrun --sdk iphoneos clang -target arm64-apple-ios16.0 -O2 -Wall -Wextra -Werror -dynamiclib -lobjc -Wl,-no_warn_inits \
	-install_name /usr/lib/mapple/MapplePLBasicSMCTrial.dylib -o "$OUT/MapplePLBasicSMCTrial.dylib" "$HERE/trial.m"
codesign -s - -f "$OUT/MapplePLBasicSMCTrial.dylib"
