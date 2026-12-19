"""Check admission, legacy compatibility, payload sizing and commanded light."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import textwrap
import unittest


ROOT = Path(__file__).resolve().parents[1]
INCLUDES = [
    ROOT / "components/sched_spec/include",
    ROOT / "components/time_sync/include",
    ROOT / "components/payload_codec/include",
    ROOT / "tests/host_stubs",
]
SCHED_SRCS = sorted((ROOT / "components/sched_spec").glob("*.c")) + [
    ROOT / "components/time_sync/time_sync.c"
]
HEADER = "schema: jii.ambyte-schedule/v1-draft\n"
JOBS = textwrap.dedent(
    """
    jobs:
      weak:
        schedule:
          cron: "*/10 * * * *"
        steps:
          - uses: ambit/trace
            with:
              protocol: P
    """
)


def compile_host(binary: Path, *sources: Path) -> None:
    subprocess.run(
        [
            os.environ.get("CC", shutil.which("clang") or "cc"),
            "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            *(f"-I{inc}" for inc in INCLUDES),
            *(str(src) for src in sources),
            "-lm", "-o", str(binary),
        ],
        check=True,
        cwd=ROOT,
    )


def protocol(*segments: str) -> str:
    """One protocol named P from 'pulses@freq/actinic[/subsampling]' strings."""
    lines = ["protocols:", "  P:"]
    for seg in segments:
        head, _, rest = seg.partition("@")
        parts = rest.split("/")
        lines += [f"    - pulses: {head}", f"      freq: {parts[0]}", f"      actinic: {parts[1]}"]
        if len(parts) > 2:
            lines.append(f"      subsampling: {parts[2]}")
    return "\n".join(lines) + "\n"


class SchedBudgetTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory(prefix="sched-budget-host-")
        cls.cli = Path(cls.tmp.name) / "sched_host"
        cls.unit = Path(cls.tmp.name) / "sched_budget_host"
        compile_host(cls.cli, ROOT / "tools/sched_host.c", *SCHED_SRCS)
        compile_host(
            cls.unit,
            ROOT / "tests/sched_budget_host.c",
            ROOT / "components/payload_codec/payload_v3.c",
            *SCHED_SRCS,
        )

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def run_cli(self, *args: str) -> subprocess.CompletedProcess:
        env = os.environ.copy()
        env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        return subprocess.run(
            [str(self.cli), *args], cwd=ROOT, capture_output=True, text=True, env=env
        )

    def check(self, name: str, body: str) -> subprocess.CompletedProcess:
        path = Path(self.tmp.name) / f"{name}.yaml"
        path.write_text(HEADER + body + JOBS, encoding="utf-8")
        return self.run_cli("--check", str(path))

    def test_bound_holds_against_the_production_builder(self) -> None:
        env = os.environ.copy()
        env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        result = subprocess.run(
            [str(self.unit)], cwd=ROOT, capture_output=True, text=True, env=env
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("FAIL", result.stdout)
        self.assertRegex(result.stdout, r"SCHED_BUDGET_HOST_OK \d+ shapes")

    def test_rate_limit_is_the_ambit_ceiling(self) -> None:
        self.assertEqual(self.check("rate_ok", protocol("400@2000/0/0")).returncode, 0)
        refused = self.check("rate_over", protocol("20@10/0", "400@2001/0/0"))
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("segment 2: freq 2001 Hz", refused.stderr)
        self.assertIn("at most 2000 Hz", refused.stderr)

    def test_mixed_protocol_with_skipped_line_requires_v2(self) -> None:
        body = protocol("20@10/0") + "    - pulses: 5\n      freq: 9000\n      actinic: 0\n      type: 0\n"
        refused = self.check("skipped_fast", body)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("7:7: protocol 'P' segment 2: type: 0", refused.stderr)
        self.assertIn("v2 fallback shape", refused.stderr)

    def test_point_limit_counts_every_active_segment(self) -> None:
        self.assertEqual(self.check("points_ok", protocol("1999@2000/0/0")).returncode, 0)
        refused = self.check("points_over", protocol("1000@2000/0/0", "1000@2000/0/0"))
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("has 2000 pulses", refused.stderr)
        self.assertIn("at most 1999", refused.stderr)

    def test_payload_limit_names_the_remedy(self) -> None:
        # 1500 pulses with both ambient series at every pulse is four full
        # series: about 80 kB against a 63 kB buffer.
        refused = self.check("payload_over", protocol("1500@1000/0/1"))
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("per trace; the limit is 63000 B", refused.stderr)
        self.assertIn("subsampling 0 or 2", refused.stderr)
        # The same pulses with averaged ambient series fit.
        self.assertEqual(self.check("payload_ok", protocol("1500@1000/0/2")).returncode, 0)

    def test_a_protocol_with_no_active_segment_is_refused(self) -> None:
        body = "protocols:\n  P:\n    - pulses: 5\n      freq: 10\n      actinic: 0\n      type: 0\n"
        refused = self.check("all_skipped", body)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("v2 fallback shape", refused.stderr)

    def test_exact_capacity_leaves_no_room_for_nul(self) -> None:
        # This shape costs 62,975 bytes plus the protocol name.
        for length in (24, 25):
            name = "P" * length
            path = Path(self.tmp.name) / "boundary.yaml"
            path.write_text(HEADER + (protocol("1165@2000/0") + JOBS).replace("P", name))
            result = self.run_cli("--check", str(path))
            if length == 24:
                self.assertEqual(result.returncode, 0, result.stderr)
            else:
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("63000 B per trace", result.stderr)

    def test_commanded_light_sums_steps_and_keeps_off_only_jobs(self) -> None:
        path = Path(self.tmp.name) / "light.yaml"
        body = protocol("1@1/-1", "1@1/-3", "1@1/-4", "1@1/1", "1@1/-256", "1@1/10000")
        path.write_text(HEADER + body + textwrap.dedent("""
            jobs:
              lit:
                schedule: boot
                steps:
                  - uses: ambit/trace
                    with:
                      protocol: P
                      channels:
                        - 0
                  - uses: ambit/actinic
                    with:
                      level: -200
                      duration: 199ms
                      channels:
                        - 1
              dark:
                schedule: boot
                steps:
                  - uses: ambit/actinic
                    with:
                      level: 0
                      duration: 1s
        """))
        result = self.run_cli("--budget", str(path))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("excluding light persisted between runs", result.stdout)
        self.assertIn("outside a step's channels", result.stdout)
        rows = [line.split() for line in result.stdout.splitlines()]
        self.assertIn(["lit", "1", "6", "6.000", "2.199"], rows)
        self.assertIn(["dark", "0", "0", "0.000", "0.000"], rows)

    def test_released_catalog_stays_inside_the_limits(self) -> None:
        for path in sorted((ROOT / "schedule").glob("*.yaml")) + [
            ROOT / "components/sched_runner/default.yaml"
        ]:
            with self.subTest(path=path.name):
                result = self.run_cli("--check", str(path))
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_budget_reports_each_protocol_and_job(self) -> None:
        result = self.run_cli("--budget", str(ROOT / "schedule/default.yaml"))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("# limits per run: 2000 Hz, 1999 pulses, 63000 B payload", result.stdout)
        rows = {line.split()[0]: line.split() for line in result.stdout.splitlines()
                if line and not line.startswith("#")}
        # protocol segs pulses max_hz pulse_s led_on_s max_led(2 words) payload_B cap
        self.assertEqual(rows["MPF"][1:6], ["6", "180", "100", "9.000", "1.000"])
        self.assertEqual(rows["MPF"][6:8], ["raw", "250"])
        self.assertEqual(rows["SS"][1:7], ["1", "45", "1", "45.000", "0.000", "-"])
        # job traces pulses pulse_s led_on_s
        self.assertEqual(rows["saturating_flash"][1:5], ["1", "180", "9.000", "1.000"])
        self.assertNotIn("health", rows)

    def test_budget_sums_a_simulated_day(self) -> None:
        result = self.run_cli(
            "--budget", str(ROOT / "schedule/default.yaml"),
            "--date", "2026-06-21", "--tz-offset-s", "7200", "--lat", "52.173", "--lon", "5.819",
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        flash = next(line for line in result.stdout.splitlines()
                     if line.startswith("saturating_flash"))
        per_firing, _, per_day = flash.partition("|")
        fires, pulses, _pulse_s, led_on_s = per_day.split()
        self.assertEqual(int(pulses), int(fires) * 180)
        self.assertAlmostEqual(float(led_on_s), int(fires) * 1.0)
        self.assertGreater(int(fires), 90)   # every 10 min across a 16.8 h day
        self.assertIn("total", result.stdout)

    def test_budget_refuses_what_check_refuses(self) -> None:
        path = Path(self.tmp.name) / "over.yaml"
        path.write_text(HEADER + protocol("400@4000/0/0") + JOBS, encoding="utf-8")
        for args in (("--budget",), ("--budget", "--date", "2026-06-21"),
                     ("--simulate", "--date", "2026-06-21")):
            with self.subTest(args=args):
                result = self.run_cli(args[0], str(path), *args[1:])
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("at most 2000 Hz", result.stderr)


if __name__ == "__main__":
    unittest.main()
