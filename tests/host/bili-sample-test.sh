#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later

set -euo pipefail

root="$(cd "$(dirname "$0")/../.." && pwd)"
source_file="${1:-guest/video/bili-sample.c}"
case "$source_file" in
  /*) ;;
  *) source_file="$root/$source_file" ;;
esac

if [ ! -f "$source_file" ]; then
  echo "bili-sample-test: no source at $source_file" >&2
  exit 1
fi

compiler="${CC:-}"
if [ -z "$compiler" ]; then
  if command -v clang >/dev/null 2>&1; then
    compiler=clang
  else
    compiler=cc
  fi
fi

output_dir="$root/build/bili-sample-test"
mkdir -p "$output_dir"
binary="$output_dir/bili-sample-test"

"$compiler" -std=c11 -O2 -Wall -Wextra -Werror \
  "$root/tests/host/bili-sample-test.c" "$source_file" -o "$binary"
"$binary"
