#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow Phase 3 — Entry 1 Full Live-Process CLI Regression Suite (`botflow-cli --json`).

Covers 05 §4.3-4.4 & 09 Entry 1 T6 acceptance gates against real `botflow-core`
and `botflow-cli` binaries using only Python 3 standard library:
  - Suite A: No-token local IPC live daemon across all 16 CLI command groups,
    manager-bot protection, conv_seq monotonicity + client_msg_id idempotency,
    0x04 sensitive vault + plaintext argv interception, multi-node cluster
    switch-exec-device (green harness / grey no-harness -209021 / offline -209007 /
    tablet role_tier=1) & managed-devices, proxy --port subcommand isolation,
    semantic exit codes (0/2/4/5/6/8), and graceful shutdown with leaked_bytes=0.
  - Suite B: Auth-enabled live daemon (`--auth-token-env BF_TEST_TOKEN`) verifying
    unauthenticated / wrong-token rejection (exit 3), authenticated dm.hello
    handshake, sensitive vault write, and clean shutdown with leaked_bytes=0.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
DEFAULT_REPORT_JSON = REPO_ROOT / "test" / "reports" / "w2_entry1_cli_report.json"
DEFAULT_REPORT_MD = REPO_ROOT / "test" / "reports" / "w2_entry1_cli_report.md"


@dataclass
class CaseResult:
    suite: str
    case_id: str
    group: str
    title: str
    passed: bool
    exit_code: int
    expected_exit: str
    duration_ms: float
    detail: str
    cmd_display: str = ""
    error_code: int | None = None

    def to_dict(self) -> dict[str, Any]:
        return {
            "suite": self.suite,
            "case_id": self.case_id,
            "group": self.group,
            "title": self.title,
            "passed": self.passed,
            "exit_code": self.exit_code,
            "expected_exit": self.expected_exit,
            "duration_ms": round(self.duration_ms, 2),
            "error_code": self.error_code,
            "cmd": self.cmd_display,
            "detail": self.detail,
        }


@dataclass
class DaemonRunInfo:
    label: str
    pid: int
    exit_code: int | None = None
    leaked_bytes: int | None = None
    ready_line: str = ""
    stopped_line: str = ""
    stderr_lines: list[str] = field(default_factory=list)


