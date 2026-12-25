#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow Phase 3 — Entry 2 Stage 1 Automated Suite (Portable Flutter Client).

IMPORTANT BOUNDARY:
  This script executes Entry 2 Stage 1 (dart analyze --fatal-infos + flutter test
  expanded widget/unit/redteam integration suite) and NEVER substitutes for Stage 2
  physical Android/iOS/HarmonyOS/iPad device acceptance!
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
DEFAULT_FLUTTER_DIR = (
    Path(os.environ["FLUTTER_BIN_DIR"]) if os.environ.get("FLUTTER_BIN_DIR") else None
)
DEFAULT_PORTABLE_DIR = REPO_ROOT / "clients" / "portable"
DEFAULT_OUT_JSON = REPO_ROOT / "test" / "reports" / "w4_entry2_stage1_portable.json"

EXIT_PASS = 0
EXIT_FAIL = 1
EXIT_BLOCKED = 3

REQUIRED_TEST_FILES = (
    "adaptive_shell_test.dart",
    "remote_media_controller_test.dart",
    "bot_devices_dual_section_test.dart",
    "attachment_transfer_test.dart",
    "primary_connector_test.dart",
    "redteam_wiring_test.dart",
)


def resolve_tool(name: str, flutter_bin_dir: Path | None) -> Path:
    if flutter_bin_dir is not None:
        cand = flutter_bin_dir / name
        if cand.is_file():
            return cand
    if DEFAULT_FLUTTER_DIR is not None:
        default_cand = DEFAULT_FLUTTER_DIR / name
        if default_cand.is_file():
            return default_cand
    which = shutil.which(name)
    if which:
        return Path(which)
    return Path(name)


def run_step(cmd: list[str], cwd: Path, timeout_s: float = 180.0) -> tuple[int, str, str, float]:
    t0 = time.monotonic()
    env = os.environ.copy()
    env["PUB_SUMMARY_ONLY"] = "1"
    proc = subprocess.run(
        cmd,
        cwd=str(cwd),
        capture_output=True,
        text=True,
        env=env,
        timeout=timeout_s,
    )
    ms = (time.monotonic() - t0) * 1000.0
    return proc.returncode, proc.stdout, proc.stderr, ms


