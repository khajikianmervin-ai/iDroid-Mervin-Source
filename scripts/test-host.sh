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
export ANDROID_SERIAL="${ANDROID_SERIAL:-emulator-5554}"
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin 2>/dev/null | head -1)/clang++"
TARGET="${IDROID_TARGET:-shell}"
case "$TARGET" in
  shell|app|local) ;;
  *) echo "IDROID_TARGET=$TARGET: shell, app or local" >&2; exit 1 ;;
esac
mkdir -p build/host
JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
PIDS=""
NJOBS=0
wait_pool() {
  pool_fail=0
  for p in $PIDS; do
    wait "$p" || pool_fail=1
  done
  PIDS=""
  NJOBS=0
  [ "$pool_fail" = 0 ] || exit 1
}
spawn() {
  "$@" &
  PIDS="$PIDS $!"
  NJOBS=$((NJOBS + 1))
  if [ "$NJOBS" -ge "$JOBS" ]; then
    wait_pool
  fi
}
OBJ="$(mktemp -d)"
trap 'rm -rf "$OBJ"' EXIT
if [ -x "$CXX" ]; then
  # Compile each shared kernel source once in parallel, then build all host tests in parallel.
  # --gc-sections: each test calls into the kernel's own files and drops what it does not use.
  KFLAGS="--target=aarch64-linux-android33 -std=gnu++20 -O2 -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections -pthread"
  for k in bsd_aio bsd_fd bsd_lock bsd_net commpage counter cred darwin fileport hostlink \
           iokit iosurface ipc kevent log memobj mig path proc sem sensors shm signals \
           torch vm wifi; do
    # shellcheck disable=SC2086
    spawn "$CXX" $KFLAGS -c "kernel/$k.cpp" -o "$OBJ/$k.o"
  done
  wait_pool
  link_test() {
    out="$1"; shift
    # shellcheck disable=SC2086
    spawn "$CXX" $KFLAGS -static -Wl,--gc-sections "$@" -o "build/host/$out"
  }
  link_test locktest       tests/host/locktest.cpp "$OBJ/commpage.o" "$OBJ/shm.o" "$OBJ/counter.o" "$OBJ/bsd_lock.o" "$OBJ/proc.o" "$OBJ/darwin.o"
  link_test waittest       tests/host/waittest.cpp "$OBJ/shm.o" "$OBJ/counter.o"
  link_test semtest        tests/host/semtest.cpp "$OBJ/sem.o" "$OBJ/shm.o"
  link_test pathtest       tests/host/pathtest.cpp "$OBJ/path.o" "$OBJ/darwin.o"
  link_test credtest       tests/host/credtest.cpp "$OBJ/cred.o"
  link_test fdtest         tests/host/fdtest.cpp "$OBJ/bsd_fd.o" "$OBJ/darwin.o" "$OBJ/path.o"
  link_test socktest       tests/host/socktest.cpp "$OBJ/bsd_net.o" "$OBJ/shm.o" "$OBJ/counter.o" "$OBJ/darwin.o"
  link_test stattest       tests/host/stattest.cpp "$OBJ/darwin.o" "$OBJ/path.o"
  link_test xattrtest      tests/host/xattrtest.cpp "$OBJ/darwin.o" "$OBJ/path.o"
  link_test bundletest     tests/host/bundletest.cpp "$OBJ/darwin.o" "$OBJ/path.o" "$OBJ/log.o"
  link_test fileporttest   -Wl,-z,separate-code tests/host/fileporttest.cpp "$OBJ/fileport.o" "$OBJ/ipc.o" "$OBJ/shm.o" "$OBJ/counter.o" "$OBJ/log.o"
  link_test torchtest      -Wl,-z,separate-code tests/host/torchtest.cpp "$OBJ/torch.o" "$OBJ/hostlink.o" "$OBJ/shm.o" "$OBJ/counter.o"
  link_test wifitest       -Wl,-z,separate-code tests/host/wifitest.cpp "$OBJ/wifi.o" "$OBJ/hostlink.o" "$OBJ/shm.o" "$OBJ/counter.o"
  link_test sensorstest    tests/host/sensorstest.cpp "$OBJ/sensors.o" "$OBJ/shm.o" "$OBJ/counter.o"
  link_test machotest      tests/host/machotest.cpp
  link_test msgtest        tests/host/msgtest.cpp "$OBJ/ipc.o" "$OBJ/shm.o" "$OBJ/counter.o"
  link_test memobjtest     tests/host/memobjtest.cpp "$OBJ/memobj.o" "$OBJ/shm.o" "$OBJ/counter.o"
  link_test iokittest      tests/host/iokittest.cpp "$OBJ/iokit.o" "$OBJ/path.o" "$OBJ/darwin.o" "$OBJ/shm.o" "$OBJ/counter.o" "$OBJ/log.o"
  link_test signtest       tests/host/signtest.cpp
  link_test codesigntest   tests/host/codesigntest.cpp
  link_test sysctltest     tests/host/sysctltest.cpp
  link_test framehinttest  tests/host/framehinttest.cpp -ldl
  link_test peerwatchtest  tests/host/peerwatchtest.cpp
  link_test keventidletest tests/host/keventidletest.cpp "$OBJ/kevent.o" "$OBJ/commpage.o" "$OBJ/counter.o" "$OBJ/darwin.o" "$OBJ/shm.o" "$OBJ/log.o"
  spawn "$(dirname "$CXX")/clang" --target=aarch64-linux-android33 -std=gnu11 -O2 -static \
    tests/host/vulkanadapttest.c -o build/host/vulkanadapttest
  link_test gpuperftest    tests/host/gpuperftest.cpp
  link_test cputopotest    tests/host/cputopotest.cpp
  link_test iosurfacetest  tests/host/iosurfacetest.cpp "$OBJ/iosurface.o"
  link_test plainformtest  tests/host/plainformtest.cpp
  link_test regiontest     tests/host/regiontest.cpp
  link_test commpagetest   tests/host/commpagetest.cpp "$OBJ/commpage.o" "$OBJ/counter.o"
  link_test aiotest        tests/host/aiotest.cpp "$OBJ/bsd_aio.o" "$OBJ/shm.o" "$OBJ/counter.o" "$OBJ/darwin.o"
  link_test shareabletest  tests/host/shareabletest.cpp "$OBJ/vm.o" "$OBJ/shm.o" "$OBJ/counter.o"
  link_test threadinfotest tests/host/threadinfotest.cpp "$OBJ/mig.o" "$OBJ/signals.o"
  link_test shmtest        tests/host/shmtest.cpp "$OBJ/shm.o" "$OBJ/counter.o"
  wait_pool
  rm -rf "$OBJ"
