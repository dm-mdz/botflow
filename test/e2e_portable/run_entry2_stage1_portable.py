#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow Entry 2 Stage 1 — Dart Presence Golden Contract Runner (Option 2A).

IMPORTANT BOUNDARY:
  1) After Boss Option 2A approval (S1226-001625), the retired legacy Flutter
     portable app tree has been removed and replaced by the self-contained
     Gate 4 Dart presence golden package at `test/contracts/dart_presence_golden/`.
  2) This script runs `dart analyze --fatal-infos` and unfiltered
     `flutter test --no-pub --reporter expanded` (21/21 assertions over the
     frozen 20-vector `schema/golden/presence_status_vectors.json`, with
     `inline_fallback=false`).
  3) The 6 legacy Flutter UI test files from the retired 102-test / 467-binding
     parity ledger (`PHONE_PARITY_FE.md` / `FE_V3_GATES_AND_TRAINS_AUDIT.md`)
     are explicitly recorded as RETIRED with 0 pass credit and NEVER substitute
     for Stage 2 physical Android/iOS/HarmonyOS/iPad acceptance.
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
DEFAULT_GOLDEN_DIR = REPO_ROOT / "test" / "contracts" / "dart_presence_golden"
DEFAULT_VECTORS_PATH = REPO_ROOT / "schema" / "golden" / "presence_status_vectors.json"
DEFAULT_OUT_JSON = REPO_ROOT / "test" / "reports" / "w4_entry2_stage1_portable.json"

EXIT_PASS = 0
EXIT_FAIL = 1
EXIT_BLOCKED = 3

REQUIRED_GOLDEN_TEST_FILES = (
    "golden_presence_contract_test.dart",
)
EXPECTED_GOLDEN_TESTS = 21

RETIRED_LEGACY_FLUTTER_TESTS = (
    "adaptive_shell_test.dart",
    "remote_media_controller_test.dart",
    "bot_devices_dual_section_test.dart",
    "attachment_transfer_test.dart",
    "primary_connector_test.dart",
    "redteam_wiring_test.dart",
)
RETIREMENT_LEDGER_META = {
    "authority": "Boss Option 2A (S1226-001625)",
    "legacy_test_count": 102,
    "legacy_binding_count": 467,
    "ledger_refs": [
        "PHONE_PARITY_FE.md",
        "FE_V3_GATES_AND_TRAINS_AUDIT.md",
    ],
    "retired_tests_passed_credit": 0,
}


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


def run_step(
    cmd: list[str],
    cwd: Path,
    timeout_s: float = 180.0,
    env_extra: dict[str, str] | None = None,
) -> tuple[int, str, str, float]:
    t0 = time.monotonic()
    env = os.environ.copy()
    env["PUB_SUMMARY_ONLY"] = "1"
    if env_extra:
        env.update(env_extra)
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
    vector_source = "unknown"

    summary_m = None
    for line in stdout.splitlines():
        s = line.strip()
        m_src = re.search(r"exact 20 nested vectors \((env|repo|inline_fallback)\)", s)
        if m_src:
            vector_source = m_src.group(1)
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
        nums = re.findall(r"\+(\d+)", stdout)
        if nums:
            passed_count = max(int(x) for x in nums)
        fnums = re.findall(r"\+\d+\s+-(\d+):", stdout)
        if fnums:
            failed_count = max(int(x) for x in fnums)

    inline_fallback = vector_source == "inline_fallback" or "(inline_fallback)" in stdout
    return {
        "passed": passed_count,
        "failed": failed_count,
        "total": passed_count + failed_count,
        "vector_source": vector_source,
        "inline_fallback": inline_fallback,
        "sample_passed_cases": passed_names[:40],
        "failed_cases": failed_names,
    }


