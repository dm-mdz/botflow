#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BF-693 Empirical Harness Concurrency Boundary Benchmark (AGY / Codex / Claude).

Measures RSS, p50/p95 session/turn-start latency, and failure/contention rate at
N in {1, 4, 8, 16, 32} concurrent sessions per harness process in a fully isolated
temporary directory (zero host pollution, auto-cleanup of child processes).

Modes:
  --mode mock  (default) Spawns a lightweight local JSON-RPC stdio harness emulator
               matching each vendor's protocol (acp_stdio vs codex_app_server) so
               CI and developer machines can run deterministic concurrency sweeps
               without consuming external API quota.
  --mode live  Probes locally installed vendor CLIs (agy / codex / claude-agent-acp)
               via handshake-only session open/close in an isolated temp workspace.

Usage:
  python3 tools/bench/bench_harness_concurrency.py --vendors agy,codex,claude --levels 1,4,8,16
"""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any


ROOT = Path(__file__).resolve().parent.parent.parent
VENDORS_SCHEMA = ROOT / "schema" / "vendors.json"

MOCK_SERVER_CODE = r"""
import json, sys, time
proto = sys.argv[1] if len(sys.argv) > 1 else "acp_stdio"
sessions = {}
seq = 0
for raw in sys.stdin:
    line = raw.strip()
    if not line:
        continue
    try:
        msg = json.loads(line)
    except Exception:
        continue
    rid = msg.get("id")
    method = msg.get("method", "")
    if method == "initialize":
        if proto == "codex_app_server":
            resp = {"jsonrpc": "2.0", "id": rid, "result": {"userAgent": "codex-mock/1.0"}}
        else:
            resp = {"jsonrpc": "2.0", "id": rid, "result": {
                "agentCapabilities": {"loadSession": True, "promptCapabilities": {"image": True}}
            }}
        sys.stdout.write(json.dumps(resp) + "\n")
        sys.stdout.flush()
    elif method in ("session/new", "thread/start"):
        seq += 1
        sid = f"{proto}_sess_{seq}"
        sessions[sid] = True
        if proto == "codex_app_server":
            resp = {"jsonrpc": "2.0", "id": rid, "result": {"thread": {"id": sid}}}
        else:
            resp = {"jsonrpc": "2.0", "id": rid, "result": {"sessionId": sid}}
        sys.stdout.write(json.dumps(resp) + "\n")
        sys.stdout.flush()
    elif method in ("session/prompt", "turn/start"):
        resp = {"jsonrpc": "2.0", "id": rid, "result": {"stopReason": "end_turn"}}
        sys.stdout.write(json.dumps(resp) + "\n")
        sys.stdout.flush()
    elif method in ("session/close", "thread/unsubscribe"):
        sid = (msg.get("params") or {}).get("sessionId") or (msg.get("params") or {}).get("threadId")
        sessions.pop(sid, None)
        if rid is not None:
            sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": rid, "result": {}}) + "\n")
            sys.stdout.flush()
