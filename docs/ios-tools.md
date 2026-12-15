<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# iPhone tools: local integration

This branch adds tools for the iPhone device in the Android launcher. It builds on
LiangKam's #608 work and was merged with current upstream main (`b0846d3`) in
`204d48e`. It has not been built or run on an Android/iOS device. Syntax and
resource checks do not establish runtime support.

## Features and entry points

| Feature | Entry point | Implemented scope |
| --- | --- | --- |
| App data backup and restore | Settings → backup and instances → app backup/restore | Password-protected export and offline restore of one installed app's private data container. Shared app groups and Keychain are excluded. The selected bundle and firmware identity must match. The destination container's metadata is preserved. |
| Multiple instances | Settings → backup and instances | Clone the current data volume, import a data backup as a new instance, and switch offline between data volumes sharing the installed firmware. One instance runs at a time. Display, frame rate, input mapping, sensor and notification preferences follow the instance. Other Android settings remain global. |
| Android home screen shortcuts | Settings → App shortcuts | Request a pinned shortcut for an installed iOS app and the current instance. The Android launcher must support pinning. A shortcut for another instance asks the user to switch first. Shortcuts use the iDroid icon. |
| Rendering size and frame rate | Settings → display controls | Even logical widths from 320 through 720 points; height follows the phone aspect ratio. Existing rendering quality controls pixels per point. Auto and 30/60/90/120 FPS limits are available, subject to display/GPU limits. Restart iOS to apply. |
| Notification bridge | Settings → Notification bridge | Opt-in iOS-to-Android notification forwarding with app filters and private lock-screen content. Tap opens the iOS app; Android dismissal requests removal on iOS. Arbitrary Android notifications are not mirrored into iOS. |
| Storage management | Settings → iPhone storage | Show firmware, downloads, active data, app data/cache/tmp and inactive instances. Confirmed cleanup stops iOS and only removes downloads, app cache/tmp or an inactive instance. |
| Controller, keyboard and mouse mapping | Settings → Controller and keyboard mapping | Map physical keys, left/right stick and hat directions, and three mouse buttons to fixed touch positions. Positions use percentages of the displayed iOS screen. This implements held touches, not macros, pointer aiming or native game-controller forwarding. |
| Android sensors | Settings → Android sensors | Per-instance controls for the existing accelerometer, gyro, magnetometer and fused device-motion bridges, including the Compass/Measure MotionLink path. Missing hardware is shown as unavailable. Display orientation remains handled by the existing orientation path. |

Storage figures are logical regular-file sizes, deduplicated by file identity within
each traversal. They are not physical allocated-block usage. App and cache rows are
subsets of active data; adding all rows would double-count data. Independently scanned
instances can also share hard links.

The whole-system and data-volume backup workflows inherited from #608 remain
available. The existing generic backup verifier recognizes full/data archives;
single-app archives are authenticated and checked during app restore instead.
Instance management currently offers cloning/importing data volumes rather than a
separate blank-instance creation workflow. Instances can be deleted from storage.

## Data and lifecycle boundaries

Backups, installs, inbound Android shares and storage writes share `Volumes.transfers`. Offline changes
hold the kernel lock, stop the guest and check that guest processes have ended.
The UI captures a volume identity and checks it again before mutating data.
Volume selection uses a recoverable rename journal outside the guest root.

The iOS document provider includes a stable active-volume token in phone root and document
identifiers, rejects references to another volume, binds legacy unqualified ids to the Default
instance, and asks Android to reload roots after switches and journal recovery. Offline volume
work waits for in-flight document changes and open writers, then rejects new writes, renames and
deletes; pending IPA shares are isolated per active volume and cleared when that instance is
deleted. Restore opens its backup source before taking the offline document lock and keeps the
descriptor open through the transfer. Shortcut launches wait for the current Kernel boot result
and that boot's HomeReady marker; queued launch requests expire with a failure notice.

App restore imports into staging before touching live data. After authentication
and bundle checks, it replaces the staged container metadata with an independent
copy of the live metadata, preserving the mode and user xattrs supported by the
archive implementation. Linux `renameat2(RENAME_EXCHANGE)` exchanges the directory
trees; cleanup then removes the old tree. Unsupported exchange or import failure
returns an error. No non-atomic replacement fallback is used. Filesystem support,
Android xattr access and failure handling still require device validation.

Cloned instances copy the five preference groups listed above but omit transient
notification connection status. Imported instances start with those preferences
cleared. Deleting an inactive instance clears these groups. Deleting the entire
system removes its data volumes and bridge files, while Android settings are
retained under the existing delete-system policy; this does not reset all saved
instance preferences.

Mapped touches share the panel's finger allocator with physical touches. Input
removal/change, loss of focus, pause, rotation, picture in picture and destruction
release held mappings. Device testing is still needed for simultaneous physical
and mapped touches, multiple controllers and reconnection.

## Host/guest bridge

