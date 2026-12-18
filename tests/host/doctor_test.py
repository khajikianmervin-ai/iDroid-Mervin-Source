# SPDX-License-Identifier: GPL-3.0-or-later

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


DOCTOR = Path(__file__).resolve().parents[2] / "scripts" / "doctor.sh"


class DoctorTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.bin = Path(self.temp.name) / "bin"
        self.bin.mkdir()

        # Keep the test independent of the developer's machine. The doctor
        # script only checks these commands; it does not execute git/python.
        for name in ("git", "python3"):
            tool = self.bin / name
            tool.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            tool.chmod(0o755)

        dirname = self.bin / "dirname"
        dirname.write_text(
            "#!/bin/sh\n"
            '[ "$1" = "--" ] && shift\n'
            'case "$1" in */*) printf "%s\\n" "${1%/*}" ;; '
            '*) printf ".\\n" ;; esac\n',
            encoding="utf-8",
        )
        dirname.chmod(0o755)

    def run_doctor(self, *, target: str = "shell", strict: bool = False):
        env = dict(os.environ)
        for key in ("ANDROID_NDK", "ANDROID_NDK_HOME", "ANDROID_HOME", "ANDROID_SDK_ROOT"):
            env.pop(key, None)
        env["PATH"] = str(self.bin)
        env["IDROID_TARGET"] = target
        args = ["/bin/sh", str(DOCTOR)]
        if strict:
            args.append("--strict")
        return subprocess.run(
            args,
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            check=False,
        )

    def test_accepts_supported_targets(self):
        for target in ("shell", "app", "local"):
            with self.subTest(target=target):
                result = self.run_doctor(target=target)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertNotIn("IDROID_TARGET must be", result.stdout)

    def test_rejects_unknown_target(self):
        result = self.run_doctor(target="desktop")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("IDROID_TARGET must be shell, app, or local", result.stdout)

    def test_normal_mode_allows_optional_tool_warnings(self):
        result = self.run_doctor()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("WARN  ", result.stdout)

    def test_strict_mode_turns_warnings_into_failure(self):
        result = self.run_doctor(strict=True)
        self.assertIn("WARN  ", result.stdout)
        self.assertNotEqual(result.returncode, 0)

    def test_usage_rejects_unknown_arguments(self):
        result = subprocess.run(
            ["/bin/sh", str(DOCTOR), "--unknown"],
            env=dict(os.environ, PATH=str(self.bin)),
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            check=False,
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn("Usage:", result.stdout)


if __name__ == "__main__":
    unittest.main()
