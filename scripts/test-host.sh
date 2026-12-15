#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the host-side tests (tests/host) on the device, or on this machine with
# IDROID_TARGET=local (scripts/device.sh). Only there may a build/host/ binary brought from
# another machine's build be run, where there is no NDK (it has none for arm64 Linux).
#   scripts/test-host.sh [build]    build: only builds (for another machine to run)
set -e
cd "$(dirname "$0")/.."
# The shell tools test needs no cross build: it runs here, on the host.
sh tests/host/triagelogtest.sh

# Keep these lists one test per line so concurrent PRs adding host tests do not
# collide on a single line. PREBUILT_TESTS is sorted; HOST_TESTS preserves the
# original execution order, and locktest stays last at run time because callers
# check its final "done" line (and local mode execs it).
PREBUILT_TESTS="
  credtest
  gpuperftest
  iokittest
  locktest
  pathtest
  semtest
  stattest
  threadinfotest
  torchtest
  vulkanadapttest
  waittest
"

HOST_TESTS="
  machotest
  pathtest
  credtest
  fdtest
  waittest
  socktest
  stattest
  xattrtest
  bundletest
  torchtest
  wifitest
  fileporttest
  sensorstest
  msgtest
  memobjtest
  iokittest
  signtest
  semtest
  codesigntest
  sysctltest
  framehinttest
  peerwatchtest
  keventidletest
  vulkanadapttest
  gpuperftest
  cputopotest
  iosurfacetest
  plainformtest
  regiontest
  commpagetest
  aiotest
  shareabletest
  threadinfotest
  shmtest
"

have_prebuilt_tests() {
  for t in $PREBUILT_TESTS; do
    [ -f "build/host/$t" ] || return 1
  done
}

chmod_host_tests() {
  set --
  for t in $HOST_TESTS locktest; do
    set -- "$@" "build/host/$t"
  done
  chmod 755 "$@"
}

push_host_tests() {
  set --
  for t in $HOST_TESTS locktest; do
    set -- "$@" "build/host/$t"
  done
  adb push -q "$@" /data/local/tmp/idroid/ >/dev/null
}

export ANDROID_SERIAL="${ANDROID_SERIAL:-emulator-5554}"
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin 2>/dev/null | head -1)/clang++"
TARGET="${IDROID_TARGET:-shell}"
case "$TARGET" in
  shell|app|local) ;;
  *) echo "IDROID_TARGET=$TARGET: shell, app or local" >&2; exit 1 ;;
esac
mkdir -p build/host
if [ -x "$CXX" ]; then
  # --gc-sections: the test calls into the kernel's own files, and drops what it does not.
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/locktest.cpp kernel/commpage.cpp kernel/shm.cpp kernel/counter.cpp kernel/bsd_lock.cpp kernel/proc.cpp kernel/darwin.cpp \
    -o build/host/locktest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/waittest.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/waittest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/semtest.cpp kernel/sem.cpp kernel/shm.cpp -o build/host/semtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/pathtest.cpp kernel/path.cpp kernel/darwin.cpp -o build/host/pathtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/credtest.cpp kernel/cred.cpp -o build/host/credtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/fdtest.cpp kernel/bsd_fd.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/fdtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/socktest.cpp kernel/bsd_net.cpp kernel/shm.cpp kernel/counter.cpp kernel/darwin.cpp -o build/host/socktest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/stattest.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/stattest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/xattrtest.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/xattrtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/bundletest.cpp kernel/darwin.cpp kernel/path.cpp kernel/log.cpp -o build/host/bundletest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-z,separate-code \
    tests/host/fileporttest.cpp kernel/fileport.cpp kernel/ipc.cpp kernel/shm.cpp kernel/counter.cpp kernel/log.cpp -o build/host/fileporttest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -Wl,-z,separate-code tests/host/torchtest.cpp kernel/torch.cpp kernel/hostlink.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/torchtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-z,separate-code \
    tests/host/wifitest.cpp kernel/wifi.cpp kernel/hostlink.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/wifitest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/sensorstest.cpp kernel/sensors.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/sensorstest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/machotest.cpp -o build/host/machotest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/msgtest.cpp kernel/ipc.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/msgtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/memobjtest.cpp kernel/memobj.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/memobjtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/iokittest.cpp kernel/iokit.cpp kernel/path.cpp kernel/darwin.cpp kernel/shm.cpp kernel/counter.cpp kernel/log.cpp \
    -o build/host/iokittest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/signtest.cpp -o build/host/signtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/codesigntest.cpp -o build/host/codesigntest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/sysctltest.cpp -o build/host/sysctltest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    tests/host/framehinttest.cpp -ldl -o build/host/framehinttest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    tests/host/peerwatchtest.cpp -o build/host/peerwatchtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/keventidletest.cpp kernel/kevent.cpp kernel/commpage.cpp kernel/counter.cpp kernel/darwin.cpp kernel/shm.cpp kernel/log.cpp \
    -o build/host/keventidletest
  "$(dirname "$CXX")/clang" --target=aarch64-linux-android33 -std=gnu11 -O2 -static \
    tests/host/vulkanadapttest.c -o build/host/vulkanadapttest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    tests/host/gpuperftest.cpp -o build/host/gpuperftest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/cputopotest.cpp -o build/host/cputopotest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/iosurfacetest.cpp kernel/iosurface.cpp -o build/host/iosurfacetest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/plainformtest.cpp -o build/host/plainformtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    tests/host/regiontest.cpp -o build/host/regiontest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    tests/host/commpagetest.cpp kernel/commpage.cpp kernel/counter.cpp -o build/host/commpagetest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/aiotest.cpp kernel/bsd_aio.cpp kernel/shm.cpp kernel/counter.cpp kernel/darwin.cpp -o build/host/aiotest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/shareabletest.cpp kernel/vm.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/shareabletest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -pthread \
    tests/host/threadinfotest.cpp kernel/mig.cpp kernel/signals.cpp -o build/host/threadinfotest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/shmtest.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/shmtest