def parse_flutter_expanded(stdout: str) -> dict[str, Any]:
    passed_count = 0
    failed_count = 0
    passed_names: list[str] = []
    failed_names: list[str] = []

    # Expanded reporter lines look like:
    # "00:01 +12: /path/.../test.dart: test name"
    # "00:02 +12 -1: /path/.../test.dart: failed name [E]"
    summary_m = None
    for line in stdout.splitlines():
        s = line.strip()
        m_sum = re.search(r"\+(\d+)(?:\s+-(\d+))?:\s+(All tests passed!|Some tests failed\.)", s)
        if m_sum:
            summary_m = m_sum
            passed_count = int(m_sum.group(1))
            failed_count = int(m_sum.group(2)) if m_sum.group(2) else 0
            continue
        m_fail = re.search(r"-\d+:\s+(.+?)\s+\[E\]$", s)
        if m_fail:
            failed_names.append(m_fail.group(1).strip())
            continue
        m_pass = re.search(r"^\d+:\d+\s+\+(\d+):\s+(.+)$", s)
        if m_pass:
            title = m_pass.group(2).strip()
            if not title.startswith("loading ") and title != "All tests passed!":
                passed_names.append(title)

    if summary_m is None:
        # Fallback if summary line format differed
        nums = re.findall(r"\+(\d+)", stdout)
        if nums:
            passed_count = max(int(x) for x in nums)
        fnums = re.findall(r"\+\d+\s+-(\d+):", stdout)
        if fnums:
            failed_count = max(int(x) for x in fnums)

    return {
        "passed": passed_count,
        "failed": failed_count,
        "total": passed_count + failed_count,
        "sample_passed_cases": passed_names[:40],
        "failed_cases": failed_names,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="BotFlow W4 Entry 2 Stage 1 Portable Flutter analyze + expanded test runner"
    )
    parser.add_argument("--portable-dir", type=Path, default=DEFAULT_PORTABLE_DIR)
    parser.add_argument("--flutter-bin-dir", type=Path, default=None)
    parser.add_argument("--out-json", type=Path, default=DEFAULT_OUT_JSON)
    args = parser.parse_args(argv)

    portable_dir = args.portable_dir.resolve()
    dart_bin = resolve_tool("dart", args.flutter_bin_dir)
    flutter_bin = resolve_tool("flutter", args.flutter_bin_dir)

    missing_deps: list[str] = []
    if not portable_dir.is_dir():
        missing_deps.append(f"portable dir not found: {portable_dir}")
    if not dart_bin.is_file():
        missing_deps.append(f"dart binary not found: {dart_bin}")
    if not flutter_bin.is_file():
        missing_deps.append(f"flutter binary not found: {flutter_bin}")

    if missing_deps:
        reason = "; ".join(missing_deps)
        blocked_cases = [
            {
                "case_id": "P01",
                "category": "dart-analyze",
                "title": "dart analyze --fatal-infos (0 issues)",
                "status": "BLOCKED",
                "passed": False,
                "blocked": True,
                "duration_ms": 0.0,
                "detail": f"BLOCKED: {reason}",
            },
            {
                "case_id": "P02",
                "category": "flutter-test",
                "title": "flutter test --reporter expanded (adaptive <720dp/>=720dp, AUD-15 <100ms, dual-section, attachments, QR fail-closed)",
                "status": "BLOCKED",
                "passed": False,
                "blocked": True,
                "duration_ms": 0.0,
                "detail": f"BLOCKED: {reason}",
            },
        ]
        blocked_payload = {
            "stage": "Entry 2 Stage 1 — Portable Automated Static Analyze & Flutter Widget/Integration Suite (NOT Stage 2 physical device sign-off)",
            "generated_at_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "status": "BLOCKED",
            "blocked_reason": reason,
            "portable_dir": str(portable_dir),
            "dart_bin": str(dart_bin),
            "flutter_bin": str(flutter_bin),
            "present_test_files": [],
            "missing_required_test_files": list(REQUIRED_TEST_FILES),
            "summary": {
                "status": "BLOCKED",
                "total": len(blocked_cases),
                "passed": 0,
                "failed": 0,
                "blocked": len(blocked_cases),
                "flutter_tests_passed": 0,
                "flutter_tests_failed": 0,
                "total_duration_ms": 0.0,
            },
            "flutter_test_details": {
                "passed": 0,
                "failed": 0,
                "total": 0,
                "sample_passed_cases": [],
                "failed_cases": [],
            },
            "cases": blocked_cases,
        }
        args.out_json.parent.mkdir(parents=True, exist_ok=True)
        args.out_json.write_text(json.dumps(blocked_payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(f"[entry2-stage1-portable] BLOCKED: {reason}", file=sys.stderr)
        print(f"[entry2-stage1-portable] json: {args.out_json}")
        return EXIT_BLOCKED

    # 1. Verify required test suite files exist & run in an isolated temp copy (zero repo pollution)
    test_dir = portable_dir / "test"
    present_files = sorted(p.name for p in test_dir.glob("*_test.dart")) if test_dir.is_dir() else []
    missing_req = [f for f in REQUIRED_TEST_FILES if f not in present_files]

    with tempfile.TemporaryDirectory(prefix="bfe2p_") as tmp:
        work_portable = Path(tmp) / "portable"
        shutil.copytree(
            portable_dir,
            work_portable,
            ignore=shutil.ignore_patterns(".dart_tool", "build", ".flutter-plugins*"),
        )
        rc_pub, _, _, _ = run_step([str(flutter_bin), "pub", "get", "--offline"], work_portable)
        if rc_pub != 0:
            run_step([str(flutter_bin), "pub", "get"], work_portable)

        # 2. dart analyze --fatal-infos
        rc_an, out_an, err_an, ms_an = run_step([str(dart_bin), "analyze", "--fatal-infos"], work_portable)
        an_ok = rc_an == 0 and ("No issues found!" in out_an or "0 issues" in out_an)
        print(f"[{'PASS' if an_ok else 'FAIL'}] P01 (dart-analyze) dart analyze --fatal-infos ({ms_an:.1f}ms) | rc={rc_an}")

        # 3. flutter test --reporter expanded
        rc_ft, out_ft, err_ft, ms_ft = run_step(
            [str(flutter_bin), "test", "--reporter", "expanded"], work_portable, timeout_s=240.0
        )
        ft_stats = parse_flutter_expanded(out_ft)
        ft_ok = rc_ft == 0 and ft_stats["failed"] == 0 and ft_stats["passed"] > 0 and len(missing_req) == 0
        print(
            f"[{'PASS' if ft_ok else 'FAIL'}] P02 (flutter-test) flutter test --reporter expanded ({ms_ft:.1f}ms) | "
            f"rc={rc_ft}, passed={ft_stats['passed']}, failed={ft_stats['failed']}, missing_files={missing_req}"
        )

    overall_ok = an_ok and ft_ok and len(missing_req) == 0
    overall_status = "PASS" if overall_ok else "FAIL"
    cases = [
        {
            "case_id": "P01",
            "category": "dart-analyze",
            "title": "dart analyze --fatal-infos (0 issues)",
            "status": "PASS" if an_ok else "FAIL",
            "passed": an_ok,
            "blocked": False,
            "duration_ms": round(ms_an, 2),
            "detail": (out_an.strip().splitlines()[-1] if out_an.strip() else err_an.strip()[:200]),
        },
        {
            "case_id": "P02",
            "category": "flutter-test",
            "title": "flutter test --reporter expanded (adaptive <720dp/>=720dp, AUD-15 <100ms, dual-section, attachments, QR fail-closed)",
            "status": "PASS" if ft_ok else "FAIL",
            "passed": ft_ok,
            "blocked": False,
            "duration_ms": round(ms_ft, 2),
            "detail": f"passed={ft_stats['passed']}, failed={ft_stats['failed']}, test_files={len(present_files)}, missing_req={missing_req}",
        },
    ]

    payload = {
        "stage": "Entry 2 Stage 1 — Portable Automated Static Analyze & Flutter Widget/Integration Suite (NOT Stage 2 physical device sign-off)",
        "generated_at_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "status": overall_status,
        "portable_dir": str(portable_dir),
        "dart_bin": str(dart_bin),
        "flutter_bin": str(flutter_bin),
        "present_test_files": present_files,
        "missing_required_test_files": missing_req,
        "summary": {
            "status": overall_status,
            "total": len(cases),
            "passed": sum(1 for c in cases if c["passed"]),
            "failed": sum(1 for c in cases if not c["passed"]),
            "blocked": 0,
            "flutter_tests_passed": ft_stats["passed"],
            "flutter_tests_failed": ft_stats["failed"],
            "total_duration_ms": round(ms_an + ms_ft, 2),
        },
        "flutter_test_details": ft_stats,
        "cases": cases,
    }
    args.out_json.parent.mkdir(parents=True, exist_ok=True)
    args.out_json.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    print(
        f"\n[entry2-stage1-portable] {overall_status} "
        f"(analyze={'OK' if an_ok else 'FAIL'}, flutter_tests={ft_stats['passed']}/{ft_stats['total']})"
    )
    print(f"[entry2-stage1-portable] json: {args.out_json}")
    return EXIT_PASS if overall_ok else EXIT_FAIL


if __name__ == "__main__":
    sys.exit(main())
