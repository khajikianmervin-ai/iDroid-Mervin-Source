#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Optional reversible installer for the tested iDroid 686/721 Bilibili sample dylib.
# Usage: ANDROID_SERIAL=IPv4:PORT [ADB=adb.exe] [ADB_SERVER_SOCKET=...] "$0" [install|status|undo]
# It never stops or restarts a kernel, clears app data, or uses a management marker.

set -euo pipefail

PKG=dev.idroid.panel
REPO=$(cd "$(dirname "$0")/.." && pwd)
LOCAL_LIB=$REPO/build/guest-video/idroid-bili-sample.dylib
LIB=files/root/usr/libexec/idroid-bili-sample.dylib
ARGS=files/ikernel.args
RUN=files/ikernel.run
STAGE=files/.idroid-bili-sample.stage
ADB=${ADB:-adb}
SERIAL=${ANDROID_SERIAL:-}

die() { printf 'install-bili-sample: %s\n' "$*" >&2; exit 1; }

[ "$#" -le 1 ] || die "usage: $0 [install|status|undo]"
OP=${1:-install}
case "$OP" in install|status|undo) ;; *) die "usage: $0 [install|status|undo]" ;; esac

[ -n "$SERIAL" ] || die "ANDROID_SERIAL must be a strict IPv4:PORT"
[[ $SERIAL =~ ^([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3}):([0-9]{1,5})$ ]] ||
  die "ANDROID_SERIAL must be a strict IPv4:PORT"
