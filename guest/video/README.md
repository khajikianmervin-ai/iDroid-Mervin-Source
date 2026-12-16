# Optional Bilibili playback adapter

This guest library selects Bilibili's own sample-buffer renderer for inline
and full-screen video. It also lets the player use its software decoder.
The latter avoids green frames observed on some clips, with a potential
cost in CPU time, heat and battery life. The setting applies to all videos
in the targeted process.

The adapter defers Objective-C work until the main queue runs. Synchronous
initialization overflowed the guest main stack on iDroid build 686.
On return from Picture in Picture, the player may reuse a layer that
remains attached to the small window. The adapter requests a fresh layer
after the transition if the player is in the foreground, attached to a
window and still using the sample-buffer renderer. A brief black frame
may be visible during this transition.

The adapter uses private player methods. It checks the process name,
class ownership and method signatures before replacing implementations.
A Bilibili update could change the behavior even if the signatures match.
The adapter is opt-in. It makes no changes to the original application
bundle or to the firmware cache.

## Build and test

From the repository root on macOS with the iPhone SDK, or on a host with
Clang and the unified LLVM linker that supports Darwin, run

```bash
bash tests/host/bili-sample-test.sh
bash scripts/build-bili-sample.sh
```

On WSL, set `CLANG` and `LLD` to absolute paths to the NDK's
`clang.exe` and `ld.lld.exe` if necessary. The output is
`build/guest-video/idroid-bili-sample.dylib`. Keep this file for rollback.

## Install and verify

The installer targets the Android package `dev.idroid.panel`, version
codes 686 and 721. It needs a prepared iOS root, the package's
`run-as` access and an already paired wireless ADB device. Set `ADB`
to `adb.exe` if using Windows platform tools from WSL. Verify the mDNS
entry, address, model and serial number before selecting the device.

```bash
"${ADB:-adb}" mdns services
export ANDROID_SERIAL='192.0.2.1:12345'  # replace with your verified endpoint
"${ADB:-adb}" -s "$ANDROID_SERIAL" shell getprop ro.serialno
"${ADB:-adb}" -s "$ANDROID_SERIAL" shell getprop ro.product.model
bash scripts/install-bili-sample.sh status
```

Stop the guest normally before installing or undoing. The script refuses
to change files when a kernel is running, when a custom `ikernel.run` is
present or when the targets conflict with existing files. To install, run

```bash
bash scripts/install-bili-sample.sh install
bash scripts/install-bili-sample.sh status
```

Expect `state=installed`, `args=match` and `dylib=match`. This verifies
the installed bytes. Start iDroid from the Android app, open Bilibili,
and verify motion in the video itself, full screen, pause, seek and a
return from Picture in Picture. Check sound on a known clip with speech.

The app reads `files/ikernel.args` on each guest start. Its four lines
select only `bili-universal` for the guest environment setting that loads
`/usr/libexec/idroid-bili-sample.dylib`. On build 721 the app's own
kernel loaded this configuration in a cold-start test. The 686 test
used the matching stock native binaries with the same options. Recheck
the status after replacing the iOS root or updating the app.

## Undo

With the same local library and the guest stopped, run

```bash
bash scripts/install-bili-sample.sh undo
bash scripts/install-bili-sample.sh status
```

Undo checks both hashes and removes only the two matching files. A
mismatch leaves the files in place for inspection. The script never
starts or stops the guest.