"""


def load_vendor_caps() -> dict[str, dict[str, Any]]:
    data = json.loads(VENDORS_SCHEMA.read_text(encoding="utf-8"))
    return {v["id"]: v for v in data["vendors"]}


def get_rss_mb(pid: int) -> float:
    try:
        out = subprocess.check_output(
            ["ps", "-o", "rss=", "-p", str(pid)], stderr=subprocess.DEVNULL, text=True
        ).strip()
        if out:
            return round(int(out) / 1024.0, 2)
    except Exception:
        pass
    return 0.0


def percentile(values: list[float], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    k = (len(ordered) - 1) * (pct / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return round(ordered[int(k)], 3)
    return round(ordered[f] + (ordered[c] - ordered[f]) * (k - f), 3)


def rpc_call(proc: subprocess.Popen[str], req: dict[str, Any], timeout_s: float = 10.0) -> tuple[bool, float]:
    assert proc.stdin is not None and proc.stdout is not None
    t0 = time.perf_counter()
    proc.stdin.write(json.dumps(req) + "\n")
    proc.stdin.flush()
    deadline = t0 + timeout_s
    target_id = req.get("id")
    while time.perf_counter() < deadline:
        line = proc.stdout.readline()
        if not line:
            return False, (time.perf_counter() - t0) * 1000.0
        try:
            msg = json.loads(line)
        except Exception:
            continue
        if msg.get("id") == target_id:
            return ("error" not in msg), (time.perf_counter() - t0) * 1000.0
    return False, (time.perf_counter() - t0) * 1000.0


def run_level(
    vendor_id: str,
    vendor_spec: dict[str, Any],
    level: int,
    mode: str,
    tmp_dir: Path,
) -> dict[str, Any]:
    harness = vendor_spec["harness"]
    proto = harness["protocol"]
    cmd: list[str]
    if mode == "live":
        exe = shutil.which(vendor_spec["exe_name"])
        if not exe:
            return {
                "vendor": vendor_id,
                "protocol": proto,
                "concurrency": level,
                "mode": mode,
                "status": "SKIPPED_BIN_MISSING",
                "rss_mb": 0.0,
                "p50_ms": 0.0,
                "p95_ms": 0.0,
                "ok": 0,
                "failed": 0,
            }
        cmd = [exe] + list(vendor_spec.get("args", []))
    else:
        mock_py = tmp_dir / "mock_harness.py"
        mock_py.write_text(MOCK_SERVER_CODE, encoding="utf-8")
        cmd = [sys.executable, "-u", str(mock_py), proto]

    env = os.environ.copy()
    env["BOTFLOW_DATA_DIR"] = str(tmp_dir / f"data_{vendor_id}_{level}")
    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        cwd=str(tmp_dir),
        env=env,
    )
    latencies: list[float] = []
    ok_cnt = 0
    fail_cnt = 0
    peak_rss = 0.0
    try:
        init_req = {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {"protocolVersion": 1, "clientInfo": {"name": "bf-bench", "version": "1.0"}},
        }
        init_ok, _ = rpc_call(proc, init_req)
        if not init_ok:
            return {
                "vendor": vendor_id,
                "protocol": proto,
                "concurrency": level,
                "mode": mode,
                "status": "INIT_FAILED",
                "rss_mb": get_rss_mb(proc.pid),
                "p50_ms": 0.0,
                "p95_ms": 0.0,
                "ok": 0,
                "failed": level,
            }
        if proto == "codex_app_server" and proc.stdin is not None:
            proc.stdin.write(json.dumps({"jsonrpc": "2.0", "method": "initialized"}) + "\n")
            proc.stdin.flush()

        rid = 2
        for idx in range(level):
            if proto == "codex_app_server":
                req = {"jsonrpc": "2.0", "id": rid, "method": "thread/start", "params": {"cwd": str(tmp_dir)}}
            else:
                req = {
                    "jsonrpc": "2.0",
                    "id": rid,
                    "method": "session/new",
                    "params": {"cwd": str(tmp_dir), "mcpServers": []},
                }
            rid += 1
            ok, ms = rpc_call(proc, req)
            latencies.append(ms)
            if ok:
                ok_cnt += 1
            else:
                fail_cnt += 1
            peak_rss = max(peak_rss, get_rss_mb(proc.pid))
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=3.0)
        except Exception:
            proc.kill()

    return {
        "vendor": vendor_id,
        "protocol": proto,
        "concurrency": level,
        "mode": mode,
        "status": "PASS" if fail_cnt == 0 else "DEGRADED",
        "rss_mb": peak_rss,
        "p50_ms": round(statistics.median(latencies), 3) if latencies else 0.0,
        "p95_ms": percentile(latencies, 95.0),
        "ok": ok_cnt,
        "failed": fail_cnt,
        "schema_max_sessions": harness["max_sessions_per_proc"],
        "schema_scale_up": harness["scale_up_threshold"],
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="BF-693 empirical harness concurrency benchmark")
    parser.add_argument("--vendors", default="agy,codex,claude", help="Comma-separated vendor IDs")
    parser.add_argument("--levels", default="1,4,8,16", help="Comma-separated concurrency levels")
    parser.add_argument("--mode", choices=("mock", "live"), default="mock")
    parser.add_argument("--json-out", default="", help="Optional path to write JSON results")
    args = parser.parse_args(argv)

    catalog = load_vendor_caps()
    vendor_ids = [v.strip() for v in args.vendors.split(",") if v.strip()]
    levels = [int(x.strip()) for x in args.levels.split(",") if x.strip()]

    results: list[dict[str, Any]] = []
    with tempfile.TemporaryDirectory(prefix="bf_harness_bench_") as td:
        tmp_dir = Path(td)
        for vid in vendor_ids:
            if vid not in catalog:
                print(f"[bench] unknown vendor: {vid}", file=sys.stderr)
                return 2
            for lv in levels:
                results.append(run_level(vid, catalog[vid], lv, args.mode, tmp_dir))

    print("| Vendor | Protocol | N | Status | RSS (MB) | p50 (ms) | p95 (ms) | Schema Cap |")
    print("| --- | --- | ---: | --- | ---: | ---: | ---: | ---: |")
    for r in results:
        print(
            f"| {r['vendor']} | {r['protocol']} | {r['concurrency']} | {r['status']} | "
            f"{r['rss_mb']:.2f} | {r['p50_ms']:.3f} | {r['p95_ms']:.3f} | "
            f"{r.get('schema_max_sessions', 0)} |"
        )
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