class LiveCoreDaemon:
    """Manages a real botflow-core --headless daemon with guaranteed cleanup."""

    def __init__(
        self,
        core_bin: Path,
        data_dir: Path,
        ipc_path: Path,
        device_id: str,
        role_tier: int = 30,
        auth_token_env: str | None = None,
        auth_token_val: str | None = None,
        label: str = "core",
    ) -> None:
        self.core_bin = core_bin
        self.data_dir = data_dir
        self.ipc_path = ipc_path
        self.device_id = device_id
        self.role_tier = role_tier
        self.auth_token_env = auth_token_env
        self.auth_token_val = auth_token_val
        self.label = label
        self.proc: subprocess.Popen[str] | None = None
        self.info: DaemonRunInfo | None = None
        self._stderr_lines: list[str] = []
        self._ready_ev = threading.Event()
        self._reader_thread: threading.Thread | None = None

    def start(self, timeout_s: float = 10.0) -> DaemonRunInfo:
        is_win_pipe = str(self.ipc_path).startswith("\\\\.\\pipe\\")
        if (not is_win_pipe) and self.ipc_path.exists():
            self.ipc_path.unlink()
        cmd = [
            str(self.core_bin),
            "--headless",
            "--data-dir",
            str(self.data_dir),
            "--ipc",
            str(self.ipc_path),
            "--role-tier",
            str(self.role_tier),
            "--device-id",
            self.device_id,
        ]
        env = os.environ.copy()
        if self.auth_token_env and self.auth_token_val is not None:
            cmd.extend(["--auth-token-env", self.auth_token_env])
            env[self.auth_token_env] = self.auth_token_val

        self.proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        self.info = DaemonRunInfo(label=self.label, pid=self.proc.pid)

        def _pump_stderr() -> None:
            assert self.proc is not None and self.proc.stderr is not None
            for raw in self.proc.stderr:
                line = raw.rstrip("\r\n")
                self._stderr_lines.append(line)
                if "[botflow-core] ready" in line:
                    assert self.info is not None
                    self.info.ready_line = line
                    self._ready_ev.set()
                if "[botflow-core] stopped" in line:
                    assert self.info is not None
                    self.info.stopped_line = line
                    m = re.search(r"leaked_bytes=(\d+)", line)
                    if m:
                        self.info.leaked_bytes = int(m.group(1))

        self._reader_thread = threading.Thread(target=_pump_stderr, daemon=True)
        self._reader_thread.start()

        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if self._ready_ev.is_set() and (is_win_pipe or self.ipc_path.exists()):
                return self.info
            if self.proc.poll() is not None:
                break
            time.sleep(0.02)

        stderr_dump = "\n".join(self._stderr_lines[-20:])
        self.force_cleanup()
        raise RuntimeError(
            f"botflow-core ({self.label}) failed to become ready within {timeout_s}s.\n"
            f"stderr:\n{stderr_dump}"
        )

    def wait_exit(self, timeout_s: float = 8.0) -> DaemonRunInfo:
        assert self.proc is not None and self.info is not None
        try:
            rc = self.proc.wait(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            self.force_cleanup()
            raise RuntimeError(f"botflow-core ({self.label}, pid={self.proc.pid}) did not exit in {timeout_s}s")
        if self._reader_thread is not None:
            self._reader_thread.join(timeout=2.0)
        self.info.exit_code = rc
        self.info.stderr_lines = list(self._stderr_lines)
        return self.info

    def is_alive(self) -> bool:
        return self.proc is not None and self.proc.poll() is None

    def force_cleanup(self) -> None:
        if self.proc is not None and self.proc.poll() is None:
            try:
                self.proc.send_signal(signal.SIGTERM)
                self.proc.wait(timeout=3.0)
            except Exception:
                try:
                    self.proc.kill()
                    self.proc.wait(timeout=2.0)
                except Exception:
                    pass
        if self._reader_thread is not None and self._reader_thread.is_alive():
            self._reader_thread.join(timeout=1.0)
        if self.info is not None:
            self.info.exit_code = self.proc.returncode if self.proc else None
            self.info.stderr_lines = list(self._stderr_lines)


def _pid_exists(pid: int) -> bool:
    if pid <= 0:
        return False
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        STILL_ACTIVE = 259
        ERROR_ACCESS_DENIED = 5
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        kernel32.OpenProcess.restype = wintypes.HANDLE
        kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        kernel32.GetExitCodeProcess.restype = wintypes.BOOL
        kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
        kernel32.CloseHandle.restype = wintypes.BOOL

        handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
        if not handle:
            return ctypes.get_last_error() == ERROR_ACCESS_DENIED
        try:
            exit_code = wintypes.DWORD(0)
            if not kernel32.GetExitCodeProcess(handle, ctypes.byref(exit_code)):
                return False
            return exit_code.value == STILL_ACTIVE
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return False


def run_cli(
    cli_bin: Path,
    args: list[str],
    *,
    ipc_path: Path | None = None,
    stdin_text: str | None = None,
    env_override: dict[str, str | None] | None = None,
    timeout_s: float = 15.0,
) -> tuple[int, dict[str, Any] | None, str, str, float, str]:
    cmd = [str(cli_bin)]
    if ipc_path is not None:
        cmd.extend(["--ipc", str(ipc_path)])
    if "--json" not in args:
        cmd.append("--json")
    cmd.extend(args)

    env = os.environ.copy()
    env.pop("BF_AUTH_TOKEN", None)
    if env_override:
        for k, v in env_override.items():
            if v is None:
                env.pop(k, None)
            else:
                env[k] = v

    t0 = time.monotonic()
    proc = subprocess.run(
        cmd,
        input=stdin_text,
        capture_output=True,
        text=True,
        env=env,
        timeout=timeout_s,
    )
    elapsed_ms = (time.monotonic() - t0) * 1000.0

    parsed: dict[str, Any] | None = None
    stdout_s = proc.stdout.strip()
    if stdout_s:
        try:
            parsed = json.loads(stdout_s)
        except json.JSONDecodeError:
            parsed = None

    disp_args = [a if a != str(ipc_path) else "<sock>" for a in cmd[1:]]
    cmd_disp = "botflow-cli " + " ".join(disp_args)
    return proc.returncode, parsed, proc.stdout, proc.stderr, elapsed_ms, cmd_disp


def seed_peer_nodes(db_path: Path) -> None:
    """Seed 4 realistic peer devices into dev_node for multi-node cluster tests."""
    now_ms = int(time.time() * 1000)
    green_harnesses = json.dumps(
        [
            {"vendor": "agy", "enabled": True, "status": "ok"},
            {"vendor": "claude", "enabled": True, "status": "ok"},
        ]
    )
    nodes = [
        (
            "dev_win_green",
            "Win11-Workstation",
            "windows",
            "desktop",
            20,
            0,
            1,
            3,
            "192.168.1.5:41688",
            "",
            green_harnesses,
            10,
            now_ms,
            now_ms,
        ),
        (
            "dev_office_grey",
            "Office-Win-Mini",
            "windows",
            "desktop",
            10,
            0,
            1,
            5,
            "192.168.1.9:41688",
            "",
            "[]",
            8,
            now_ms,
            now_ms,
        ),
        (
            "dev_mac_offline",
            "Mac-Offline",
            "macos",
            "desktop",
            20,
            0,
            0,
            0,
            "192.168.1.12:41688",
            "",
            green_harnesses,
            5,
            now_ms - 60000,
            now_ms,
        ),
        (
            "dev_ipad_ctrl",
            "iPad-Pro",
            "ipados",
            "tablet",
            1,
            0,
            1,
            8,
            "192.168.1.21:41688",
            "",
            "[]",
            0,
            now_ms,
            now_ms,
        ),
    ]
    conn = sqlite3.connect(str(db_path))
    try:
        conn.executemany(
            "INSERT OR REPLACE INTO dev_node ("
            "device_id, name, os, device_form_factor, role_tier, is_metered, "
            "online, rtt_ms, addr_lan, addr_tsnet, harnesses_json, "
            "last_sync_seq, last_seen_ms, updated_ms"
            ") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            nodes,
        )
        conn.commit()
    finally:
        conn.close()


class Entry1Runner:
    def __init__(self, core_bin: Path, cli_bin: Path) -> None:
        self.core_bin = core_bin
        self.cli_bin = cli_bin
        self.cases: list[CaseResult] = []
        self.daemon_runs: list[DaemonRunInfo] = []
        self.spawned_pids: list[int] = []

    def record(
        self,
        suite: str,
        case_id: str,
        group: str,
        title: str,
        passed: bool,
        exit_code: int,
        expected_exit: str,
        duration_ms: float,
        detail: str,
        cmd_display: str = "",
        error_code: int | None = None,
    ) -> None:
        res = CaseResult(
            suite=suite,
            case_id=case_id,
            group=group,
            title=title,
            passed=passed,
            exit_code=exit_code,
            expected_exit=expected_exit,
            duration_ms=duration_ms,
            detail=detail,
            cmd_display=cmd_display,
            error_code=error_code,
        )
        self.cases.append(res)
        tag = "PASS" if passed else "FAIL"
        print(f"[{tag}] {case_id} ({group}) {title} -> exit={exit_code} ({duration_ms:.1f}ms) | {detail}")

    def _err_code(self, parsed: dict[str, Any] | None) -> int | None:
        if isinstance(parsed, dict) and isinstance(parsed.get("error"), dict):
            code = parsed["error"].get("code")
            if isinstance(code, int):
                return code
        return None

    def _json_pure_ok(
        self, rc: int, parsed: dict[str, Any] | None, stdout: str
    ) -> tuple[bool, str]:
        if rc != 0:
            return False, f"expected exit 0, got {rc}; stdout={stdout.strip()[:200]}"
        if parsed is None:
            return False, f"stdout is not pure JSON: {stdout.strip()[:200]}"
        if parsed.get("ok") is not True:
            return False, f"JSON ok!=true: {parsed}"
        return True, "ok=true"

    def run_suite_a(self) -> None:
        tmp_dir = Path(tempfile.mkdtemp(prefix="bfe1a_", dir=tempfile.gettempdir()))
        data_dir = tmp_dir / "data"
        if os.name == "nt":
            sock1 = Path(rf"\\.\pipe\bfe1a1_{os.getpid()}")
            sock2 = Path(rf"\\.\pipe\bfe1a2_{os.getpid()}")
        else:
            sock1 = tmp_dir / "a1.sock"
            sock2 = tmp_dir / "a2.sock"
        work_dir = tmp_dir / "workspace"
        work_dir.mkdir(parents=True, exist_ok=True)

        daemon1: LiveCoreDaemon | None = None
        daemon2: LiveCoreDaemon | None = None
        try:
            # --- Phase A1: Clean daemon boot & core CRUD/workflow regression ---
            daemon1 = LiveCoreDaemon(
                self.core_bin,
                data_dir=data_dir,
                ipc_path=sock1,
                device_id="dev_headless_linux",
                role_tier=30,
                label="SuiteA-Phase1",
            )
            info1 = daemon1.start()
            self.spawned_pids.append(info1.pid)

            # A01: --version & --help pure JSON
            rc, p, out, _, ms, cmd = run_cli(self.cli_bin, ["--version", "--json"])
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                d = p["data"]
                ok = d.get("name") == "botflow-cli" and d.get("sensitive_flag") == 4
                msg = f"version={d.get('version')}, rpcs={d.get('rpc_count')}, sensitive_flag={d.get('sensitive_flag')}"
            self.record("A", "A01", "meta", "CLI --version --json envelope", ok, rc, "0", ms, msg, cmd)

            # A02: status & diag ping
            rc, p, out, _, ms, cmd = run_cli(self.cli_bin, ["status"], ipc_path=sock1)
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                d = p["data"]
                ok = d.get("local_device_id") == "dev_headless_linux" and d.get("role") == "PRIMARY"
                msg = f"role={d.get('role')}, device={d.get('local_device_id')}, epoch={d.get('cluster_epoch')}"
            self.record("A", "A02", "cluster", "status live IPC pure JSON", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(self.cli_bin, ["diag", "ping"], ipc_path=sock1)
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A03", "diag", "diag ping live IPC", ok, rc, "0", ms, msg, cmd)

            # A04-A08: proj create / list / update / archive / unarchive / workspace
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["proj", "create", "--name", "Entry1Proj", "--work-dir", str(work_dir)],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            proj_id = 0
            proj_uid = ""
            manager_bot_id = 0
            if ok:
                d = p["data"]
                proj_id = int(d.get("id", 0))
                proj_uid = str(d.get("proj_uid", ""))
                manager_bot_id = int(d.get("manager_bot_id", 0))
                ok = proj_id > 0
                msg = f"proj_id={proj_id}, manager_bot_id={manager_bot_id}, proj_uid={proj_uid}"
            self.record("A", "A04", "proj", "proj create", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(self.cli_bin, ["proj", "list"], ipc_path=sock1)
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                items = p["data"].get("projects", p["data"].get("items", []))
                ok = any(int(x.get("id", 0)) == proj_id for x in items)
                msg = f"projects={len(items)}"
            self.record("A", "A05", "proj", "proj list includes created project", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["proj", "update", str(proj_id), "--name", "Entry1ProjV2", "--stage", "testing"],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A06", "proj", "proj update name & stage", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["proj", "archive", str(proj_id)], ipc_path=sock1
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A07", "proj", "proj archive", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["proj", "archive", str(proj_id), "--undo"], ipc_path=sock1
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A08", "proj", "proj archive --undo restore", ok, rc, "0", ms, msg, cmd)

            # A09-A10 (BF-498): pruned group commands return exit 2, retained proj workspace get succeeds
            rc_gu, p_gu, out_gu, _, ms_gu, cmd_gu = run_cli(
                self.cli_bin,
                ["group", "upsert", "--proj", str(proj_id), "--name", "QA-Squad"],
                ipc_path=sock1,
            )
            rc_gl, p_gl, out_gl, _, ms_gl, _ = run_cli(
                self.cli_bin, ["group", "list", "--proj", str(proj_id)], ipc_path=sock1
            )
            ec_gu = self._err_code(p_gu)
            ec_gl = self._err_code(p_gl)
            ok = (
                rc_gu == 2
                and rc_gl == 2
                and p_gu is not None
                and p_gu.get("ok") is False
                and p_gl is not None
                and p_gl.get("ok") is False
            )
            self.record(
                "A",
                "A09",
                "proj",
                "BF-498 pruned group upsert/list rejected (exit 2)",
                ok,
                rc_gu if rc_gu != 2 else rc_gl,
                "2",
                ms_gu + ms_gl,
                f"upsert_rc={rc_gu}(err={ec_gu}), list_rc={rc_gl}(err={ec_gl})",
                cmd_gu,
                ec_gu,
            )

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["proj", "workspace", "get", "--proj-uid", proj_uid], ipc_path=sock1
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A10", "proj", "proj workspace get (retained BF-498 cmd)", ok, rc, "0", ms, msg, cmd)

            # A11-A15: bot create / list / update + manager bot delete/hide protection
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "bot",
                    "create",
                    "--proj",
                    str(proj_id),
                    "--name",
                    "WorkerBot1",
                    "--vendor",
                    "agy",
                    "--exec-device",
                    "dev_headless_linux",
                ],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            worker_bot_id = int(p["data"].get("id", 0)) if ok else 0
            if ok:
                ok = worker_bot_id > 0
                msg = f"worker_bot_id={worker_bot_id}"
            self.record("A", "A11", "bot", "bot create worker bot", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["bot", "list", "--proj", str(proj_id)], ipc_path=sock1
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                bots = p["data"].get("bots", p["data"].get("items", []))
                # Discover manager_bot_id from list if proj create returned 0
                if manager_bot_id == 0:
                    for b in bots:
                        if b.get("is_manager") or b.get("role") == "manager":
                            manager_bot_id = int(b.get("id", 0))
                            break
                ok = any(int(b.get("id", 0)) == worker_bot_id for b in bots)
                msg = f"bots={len(bots)}, manager_bot_id={manager_bot_id}"
            self.record("A", "A12", "bot", "bot list", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["bot", "update", str(worker_bot_id), "--name", "WorkerBot1-Renamed", "--pinned", "true"],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A13", "bot", "bot update worker bot", ok, rc, "0", ms, msg, cmd)

            # Ensure manager_bot_id is set on project if proj create didn't auto-create one
            if manager_bot_id == 0:
                rc_mb, p_mb, _, _, _, _ = run_cli(
                    self.cli_bin,
                    ["bot", "create", "--proj", str(proj_id), "--name", "ManagerBot", "--vendor", "agy"],
                    ipc_path=sock1,
                )
                if rc_mb == 0 and p_mb and p_mb.get("ok"):
                    manager_bot_id = int(p_mb["data"].get("id", 0))
                    run_cli(
                        self.cli_bin,
                        ["proj", "update", str(proj_id), "--manager-bot", str(manager_bot_id)],
                        ipc_path=sock1,
                    )

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["bot", "update", str(manager_bot_id), "--hidden", "true"],
                ipc_path=sock1,
            )
            ec = self._err_code(p)
            ok = rc == 5 and ec == -207006
            self.record(
                "A",
                "A14",
                "bot",
                "manager bot hide blocked (-207006)",
                ok,
                rc,
                "5",
                ms,
                f"error_code={ec}, stdout={out.strip()[:160]}",
                cmd,
                ec,
            )

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["bot", "delete", str(manager_bot_id)], ipc_path=sock1
            )
            ec = self._err_code(p)
            ok = rc == 5 and ec == -207006
            self.record(
                "A",
                "A15",
                "bot",
                "manager bot delete blocked (-207006)",
                ok,
                rc,
                "5",
                ms,
                f"error_code={ec}, stdout={out.strip()[:160]}",
                cmd,
                ec,
            )

            # A16-A21: conv create/list + msg send/idempotency/history/search
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "conv",
                    "create",
                    "--proj",
                    str(proj_id),
                    "--kind",
                    "named_group",
                    "--title",
                    "Entry1GroupChat",
                    "--bots",
                    f"{worker_bot_id},{manager_bot_id}",
                ],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            conv_id = int(p["data"].get("id", 0)) if ok else 0
            if ok:
                ok = conv_id > 0
                msg = f"conv_id={conv_id}"
            self.record("A", "A16", "conv", "conv create", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["conv", "list", "--proj", str(proj_id)], ipc_path=sock1
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A17", "conv", "conv list", ok, rc, "0", ms, msg, cmd)

            # Send 3 messages + 1 duplicate client_msg_id
            sent_seqs: list[int] = []
            msg_id_1 = 0
            for idx, (cid, txt) in enumerate(
                [
                    ("cmsg-001", "Alpha entry1 needle message"),
                    ("cmsg-002", "Beta second sequential message"),
                    ("cmsg-003", "Gamma third sequential message"),
                ],
                start=1,
            ):
                rc, p, out, _, ms, cmd = run_cli(
                    self.cli_bin,
                    [
                        "msg",
                        "send",
                        "--conv",
                        str(conv_id),
                        "--bot",
                        str(worker_bot_id),
                        "--client-msg-id",
                        cid,
                        "--text",
                        txt,
                    ],
                    ipc_path=sock1,
                )
                ok, msg = self._json_pure_ok(rc, p, out)
                if ok:
                    d = p["data"]
                    seq = int(d.get("conv_seq", 0))
                    sent_seqs.append(seq)
                    if idx == 1:
                        msg_id_1 = int(d.get("msg_id", d.get("id", 0)))
                    msg = f"msg_id={d.get('msg_id', d.get('id'))}, conv_seq={seq}"
                if idx == 1:
                    self.record("A", "A18", "msg", "msg send with client_msg_id", ok, rc, "0", ms, msg, cmd)

            # Duplicate client_msg_id must be idempotent (return same msg_id / conv_seq)
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "msg",
                    "send",
                    "--conv",
                    str(conv_id),
                    "--bot",
                    str(worker_bot_id),
                    "--client-msg-id",
                    "cmsg-001",
                    "--text",
                    "Alpha entry1 needle message",
                ],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                d = p["data"]
                dup_id = int(d.get("msg_id", d.get("id", 0)))
                dup_seq = int(d.get("conv_seq", 0))
                ok = dup_id == msg_id_1 and (len(sent_seqs) >= 1 and dup_seq == sent_seqs[0])
                msg = f"idempotent msg_id={dup_id} (orig={msg_id_1}), conv_seq={dup_seq} (orig={sent_seqs[0] if sent_seqs else None})"
            self.record("A", "A19", "msg", "msg send client_msg_id idempotency", ok, rc, "0", ms, msg, cmd)

            # msg history must be strictly conv_seq ASC with exactly 3 unique messages
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["msg", "history", "--conv", str(conv_id)], ipc_path=sock1
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                msgs = p["data"].get("messages", p["data"].get("items", []))
                seqs = [int(m.get("conv_seq", 0)) for m in msgs]
                ok = len(seqs) == 3 and seqs == sorted(seqs) and len(set(seqs)) == 3
                msg = f"count={len(seqs)}, conv_seqs={seqs}"
            self.record("A", "A20", "msg", "msg history strict conv_seq ASC", ok, rc, "0", ms, msg, cmd)

            # msg search
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["msg", "search", "--proj", str(proj_id), "--conv", str(conv_id), "--query", "needle"],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                hits = p["data"].get("items", p["data"].get("messages", []))
                ok = len(hits) >= 1
                msg = f"search_hits={len(hits)}"
            self.record("A", "A21", "msg", "msg search full-text", ok, rc, "0", ms, msg, cmd)

            # A22-A28: task / decision / schedule
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "task",
                    "create",
                    "--proj",
                    str(proj_id),
                    "--bot",
                    str(worker_bot_id),
                    "--title",
                    "Entry1 Task Alpha",
                ],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            task_id = int(p["data"].get("id", 0)) if ok else 0
            if ok:
                ok = task_id > 0
                msg = f"task_id={task_id}"
            self.record("A", "A22", "task", "task create", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["task", "list", "--proj", str(proj_id)], ipc_path=sock1
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A23", "task", "task list", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["task", "update", str(task_id), "--title", "Entry1 Task Updated"],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A24", "task", "task update", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "task",
                    "pause",
                    "--proj",
                    str(proj_id),
                    "--scope",
                    "bot",
                    "--id",
                    str(worker_bot_id),
                    "--reason",
                    "entry1-pause",
                ],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A25", "task", "task pause", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "task",
                    "resume",
                    "--proj",
                    str(proj_id),
                    "--scope",
                    "bot",
                    "--id",
                    str(worker_bot_id),
                ],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A26", "task", "task resume", ok, rc, "0", ms, msg, cmd)

            # decision create / list / answer
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "decision",
                    "create",
                    "--proj",
                    str(proj_id),
                    "--conv",
                    str(conv_id),
                    "--bot",
                    str(worker_bot_id),
                    "--title",
                    "Choose Option",
                    "--options-json",
                    '["A","B"]',
                ],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            dec_id = int(p["data"].get("id", 0)) if ok else 0
            if ok and dec_id > 0:
                rc2, p2, out2, _, ms2, _ = run_cli(
                    self.cli_bin,
                    ["decision", "answer", str(dec_id), "--opt", "A", "--note", "approved"],
                    ipc_path=sock1,
                )
                ok, msg = self._json_pure_ok(rc2, p2, out2)
                ms += ms2
                rc = rc2
                msg = f"decision_id={dec_id}, answered ok={ok}"
            self.record("A", "A27", "decision", "decision create & answer", ok, rc, "0", ms, msg, cmd)

            # schedule upsert / list / delete
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "schedule",
                    "upsert",
                    "--proj",
                    str(proj_id),
                    "--bot",
                    str(worker_bot_id),
                    "--expr",
                    "0 9 * * *",
                    "--prompt",
                    "daily standup",
                    "--enabled",
                    "true",
                ],
                ipc_path=sock1,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            sched_id = int(p["data"].get("id", 0)) if ok else 0
            if ok and sched_id > 0:
                rc_l, p_l, out_l, _, ms_l, _ = run_cli(
                    self.cli_bin, ["schedule", "list", "--proj", str(proj_id)], ipc_path=sock1
                )
                rc_d, p_d, out_d, _, ms_d, _ = run_cli(
                    self.cli_bin, ["schedule", "delete", str(sched_id)], ipc_path=sock1
                )
                ok = rc_l == 0 and rc_d == 0
                ms += ms_l + ms_d
                rc = rc_d if rc_d != 0 else rc_l
                msg = f"sched_id={sched_id}, list_rc={rc_l}, del_rc={rc_d}"
            self.record("A", "A28", "schedule", "schedule upsert/list/delete", ok, rc, "0", ms, msg, cmd)

            # A29-A32 (BF-498): sec vault upsert --secret-stdin (0x04) + pruned sec vault set (exit 2) + plaintext argv interception
            rc_old_set, p_old_set, _, _, ms_old_set, _ = run_cli(
                self.cli_bin, ["sec", "vault", "set", "--scope", "https://pruned.test"], ipc_path=sock1
            )
            old_set_pruned = rc_old_set == 2 and p_old_set is not None and p_old_set.get("ok") is False

            secret_val = "S3cr3t!Entry1#99"
            rc, p, out, err, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "sec",
                    "vault",
                    "upsert",
                    "--scope",
                    "https://entry1.example.test",
                    "--user",
                    "alice",
                    "--note",
                    "entry1-vault",
                    "--secret-stdin",
                ],
                ipc_path=sock1,
                stdin_text=secret_val + "\n",
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            ref_id = ""
            if ok:
                ref_id = str(p["data"].get("ref_id", ""))
                leaked = (secret_val in out) or (secret_val in err)
                ok = bool(ref_id) and (not leaked) and old_set_pruned
                msg = f"ref_id={ref_id}, zero_plaintext_echo={not leaked}, pruned_set_rc={rc_old_set}"
            self.record(
                "A",
                "A29",
                "sec",
                "sec vault upsert --secret-stdin (0x04) & pruned sec vault set (exit 2)",
                ok,
                rc,
                "0",
                ms + ms_old_set,
                msg,
                cmd,
            )

            rc, p, out, err, ms, cmd = run_cli(self.cli_bin, ["sec", "vault", "list"], ipc_path=sock1)
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                leaked = secret_val in out
                ok = (ref_id in out) and (not leaked)
                msg = f"ref_present={ref_id in out}, zero_plaintext_echo={not leaked}"
            self.record("A", "A30", "sec", "sec vault list metadata only (0 plaintext)", ok, rc, "0", ms, msg, cmd)

            # Plaintext positional secret MUST be intercepted locally by CLI (exit 2)
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["sec", "vault", "upsert", "PlaintextSecretPositional123"],
                ipc_path=sock1,
            )
            ec = self._err_code(p)
            err_msg = str((p or {}).get("error", {}).get("message", ""))
            ok = rc == 2 and p is not None and p.get("ok") is False and ("positional secret" in err_msg)
            self.record(
                "A",
                "A31",
                "sec",
                "plaintext positional secret blocked locally by CLI",
                ok,
                rc,
                "2",
                ms,
                f"error={p.get('error') if p else out.strip()[:120]}",
                cmd,
                ec,
            )

            # Forbidden --secret flag MUST also be blocked locally (exit 2)
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["sec", "vault", "upsert", "--secret", "PlaintextFlagSecret123"],
                ipc_path=sock1,
            )
            ec = self._err_code(p)
            err_msg = str((p or {}).get("error", {}).get("message", ""))
            ok = rc == 2 and p is not None and p.get("ok") is False and ("secrets forbidden" in err_msg)
            self.record(
                "A",
                "A32",
                "sec",
                "forbidden --secret flag blocked locally by CLI",
                ok,
                rc,
                "2",
                ms,
                f"error={p.get('error') if p else out.strip()[:120]}",
                cmd,
                ec,
            )

            # Clean shutdown Phase 1 before seeding multi-node dev_node rows
            rc, p, out, _, ms, cmd = run_cli(self.cli_bin, ["diag", "shutdown"], ipc_path=sock1)
            ok_sd, msg_sd = self._json_pure_ok(rc, p, out)
            info1_end = daemon1.wait_exit()
            self.daemon_runs.append(info1_end)
            ok = ok_sd and info1_end.exit_code == 0 and info1_end.leaked_bytes == 0
            self.record(
                "A",
                "A33",
                "diag",
                "Phase1 diag shutdown clean exit & leaked_bytes=0",
                ok,
                rc,
                "0",
                ms,
                f"daemon_rc={info1_end.exit_code}, leaked_bytes={info1_end.leaked_bytes}",
                cmd,
            )

            # --- Phase A2: Seed peer nodes & restart daemon for multi-node cluster/bot/proxy/all-group tests ---
            seed_peer_nodes(data_dir / "botflow.db")
            daemon2 = LiveCoreDaemon(
                self.core_bin,
                data_dir=data_dir,
                ipc_path=sock2,
                device_id="dev_headless_linux",
                role_tier=30,
                label="SuiteA-Phase2",
            )
            info2 = daemon2.start()
            self.spawned_pids.append(info2.pid)

            # A34: cluster nodes sees all 5 nodes
            rc, p, out, _, ms, cmd = run_cli(self.cli_bin, ["cluster", "nodes"], ipc_path=sock2)
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                nodes = p["data"].get("nodes", [])
                ids = {n.get("device_id") for n in nodes}
                req_ids = {
                    "dev_headless_linux",
                    "dev_win_green",
                    "dev_office_grey",
                    "dev_mac_offline",
                    "dev_ipad_ctrl",
                }
                ok = req_ids.issubset(ids)
                msg = f"nodes={sorted(ids)}"
            self.record("A", "A34", "cluster", "cluster nodes lists 5 seeded devices", ok, rc, "0", ms, msg, cmd)

            # A35: bot switch-exec-device -> green harness node succeeds
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["bot", "switch-exec-device", str(worker_bot_id), "--device", "dev_win_green"],
                ipc_path=sock2,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                d = p["data"]
                ok = d.get("exec_device_id") == "dev_win_green" and int(d.get("bind_epoch", 0)) >= 2
                msg = f"exec_device_id={d.get('exec_device_id')}, bind_epoch={d.get('bind_epoch')}"
            self.record("A", "A35", "bot", "bot switch-exec-device to green harness node", ok, rc, "0", ms, msg, cmd)

            # A36: bot switch-exec-device -> grey no-harness node rejected (-209021, exit 6)
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["bot", "switch-exec-device", str(worker_bot_id), "--device", "dev_office_grey"],
                ipc_path=sock2,
            )
            ec = self._err_code(p)
            ok = rc == 6 and ec == -209021
            self.record(
                "A",
                "A36",
                "bot",
                "bot switch-exec-device to grey no-harness blocked (-209021)",
                ok,
                rc,
                "6",
                ms,
                f"error_code={ec}, stdout={out.strip()[:160]}",
                cmd,
                ec,
            )

            # A37: bot switch-exec-device -> offline node rejected (-209007, exit 8) & no auto-switch
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["bot", "switch-exec-device", str(worker_bot_id), "--device", "dev_mac_offline"],
                ipc_path=sock2,
            )
            ec = self._err_code(p)
            rc_chk, p_chk, _, _, _, _ = run_cli(
                self.cli_bin, ["bot", "managed-devices", "list", str(worker_bot_id)], ipc_path=sock2
            )
            cur_exec = p_chk["data"].get("exec_device_id") if (rc_chk == 0 and p_chk and p_chk.get("ok")) else ""
            ok = rc == 8 and ec == -209007 and cur_exec == "dev_win_green"
            self.record(
                "A",
                "A37",
                "bot",
                "bot switch-exec-device to offline node blocked (-209007, unchanged)",
                ok,
                rc,
                "8",
                ms,
                f"error_code={ec}, exec_device_still={cur_exec}",
                cmd,
                ec,
            )

            # A38: bot managed-devices set with green + grey desktop nodes succeeds
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "bot",
                    "managed-devices",
                    "set",
                    str(worker_bot_id),
                    "--devices",
                    "dev_win_green:7,dev_office_grey:3",
                ],
                ipc_path=sock2,
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                mc = int(p["data"].get("managed_count", 0))
                ok = mc >= 2
                msg = f"managed_count={mc}"
            self.record(
                "A",
                "A38",
                "bot",
                "bot managed-devices set allows green + grey desktop nodes",
                ok,
                rc,
                "0",
                ms,
                msg,
                cmd,
            )

            # A39: bot managed-devices list verifies both nodes
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["bot", "managed-devices", "list", str(worker_bot_id)], ipc_path=sock2
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                devs = p["data"].get("devices", [])
                enabled_ids = {d.get("device_id") for d in devs if d.get("enabled")}
                ok = {"dev_win_green", "dev_office_grey"}.issubset(enabled_ids)
                msg = f"exec={p['data'].get('exec_device_id')}, enabled={sorted(enabled_ids)}"
            self.record("A", "A39", "bot", "bot managed-devices list reflects authorized devices", ok, rc, "0", ms, msg, cmd)

            # A40: bot managed-devices set rejects tablet role_tier=1
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["bot", "managed-devices", "set", str(worker_bot_id), "--devices", "dev_ipad_ctrl:7"],
                ipc_path=sock2,
            )
            ec = self._err_code(p)
            ok = rc in (2, 6) and ec in (-100001, -209008)
            self.record(
                "A",
                "A40",
                "bot",
                "bot managed-devices set rejects tablet role_tier=1",
                ok,
                rc,
                "6 or 2",
                ms,
                f"error_code={ec}, stdout={out.strip()[:160]}",
                cmd,
                ec,
            )

            # A41-A42: proxy status & proxy config set --port (verify --port not hijacked!)
            rc, p, out, _, ms, cmd = run_cli(self.cli_bin, ["proxy", "status"], ipc_path=sock2)
            ok, msg = self._json_pure_ok(rc, p, out)
            self.record("A", "A41", "proxy", "proxy status", ok, rc, "0", ms, msg, cmd)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["proxy", "config", "set", "--port", "19901", "--enabled", "false"],
                ipc_path=sock2,
            )
            ok_set, msg_set = self._json_pure_ok(rc, p, out)
            rc_st, p_st, out_st, _, ms_st, _ = run_cli(self.cli_bin, ["proxy", "status"], ipc_path=sock2)
            got_port = p_st["data"].get("listen_port", p_st["data"].get("port")) if (rc_st == 0 and p_st and p_st.get("ok")) else None
            ok = ok_set and rc_st == 0 and got_port == 19901
            self.record(
                "A",
                "A42",
                "proxy",
                "proxy config set --port 19901 (not hijacked & persisted)",
                ok,
                rc,
                "0",
                ms + ms_st,
                f"set_ok={ok_set}, status_listen_port={got_port}, status={out_st.strip()[:160]}",
                cmd,
            )

            # A43-A47: account / usage / tool / asset (MCP) / diag (agent pool)
            read_matrix = [
                ("A43", "account", "account catalog/vendor/provider/env queries", [
                    ["account", "catalog", "list"],
                    ["account", "vendor", "list"],
                    ["account", "provider", "list"],
                    ["account", "env", "check"],
                ]),
                ("A44", "usage", "usage query & budget get", [
                    ["usage", "query"],
                    ["usage", "budget", "get"],
                ]),
                ("A45", "tool", "tool harness/acl/cua/policy queries & pruned tool git status (exit 2)", [
                    ["tool", "harness", "probe"],
                    ["tool", "browser", "acl", "list", "--proj", str(proj_id)],
                    ["tool", "cua", "lease", "status"],
                    ["tool", "file", "policy", "get"],
                ]),
                ("A46", "asset", "asset mcp-tools list & asset list", [
                    ["asset", "mcp-tools", "list"],
                    ["asset", "list"],
                ]),
                ("A47", "diag", "diag stat/iface/proc/pool/snapshot/topology", [
                    ["diag", "stat"],
                    ["diag", "iface", "list"],
                    ["diag", "proc", "list"],
                    ["diag", "pool", "list"],
                    ["diag", "snapshot"],
                    ["diag", "topology"],
                ]),
            ]
            for cid, grp, title, sub_cmds in read_matrix:
                all_sub_ok = True
                tot_ms = 0.0
                last_rc = 0
                details: list[str] = []
                for sc in sub_cmds:
                    r_i, p_i, out_i, _, ms_i, _ = run_cli(self.cli_bin, sc, ipc_path=sock2)
                    tot_ms += ms_i
                    ok_i, _ = self._json_pure_ok(r_i, p_i, out_i)
                    if not ok_i:
                        all_sub_ok = False
                        last_rc = r_i
                        details.append(f"{' '.join(sc)}=FAIL(rc={r_i})")
                    else:
                        details.append(f"{' '.join(sc)}=OK")
                if cid == "A45":
                    r_g, p_g, _, _, ms_g, _ = run_cli(self.cli_bin, ["tool", "git", "status"], ipc_path=sock2)
                    tot_ms += ms_g
                    if r_g == 2 and p_g is not None and p_g.get("ok") is False:
                        details.append("tool git status=PRUNED(rc=2)")
                    else:
                        all_sub_ok = False
                        last_rc = r_g
                        details.append(f"tool git status=UNEXPECTED(rc={r_g})")
                self.record(
                    "A",
                    cid,
                    grp,
                    title,
                    all_sub_ok,
                    last_rc,
                    "0",
                    tot_ms,
                    ", ".join(details),
                    f"botflow-cli ({len(sub_cmds)} cmds)",
                )

            # A48-A50: Exit code semantics (2=bad arg, 4=not found, 8=offline/connect fail)
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["proj", "update", "not_an_int", "--name", "x"], ipc_path=sock2
            )
            ec = self._err_code(p)
            ok = rc == 2 and p is not None and p.get("ok") is False
            self.record("A", "A48", "exit-code", "invalid argument -> exit 2", ok, rc, "2", ms, f"error_code={ec}", cmd, ec)

            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["task", "update", "999999", "--title", "ghost"], ipc_path=sock2
            )
            ec = self._err_code(p)
            ok = rc == 4 and p is not None and p.get("ok") is False
            self.record("A", "A49", "exit-code", "not found target -> exit 4", ok, rc, "4", ms, f"error_code={ec}", cmd, ec)

            bad_sock = tmp_dir / "does_not_exist.sock"
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["--timeout-ms", "500", "status"], ipc_path=bad_sock
            )
            ec = self._err_code(p)
            ok = rc == 8 and p is not None and p.get("ok") is False
            self.record("A", "A50", "exit-code", "unreachable IPC socket -> exit 8", ok, rc, "8", ms, f"error_code={ec}", cmd, ec)

            # A51: Final diag shutdown + leaked_bytes=0 + clean exit 0
            rc, p, out, _, ms, cmd = run_cli(self.cli_bin, ["diag", "shutdown"], ipc_path=sock2)
            ok_sd, _ = self._json_pure_ok(rc, p, out)
            info2_end = daemon2.wait_exit()
            self.daemon_runs.append(info2_end)
            ok = ok_sd and info2_end.exit_code == 0 and info2_end.leaked_bytes == 0
            self.record(
                "A",
                "A51",
                "diag",
                "Phase2 diag shutdown clean exit & leaked_bytes=0",
                ok,
                rc,
                "0",
                ms,
                f"daemon_rc={info2_end.exit_code}, leaked_bytes={info2_end.leaked_bytes}",
                cmd,
            )

        finally:
            if daemon1 is not None:
                daemon1.force_cleanup()
            if daemon2 is not None:
                daemon2.force_cleanup()
            shutil.rmtree(tmp_dir, ignore_errors=True)

    def run_suite_b(self) -> None:
        tmp_dir = Path(tempfile.mkdtemp(prefix="bfe1b_", dir=tempfile.gettempdir()))
        data_dir = tmp_dir / "data"
        sock = Path(rf"\\.\pipe\bfe1b_{os.getpid()}") if os.name == "nt" else (tmp_dir / "b.sock")
        token_env_name = "BF_TEST_TOKEN"
        token_val = "bf_entry1_auth_tok_7f8e9d0c1b2a"

        daemon: LiveCoreDaemon | None = None
        try:
            daemon = LiveCoreDaemon(
                self.core_bin,
                data_dir=data_dir,
                ipc_path=sock,
                device_id="dev_auth_headless",
                role_tier=30,
                auth_token_env=token_env_name,
                auth_token_val=token_val,
                label="SuiteB-Auth",
            )
            info = daemon.start()
            self.spawned_pids.append(info.pid)

            # B01: Unauthenticated status -> MUST fail with exit 3 (DM_PERM / BF_SEC_E_BAD_TOKEN)
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin, ["status"], ipc_path=sock, env_override={"BF_AUTH_TOKEN": None}
            )
            ec = self._err_code(p)
            ok = rc == 3 and p is not None and p.get("ok") is False
            self.record(
                "B",
                "B01",
                "auth",
                "unauthenticated status rejected (exit 3)",
                ok,
                rc,
                "3",
                ms,
                f"error_code={ec}, stdout={out.strip()[:160]}",
                cmd,
                ec,
            )

            # B02: Wrong BF_AUTH_TOKEN -> MUST fail with exit 3
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["status"],
                ipc_path=sock,
                env_override={"BF_AUTH_TOKEN": "wrong_token_0000"},
            )
            ec = self._err_code(p)
            ok = rc == 3 and p is not None and p.get("ok") is False
            self.record(
                "B",
                "B02",
                "auth",
                "wrong BF_AUTH_TOKEN rejected (exit 3)",
                ok,
                rc,
                "3",
                ms,
                f"error_code={ec}, stdout={out.strip()[:160]}",
                cmd,
                ec,
            )

            # B03: Correct BF_AUTH_TOKEN -> dm.hello + status exit 0
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["status"],
                ipc_path=sock,
                env_override={"BF_AUTH_TOKEN": token_val},
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                d = p["data"]
                ok = d.get("local_device_id") == "dev_auth_headless"
                msg = f"role={d.get('role')}, device={d.get('local_device_id')}"
            self.record("B", "B03", "auth", "authenticated status via dm.hello", ok, rc, "0", ms, msg, cmd)

            # B04: Authenticated sec vault upsert --secret-stdin (0x04)
            auth_secret = "AuthModeSecret!2026"
            rc, p, out, err, ms, cmd = run_cli(
                self.cli_bin,
                [
                    "sec",
                    "vault",
                    "upsert",
                    "--scope",
                    "https://auth.example.test",
                    "--user",
                    "bob",
                    "--secret-stdin",
                ],
                ipc_path=sock,
                stdin_text=auth_secret + "\n",
                env_override={"BF_AUTH_TOKEN": token_val},
            )
            ok, msg = self._json_pure_ok(rc, p, out)
            if ok:
                ref_id = str(p["data"].get("ref_id", ""))
                leaked = (auth_secret in out) or (auth_secret in err)
                ok = bool(ref_id) and (not leaked)
                msg = f"ref_id={ref_id}, zero_plaintext_echo={not leaked}"
            self.record("B", "B04", "auth", "authenticated sec vault upsert --secret-stdin", ok, rc, "0", ms, msg, cmd)

            # B05: Authenticated diag shutdown -> exit 0 & leaked_bytes=0
            rc, p, out, _, ms, cmd = run_cli(
                self.cli_bin,
                ["diag", "shutdown"],
                ipc_path=sock,
                env_override={"BF_AUTH_TOKEN": token_val},
            )
            ok_sd, _ = self._json_pure_ok(rc, p, out)
            info_end = daemon.wait_exit()
            self.daemon_runs.append(info_end)
            ok = ok_sd and info_end.exit_code == 0 and info_end.leaked_bytes == 0
            self.record(
                "B",
                "B05",
                "auth",
                "authenticated diag shutdown clean exit & leaked_bytes=0",
                ok,
                rc,
                "0",
                ms,
                f"daemon_rc={info_end.exit_code}, leaked_bytes={info_end.leaked_bytes}",
                cmd,
            )

        finally:
            if daemon is not None:
                daemon.force_cleanup()
            shutil.rmtree(tmp_dir, ignore_errors=True)

    def check_zero_orphans(self) -> None:
        t0 = time.monotonic()
        alive = [pid for pid in self.spawned_pids if _pid_exists(pid)]
        ms = (time.monotonic() - t0) * 1000.0
        self.record(
            "SYS",
            "S01",
            "lifecycle",
            "zero orphan botflow-core processes remain",
            len(alive) == 0,
            0 if len(alive) == 0 else 1,
            "0",
            ms,
            f"checked_pids={self.spawned_pids}, alive={alive}",
            "os.kill(pid, 0)",
        )


