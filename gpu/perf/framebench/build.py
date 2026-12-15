#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the input fixture with a JDK, Android platform and SDK build-tools directory."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile


def run(*args):
    subprocess.run([str(arg) for arg in args], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("android_jar", type=Path)
    parser.add_argument("build_tools", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    src = Path(__file__).resolve().parent
    bt = args.build_tools
    aapt = bt / ("aapt2.exe" if os.name == "nt" else "aapt2")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    key = args.output.parent / "framebench.keystore"
    if not key.exists():
        run("keytool", "-genkeypair", "-keystore", key, "-storepass", "android", "-keypass", "android",
            "-alias", "framebench", "-keyalg", "RSA", "-validity", "3650", "-dname", "CN=iDroid frame benchmark")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        run("javac", "--release", "8", "-encoding", "UTF-8", "-cp", args.android_jar, "-d", work, src / "Drag.java")
        run("java", "-cp", bt / "lib/d8.jar", "com.android.tools.r8.D8", "--min-api", "26", "--lib",
            args.android_jar, "--output", work, work / "dev/idroid/framebench/Drag.class")
        apk = work / "fixture.apk"
        run(aapt, "link", "--debug-mode", "-I", args.android_jar, "--manifest", src / "AndroidManifest.xml", "-o", apk)
        with zipfile.ZipFile(apk, "a") as zip_apk:
            zip_apk.write(work / "classes.dex", "classes.dex")
        align = bt / ("zipalign.exe" if os.name == "nt" else "zipalign")
        run(align, "-f", "4", apk, work / "aligned.apk")
        signer = bt / "lib/apksigner.jar"
        run("java", "-jar", signer, "sign", "--ks", key, "--ks-pass", "pass:android",
            "--out", args.output, work / "aligned.apk")
        run("java", "-jar", signer, "verify", args.output)


if __name__ == "__main__":
    main()