elif [ "$1" = build ] || [ "$TARGET" != local ]; then
  echo "test-host.sh: no NDK ($NDK)" >&2
  exit 1
elif [ ! -f build/host/locktest ] || [ ! -f build/host/pathtest ] || [ ! -f build/host/waittest ] || [ ! -f build/host/stattest ] || [ ! -f build/host/torchtest ] || [ ! -f build/host/iokittest ] || [ ! -f build/host/credtest ] || [ ! -f build/host/semtest ] || [ ! -f build/host/threadinfotest ] || [ ! -f build/host/vulkanadapttest ] || [ ! -f build/host/gpuperftest ]; then
  echo "test-host.sh: no NDK ($NDK) and no build/host binaries from another machine" >&2
  exit 1
fi
# Artifacts downloaded from another machine lose their execute bits; restore them before
# checking which binaries still need to be built locally.
if [ "$TARGET" = local ]; then
  for b in build/host/*; do
    [ -f "$b" ] && chmod 755 "$b"
  done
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
  WQOBJ="$OBJ/workq"
  mkdir -p "$WQOBJ"
  wq_objs=""
  for src in tests/host/workqtest.cpp kernel/entry.S kernel/*.cpp; do
    [ "$src" = kernel/main.cpp ] && continue
    o="$WQOBJ/$(basename "$src").o"
    wq_objs="$wq_objs $o"
    spawn "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -fno-stack-protector -c "$src" -o "$o"
  done
  wait_pool
  # shellcheck disable=SC2086
  "${CXX_HOST:-c++}" -static $wq_objs -o build/host/workqtest
  rm -rf "$WQOBJ"
fi
[ "$1" = build ] && exit 0
if [ "$TARGET" = local ]; then
  rm -rf "$OBJ"
  . scripts/device.sh
  chmod 755 build/host/locktest build/host/pathtest build/host/credtest build/host/fdtest build/host/waittest build/host/socktest build/host/stattest build/host/xattrtest build/host/bundletest build/host/torchtest build/host/sensorstest build/host/wifitest build/host/fileporttest build/host/machotest build/host/msgtest build/host/memobjtest build/host/iokittest build/host/signtest build/host/codesigntest build/host/sysctltest build/host/semtest build/host/framehinttest build/host/keventidletest build/host/peerwatchtest build/host/gpuperftest build/host/cputopotest build/host/iosurfacetest build/host/plainformtest build/host/regiontest build/host/commpagetest build/host/aiotest build/host/shareabletest build/host/shmtest build/host/threadinfotest
  build/host/machotest
  build/host/pathtest
  build/host/credtest
  build/host/fdtest
  build/host/waittest
  build/host/socktest
  build/host/stattest
  build/host/xattrtest
  build/host/bundletest
  build/host/torchtest
  build/host/wifitest
  build/host/fileporttest
  build/host/sensorstest
  build/host/msgtest
  build/host/memobjtest
  build/host/iokittest
  build/host/signtest
  build/host/semtest
  build/host/codesigntest
  build/host/sysctltest
  build/host/framehinttest
  build/host/peerwatchtest
  build/host/keventidletest
  chmod 755 build/host/vulkanadapttest
  build/host/vulkanadapttest
  build/host/gpuperftest
  build/host/cputopotest
  build/host/iosurfacetest
  build/host/plainformtest
  build/host/regiontest
  build/host/commpagetest
  build/host/aiotest
  build/host/shareabletest
  build/host/threadinfotest
  build/host/shmtest
  build/host/workqtest
  exec build/host/locktest
fi
adb push -q build/host/locktest build/host/pathtest build/host/credtest build/host/fdtest build/host/waittest build/host/socktest build/host/stattest build/host/xattrtest build/host/bundletest build/host/torchtest build/host/sensorstest build/host/wifitest build/host/fileporttest build/host/machotest build/host/msgtest build/host/memobjtest build/host/iokittest build/host/signtest build/host/codesigntest build/host/sysctltest build/host/semtest build/host/framehinttest build/host/keventidletest build/host/peerwatchtest build/host/gpuperftest build/host/cputopotest build/host/iosurfacetest build/host/plainformtest build/host/regiontest build/host/commpagetest build/host/aiotest build/host/shareabletest build/host/shmtest build/host/threadinfotest /data/local/tmp/idroid/ >/dev/null
adb shell /data/local/tmp/idroid/machotest
adb shell /data/local/tmp/idroid/pathtest
adb shell /data/local/tmp/idroid/credtest
adb shell /data/local/tmp/idroid/fdtest
adb shell /data/local/tmp/idroid/waittest
adb shell /data/local/tmp/idroid/socktest
adb shell /data/local/tmp/idroid/stattest
adb shell /data/local/tmp/idroid/xattrtest
adb shell /data/local/tmp/idroid/bundletest
adb shell /data/local/tmp/idroid/torchtest
adb shell /data/local/tmp/idroid/wifitest
adb shell /data/local/tmp/idroid/fileporttest
adb shell /data/local/tmp/idroid/sensorstest
adb shell /data/local/tmp/idroid/msgtest
adb shell /data/local/tmp/idroid/memobjtest
adb shell /data/local/tmp/idroid/iokittest
adb shell /data/local/tmp/idroid/signtest
adb shell /data/local/tmp/idroid/semtest
adb shell /data/local/tmp/idroid/codesigntest
adb shell /data/local/tmp/idroid/sysctltest
adb shell /data/local/tmp/idroid/framehinttest
adb shell /data/local/tmp/idroid/peerwatchtest
adb shell /data/local/tmp/idroid/keventidletest
adb push -q build/host/vulkanadapttest /data/local/tmp/idroid/ >/dev/null
adb shell /data/local/tmp/idroid/vulkanadapttest
adb shell /data/local/tmp/idroid/gpuperftest
adb shell /data/local/tmp/idroid/cputopotest
adb shell /data/local/tmp/idroid/iosurfacetest
adb shell /data/local/tmp/idroid/plainformtest
adb shell /data/local/tmp/idroid/regiontest
adb shell /data/local/tmp/idroid/commpagetest
adb shell /data/local/tmp/idroid/aiotest
adb shell /data/local/tmp/idroid/shareabletest
adb shell /data/local/tmp/idroid/shmtest
adb shell /data/local/tmp/idroid/threadinfotest
adb shell /data/local/tmp/idroid/locktest