def write_reports(
    runner: Entry1Runner,
    report_json: Path,
    report_md: Path,
    total_ms: float,
) -> None:
    report_json.parent.mkdir(parents=True, exist_ok=True)
    report_md.parent.mkdir(parents=True, exist_ok=True)

    total = len(runner.cases)
    passed = sum(1 for c in runner.cases if c.passed)
    failed = total - passed
    now_iso = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    payload = {
        "acceptance_level": "Entry 1 — Real Local Headless Process E2E (botflow-core + botflow-cli --json)",
        "generated_at_utc": now_iso,
        "core_bin": str(runner.core_bin),
        "cli_bin": str(runner.cli_bin),
        "summary": {
            "total": total,
            "passed": passed,
            "failed": failed,
            "pass_rate_pct": round((passed / total * 100.0) if total else 0.0, 2),
            "total_duration_ms": round(total_ms, 2),
        },
        "daemons": [
            {
                "label": d.label,
                "pid": d.pid,
                "exit_code": d.exit_code,
                "leaked_bytes": d.leaked_bytes,
                "ready_line": d.ready_line,
                "stopped_line": d.stopped_line,
            }
            for d in runner.daemon_runs
        ],
        "cases": [c.to_dict() for c in runner.cases],
    }
    report_json.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    lines = [
        "# W2 入口 1 真实本地无界面进程实测验收报告（`botflow-cli --json`）",
        "",
        f"- **验收层级**：入口 1 真实本地无界面进程实测（非 mock、非静态单测；真实 `botflow-core --headless` + `botflow-cli --ipc --json`）",
        f"- **生成时间 (UTC)**：`{now_iso}`",
        f"- **实测二进制**：`{runner.core_bin}` / `{runner.cli_bin}`",
        f"- **总体结果**：**{'PASS' if failed == 0 else 'FAIL'}**（`{passed}/{total}` 通过，失败 `{failed}`，总耗时 `{total_ms:.1f} ms`）",
        "",
        "## 一、活进程生命周期与内存零泄漏实证",
        "",
        "| 实例 | PID | 退出码 | `leaked_bytes` | 退出实证日志 |",
        "| :--- | :---: | :---: | :---: | :--- |",
    ]
    for d in runner.daemon_runs:
        lines.append(
            f"| `{d.label}` | `{d.pid}` | `{d.exit_code}` | `{d.leaked_bytes}` | `{d.stopped_line}` |"
        )
    lines.extend(
        [
            "",
            "## 二、全量用例明细（Suite A + Suite B + 零孤儿核验）",
            "",
            "| 用例 | Suite | 分组 | 检查项 | 结果 | 退出码 (实测/预期) | 耗时 (ms) | 实证摘要 |",
            "| :--- | :---: | :--- | :--- | :---: | :---: | :---: | :--- |",
        ]
    )
    for c in runner.cases:
        st = "PASS" if c.passed else "**FAIL**"
        det = c.detail.replace("|", "\\|").replace("\n", " ")
        lines.append(
            f"| `{c.case_id}` | {c.suite} | `{c.group}` | {c.title} | {st} | `{c.exit_code}` / `{c.expected_exit}` | {c.duration_ms:.1f} | {det} |"
        )
    report_md.write_text("\n".join(lines) + "\n", encoding="utf-8")


