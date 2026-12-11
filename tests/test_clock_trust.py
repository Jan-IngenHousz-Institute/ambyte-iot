"""Clock trust across restarts: the PRODUCTION components/clock_trust/clock_trust.c
against a fake NVS and wall clock (tests/clock_trust_host.c). Replays the AIKO D3
sequence of December 2026, where a fallback time written into the RTC was read
back as trusted after the next restart, plus the latch's clear paths. Run with
CC=clang."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class ClockTrust(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("cc")
        if not cc:
            raise unittest.SkipTest("no C compiler")
        cls.tmp = tempfile.TemporaryDirectory(prefix="clock-trust-")
        cls.bin = Path(cls.tmp.name) / "clock-trust"
        subprocess.run([cc, "-std=c11", "-D_DEFAULT_SOURCE", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                        f"-I{ROOT / 'tests/clock_trust_host'}", f"-I{ROOT / 'tests/host_stubs'}",
                        f"-I{ROOT / 'components/clock_trust/include'}",
                        str(ROOT / "tests/clock_trust_host.c"), "-o", str(cls.bin)],
                       check=True, cwd=ROOT)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_host_binary(self):
        env = os.environ.copy()
        env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        result = subprocess.run([str(self.bin)], capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout, r"CLOCK_TRUST_HOST_OK \d+ checks")


if __name__ == "__main__":
    unittest.main()
