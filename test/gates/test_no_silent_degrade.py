#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Regression gate tests for BF-P3-048: Zero Silent Degradation in Entry 2 & Checklist Runners.

Verifies with real subprocess execution under controlled missing-dependency environments that:
  1. run_entry2_stage1_desktop.py NEVER downgrades missing browser/CDP to PASS (exits 3 / BLOCKED).
  2. run_entry2_stage1_portable.py emits BLOCKED JSON & exits non-zero when dart/flutter are missing.
  3. run_7device_checklist.py propagates BLOCKED (and browser_probe.available=False / missing Stage 2)
     with non-zero exit code rather than reporting PASS.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
DESKTOP_RUNNER = REPO_ROOT / "test" / "e2e_desktop" / "run_entry2_stage1_desktop.py"
PORTABLE_RUNNER = REPO_ROOT / "test" / "e2e_portable" / "run_entry2_stage1_portable.py"
CHECKLIST_RUNNER = REPO_ROOT / "test" / "real_devices" / "run_7device_checklist.py"
MATRIX_PATH = REPO_ROOT / "test" / "real_devices" / "7device_acceptance_matrix.json"


def _minimal_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    env = {
        "PATH": "/usr/bin:/bin",
        "HOME": os.environ.get("HOME", "/tmp"),
        "TMPDIR": os.environ.get("TMPDIR", "/tmp"),
        "LANG": "C.UTF-8",
    }
    if extra:
        env.update(extra)
    return env


