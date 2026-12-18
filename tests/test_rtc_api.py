"""RTC locking: the PRODUCTION components/pcf2131tfy_rtc API and PCF2131 driver
against fake registers, lock and timer (tests/rtc_api_host.cpp). Run with
CXX=clang++."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RTC = ROOT / "components/pcf2131tfy_rtc"


class RtcApi(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("c++")
        if not cxx:
            raise unittest.SkipTest("no C++ compiler")
        cls.tmp = tempfile.TemporaryDirectory(prefix="rtc-api-")
        cls.bin = Path(cls.tmp.name) / "rtc-api"
        subprocess.run([cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        "-Wno-deprecated-enum-enum-conversion",
                        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                        "-Dsettimeofday=fake_settimeofday",
                        f"-I{ROOT / 'tests/rtc_api_host'}", f"-I{RTC}", f"-I{RTC / 'include'}",
                        f"-I{ROOT / 'components/domain/include'}",
                        str(RTC / "RTC_NXP.cpp"), str(RTC / "PCF2131_base.cpp"),
                        str(RTC / "pcf2131tfy_rtc_api.cpp"), str(ROOT / "tests/rtc_api_host.cpp"),
                        "-o", str(cls.bin)],
                       check=True, cwd=ROOT)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_host_binary(self):
        env = os.environ.copy()
        env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        result = subprocess.run([str(self.bin)], capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout, r"RTC_API_HOST_OK \d+ checks")


if __name__ == "__main__":
    unittest.main()
