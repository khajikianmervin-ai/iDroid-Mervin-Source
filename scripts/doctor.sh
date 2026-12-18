#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Read-only development environment diagnostics for iDroid.
# Usage: scripts/doctor.sh [--strict]
set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
STRICT=0
if [ "${1:-}" = "--strict" ]; then
  STRICT=1
elif [ "$#" -gt 0 ]; then
  echo "Usage: $0 [--strict]" >&2
  exit 2
fi

PASS=0
WARN=0
FAIL=0

pass() { PASS=$((PASS + 1)); printf 'PASS  %s\n' "$1"; }
warn() { WARN=$((WARN + 1)); printf 'WARN  %s\n' "$1"; }
fail() { FAIL=$((FAIL + 1)); printf 'FAIL  %s\n' "$1"; }

has_cmd() { command -v "$1" >/dev/null 2>&1; }

printf 'iDroid developer diagnostics\n'
printf 'Repository: %s\n' "$ROOT"
printf 'Target: %s\n' "${IDROID_TARGET:-shell}"
printf '\n'

for tool in git python3 cmake ninja; do
  if has_cmd "$tool"; then
    pass "$tool is available"
  else
    if [ "$tool" = git ] || [ "$tool" = python3 ]; then
      fail "$tool is required for normal development workflows"
    else
      warn "$tool is missing; native/kernel build steps may be unavailable"
    fi
  fi
done

if has_cmd adb; then
  pass "adb is available"
  if adb get-state >/dev/null 2>&1; then
    pass "an Android device or emulator is connected"
    SERIAL=$(adb get-serialno 2>/dev/null || true)
    [ -n "$SERIAL" ] && printf '      Device serial: %s\n' "$SERIAL"
  else
    warn "adb is installed but no device is currently connected"
  fi
else
  warn "adb is missing; device install and test commands cannot run"
fi

NDK=${ANDROID_NDK:-}
if [ -z "$NDK" ] && [ -n "${ANDROID_NDK_HOME:-}" ]; then
  NDK=$ANDROID_NDK_HOME
fi
if [ -z "$NDK" ] && [ -n "${ANDROID_HOME:-}" ] && [ -d "$ANDROID_HOME/ndk" ]; then
  for candidate in "$ANDROID_HOME"/ndk/*; do
    [ -d "$candidate" ] && NDK=$candidate
  done
fi

if [ -n "$NDK" ] && [ -d "$NDK" ]; then
  pass "Android NDK directory exists"
  if [ -x "$NDK/ndk-build" ] || [ -d "$NDK/toolchains/llvm" ]; then
    pass "Android NDK toolchain files are present"
  else
    warn "NDK directory exists but expected toolchain files were not found"
  fi
elif [ -n "$NDK" ]; then
  fail "ANDROID_NDK points to a directory that does not exist: $NDK"
else
  warn "Android NDK not detected (set ANDROID_NDK or ANDROID_NDK_HOME)"
fi

if [ -n "${ANDROID_HOME:-}" ] && [ -d "$ANDROID_HOME" ]; then
  pass "ANDROID_HOME directory exists"
elif [ -n "${ANDROID_SDK_ROOT:-}" ] && [ -d "$ANDROID_SDK_ROOT" ]; then
  pass "ANDROID_SDK_ROOT directory exists"
else
  warn "Android SDK root not detected (ANDROID_HOME / ANDROID_SDK_ROOT)"
fi

case "${IDROID_TARGET:-shell}" in
  shell|app|local) pass "IDROID_TARGET is valid" ;;
  *) fail "IDROID_TARGET must be shell, app, or local" ;;
esac

if [ -f "$ROOT/CMakeLists.txt" ] && [ -d "$ROOT/kernel" ] && [ -d "$ROOT/scripts" ]; then
  pass "core source directories are present"
else
  fail "repository layout is incomplete (expected CMakeLists.txt, kernel/, scripts/)"
fi

printf '\nSummary: %s passed, %s warning(s), %s failure(s)\n' "$PASS" "$WARN" "$FAIL"
if [ "$FAIL" -gt 0 ]; then
  exit 1
fi
if [ "$STRICT" -eq 1 ] && [ "$WARN" -gt 0 ]; then
  exit 1
fi
exit 0
