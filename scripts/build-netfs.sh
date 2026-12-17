#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds netfs-host, the SMB client of the guest's network volumes, with libsmb2
# (LGPL-2.1, https://github.com/sahlberg/libsmb2), as build/netfs/netfs-host. It is static, so
# it runs on an ordinary Linux too. LIBSMB2 names a checkout; without it one is fetched.
set -eu
cd "$(dirname "$0")/.."
REV=43095d96a1 # 2026-12-16
O=build/netfs
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
SRC="${LIBSMB2:-$PWD/$O/libsmb2}"
mkdir -p "$O"
if [ ! -d "$SRC/lib" ]; then
  git clone -q https://github.com/sahlberg/libsmb2 "$SRC"
  git -C "$SRC" checkout -q "$REV"
fi
cp "$SRC/LICENCE-LGPL-2.1.txt" "$O/LICENSE-libsmb2.txt"
cmake -S "$SRC" -B "$O/smb2" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-29 -DENABLE_EXAMPLES=OFF -DENABLE_UTILS=OFF -DENABLE_LIBKRB5=OFF \
  -DENABLE_GSSAPI=OFF -DENABLE_LIBDCERPC=OFF -Wno-dev >/dev/null 2>&1
cmake --build "$O/smb2" --target smb2 -j8 >/dev/null
CXX="$(ls "$NDK"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android29-clang++)"
# Not -static: bionic asks netd for names only from a program with the dynamic linker.
"$CXX" -std=c++20 -O2 -g -Wall -static-libstdc++ -I kernel -I "$SRC/include" netfs/netfs-host.cpp \
  "$(find "$O/smb2" -name libsmb2.a | head -1)" -o "$O/netfs-host"
echo "built $O/netfs-host"