`GuestBridge` writes an AtomicFile request mailbox, then sends `O` through the
existing quick-action pipe. The guest installer reads the request through
`/dev/idroid-app-request` and returns newline-delimited JSON through
`/dev/idroid-host-events`. The kernel maps these to fixed files outside the guest
root and checks executable path, direction, type, owner, permissions and link count.
Request and event lines are bounded to 4096 bytes.

Each Android bridge session has a random UUID. Requests, acknowledgments and
notification events carry this session; Android ignores old sessions. The guest
resets its successful-request cache on a new session and filters callbacks from
replaced notification observers. Requests use a nonce, one in-flight mailbox
owner, a queue capped at 64, retries after roughly 1.5 seconds and a 120-second
expiry. Successful replies are cached, up to 64 entries, to suppress duplicate
operations while that guest process is alive. This is not persistent exactly-once
delivery across a daemon crash. A configure/dismiss acknowledgment means queued,
not confirmation that the private notification service completed the operation.

Notification forwarding defaults off and needs Android notification permission
on Android 13+. At most 40 local notifications are tracked. A new Android session
clears residual iOS bridge notifications and connection status; closing the bridge
also cancels tracked notifications. Connection status expires after 15 seconds
without a status event. Open the settings page again to refresh its displayed status.
Notifications are not durably queued; a full/unavailable FIFO can drop an event.

The guest loads BulletinBoard dynamically and checks selectors at runtime. Public
historical interface declarations do not prove support on iOS 27.2.1. Connection,
notification delivery, dismissal, observer reconnection and launch workspace calls
remain unverified on the target firmware.

## Sources and attribution

- LiangKam's [tiann/iDroid#608](https://github.com/tiann/iDroid/pull/608) supplies the
  backup stream and data-volume foundation. Its original history is preserved by
  local merge `5ff3af5`, based on upstream `52f9428`; current upstream main
  (`b0846d3`) was merged in `204d48e`. PR #608 remains unmerged upstream, and its
  presence here is not acceptance of that PR.
- Single-app backup work was carried forward from the local
  `feat/guest-management` history and adapted to the #608 snapshot implementation.
  Any future commit series must preserve this provenance and the original notices.
- Sensor delivery, display geometry, panel input, quick actions and installer
  lifecycle build on the existing iDroid implementations. This branch adds controls
  and integration around those paths.
- BulletinBoard interface names and method signatures were checked against
  [BBObserver.h](https://github.com/nst/iOS-Runtime-Headers/blob/master/PrivateFrameworks/BulletinBoard.framework/BBObserver.h),
  [BBBulletin.h](https://github.com/nst/iOS-Runtime-Headers/blob/master/PrivateFrameworks/BulletinBoard.framework/BBBulletin.h)
  and [BBObserverDelegate.h](https://github.com/nst/iOS-Runtime-Headers/blob/master/protocols/BBObserverDelegate.h).
  The bridge header records this interface origin. No Apple firmware content is
  part of these changes.

## Validation status

Completed without compilation:

- Java syntax parsing for all 28 changed/added Java files, Android XML parsing and
  selected resource-reference checks. `VolumesTest` is now part of the Android host test
  workflow used by CI.
- Go syntax parsing for all 8 changed/added Go files, including `backup.go`,
  `backup_test.go`, `snapshot/copy.go` and the snapshot archive/attribute files.
- Objective-C syntax parsing for `host_bridge.h` and `idroid-installd.m`.
- C++ syntax parsing for `kernel/identity.cpp` and `kernel/bsd.cpp`.
- Translation checker: Simplified Chinese 596/598 resources; all format and
  duplicate-key checks passed. Other locales retain their existing fallback gaps.
- Seven Python translation tests passed; `git diff --check` passed.
- `scripts/check-pr-hygiene.py --base origin/main --head HEAD` passed (DCO, SPDX,
  and GPU patch series checks).

Added, reviewed but not executed: `tools/fwprep/backup_test.go`, covering invalid
password/firmware, truncated/tampered/trailing data, authenticated metadata mismatch,
atomic restore with independent target metadata, exchange failure and ambiguous or
symlinked container identifiers. These are test sources, not passing test results.

Still required before claiming a working release:

1. Compile/type-check Android Java, guest Objective-C, kernel C++ and fwprep Go in
   an authorized build environment; run snapshot and app-backup tests.
2. Exercise export/restore and failed restores on the Android target filesystem,
   including permission/xattr restrictions, cancellation and interrupted switching.
3. Verify launcher pinning and cold/warm app launch, including a stale shortcut.
4. Verify notification permission, lock-screen privacy, filtering, tap/dismiss,
   service reconnect, process restart and isolation across instance switches.
5. Verify all display modes, FPS limits, real touch/input mapping combinations,
   controller disconnection and sensor units/orientation on device.

No local compilation or device verification has been performed for this
integration; the results above are static checks only.