def resolve_default_bin(name: str) -> Path:
    candidates = [
        Path.cwd() / "build" / name,
        REPO_ROOT / "build" / name,
    ]
    for c in candidates:
        if c.is_file():
            return c
    return candidates[0]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="BotFlow W2 Entry 1 live-process CLI regression suite"
    )
    parser.add_argument("--core-bin", type=Path, default=None, help="Path to botflow-core binary")
    parser.add_argument("--cli-bin", type=Path, default=None, help="Path to botflow-cli binary")
    parser.add_argument("--report-json", type=Path, default=DEFAULT_REPORT_JSON)
    parser.add_argument("--report-md", type=Path, default=DEFAULT_REPORT_MD)
    args = parser.parse_args(argv)

    core_bin = (args.core_bin or resolve_default_bin("botflow-core")).resolve()
    cli_bin = (args.cli_bin or resolve_default_bin("botflow-cli")).resolve()

    if not core_bin.is_file():
        print(f"ERROR: botflow-core binary not found: {core_bin}", file=sys.stderr)
        return 2
    if not cli_bin.is_file():
        print(f"ERROR: botflow-cli binary not found: {cli_bin}", file=sys.stderr)
        return 2

    runner = Entry1Runner(core_bin=core_bin, cli_bin=cli_bin)
    t0 = time.monotonic()
    runner.run_suite_a()
    runner.run_suite_b()
    runner.check_zero_orphans()
    total_ms = (time.monotonic() - t0) * 1000.0

    write_reports(runner, args.report_json, args.report_md, total_ms)

    total = len(runner.cases)
    passed = sum(1 for c in runner.cases if c.passed)
    failed = total - passed
    print(f"\n[entry1] {'PASS' if failed == 0 else 'FAIL'} ({passed}/{total} passed, {failed} failed, {total_ms:.1f}ms)")
    print(f"[entry1] reports: {args.report_json} | {args.report_md}")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
