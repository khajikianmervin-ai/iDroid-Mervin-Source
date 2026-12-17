#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the plug-in of Finder's Connect to Server (guest/netfs/smb.c), as build/guest-netfs/smb.
# On a Mac, with the macOS SDK.
set -eu
cd "$(dirname "$0")/.."
O=build/guest-netfs
mkdir -p "$O"
xcrun -sdk macosx clang -bundle -arch arm64e -mmacosx-version-min=27.0 -O2 -Wall -Wextra -fvisibility=hidden \
  -I kernel -framework CoreFoundation -framework NetFS guest/netfs/smb.c -o "$O/smb"
codesign -f -s - -i com.apple.URLMount.CIFSPlugin "$O/smb"
echo "built $O/smb"