class TestNoSilentDegrade(unittest.TestCase):
    def test_01_desktop_stage1_missing_browser_is_blocked_nonzero(self) -> None:
        core_bin = Path(os.environ.get("BOTFLOW_CORE_BIN", str(REPO_ROOT / "build" / "botflow-core")))
        cli_bin = Path(os.environ.get("BOTFLOW_CLI_BIN", str(REPO_ROOT / "build" / "botflow-cli")))
        dist_dir = Path(os.environ.get("BOTFLOW_UI_DIST_DIR", str(REPO_ROOT / "packages" / "ui" / "dist")))
        self.assertTrue(core_bin.is_file(), f"Missing {core_bin}")
        self.assertTrue(cli_bin.is_file(), f"Missing {cli_bin}")
        self.assertTrue(dist_dir.is_dir(), f"Missing {dist_dir}")

        with tempfile.TemporaryDirectory(prefix="bf_nsd_desk_") as tmp:
            out_json = Path(tmp) / "desktop.json"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(DESKTOP_RUNNER),
                    "--core-bin",
                    str(core_bin),
                    "--cli-bin",
                    str(cli_bin),
                    "--dist-dir",
                    str(dist_dir),
                    "--out-json",
                    str(out_json),
                ],
                env=_minimal_env(),
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertNotEqual(proc.returncode, 0, f"Must not exit 0 without browser:\n{proc.stdout}\n{proc.stderr}")
            self.assertEqual(proc.returncode, 3, f"Expected EXIT_BLOCKED (3), got {proc.returncode}:\n{proc.stdout}")
            self.assertTrue(out_json.is_file(), "BLOCKED run must still emit JSON report")

            data: dict[str, Any] = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(data.get("status"), "BLOCKED")
            self.assertEqual(data["summary"].get("status"), "BLOCKED")
            self.assertGreaterEqual(data["summary"].get("blocked", 0), 1)
            self.assertFalse(data["browser_probe"].get("available"))
            self.assertNotEqual(data["browser_probe"].get("mode"), "live_http_ws_core_plus_static_dist_audit")

            d14_list = [c for c in data.get("cases", []) if c.get("case_id") == "D14"]
            self.assertEqual(len(d14_list), 1)
            d14 = d14_list[0]
            self.assertEqual(d14.get("status"), "BLOCKED")
            self.assertFalse(d14.get("passed"))
            self.assertTrue(d14.get("blocked"))

    def test_02_desktop_stage1_missing_core_bin_is_blocked_nonzero(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bf_nsd_desk_nobin_") as tmp:
            out_json = Path(tmp) / "desktop_missing.json"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(DESKTOP_RUNNER),
                    "--core-bin",
                    str(Path(tmp) / "nonexistent-core"),
                    "--cli-bin",
                    str(Path(tmp) / "nonexistent-cli"),
                    "--dist-dir",
                    str(Path(tmp) / "nonexistent-dist"),
                    "--out-json",
                    str(out_json),
                ],
                env=_minimal_env(),
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(proc.returncode, 3)
            self.assertTrue(out_json.is_file())
            data = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(data.get("status"), "BLOCKED")
            self.assertEqual(data["summary"].get("status"), "BLOCKED")

    def test_03_portable_stage1_missing_flutter_dart_is_blocked_nonzero(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bf_nsd_port_") as tmp:
            out_json = Path(tmp) / "portable.json"
            empty_bin_dir = Path(tmp) / "empty_bin"
            empty_bin_dir.mkdir()
            proc = subprocess.run(
                [
                    sys.executable,
                    str(PORTABLE_RUNNER),
                    "--flutter-bin-dir",
                    str(empty_bin_dir),
                    "--out-json",
                    str(out_json),
                ],
                env=_minimal_env(),
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertEqual(proc.returncode, 3, f"Expected EXIT_BLOCKED (3), got {proc.returncode}:\n{proc.stderr}")
            self.assertTrue(out_json.is_file(), "Portable BLOCKED run must emit JSON report")

            data = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(data.get("status"), "BLOCKED")
            self.assertEqual(data["summary"].get("status"), "BLOCKED")
            self.assertEqual(data["summary"].get("blocked"), 2)
            self.assertEqual(data["summary"].get("passed"), 0)
            self.assertTrue(all(c.get("status") == "BLOCKED" and not c.get("passed") for c in data["cases"]))

    def test_04_7device_checklist_propagates_blocked_desktop_or_missing_probe(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bf_nsd_chk_") as tmp:
            t = Path(tmp)
            portable_ok = t / "portable_ok.json"
            portable_ok.write_text(
                json.dumps(
                    {
                        "status": "PASS",
                        "summary": {"status": "PASS", "total": 2, "passed": 2, "failed": 0, "blocked": 0},
                        "cases": [],
                    }
                ),
                encoding="utf-8",
            )

            # Case A: desktop report explicitly BLOCKED
            desktop_blocked = t / "desktop_blocked.json"
            desktop_blocked.write_text(
                json.dumps(
                    {
                        "status": "BLOCKED",
                        "browser_probe": {"available": False, "mode": "blocked_missing_browser_runtime"},
                        "summary": {"status": "BLOCKED", "total": 17, "passed": 16, "failed": 0, "blocked": 1},
                        "cases": [],
                    }
                ),
                encoding="utf-8",
            )
            rep_json = t / "rep_a.json"
            rep_md = t / "rep_a.md"
            p_a = subprocess.run(
                [
                    sys.executable,
                    str(CHECKLIST_RUNNER),
                    "--matrix",
                    str(MATRIX_PATH),
                    "--desktop-json",
                    str(desktop_blocked),
                    "--portable-json",
                    str(portable_ok),
                    "--report-json",
                    str(rep_json),
                    "--report-md",
                    str(rep_md),
                ],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(p_a.returncode, 3, f"BLOCKED desktop must yield exit 3, got {p_a.returncode}")
            d_a = json.loads(rep_json.read_text(encoding="utf-8"))
            self.assertEqual(d_a.get("status"), "BLOCKED")
            self.assertFalse(d_a.get("entry2_stage1_passed"))

            # Case B: legacy/spoofed desktop report claiming failed=0 while browser_probe.available=False -> MUST STILL BE BLOCKED
            desktop_spoofed = t / "desktop_spoofed.json"
            desktop_spoofed.write_text(
                json.dumps(
                    {
                        "browser_probe": {"available": False, "mode": "legacy_static"},
                        "summary": {"total": 17, "passed": 17, "failed": 0},
                        "cases": [],
                    }
                ),
                encoding="utf-8",
            )
            rep_b_json = t / "rep_b.json"
            rep_b_md = t / "rep_b.md"
            p_b = subprocess.run(
                [
                    sys.executable,
                    str(CHECKLIST_RUNNER),
                    "--matrix",
                    str(MATRIX_PATH),
                    "--desktop-json",
                    str(desktop_spoofed),
                    "--portable-json",
                    str(portable_ok),
                    "--report-json",
                    str(rep_b_json),
                    "--report-md",
                    str(rep_b_md),
                ],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(p_b.returncode, 3, "browser_probe.available=False must be BLOCKED (exit 3)")
            d_b = json.loads(rep_b_json.read_text(encoding="utf-8"))
            self.assertEqual(d_b.get("status"), "BLOCKED")
            self.assertFalse(d_b.get("entry2_stage1_passed"))

            # Case C: Stage 1 both PASS & browser_probe.available=True, but --require-stage2 with pending devices -> BLOCKED
            desktop_ok = t / "desktop_ok.json"
            desktop_ok.write_text(
                json.dumps(
                    {
                        "status": "PASS",
                        "browser_probe": {"available": True, "mode": "headless_browser_plus_http_ws"},
                        "summary": {"status": "PASS", "total": 17, "passed": 17, "failed": 0, "blocked": 0},
                        "cases": [],
                    }
                ),
                encoding="utf-8",
            )
            rep_c_json = t / "rep_c.json"
            rep_c_md = t / "rep_c.md"
            p_c = subprocess.run(
                [
                    sys.executable,
                    str(CHECKLIST_RUNNER),
                    "--matrix",
                    str(MATRIX_PATH),
                    "--desktop-json",
                    str(desktop_ok),
                    "--portable-json",
                    str(portable_ok),
                    "--report-json",
                    str(rep_c_json),
                    "--report-md",
                    str(rep_c_md),
                    "--require-stage2",
                ],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(p_c.returncode, 3, "--require-stage2 with pending devices must exit 3")
            d_c = json.loads(rep_c_json.read_text(encoding="utf-8"))
            self.assertEqual(d_c.get("status"), "BLOCKED")

            # Positive sanity: without --require-stage2 and both Stage 1 genuinely PASS -> exit 0
            rep_ok_json = t / "rep_ok.json"
            rep_ok_md = t / "rep_ok.md"
            p_ok = subprocess.run(
                [
                    sys.executable,
                    str(CHECKLIST_RUNNER),
                    "--matrix",
                    str(MATRIX_PATH),
                    "--desktop-json",
                    str(desktop_ok),
                    "--portable-json",
                    str(portable_ok),
                    "--report-json",
                    str(rep_ok_json),
                    "--report-md",
                    str(rep_ok_md),
                ],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(p_ok.returncode, 0, f"Genuine Stage 1 PASS should exit 0:\n{p_ok.stdout}\n{p_ok.stderr}")
            d_ok = json.loads(rep_ok_json.read_text(encoding="utf-8"))
            self.assertEqual(d_ok.get("status"), "PASS")
            self.assertTrue(d_ok.get("entry2_stage1_passed"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