for octet in 1 2 3 4; do
  value=${BASH_REMATCH[octet]}
  (( 10#$value <= 255 )) || die "ANDROID_SERIAL IPv4 octet out of range"
  [ "$value" = 0 ] || [ "${value#0}" = "$value" ] || die "ANDROID_SERIAL must not use leading zeros"
done
PORT=${BASH_REMATCH[5]}
(( 10#$PORT >= 1 && 10#$PORT <= 65535 )) || die "ANDROID_SERIAL port out of range"
[ "$PORT" = "${PORT#0}" ] || die "ANDROID_SERIAL must not use leading zeros"

[ -f "$LOCAL_LIB" ] && [ ! -L "$LOCAL_LIB" ] || die "missing local library: $LOCAL_LIB"
HEAD=$(od -An -tx1 -N8 "$LOCAL_LIB" | tr -d ' \n')
[ "$HEAD" = cffaedfe0c000001 ] || die "local library is not an arm64 Mach-O binary"
LIB_SHA=$(sha256sum "$LOCAL_LIB" | awk '{print $1}')
print_args() {
  printf '%s\n' \
    '--only' \
    'bili-universal' \
    '--guest-env' \
    'DYLD_INSERT_LIBRARIES=/usr/libexec/idroid-bili-sample.dylib'
}
ARGS_SHA=$(print_args | sha256sum | awk '{print $1}')

adb_run() { "$ADB" -s "$SERIAL" "$@"; }
remote() { adb_run shell "run-as $PKG sh -c '$1'" | tr -d '\r'; }
upload_stream() { adb_run shell -T "run-as $PKG sh -c 'cat > $1'"; }
upload() { upload_stream "$1" <"$2"; }

SNAP_CMD='
k=none
pids=$(ps -o pid= -u "$(id -u)" 2>/dev/null) || k=error
for p in $pids; do
  [ "$k" = none ] || break
  e=$(readlink /proc/$p/exe 2>/dev/null) || continue
  n=${e##*/}
  case "$n" in libikernel.so|libikernel.so\ *|ikernel|ikernel\ *|ikernel-*|libikernel-*) k=running; break;; esac
done
d=ok
for p in files files/root files/root/usr files/root/usr/libexec; do
  [ -d "$p" ] && [ ! -L "$p" ] || d=bad
done
r=absent; { [ -e files/ikernel.run ] || [ -L files/ikernel.run ]; } && r=present
s=absent; { [ -e files/.idroid-bili-sample.stage ] || [ -L files/.idroid-bili-sample.stage ]; } && s=present
f=files/root/usr/libexec/idroid-bili-sample.dylib
if [ -L "$f" ] || { [ -e "$f" ] && [ ! -f "$f" ]; }; then l=other
elif [ ! -e "$f" ]; then l=absent
else set -- $(sha256sum "$f" 2>/dev/null); l=${1:-error}; fi
f=files/ikernel.args
if [ -L "$f" ] || { [ -e "$f" ] && [ ! -f "$f" ]; }; then a=other
elif [ ! -e "$f" ]; then a=absent
else set -- $(sha256sum "$f" 2>/dev/null); a=${1:-error}; fi
echo "k=$k d=$d r=$r s=$s l=$l a=$a"
'

snapshot() {
  local line
  line=$(remote "$SNAP_CMD") || return 1
  [[ $line =~ ^k=(none|running|error)\ d=(ok|bad)\ r=(absent|present)\ s=(absent|present)\ l=(absent|other|error|[0-9a-f]{64})\ a=(absent|other|error|[0-9a-f]{64})$ ]] || return 1
  K=${BASH_REMATCH[1]} D=${BASH_REMATCH[2]} R=${BASH_REMATCH[3]}
  S=${BASH_REMATCH[4]} L=${BASH_REMATCH[5]} A=${BASH_REMATCH[6]}
}

PKG_OUT=$(adb_run shell dumpsys package "$PKG" | tr -d '\r') || die "cannot query $PKG"
VC=
while IFS= read -r line; do
  if [[ $line =~ versionCode=([0-9]+) ]]; then VC=${BASH_REMATCH[1]}; break; fi
done <<<"$PKG_OUT"
[[ $VC =~ ^[0-9]+$ ]] || die "cannot read $PKG versionCode"
SUPPORTED=no
case "$VC" in 686|721) SUPPORTED=yes ;; esac
case "$OP" in install|undo) [ "$SUPPORTED" = yes ] || die "unsupported iDroid build: versionCode=$VC" ;; esac

snapshot || die "cannot inspect $PKG app files"

file_state() {
  if [ "$1" = absent ]; then echo absent
  elif [ "$1" = "$2" ]; then echo match
  elif [ "$1" = other ] || [ "$1" = error ]; then echo other
  else echo mismatch
  fi
}

if [ "$OP" = status ]; then
  STATE=conflict
  if [ "$K" != error ] && [ "$D" = ok ] && [ "$R" = absent ] && [ "$S" = absent ]; then
    if [ "$L" = absent ] && [ "$A" = absent ]; then STATE=not-installed
    elif [ "$L" = "$LIB_SHA" ] && [ "$A" = "$ARGS_SHA" ]; then STATE=installed
    fi
  fi
  echo "package=$PKG"
  echo "versionCode=$VC"
  echo "build_supported=$SUPPORTED"
  echo "kernel=$K"
  echo "state=$STATE"
  echo "dylib=$(file_state "$L" "$LIB_SHA")"
  echo "args=$(file_state "$A" "$ARGS_SHA")"
  echo "run=$R"
  echo "staging=$S"
  exit 0
fi

[ "$K" = none ] || die "kernel state is '$K'; this tool never stops or restarts it"
[ "$D" = ok ] || die "refusing: a path under app files is not a plain directory"
[ "$R" = absent ] || die "refusing: $RUN exists"
[ "$S" = absent ] || die "refusing: staging path exists"

if [ "$OP" = install ]; then
  if [ "$L" = "$LIB_SHA" ] && [ "$A" = "$ARGS_SHA" ]; then
    echo "already installed: $PKG versionCode=$VC"
    exit 0
  fi
  [ "$L" = absent ] && [ "$A" = absent ] ||
    die "refusing install: target files are unknown, partial, or do not match local build"

  STAGE_MADE=0 COMMITTED_LIB=0 COMMITTED_ARGS=0
  cleanup() {
    local rc=$?
    trap - EXIT
    if [ "$rc" -ne 0 ]; then
      if [ "$COMMITTED_ARGS" = 1 ]; then remote "rm -f $ARGS" >/dev/null 2>&1 || :; fi
      if [ "$COMMITTED_LIB" = 1 ]; then remote "rm -f $LIB" >/dev/null 2>&1 || :; fi
    fi
    if [ "$STAGE_MADE" = 1 ]; then
      remote "rm -f $STAGE/idroid-bili-sample.dylib $STAGE/ikernel.args; rmdir $STAGE 2>/dev/null || :" >/dev/null 2>&1 || :
    fi
    exit "$rc"
  }
  trap cleanup EXIT

  remote "mkdir $STAGE" >/dev/null ||
    die "cannot create app staging directory"
  STAGE_MADE=1
  upload "$STAGE/idroid-bili-sample.dylib" "$LOCAL_LIB" || die "failed to upload local library"
  print_args | upload_stream "$STAGE/ikernel.args" || die "failed to upload local config"
  remote "chmod 755 $STAGE/idroid-bili-sample.dylib && chmod 600 $STAGE/ikernel.args" >/dev/null ||
    die "failed to set staged file modes"
  got=$(remote 'set -- $(sha256sum files/.idroid-bili-sample.stage/idroid-bili-sample.dylib 2>/dev/null); echo "${1:-}"; set -- $(sha256sum files/.idroid-bili-sample.stage/ikernel.args 2>/dev/null); echo "${1:-}"') ||
    die "cannot hash staging files"
  { IFS= read -r h1; IFS= read -r h2; } <<<"$got"
  [ "${h1:-}" = "$LIB_SHA" ] && [ "${h2:-}" = "$ARGS_SHA" ] || die "staging hash mismatch"

  snapshot || die "cannot re-check target state"
  [ "$K" = none ] && [ "$D" = ok ] && [ "$R" = absent ] && [ "$S" = present ] &&
    [ "$L" = absent ] && [ "$A" = absent ] || die "target state changed or kernel is running"

  remote "if [ -e $LIB ] || [ -L $LIB ]; then exit 1; fi; mv $STAGE/idroid-bili-sample.dylib $LIB" >/dev/null ||
    die "failed to install dylib"
  COMMITTED_LIB=1
  snapshot || die "cannot verify installed dylib"
  [ "$K" = none ] && [ "$L" = "$LIB_SHA" ] && [ "$A" = absent ] ||
    die "dylib verification failed"

  remote "if [ -e $ARGS ] || [ -L $ARGS ]; then exit 1; fi; mv $STAGE/ikernel.args $ARGS" >/dev/null ||
    die "failed to install config"
  COMMITTED_ARGS=1
  remote "rmdir $STAGE" >/dev/null || die "failed to remove staging directory"
  STAGE_MADE=0
  snapshot || die "cannot verify final state"
  [ "$K" = none ] && [ "$D" = ok ] && [ "$R" = absent ] && [ "$S" = absent ] &&
    [ "$L" = "$LIB_SHA" ] && [ "$A" = "$ARGS_SHA" ] || die "final verification failed"
  trap - EXIT
  echo "installed: $PKG versionCode=$VC"
  exit 0
fi

[ "$L" = "$LIB_SHA" ] && [ "$A" = "$ARGS_SHA" ] ||
  die "refusing undo: both files must exactly match current local build and config"
remote "rm -f $ARGS" >/dev/null || die "failed to remove config"
remote "rm -f $LIB" >/dev/null || die "failed to remove dylib"
snapshot || die "cannot verify undo"
[ "$K" = none ] && [ "$D" = ok ] && [ "$R" = absent ] && [ "$S" = absent ] &&
  [ "$L" = absent ] && [ "$A" = absent ] || die "undo verification failed"
echo "uninstalled: $PKG versionCode=$VC"
