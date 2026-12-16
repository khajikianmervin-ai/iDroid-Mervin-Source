#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build a standalone opt-in guest adapter. No iOS frameworks are redistributed.
set -euo pipefail
cd "$(dirname "$0")/.."
out=build/guest-video
mkdir -p "$out"
src=guest/video/bili-sample.c
lib=idroid-bili-sample.dylib
if [[ $(uname -s) == Darwin ]]; then
  xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=15.0 -std=c11 -O2 \
    -Wall -Wextra -Werror -dynamiclib -lobjc -Wl,-install_name,/usr/libexec/$lib \
    "$src" -o "$out/$lib"
  codesign -fs - "$out/$lib"
else
  # LLVM's unified linker includes the Darwin driver in the Android NDK.
  # WSL callers may pass paths to clang.exe and ld.lld.exe.
  "${CLANG:-clang}" -target arm64-apple-ios15.0 -std=c11 -O2 -Wall -Wextra -Werror \
    -c "$src" -o "$out/bili-sample.o"
  "${LLD:-ld.lld}" -flavor darwin -arch arm64 -platform_version ios 15 18 \
    -dylib -adhoc_codesign -undefined dynamic_lookup -install_name "/usr/libexec/$lib" \
    "$out/bili-sample.o" -o "$out/$lib"
fi
echo "$out/$lib"