def _retired_ledger_entries() -> list[dict[str, Any]]:
    return [
        {
            "test_file": name,
            "status": "RETIRED",
            "passed_credit": 0,
            "reason": "Legacy Flutter UI suite retired under Boss Option 2A (102-test / 467-binding ledger); 0 pass credit.",
        }
        for name in RETIRED_LEGACY_FLUTTER_TESTS
    ]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="BotFlow Entry 2 Stage 1 Dart Presence Golden analyze + unfiltered test runner (Option 2A)"
    )
    parser.add_argument(
        "--golden-dir",
        "--portable-dir",
        dest="golden_dir",
        type=Path,
        default=DEFAULT_GOLDEN_DIR,
    )
    parser.add_argument("--vectors-json", type=Path, default=DEFAULT_VECTORS_PATH)
    parser.add_argument("--flutter-bin-dir", type=Path, default=None)
    parser.add_argument("--out-json", type=Path, default=DEFAULT_OUT_JSON)
    args = parser.parse_args(argv)

    golden_dir = args.golden_dir.resolve()
    vectors_json = args.vectors_json.resolve()
    dart_bin = resolve_tool("dart", args.flutter_bin_dir)
    flutter_bin = resolve_tool("flutter", args.flutter_bin_dir)

    missing_deps: list[str] = []
    if not golden_dir.is_dir():
        missing_deps.append(f"dart_presence_golden dir not found: {golden_dir}")
    if not vectors_json.is_file():
        missing_deps.append(f"golden vectors json not found: {vectors_json}")
    if not dart_bin.is_file():
        missing_deps.append(f"dart binary not found: {dart_bin}")
    if not flutter_bin.is_file():
        missing_deps.append(f"flutter binary not found: {flutter_bin}")

    retired_entries = _retired_ledger_entries()

    if missing_deps:
        reason = "; ".join(missing_deps)
        blocked_cases = [
            {
                "case_id": "G4-P01",
                "category": "dart-analyze",
                "title": "dart analyze --fatal-infos on dart_presence_golden (0 issues)",
                "status": "BLOCKED",
                "passed": False,
                "blocked": True,
                "duration_ms": 0.0,
                "detail": f"BLOCKED: {reason}",
            },
            {
                "case_id": "G4-P02",
                "category": "flutter-test",
                "title": "flutter test --no-pub --reporter expanded (unfiltered 21/21 golden vectors, inline_fallback=false)",
                "status": "BLOCKED",
                "passed": False,
                "blocked": True,
                "duration_ms": 0.0,
                "detail": f"BLOCKED: {reason}",
            },
        ]
        blocked_payload = {
            "stage": "Entry 2 Stage 1 — Option 2A Dart Presence Golden Contract Runner (NOT Stage 2 physical device sign-off)",
            "generated_at_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "status": "BLOCKED",
            "blocked_reason": reason,
            "golden_dir": str(golden_dir),
            "vectors_json": str(vectors_json),
            "dart_bin": str(dart_bin),
            "flutter_bin": str(flutter_bin),
            "present_test_files": [],
            "missing_required_test_files": list(REQUIRED_GOLDEN_TEST_FILES),
            "retired_legacy_flutter_tests": retired_entries,
            "retirement_ledger": RETIREMENT_LEDGER_META,
            "summary": {
                "status": "BLOCKED",
                "total": len(blocked_cases),
                "passed": 0,
                "failed": 0,
                "blocked": len(blocked_cases),
                "flutter_tests_passed": 0,
                "flutter_tests_failed": 0,
                "retired_tests_count": len(retired_entries),
                "retired_tests_passed_credit": 0,
                "total_duration_ms": 0.0,
            },
            "flutter_test_details": {
                "passed": 0,
                "failed": 0,
                "total": 0,
                "vector_source": "unknown",
                "inline_fallback": True,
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

    test_dir = golden_dir / "test"
    present_files = sorted(p.name for p in test_dir.glob("*_test.dart")) if test_dir.is_dir() else []
    missing_req = [f for f in REQUIRED_GOLDEN_TEST_FILES if f not in present_files]

    with tempfile.TemporaryDirectory(prefix="bfe2g4_") as tmp:
        work_golden = Path(tmp) / "dart_presence_golden"
        shutil.copytree(
            golden_dir,
            work_golden,
            ignore=shutil.ignore_patterns(".dart_tool", "build", ".flutter-plugins*"),
        )
        rc_pub, out_pub, err_pub, ms_pub = run_step(
            [str(flutter_bin), "pub", "get", "--offline"], work_golden
        )
        pub_ok = rc_pub == 0

        rc_an, out_an, err_an, ms_an = run_step(
            [str(dart_bin), "analyze", "--fatal-infos"], work_golden
        )
        an_ok = pub_ok and rc_an == 0 and ("No issues found!" in out_an or "0 issues" in out_an)
        print(
            f"[{'PASS' if an_ok else 'FAIL'}] G4-P01 (dart-analyze) dart analyze --fatal-infos ({ms_an:.1f}ms) | "
            f"pub_rc={rc_pub}, rc={rc_an}"
        )

        rc_ft, out_ft, err_ft, ms_ft = run_step(
            [str(flutter_bin), "test", "--no-pub", "--reporter", "expanded"],
            work_golden,
            timeout_s=240.0,
            env_extra={"BOTFLOW_GOLDEN_PRESENCE_PATH": str(vectors_json)},
        )
        ft_stats = parse_flutter_expanded(out_ft)
        ft_ok = (
            pub_ok
            and rc_ft == 0
            and ft_stats["failed"] == 0
            and ft_stats["passed"] == EXPECTED_GOLDEN_TESTS
            and not ft_stats["inline_fallback"]
            and ft_stats["vector_source"] in ("env", "repo")
            and len(missing_req) == 0
        )
        print(
            f"[{'PASS' if ft_ok else 'FAIL'}] G4-P02 (flutter-test) flutter test --no-pub --reporter expanded ({ms_ft:.1f}ms) | "
            f"rc={rc_ft}, passed={ft_stats['passed']}/{EXPECTED_GOLDEN_TESTS}, failed={ft_stats['failed']}, "
            f"source={ft_stats['vector_source']}, inline_fallback={ft_stats['inline_fallback']}, missing_files={missing_req}"
        )

    overall_ok = pub_ok and an_ok and ft_ok and len(missing_req) == 0
    overall_status = "PASS" if overall_ok else "FAIL"
    cases = [
        {
            "case_id": "G4-P01",
            "category": "dart-analyze",
            "title": "dart analyze --fatal-infos on dart_presence_golden (0 issues)",
            "status": "PASS" if an_ok else "FAIL",
            "passed": an_ok,
            "blocked": False,
            "duration_ms": round(ms_an, 2),
            "detail": (
                out_an.strip().splitlines()[-1]
                if out_an.strip()
                else (err_pub or err_an or out_pub).strip()[:200]
            ),
        },
        {
            "case_id": "G4-P02",
            "category": "flutter-test",
            "title": "flutter test --no-pub --reporter expanded (unfiltered 21/21 golden vectors, inline_fallback=false)",
            "status": "PASS" if ft_ok else "FAIL",
            "passed": ft_ok,
            "blocked": False,
            "duration_ms": round(ms_ft, 2),
            "detail": (
                f"passed={ft_stats['passed']}/{EXPECTED_GOLDEN_TESTS}, failed={ft_stats['failed']}, "
                f"source={ft_stats['vector_source']}, inline_fallback={ft_stats['inline_fallback']}, "
                f"test_files={len(present_files)}, missing_req={missing_req}"
            ),
        },
    ]

    payload = {
        "stage": "Entry 2 Stage 1 — Option 2A Dart Presence Golden Contract Runner (NOT Stage 2 physical device sign-off)",
        "generated_at_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "status": overall_status,
        "golden_dir": str(golden_dir),
        "vectors_json": str(vectors_json),
        "dart_bin": str(dart_bin),
        "flutter_bin": str(flutter_bin),
        "present_test_files": present_files,
        "missing_required_test_files": missing_req,
        "retired_legacy_flutter_tests": retired_entries,
        "retirement_ledger": RETIREMENT_LEDGER_META,
        "summary": {
            "status": overall_status,
            "total": len(cases),
            "passed": sum(1 for c in cases if c["passed"]),
            "failed": sum(1 for c in cases if not c["passed"]),
            "blocked": 0,
            "flutter_tests_passed": ft_stats["passed"],
            "flutter_tests_failed": ft_stats["failed"],
            "retired_tests_count": len(retired_entries),
            "retired_tests_passed_credit": 0,
            "total_duration_ms": round(ms_pub + ms_an + ms_ft, 2),
        },
        "flutter_test_details": ft_stats,
        "cases": cases,
    }
    args.out_json.parent.mkdir(parents=True, exist_ok=True)
    args.out_json.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    print(
        f"\n[entry2-stage1-portable] {overall_status} "
        f"(analyze={'OK' if an_ok else 'FAIL'}, golden_tests={ft_stats['passed']}/{ft_stats['total']}, "
        f"retired_legacy_flutter_tests={len(retired_entries)} with passed_credit=0)"
    )
    print(f"[entry2-stage1-portable] json: {args.out_json}")
    return EXIT_PASS if overall_ok else EXIT_FAIL


if __name__ == "__main__":
    sys.exit(main())
