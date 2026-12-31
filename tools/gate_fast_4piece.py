#!/usr/bin/env python3
"""
BF-710 Fast 4-Piece Hard Gate Orchestrator (3 Non-Circular Modes).

Modes:
  - precommit  (<= 8s):  Gate 3 Static (Emoji / file:// / stubs / BOM) + Gate 4 Golden Contract (C11/TS/Dart)
  - prepush-rc (~18-25s): Gate 1 (NO-GC 30-round Tab Memory) || Gate 2 (Follower 15s Idle Storm)
                          || Gate 3 Static + Fail-Closed Secret Scanner (S1223-151329 Option A)
                          || Gate 4 Golden Contract (C11/TS/Dart)
  - post-stage (~2s):    Gate 3 Stage-2 Binary & Manifest checks (UTF-8 BOM-free release-manifest.json,
                         --expected-sha match, SHA-256 sums, PE RT_GROUP_ICON/RT_ICON match on Win)

Outputs structured JSON summary:
  { mode, elapsed_sec, gates: { g1, g2, g3, g4 }, overall: "PASS"|"READY"|"FAIL" }
Exits 0 ONLY when every enabled gate passes (or when --allow-self-check-ready is set and overall=="READY").
NEVER silently passes when any native Gate 4 runner (C11/TS/Dart) is missing or fails, and NEVER overwrites
Gate 1/2 self-check status=="READY" to "PASS".
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple


REQUIRED_GOLDEN_INPUT_KEYS = (
    "presence_state",
    "paused",
    "active_turn_id",
    "boot_resume_breaker",
    "open_decisions_count",
    "active_tasks",
    "historical_tasks",
    "device_can_run_bot",
    "device_online",
)

REQUIRED_GOLDEN_EXPECTED_KEYS = (
    "ui_status_badge",
    "device_visible",
    "device_greyed",
)

TS_GOLDEN_REL = "packages/ui/src/__tests__/golden_presence_contract.test.ts"
TS_GOLDEN_CORE_REL = "packages/core/__tests__/golden_presence_contract.test.ts"
DART_GOLDEN_REL = "test/contracts/dart_presence_golden/test/golden_presence_contract_test.dart"


def _run_subprocess(
    cmd: List[str],
    cwd: Path,
    timeout: int = 120,
    env: Optional[Dict[str, str]] = None,
) -> Tuple[int, str, str]:
    try:
        cp = subprocess.run(
            cmd,
            cwd=str(cwd),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        return cp.returncode, (cp.stdout or "").strip(), (cp.stderr or "").strip()
    except subprocess.TimeoutExpired:
        return 124, "", f"timeout after {timeout}s"
    except OSError as exc:
        return 127, "", f"exec error: {exc}"


def _run_gate3(
    repo: Path,
    mode: str,
    artifact_dir: Optional[str],
    expected_sha: Optional[str],
    target_os: Optional[str],
) -> Dict[str, Any]:
    scanner = repo / "tools" / "verify" / "gate3_artifact_redlines.py"
    if not scanner.is_file():
        return {
            "status": "FAIL",
            "reason": f"FAIL_CLOSED: missing scanner {scanner}",
        }
    cmd = [sys.executable, str(scanner), "--repo", str(repo), "--mode", mode, "--json"]
    if mode == "post-stage":
        if artifact_dir:
            cmd.extend(["--artifact-dir", artifact_dir])
        if expected_sha:
            cmd.extend(["--expected-sha", expected_sha])
        if target_os:
            cmd.extend(["--os", target_os])
    rc, out, err = _run_subprocess(cmd, repo, timeout=60)
    parsed: Dict[str, Any] = {}
    if out:
        try:
            parsed = json.loads(out)
        except json.JSONDecodeError:
            parsed = {"raw_stdout": out[:500]}
    if rc != 0:
        parsed["status"] = "FAIL"
        parsed["exit_code"] = rc
        if err:
            parsed["stderr"] = err[:500]
        return parsed
    parsed["status"] = "PASS"
    parsed["exit_code"] = 0
    return parsed


def _eval_golden_vector(inp: Dict[str, Any]) -> Tuple[str, bool, bool]:
    state = str(inp["presence_state"])
    paused = bool(inp["paused"])
    active_turn_id = int(inp["active_turn_id"])
    breaker = bool(inp["boot_resume_breaker"])
    open_decisions = int(inp["open_decisions_count"])
    can_run = bool(inp["device_can_run_bot"])
    online = bool(inp["device_online"])

    eff = state
    if paused or eff == "PAUSED":
        badge = "paused"
    else:
        if breaker and active_turn_id <= 0 and eff in ("STREAMING", "STARTING", "THINKING", "TOOL_CALLING"):
            eff = "IDLE"
        if eff == "ERROR":
            badge = "error"
        elif eff == "OFFLINE":
            badge = "offline"
        elif eff == "WAITING_USER":
            badge = "waiting"
        elif eff in ("QUEUED", "STARTING", "THINKING"):
            badge = "thinking"
        elif eff in ("STREAMING", "TOOL_CALLING", "CANCELLING"):
            badge = "busy"
        elif open_decisions > 0:
            badge = "waiting"
        else:
            badge = "idle"
    return badge, can_run, (can_run and not online)


def _find_c11_golden_bin(repo: Path, c_runner_bin: Optional[str]) -> Optional[Path]:
    cand_bins: List[Path] = []
    if c_runner_bin:
        cand_bins.append(Path(c_runner_bin))
    env_bin = os.environ.get("BOTFLOW_C_GOLDEN_BIN", "").strip()
    if env_bin:
        cand_bins.append(Path(env_bin))
    for rel in (
        "build/test/test_golden_presence_contract",
        "build/test/test_golden_presence_contract.exe",
        "build/Debug/test/test_golden_presence_contract.exe",
        "build/Release/test/test_golden_presence_contract.exe",
        "build/win-x64-release/test/test_golden_presence_contract.exe",
        "build/mac-arm64-release/test/test_golden_presence_contract",
    ):
        cand_bins.append(repo / rel)
    for b in cand_bins:
        if b.is_file() and os.access(b, os.X_OK):
            return b.resolve()
    return None


def _run_c11_golden(repo: Path, vec_path: Path, c_runner_bin: Optional[str]) -> Tuple[str, Optional[str], Optional[str]]:
    bin_path = _find_c11_golden_bin(repo, c_runner_bin)
    if bin_path is None:
        return (
            "MISSING",
            None,
            "FAIL_CLOSED: c11_runner missing (test_golden_presence_contract not found; pass --c-golden-bin or BOTFLOW_C_GOLDEN_BIN)",
        )
    rc, out, err = _run_subprocess([str(bin_path), str(vec_path)], repo, timeout=60)
    if rc != 0:
        detail = (err or out or "non-zero exit")[:400]
        return "FAIL", str(bin_path), f"c11_runner failed (rc={rc}): {detail}"
    return "PASS", str(bin_path), None


def _run_ts_golden(repo: Path) -> Tuple[str, str, Optional[str]]:
    ui_dir = repo / "packages" / "ui"
    ts_test = repo / TS_GOLDEN_REL
    vitest_arg = "src/__tests__/golden_presence_contract.test.ts"
    if not ts_test.is_file() and (repo / TS_GOLDEN_CORE_REL).is_file():
        ts_test = repo / TS_GOLDEN_CORE_REL
        vitest_arg = "../core/__tests__/golden_presence_contract.test.ts"
    if not ui_dir.is_dir() or not ts_test.is_file():
        return "MISSING", str(ts_test), f"FAIL_CLOSED: ts_runner test missing ({ts_test})"
    pnpm_bin = shutil.which("pnpm") or shutil.which("pnpm.cmd")
    if not pnpm_bin:
        return "MISSING", str(ts_test), "FAIL_CLOSED: ts_runner missing pnpm executable on PATH"
    cmd = [
        pnpm_bin,
        "--dir",
        str(ui_dir),
        "exec",
        "vitest",
        "run",
        vitest_arg,
    ]
    rc, out, err = _run_subprocess(cmd, repo, timeout=90)
    if rc != 0:
        detail = (err or out or "non-zero exit")[:400]
        return "FAIL", str(ts_test), f"ts_runner failed (rc={rc}): {detail}"
    return "PASS", str(ts_test), None


def _run_dart_golden(repo: Path) -> Tuple[str, str, Optional[str]]:
    dart_pkg_dir = repo / "test" / "contracts" / "dart_presence_golden"
    dart_test = repo / DART_GOLDEN_REL
    if not dart_pkg_dir.is_dir() or not dart_test.is_file():
        return "MISSING", str(dart_test), f"FAIL_CLOSED: dart_runner test missing ({dart_test})"
    flutter_bin = shutil.which("flutter") or shutil.which("flutter.bat")
    if not flutter_bin:
        return "MISSING", str(dart_test), "FAIL_CLOSED: dart_runner missing flutter executable on PATH"
    cmd = [flutter_bin, "test", "--no-pub", "test/golden_presence_contract_test.dart"]
    # Strip git-hook GIT_* env vars so Flutter SDK inspects its own git repo instead of BOTFLOW's worktree.
    clean_env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    rc, out, err = _run_subprocess(cmd, dart_pkg_dir, timeout=120, env=clean_env)
    if rc != 0:
        detail = (err or out or "non-zero exit")[:400]
        return "FAIL", str(dart_test), f"dart_runner failed (rc={rc}): {detail}"
    return "PASS", str(dart_test), None


def _run_gate4(repo: Path, c_runner_bin: Optional[str] = None) -> Dict[str, Any]:
    vec_path = repo / "schema" / "golden" / "presence_status_vectors.json"
    if not vec_path.is_file():
        return {
            "status": "FAIL",
            "c11_runner": "MISSING",
            "ts_runner": "MISSING",
            "dart_runner": "MISSING",
            "reason": f"missing golden vector file: {vec_path}",
            "errors": [f"missing golden vector file: {vec_path}"],
        }
    raw = vec_path.read_bytes()
    if raw.startswith(b"\xef\xbb\xbf"):
        return {
            "status": "FAIL",
            "c11_runner": "SKIPPED_SCHEMA_ERR",
            "ts_runner": "SKIPPED_SCHEMA_ERR",
            "dart_runner": "SKIPPED_SCHEMA_ERR",
            "reason": "presence_status_vectors.json contains UTF-8 BOM",
            "errors": ["presence_status_vectors.json contains UTF-8 BOM"],
        }
    try:
        doc = json.loads(raw.decode("utf-8"))
    except Exception as exc:
        return {
            "status": "FAIL",
            "c11_runner": "SKIPPED_SCHEMA_ERR",
            "ts_runner": "SKIPPED_SCHEMA_ERR",
            "dart_runner": "SKIPPED_SCHEMA_ERR",
            "reason": f"invalid golden JSON: {exc}",
            "errors": [f"invalid golden JSON: {exc}"],
        }

    if doc.get("schema_version") != 1:
        msg = f"unexpected schema_version={doc.get('schema_version')}"
        return {"status": "FAIL", "reason": msg, "errors": [msg]}
    vectors = doc.get("vectors")
    if not isinstance(vectors, list) or len(vectors) < 16:
        msg = f"expected >=16 golden vectors, got {len(vectors) if isinstance(vectors, list) else 0}"
        return {"status": "FAIL", "reason": msg, "errors": [msg]}

    errors: List[str] = []
    for idx, vec in enumerate(vectors):
        vid = vec.get("id", f"index_{idx}")
        inp = vec.get("input", {})
        exp = vec.get("expected", {})
        vec_errs: List[str] = []
        for k in REQUIRED_GOLDEN_INPUT_KEYS:
            if k not in inp:
                vec_errs.append(f"{vid}: missing input.{k}")
        for k in REQUIRED_GOLDEN_EXPECTED_KEYS:
            if k not in exp:
                vec_errs.append(f"{vid}: missing expected.{k}")
        if vec_errs:
            errors.extend(vec_errs)
            continue
        badge, vis, grey = _eval_golden_vector(inp)
        if badge != exp["ui_status_badge"]:
            errors.append(f"{vid}: ui_status_badge got={badge} expected={exp['ui_status_badge']}")
        if vis != exp["device_visible"]:
            errors.append(f"{vid}: device_visible got={vis} expected={exp['device_visible']}")
        if grey != exp["device_greyed"]:
            errors.append(f"{vid}: device_greyed got={grey} expected={exp['device_greyed']}")

    # Fail-closed execution of ALL 3 native contract runners (C11, TS, Dart)
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        f_c11 = pool.submit(_run_c11_golden, repo, vec_path, c_runner_bin)
        f_ts = pool.submit(_run_ts_golden, repo)
        f_dart = pool.submit(_run_dart_golden, repo)
        c11_status, c11_bin_used, c11_err = f_c11.result()
        ts_status, ts_test_path, ts_err = f_ts.result()
        dart_status, dart_test_path, dart_err = f_dart.result()

    for err_msg in (c11_err, ts_err, dart_err):
        if err_msg:
            errors.append(err_msg)

    all_native_pass = (
        c11_status == "PASS" and ts_status == "PASS" and dart_status == "PASS"
    )
    return {
        "status": "PASS" if (not errors and all_native_pass) else "FAIL",
        "vector_count": len(vectors),
        "c11_runner": c11_status,
        "ts_runner": ts_status,
        "dart_runner": dart_status,
        "runners": {
            "c11": {"status": c11_status, "bin": c11_bin_used},
            "ts": {"status": ts_status, "test": ts_test_path},
            "dart": {"status": dart_status, "test": dart_test_path},
        },
        "errors": errors,
    }


def _run_node_gate(repo: Path, script_rel: str, extra_args: List[str], timeout: int) -> Dict[str, Any]:
    script = repo / script_rel
    if not script.is_file():
        return {"status": "FAIL", "reason": f"FAIL_CLOSED: missing {script}"}
    cmd = ["node", str(script), "--json", *extra_args]
    rc, out, err = _run_subprocess(cmd, repo, timeout=timeout)
    parsed: Dict[str, Any] = {}
    if out:
        last_line = out.splitlines()[-1]
        try:
            parsed = json.loads(out)
        except json.JSONDecodeError:
            try:
                parsed = json.loads(last_line)
            except json.JSONDecodeError:
                parsed = {"raw_stdout": out[:400]}
    raw_status = str(parsed.get("status", "")).upper()
    if rc == 0:
        if raw_status == "READY":
            # NEVER overwrite self-check READY to PASS!
            parsed["status"] = "READY"
        elif raw_status == "PASS":
            parsed["status"] = "PASS"
        else:
            parsed["status"] = "FAIL"
            parsed["reason"] = f"FAIL_CLOSED: unexpected gate status={parsed.get('status')!r} on rc=0"
    elif rc == 3 and raw_status == "BLOCKED":
        parsed["status"] = "BLOCKED"
    else:
        parsed["status"] = "FAIL"
        parsed["exit_code"] = rc
        if err:
            parsed["stderr"] = err[:400]
    return parsed


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="BF-710 Fast 4-Piece Hard Gate")
    ap.add_argument("--repo", default=".", help="Repository root")
    ap.add_argument("--mode", choices=("precommit", "prepush-rc", "post-stage"), required=True)
    ap.add_argument("--artifact-dir", default=None)
    ap.add_argument("--expected-sha", default=None)
    ap.add_argument("--os", dest="target_os", choices=("mac", "win", "linux", "ios", "android"), default=None)
    ap.add_argument("--c-golden-bin", default=None, help="Optional path to test_golden_presence_contract binary")
    ap.add_argument(
        "--skip-live-electron",
        action="store_true",
        help="Run Gate 1/2 self-check contract only (g1/g2 report READY, NEVER PASS; non-dry-run Lock 3 rejects READY)",
    )
    ap.add_argument(
        "--allow-self-check-ready",
        action="store_true",
        help="Exit 0 when overall==READY (explicit unit-test / dry-run acknowledgement only)",
    )
    args = ap.parse_args(argv)

    t0 = time.monotonic()
    repo = Path(args.repo).resolve()
    gates: Dict[str, Any] = {
        "g1": {"status": "SKIPPED_BY_MODE"},
        "g2": {"status": "SKIPPED_BY_MODE"},
        "g3": {"status": "SKIPPED_BY_MODE"},
        "g4": {"status": "SKIPPED_BY_MODE"},
    }

    if args.mode == "precommit":
        gates["g3"] = _run_gate3(repo, "precommit", None, None, None)
        gates["g4"] = _run_gate4(repo, args.c_golden_bin)
    elif args.mode == "prepush-rc":
        g1_args = ["--self-check"] if args.skip_live_electron else ["--repo-root", str(repo)]
        g2_args = ["--self-check"] if args.skip_live_electron else ["--repo-root", str(repo)]
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            f_g1 = pool.submit(_run_node_gate, repo, "tools/verify/gate1_tab_memory.mjs", g1_args, 150)
            f_g2 = pool.submit(_run_node_gate, repo, "tools/verify/gate2_follower_idle_storm.mjs", g2_args, 150)
            f_g3 = pool.submit(_run_gate3, repo, "prepush-rc", None, None, None)
            f_g4 = pool.submit(_run_gate4, repo, args.c_golden_bin)
            gates["g1"] = f_g1.result()
            gates["g2"] = f_g2.result()
            gates["g3"] = f_g3.result()
            gates["g4"] = f_g4.result()
    elif args.mode == "post-stage":
        gates["g3"] = _run_gate3(repo, "post-stage", args.artifact_dir, args.expected_sha, args.target_os)

    enabled = [v for v in gates.values() if v.get("status") != "SKIPPED_BY_MODE"]
    statuses = [str(v.get("status", "")).upper() for v in enabled]
    if not enabled or any(st not in ("PASS", "READY") for st in statuses):
        overall = "FAIL"
        exit_rc = 1
    elif all(st == "PASS" for st in statuses):
        overall = "PASS"
        exit_rc = 0
    else:
        overall = "READY"
        exit_rc = 0 if args.allow_self_check_ready else 2

    elapsed = round(time.monotonic() - t0, 3)
    summary = {
        "mode": args.mode,
        "elapsed_sec": elapsed,
        "gates": gates,
        "overall": overall,
    }
    print(json.dumps(summary, indent=2, ensure_ascii=False))
    return exit_rc


if __name__ == "__main__":
    raise SystemExit(main())