elif [ "$1" = build ] || [ "$TARGET" != local ]; then
  echo "test-host.sh: no NDK ($NDK)" >&2
  exit 1
elif ! have_prebuilt_tests; then
  echo "test-host.sh: no NDK ($NDK) and no build/host binaries from another machine" >&2
  exit 1
fi
# fdtest, xattrtest and machotest need nothing of Android: without the NDK, this machine builds them.
if [ "$TARGET" = local ] && [ ! -x build/host/fdtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/fdtest.cpp kernel/bsd_fd.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/fdtest
fi
# socktest needs nothing of Android either.
if [ "$TARGET" = local ] && [ ! -x build/host/socktest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/socktest.cpp kernel/bsd_net.cpp kernel/shm.cpp kernel/counter.cpp kernel/darwin.cpp -o build/host/socktest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/fileporttest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/fileporttest.cpp kernel/fileport.cpp kernel/ipc.cpp kernel/shm.cpp kernel/counter.cpp kernel/log.cpp -o build/host/fileporttest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/machotest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/machotest.cpp -o build/host/machotest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/xattrtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/xattrtest.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/xattrtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/bundletest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/bundletest.cpp kernel/darwin.cpp kernel/path.cpp kernel/log.cpp -o build/host/bundletest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/msgtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/msgtest.cpp kernel/ipc.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/msgtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/sensorstest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/sensorstest.cpp kernel/sensors.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/sensorstest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/memobjtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/memobjtest.cpp kernel/memobj.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/memobjtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/signtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/signtest.cpp -o build/host/signtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/codesigntest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/codesigntest.cpp -o build/host/codesigntest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/sysctltest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/sysctltest.cpp -o build/host/sysctltest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/framehinttest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    tests/host/framehinttest.cpp -o build/host/framehinttest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/peerwatchtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    tests/host/peerwatchtest.cpp -o build/host/peerwatchtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/keventidletest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/keventidletest.cpp kernel/kevent.cpp kernel/commpage.cpp kernel/counter.cpp kernel/darwin.cpp kernel/shm.cpp kernel/log.cpp \
    -o build/host/keventidletest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/gpuperftest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    tests/host/gpuperftest.cpp -o build/host/gpuperftest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/cputopotest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/cputopotest.cpp -o build/host/cputopotest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/iosurfacetest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/iosurfacetest.cpp kernel/iosurface.cpp -o build/host/iosurfacetest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/plainformtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/plainformtest.cpp -o build/host/plainformtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/regiontest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    tests/host/regiontest.cpp -o build/host/regiontest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/wifitest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/wifitest.cpp kernel/wifi.cpp kernel/hostlink.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/wifitest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/commpagetest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    tests/host/commpagetest.cpp kernel/commpage.cpp kernel/counter.cpp -o build/host/commpagetest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/aiotest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/aiotest.cpp kernel/bsd_aio.cpp kernel/shm.cpp kernel/counter.cpp kernel/darwin.cpp -o build/host/aiotest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/shareabletest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/shareabletest.cpp kernel/vm.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/shareabletest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/shmtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/shmtest.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/shmtest
fi
# Exercise the native Linux workqueue and its guest upcall, with no firmware.
if [ "$TARGET" = local ] && [ ! -x build/host/workqtest ]; then
  sources=
  for src in kernel/*.cpp; do
    [ "$src" = kernel/main.cpp ] || sources="$sources $src"
  done
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -fno-stack-protector -static \
    tests/host/workqtest.cpp kernel/entry.S $sources -o build/host/workqtest
fi
[ "$1" = build ] && exit 0
if [ "$TARGET" = local ]; then
  . scripts/device.sh
  chmod_host_tests
  for t in $HOST_TESTS; do
    "build/host/$t"
  done
  build/host/workqtest
  exec build/host/locktest
fi
push_host_tests
for t in $HOST_TESTS locktest; do
  adb shell "/data/local/tmp/idroid/$t"
done
