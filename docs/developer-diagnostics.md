# Developer diagnostics

Run the read-only environment check before building or testing:

```sh
scripts/doctor.sh
```

The report checks common host tools, Android SDK/NDK environment variables, ADB
connectivity, the selected `IDROID_TARGET`, and the expected repository layout.
It does not install packages, change device state, modify environment files, or
start a build.

Use strict mode in CI or when you want missing optional tools to fail the check:

```sh
scripts/doctor.sh --strict
```

A normal run exits non-zero only when a required check fails or the repository
layout/target is invalid. Missing optional build tools and an unattached Android
device are warnings. Set `ANDROID_NDK` (or `ANDROID_NDK_HOME`) to the NDK
directory used by the build scripts. Set `ANDROID_HOME` or
`ANDROID_SDK_ROOT` to your Android SDK directory.
