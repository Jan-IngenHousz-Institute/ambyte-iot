"""Host-side checks for the schedule runner and its startup decision.

Compiles tests/sched_runner_host.c against sched_spec + the extracted
db/store-event JSON writer (components/sched_runner/sched_runner_json.c) and
runs it. Pattern: tests/test_sched_spec.py.
"""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
INCLUDES = [
    ROOT / "components/sched_runner",  # sched_runner_priv.h
    ROOT / "components/sched_spec/include",
    ROOT / "components/time_sync/include",
    ROOT / "tests/host_stubs",
]
COMPONENT_SRCS = sorted((ROOT / "components/sched_spec").glob("*.c")) + [
    ROOT / "components/time_sync/time_sync.c",
    ROOT / "components/sched_runner/sched_runner_json.c",
    ROOT / "components/sched_runner/sched_runner_shed.c",
]


class SchedRunnerHostTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory(prefix="sched-runner-host-")
        cls.unit = Path(cls.tmp.name) / "sched_runner_host"
        compile_cmd = [
            os.environ.get("CC", shutil.which("clang") or "cc"),
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-omit-frame-pointer",
            *(f"-I{inc}" for inc in INCLUDES),
            str(ROOT / "tests/sched_runner_host.c"),
            *(str(src) for src in COMPONENT_SRCS),
            "-lm",
            "-o",
            str(cls.unit),
        ]
        subprocess.run(compile_cmd, check=True, cwd=ROOT)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def test_unit_host_binary(self) -> None:
        result = subprocess.run(
            [str(self.unit)], cwd=ROOT, capture_output=True, text=True
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("FAIL", result.stdout)
        self.assertRegex(result.stdout, r"SCHED_RUNNER_HOST_OK \d+ checks")

    def test_installed_schedule_survives_stricter_install_rules(self) -> None:
        tmp = Path(self.tmp.name)
        binary = tmp / "runner_start"
        fixture = tmp / "schedule.yaml"
        fixture.write_text("""schema: jii.ambyte-schedule/v1-draft
protocols:
  P:
    - pulses: 1500
      freq: 100
      actinic: 0
      subsampling: 1
jobs:
  unlit:
    schedule: boot
    steps:
      - uses: ambit/trace
        with:
          protocol: P
""")
        (tmp / "default_yaml_embed.h").write_text(
            'static const char default_yaml_start[] = "";\n'
            'static const unsigned default_yaml_size = 0;\n'
        )
        includes = [ROOT / "tests/identity_host/include", tmp, *INCLUDES]
        includes.extend((ROOT / "components").glob("*/include"))
        subprocess.run([
            os.environ.get("CC", shutil.which("clang") or "cc"),
            "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-O1",
            "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-ffunction-sections", "-fdata-sections",
            "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
            *(f"-I{inc}" for inc in includes),
            str(ROOT / "tests/sched_runner_start_host.c"),
            *(str(src) for src in COMPONENT_SRCS), "-lm", "-o", str(binary),
        ], check=True, cwd=ROOT)
        subprocess.run([str(binary), str(fixture)], check=True, cwd=ROOT)


if __name__ == "__main__":
    unittest.main()
