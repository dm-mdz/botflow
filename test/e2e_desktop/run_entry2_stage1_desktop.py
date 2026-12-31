#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow Phase 3 — Entry 2 Stage 1 Automated E2E Injection Suite (Desktop Core + HTTP/WS + UI Dist).

IMPORTANT BOUNDARY:
  This script executes Entry 2 Stage 1 (automated injection & live core HTTP/WS/dist E2E).
  It serves strictly as the entry gate to Stage 2 and NEVER substitutes for Stage 2
  physical 7-device human-eye/interaction acceptance!

Zero external dependencies (Python 3 stdlib only):
  - Spawns real `botflow-core --headless --http-port <port> --auth-token-env BF_E2E_TOKEN`
  - Verifies HTTP `POST /rpc`, `POST /rpc/sensitive`, and RFC 6455 `/ws` (auth + M2 push)
  - Verifies static serving of `packages/ui/dist/` (HTML, strict CSP, JS/CSS assets)
  - Verifies graceful `dm.shutdown`, `exit_code == 0`, `leaked_bytes == 0`, and 0 orphan PIDs
"""

from __future__ import annotations

import argparse
import base64
import functools
import hashlib
import http.client
import http.server
import json
import os
import re
import secrets
import shutil
import signal
import socket
import sqlite3
import struct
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
DEFAULT_CORE_CANDIDATES = tuple(
    p
    for p in (
        Path(os.environ["BOTFLOW_CORE_BIN"]) if os.environ.get("BOTFLOW_CORE_BIN") else None,
        REPO_ROOT / "build" / "botflow-core",
    )
    if p is not None
)
DEFAULT_CLI_CANDIDATES = tuple(
    p
    for p in (
        Path(os.environ["BOTFLOW_CLI_BIN"]) if os.environ.get("BOTFLOW_CLI_BIN") else None,
        REPO_ROOT / "build" / "botflow-cli",
    )
    if p is not None
)
DEFAULT_DIST_CANDIDATES = tuple(
    p
    for p in (
        Path(os.environ["BOTFLOW_UI_DIST"]) if os.environ.get("BOTFLOW_UI_DIST") else None,
        REPO_ROOT / "packages" / "ui" / "dist",
    )
    if p is not None
)
DEFAULT_OUT_JSON = REPO_ROOT / "test" / "reports" / "w4_entry2_stage1_desktop.json"


EXIT_PASS = 0
EXIT_FAIL = 1
EXIT_BLOCKED = 3


@dataclass
class CaseResult:
    case_id: str
    category: str
    title: str
    passed: bool
    duration_ms: float
    detail: str
    blocked: bool = False
    http_status: int | None = None
    error_code: int | None = None

    @property
    def status(self) -> str:
        if self.blocked:
            return "BLOCKED"
        return "PASS" if self.passed else "FAIL"

    def to_dict(self) -> dict[str, Any]:
        return {
            "case_id": self.case_id,
            "category": self.category,
            "title": self.title,
            "status": self.status,
            "passed": self.passed and not self.blocked,
            "blocked": self.blocked,
            "duration_ms": round(self.duration_ms, 2),
            "http_status": self.http_status,
            "error_code": self.error_code,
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
    stderr_tail: list[str] = field(default_factory=list)


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _pid_exists(pid: int) -> bool:
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


class LiveHttpCoreDaemon:
    """Lifecycle controller for real botflow-core --headless --http-port."""

    def __init__(
        self,
        core_bin: Path,
        data_dir: Path,
        ipc_path: Path,
        http_port: int,
        device_id: str,
        auth_token_env: str,
        auth_token_val: str,
        label: str,
    ) -> None:
        self.core_bin = core_bin
        self.data_dir = data_dir
        self.ipc_path = ipc_path
        self.http_port = http_port
        self.device_id = device_id
        self.auth_token_env = auth_token_env
        self.auth_token_val = auth_token_val
        self.label = label
        self.proc: subprocess.Popen[str] | None = None
        self.info: DaemonRunInfo | None = None
        self._stderr: list[str] = []
        self._ready = threading.Event()
        self._reader: threading.Thread | None = None

    def start(self, timeout_s: float = 10.0) -> DaemonRunInfo:
        if self.ipc_path.exists():
            self.ipc_path.unlink()
        cmd = [
            str(self.core_bin),
            "--headless",
            "--data-dir",
            str(self.data_dir),
            "--ipc",
            str(self.ipc_path),
            "--http-port",
            str(self.http_port),
            "--role-tier",
            "30",
            "--device-id",
            self.device_id,
            "--auth-token-env",
            self.auth_token_env,
        ]
        env = os.environ.copy()
        env[self.auth_token_env] = self.auth_token_val
        self.proc = subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env
        )
        self.info = DaemonRunInfo(label=self.label, pid=self.proc.pid)

        def _pump() -> None:
            assert self.proc is not None and self.proc.stderr is not None
            for raw in self.proc.stderr:
                line = raw.rstrip("\r\n")
                self._stderr.append(line)
                if "[botflow-core] ready" in line:
                    assert self.info is not None
                    self.info.ready_line = line
                    self._ready.set()
                if "[botflow-core] stopped" in line:
                    assert self.info is not None
                    self.info.stopped_line = line
                    m = re.search(r"leaked_bytes=(\d+)", line)
                    if m:
                        self.info.leaked_bytes = int(m.group(1))

        self._reader = threading.Thread(target=_pump, daemon=True)
        self._reader.start()

        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if self._ready.is_set() and self.ipc_path.exists():
                # Verify TCP port is listening
                try:
                    with socket.create_connection(("127.0.0.1", self.http_port), timeout=0.3):
                        return self.info
                except OSError:
                    pass
            if self.proc.poll() is not None:
                break
            time.sleep(0.03)

        tail = "\n".join(self._stderr[-20:])
        self.force_cleanup()
        raise RuntimeError(f"botflow-core ({self.label}) failed to start:\n{tail}")

    def wait_exit(self, timeout_s: float = 8.0) -> DaemonRunInfo:
        assert self.proc is not None and self.info is not None
        try:
            rc = self.proc.wait(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            self.force_cleanup()
            raise RuntimeError(f"botflow-core ({self.label}) timed out on shutdown")
        if self._reader is not None:
            self._reader.join(timeout=2.0)
        self.info.exit_code = rc
        self.info.stderr_tail = self._stderr[-10:]
        return self.info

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
        if self._reader is not None and self._reader.is_alive():
            self._reader.join(timeout=1.0)
        if self.info is not None:
            self.info.exit_code = self.proc.returncode if self.proc else None
            self.info.stderr_tail = self._stderr[-10:]


class SimpleWsClient:
    """Minimal zero-dependency RFC 6455 WebSocket client over stdlib socket."""

    WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

    def __init__(self, host: str, port: int, path: str = "/ws", timeout_s: float = 5.0) -> None:
        self.host = host
        self.port = port
        self.path = path
        self.sock = socket.create_connection((host, port), timeout=timeout_s)
        self.sock.settimeout(timeout_s)
        self._buf = bytearray()
        self._handshake()

    def _handshake(self) -> None:
        key = base64.b64encode(secrets.token_bytes(16)).decode("ascii")
        expected_accept = base64.b64encode(
            hashlib.sha1((key + self.WS_GUID).encode("ascii")).digest()
        ).decode("ascii")
        req = (
            f"GET {self.path} HTTP/1.1\r\n"
            f"Host: {self.host}:{self.port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode("ascii"))
        while b"\r\n\r\n" not in self._buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("WS handshake closed before HTTP response headers")
            self._buf.extend(chunk)
        sep = self._buf.index(b"\r\n\r\n")
        head_bytes = bytes(self._buf[:sep])
        del self._buf[: sep + 4]
        head_lines = head_bytes.decode("latin1").split("\r\n")
        if not head_lines or "101" not in head_lines[0]:
            raise RuntimeError(f"WS handshake failed: {head_lines[0] if head_lines else ''}")
        hdrs: dict[str, str] = {}
        for ln in head_lines[1:]:
            if ":" in ln:
                k, v = ln.split(":", 1)
                hdrs[k.strip().lower()] = v.strip()
        if hdrs.get("sec-websocket-accept") != expected_accept:
            raise RuntimeError(
                f"WS Sec-WebSocket-Accept mismatch: got {hdrs.get('sec-websocket-accept')}, expected {expected_accept}"
            )

    def send_text(self, text: str) -> None:
        payload = text.encode("utf-8")
        mask = secrets.token_bytes(4)
        header = bytearray([0x81])  # FIN=1, opcode=1 (text)
        n = len(payload)
        if n < 126:
            header.append(0x80 | n)
        elif n < 65536:
            header.append(0x80 | 126)
            header.extend(struct.pack("!H", n))
        else:
            header.append(0x80 | 127)
            header.extend(struct.pack("!Q", n))
        header.extend(mask)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(bytes(header) + masked)

    def _read_exact(self, n: int) -> bytes:
        while len(self._buf) < n:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise EOFError("WS connection closed by peer")
            self._buf.extend(chunk)
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def recv_text(self, timeout_s: float = 3.0) -> str:
        self.sock.settimeout(timeout_s)
        while True:
            b1, b2 = self._read_exact(2)
            opcode = b1 & 0x0F
            masked = bool(b2 & 0x80)
            plen = b2 & 0x7F
            if plen == 126:
                plen = struct.unpack("!H", self._read_exact(2))[0]
            elif plen == 127:
                plen = struct.unpack("!Q", self._read_exact(8))[0]
            mask = self._read_exact(4) if masked else b""
            data = self._read_exact(plen)
            if masked:
                data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
            if opcode == 0x8:  # close
                raise EOFError("WS server sent CLOSE frame")
            if opcode == 0x9:  # ping -> send pong
                pmask = secrets.token_bytes(4)
                phead = bytes([0x8A, 0x80 | len(data)]) + pmask
                self.sock.sendall(phead + bytes(b ^ pmask[i % 4] for i, b in enumerate(data)))
                continue
            if opcode in (0x1, 0x2):
                return data.decode("utf-8", errors="replace")

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def http_rpc(
    port: int,
    path: str,
    *,
    method: str | None = None,
    link_id: int | None = None,
    params: dict[str, Any] | None = None,
    token: str | None = None,
    req_id: int = 1,
    timeout_s: float = 10.0,
) -> tuple[int, dict[str, Any] | None, str, float]:
    body_obj: dict[str, Any] = {"id": req_id, "params": params if params is not None else {}}
    if method is not None:
        body_obj["method"] = method
    if link_id is not None:
        body_obj["linkId"] = link_id
    raw_body = json.dumps(body_obj).encode("utf-8")
    headers = {"Content-Type": "application/json", "Content-Length": str(len(raw_body))}
    if token is not None:
        headers["Authorization"] = f"Bearer {token}"

    t0 = time.monotonic()
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout_s)
    try:
        conn.request("POST", path, body=raw_body, headers=headers)
        resp = conn.getresponse()
        raw_resp = resp.read().decode("utf-8", errors="replace")
        status = resp.status
    finally:
        conn.close()
    ms = (time.monotonic() - t0) * 1000.0
    parsed: dict[str, Any] | None = None
    try:
        parsed = json.loads(raw_resp) if raw_resp.strip() else None
    except json.JSONDecodeError:
        parsed = None
    return status, parsed, raw_resp, ms


def seed_peer_nodes(db_path: Path) -> None:
    now_ms = int(time.time() * 1000)
    green_harnesses = json.dumps(
        [
            {"vendor": "agy", "enabled": True, "status": "ok"},
            {"vendor": "claude", "enabled": True, "status": "ok"},
        ]
    )
    nodes = [
        ("dev_win_green", "Win11-Workstation", "windows", "desktop", 20, 0, 1, 3, "192.168.1.5:41688", "", green_harnesses, 10, now_ms, now_ms),
        ("dev_office_grey", "Office-Win-Mini", "windows", "desktop", 10, 0, 1, 5, "192.168.1.9:41688", "", "[]", 8, now_ms, now_ms),
        ("dev_mac_offline", "Mac-Offline", "macos", "desktop", 20, 0, 0, 0, "192.168.1.12:41688", "", green_harnesses, 5, now_ms - 60000, now_ms),
        ("dev_ipad_ctrl", "iPad-Pro", "ipados", "tablet", 1, 0, 1, 8, "192.168.1.21:41688", "", "[]", 0, now_ms, now_ms),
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


class _QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
        return


class Stage1DesktopRunner:
    def __init__(self, core_bin: Path, cli_bin: Path, dist_dir: Path) -> None:
        self.core_bin = core_bin
        self.cli_bin = cli_bin
        self.dist_dir = dist_dir
        self.cases: list[CaseResult] = []
        self.daemons: list[DaemonRunInfo] = []
        self.pids: list[int] = []
        self.browser_probe = self._detect_headless_browser()

    def cli_shutdown(self, ipc_path: Path, token: str) -> tuple[int, dict[str, Any] | None, float]:
        env = os.environ.copy()
        env["BF_AUTH_TOKEN"] = token
        t0 = time.monotonic()
        proc = subprocess.run(
            [str(self.cli_bin), "--ipc", str(ipc_path), "--json", "diag", "shutdown"],
            capture_output=True,
            text=True,
            env=env,
            timeout=10.0,
        )
        ms = (time.monotonic() - t0) * 1000.0
        parsed = None
        if proc.stdout.strip():
            try:
                parsed = json.loads(proc.stdout.strip())
            except json.JSONDecodeError:
                parsed = None
        return proc.returncode, parsed, ms

    @staticmethod
    def _detect_headless_browser() -> dict[str, Any]:
        found = {
            "playwright": shutil.which("playwright"),
            "chromium": shutil.which("chromium") or shutil.which("google-chrome"),
        }
        missing = [name for name, path in found.items() if not path]
        available = len(missing) == 0
        return {
            "available": available,
            "tools": found,
            "missing": missing,
            "mode": (
                "headless_browser_plus_http_ws"
                if available
                else "blocked_missing_browser_runtime"
            ),
        }

    def record(
        self,
        case_id: str,
        category: str,
        title: str,
        passed: bool,
        ms: float,
        detail: str,
        *,
        blocked: bool = False,
        http_status: int | None = None,
        error_code: int | None = None,
    ) -> None:
        effective_passed = bool(passed) and not blocked
        res = CaseResult(
            case_id=case_id,
            category=category,
            title=title,
            passed=effective_passed,
            duration_ms=ms,
            detail=detail,
            blocked=blocked,
            http_status=http_status,
            error_code=error_code,
        )
        self.cases.append(res)
        print(f"[{res.status}] {case_id} ({category}) {title} ({ms:.1f}ms) | {detail}")

    @staticmethod
    def _err_code(parsed: dict[str, Any] | None) -> int | None:
        if isinstance(parsed, dict) and isinstance(parsed.get("error"), dict):
            c = parsed["error"].get("code")
            return c if isinstance(c, int) else None
        return None

    def run(self) -> None:
        tmp_dir = Path(tempfile.mkdtemp(prefix="bfe2d_", dir="/tmp"))
        data_dir = tmp_dir / "data"
        work_dir = tmp_dir / "workspace"
        work_dir.mkdir(parents=True, exist_ok=True)
        sock1 = tmp_dir / "c1.sock"
        sock2 = tmp_dir / "c2.sock"
        token = "bf_e2e_stage1_tok_88aabbccddeeff"
        token_env = "BF_E2E_TOKEN"
        port1 = pick_free_port()
        port2 = pick_free_port()

        d1: LiveHttpCoreDaemon | None = None
        d2: LiveHttpCoreDaemon | None = None
        ws_live: SimpleWsClient | None = None
        static_srv: http.server.ThreadingHTTPServer | None = None

        try:
            # --- Phase 1: Quick schema bootstrap + clean shutdown before seeding peer nodes ---
            d1 = LiveHttpCoreDaemon(
                self.core_bin, data_dir, sock1, port1, "dev_e2e_primary", token_env, token, "Stage1-Bootstrap"
            )
            info1 = d1.start()
            self.pids.append(info1.pid)
            rc_sd1, parsed_sd1, ms = self.cli_shutdown(sock1, token)
            info1_end = d1.wait_exit()
            self.daemons.append(info1_end)
            ok_boot = rc_sd1 == 0 and bool(parsed_sd1 and parsed_sd1.get("ok")) and info1_end.exit_code == 0 and info1_end.leaked_bytes == 0
            self.record(
                "D00",
                "lifecycle",
                "Bootstrap core init & clean CLI dm.shutdown (leaked_bytes=0)",
                ok_boot,
                ms,
                f"cli_rc={rc_sd1}, daemon_rc={info1_end.exit_code}, leaked_bytes={info1_end.leaked_bytes}",
            )

            # Seed 4 peer nodes into dev_node and start main Stage 1 live core
            seed_peer_nodes(data_dir / "botflow.db")
            d2 = LiveHttpCoreDaemon(
                self.core_bin, data_dir, sock2, port2, "dev_e2e_primary", token_env, token, "Stage1-Main"
            )
            info2 = d2.start()
            self.pids.append(info2.pid)

            # D01: Unauthenticated POST /rpc -> 401
            st, p, raw, ms = http_rpc(port2, "/rpc", method="dev.cluster.status", token=None, req_id=10)
            ec = self._err_code(p)
            self.record(
                "D01",
                "http-auth",
                "Unauthenticated POST /rpc rejected with HTTP 401",
                st == 401 and p is not None and p.get("ok") is False,
                ms,
                f"http={st}, error_code={ec}",
                http_status=st,
                error_code=ec,
            )

            # D02: chat.proj.create
            st, p, raw, ms = http_rpc(
                port2,
                "/rpc",
                method="chat.proj.create",
                params={"name": "Stage1Proj", "work_dir": str(work_dir)},
                token=token,
                req_id=11,
            )
            proj_id = int(p["result"].get("id", 0)) if (st == 200 and p and p.get("ok")) else 0
            self.record(
                "D02",
                "http-rpc",
                "POST /rpc chat.proj.create",
                st == 200 and proj_id > 0,
                ms,
                f"http={st}, proj_id={proj_id}",
                http_status=st,
            )

            # D03: chat.bot.create
            st, p, raw, ms = http_rpc(
                port2,
                "/rpc",
                method="chat.bot.create",
                params={
                    "proj_id": proj_id,
                    "name": "Stage1Bot",
                    "vendor": "agy",
                    "exec_device_id": "dev_e2e_primary",
                },
                token=token,
                req_id=12,
            )
            bot_id = int(p["result"].get("id", 0)) if (st == 200 and p and p.get("ok")) else 0
            self.record(
                "D03",
                "http-rpc",
                "POST /rpc chat.bot.create",
                st == 200 and bot_id > 0,
                ms,
                f"http={st}, bot_id={bot_id}",
                http_status=st,
            )

            # Create group so chat.snapshot has non-empty projects, groups, and bots
            http_rpc(
                port2,
                "/rpc",
                method="chat.group.upsert",
                params={"proj_id": proj_id, "name": "Stage1Group"},
                token=token,
                req_id=13,
            )

            # D04: chat.snapshot(5914) returns real non-empty projects/groups/bots
            st, p, raw, ms = http_rpc(
                port2, "/rpc", link_id=5914, params={"proj_id": proj_id}, token=token, req_id=14
            )
            res = p.get("result", {}) if (st == 200 and p and p.get("ok")) else {}
            projs = res.get("projects", [])
            grps = res.get("groups", [])
            bots = res.get("bots", [])
            ok_snap = (
                st == 200
                and bool(p and p.get("ok"))
                and len(projs) >= 1
                and len(grps) >= 1
                and len(bots) >= 1
                and any(int(b.get("id", 0)) == bot_id for b in bots)
            )
            self.record(
                "D04",
                "http-rpc",
                "POST /rpc chat.snapshot(5914) non-empty projects/groups/bots",
                ok_snap,
                ms,
                f"projects={len(projs)}, groups={len(grps)}, bots={len(bots)}",
                http_status=st,
            )

            # Create conversation & send 2 messages via chat.msg.send(5910) with `text`
            st_c, p_c, _, _ = http_rpc(
                port2,
                "/rpc",
                method="chat.conv.create",
                params={"proj_id": proj_id, "kind": "named_group", "title": "Stage1Chat", "bots": [bot_id]},
                token=token,
                req_id=15,
            )
            conv_id = int(p_c["result"].get("id", 0)) if (st_c == 200 and p_c and p_c.get("ok")) else 0

            # D05: chat.msg.send(5910) text persisted + chat.msg.history conv_seq ASC
            t0 = time.monotonic()
            st_m1, p_m1, _, _ = http_rpc(
                port2,
                "/rpc",
                link_id=5910,
                params={"conv_id": conv_id, "bot_id": bot_id, "client_msg_id": "s1-m1", "text": "Hello Stage1 Alpha"},
                token=token,
                req_id=16,
            )
            st_m2, p_m2, _, _ = http_rpc(
                port2,
                "/rpc",
                link_id=5910,
                params={"conv_id": conv_id, "bot_id": bot_id, "client_msg_id": "s1-m2", "text": "Hello Stage1 Beta"},
                token=token,
                req_id=17,
            )
            st_h, p_h, _, _ = http_rpc(
                port2,
                "/rpc",
                method="chat.msg.history",
                params={"conv_id": conv_id},
                token=token,
                req_id=18,
            )
            ms = (time.monotonic() - t0) * 1000.0
            msgs = p_h["result"].get("items", p_h["result"].get("messages", [])) if (st_h == 200 and p_h and p_h.get("ok")) else []
            seqs = [int(m.get("conv_seq", 0)) for m in msgs]
            bodies = [str(m.get("body_text", m.get("text", ""))) for m in msgs]
            ok_msg = (
                st_m1 == 200
                and st_m2 == 200
                and st_h == 200
                and len(seqs) == 2
                and all(s > 0 for s in seqs)
                and seqs[0] < seqs[1]
                and bodies == ["Hello Stage1 Alpha", "Hello Stage1 Beta"]
            )
            self.record(
                "D05",
                "http-rpc",
                "chat.msg.send(5910) text persisted & conv_seq ASC history",
                ok_msg,
                ms,
                f"seqs={seqs}, bodies={bodies}",
                http_status=st_h,
            )

            # D06: dev.node.list(6401) returns nodes[] + bot_cap
            st, p, _, ms = http_rpc(
                port2, "/rpc", link_id=6401, params={"bot_id": bot_id}, token=token, req_id=19
            )
            nodes = p["result"].get("nodes", []) if (st == 200 and p and p.get("ok")) else []
            caps = {n.get("device_id"): n.get("bot_cap") for n in nodes}
            ok_nodes = (
                st == 200
                and len(nodes) >= 5
                and all(bool(n.get("bot_cap")) for n in nodes)
                and "dev_win_green" in caps
                and "dev_office_grey" in caps
            )
            self.record(
                "D06",
                "http-cluster",
                "dev.node.list(6401) returns nodes[] with bot_cap",
                ok_nodes,
                ms,
                f"count={len(nodes)}, caps={caps}",
                http_status=st,
            )

            # D07: bot.exec_device.switch(6427) green OK, grey -209021, offline -209007 (no auto-switch)
            t0 = time.monotonic()
            st_g, p_g, _, _ = http_rpc(
                port2, "/rpc", link_id=6427,
                params={"bot_id": bot_id, "target_device_id": "dev_win_green"},
                token=token, req_id=20,
            )
            st_y, p_y, _, _ = http_rpc(
                port2, "/rpc", link_id=6427,
                params={"bot_id": bot_id, "target_device_id": "dev_office_grey"},
                token=token, req_id=21,
            )
            st_o, p_o, _, _ = http_rpc(
                port2, "/rpc", link_id=6427,
                params={"bot_id": bot_id, "target_device_id": "dev_mac_offline"},
                token=token, req_id=22,
            )
            st_chk, p_chk, _, _ = http_rpc(
                port2, "/rpc", link_id=6428, params={"bot_id": bot_id}, token=token, req_id=23
            )
            ms = (time.monotonic() - t0) * 1000.0
            cur_exec = p_chk["result"].get("exec_device_id") if (st_chk == 200 and p_chk and p_chk.get("ok")) else ""
            ec_grey = self._err_code(p_y)
            ec_off = self._err_code(p_o)
            ok_sw = (
                st_g == 200 and bool(p_g and p_g.get("ok"))
                and p_g["result"].get("exec_device_id") == "dev_win_green"
                and ec_grey == -209021
                and ec_off == -209007
                and cur_exec == "dev_win_green"
            )
            self.record(
                "D07",
                "http-cluster",
                "bot.exec_device.switch(6427) green OK / grey -209021 / offline -209007",
                ok_sw,
                ms,
                f"green_ok={bool(p_g and p_g.get('ok'))}, grey_err={ec_grey}, offline_err={ec_off}, cur_exec={cur_exec}",
                http_status=st_g,
            )

            # D08: bot.managed_devices.set(6429) allows green+grey, rejects tablet
            t0 = time.monotonic()
            st_m, p_m, _, _ = http_rpc(
                port2, "/rpc", link_id=6429,
                params={
                    "bot_id": bot_id,
                    "items": [
                        {"target_device_id": "dev_win_green", "enabled": True, "scope_mask": 7},
                        {"target_device_id": "dev_office_grey", "enabled": True, "scope_mask": 3},
                    ],
                },
                token=token, req_id=24,
            )
            st_t, p_t, _, _ = http_rpc(
                port2, "/rpc", link_id=6429,
                params={
                    "bot_id": bot_id,
                    "items": [{"target_device_id": "dev_ipad_ctrl", "enabled": True, "scope_mask": 7}],
                },
                token=token, req_id=25,
            )
            ms = (time.monotonic() - t0) * 1000.0
            mc = int(p_m["result"].get("managed_count", 0)) if (st_m == 200 and p_m and p_m.get("ok")) else 0
            ec_tab = self._err_code(p_t)
            ok_mgd = st_m == 200 and mc >= 2 and p_t is not None and p_t.get("ok") is False and ec_tab in (-209008, -100001)
            self.record(
                "D08",
                "http-cluster",
                "bot.managed_devices.set(6429) desktop green+grey OK, tablet rejected",
                ok_mgd,
                ms,
                f"managed_count={mc}, tablet_err={ec_tab}",
                http_status=st_m,
            )

            # D09: dev.remote_control.policy(6412) set true -> get true -> disconnect_all
            t0 = time.monotonic()
            st_s, p_s, _, _ = http_rpc(
                port2, "/rpc", link_id=6412,
                params={"action": "set", "allow_desktop_takeover": True},
                token=token, req_id=26,
            )
            st_get, p_get, _, _ = http_rpc(
                port2, "/rpc", link_id=6412, params={"action": "get"}, token=token, req_id=27
            )
            st_disc, p_disc, _, _ = http_rpc(
                port2, "/rpc", link_id=6412, params={"action": "disconnect_all"}, token=token, req_id=28
            )
            ms = (time.monotonic() - t0) * 1000.0
            ok_rc = (
                st_s == 200 and bool(p_s and p_s.get("ok")) and p_s["result"].get("allow_desktop_takeover") is True
                and st_get == 200 and bool(p_get and p_get.get("ok")) and p_get["result"].get("allow_desktop_takeover") is True
                and st_disc == 200 and bool(p_disc and p_disc.get("ok"))
            )
            self.record(
                "D09",
                "http-cluster",
                "dev.remote_control.policy(6412) set/get/disconnect_all",
                ok_rc,
                ms,
                f"set={p_s.get('result') if p_s else None}, disc={p_disc.get('result') if p_disc else None}",
                http_status=st_disc,
            )

            # D10: tool.attachment.save(5700) real content_b64 + sha256 + ../escape blocked
            raw_att = b"BotFlow Stage1 Attachment Payload 2026\n"
            exp_sha = hashlib.sha256(raw_att).hexdigest()
            b64_att = base64.b64encode(raw_att).decode("ascii")
            t0 = time.monotonic()
            st_a1, p_a1, _, _ = http_rpc(
                port2, "/rpc", link_id=5700,
                params={"work_dir": str(work_dir), "file_name": "stage1_sample.txt", "content_b64": b64_att},
                token=token, req_id=29,
            )
            st_a2, p_a2, _, _ = http_rpc(
                port2, "/rpc", link_id=5700,
                params={"work_dir": str(work_dir), "file_name": "../escape.txt", "content_b64": b64_att},
                token=token, req_id=30,
            )
            ms = (time.monotonic() - t0) * 1000.0
            saved_path = Path(p_a1["result"]["path"]) if (st_a1 == 200 and p_a1 and p_a1.get("ok") and "path" in p_a1.get("result", {})) else None
            got_sha = p_a1["result"].get("sha256") if (st_a1 == 200 and p_a1 and p_a1.get("ok")) else ""
            on_disk_ok = saved_path is not None and saved_path.is_file() and saved_path.read_bytes() == raw_att
            ec_esc = self._err_code(p_a2)
            ok_att = st_a1 == 200 and got_sha == exp_sha and on_disk_ok and p_a2 is not None and p_a2.get("ok") is False
            self.record(
                "D10",
                "http-tool",
                "tool.attachment.save(5700) content_b64 disk+sha256 & ../escape rejected",
                ok_att,
                ms,
                f"sha_match={got_sha == exp_sha}, on_disk={on_disk_ok}, escape_err={ec_esc}",
                http_status=st_a1,
                error_code=ec_esc,
            )

            # D11: sec.vault.upsert via plain /rpc rejected; via /rpc/sensitive succeeds; list 0 plaintext; delete OK
            secret_val = "Stage1Vault#TopSecret!999"
            t0 = time.monotonic()
            st_plain, p_plain, _, _ = http_rpc(
                port2, "/rpc", method="sec.vault.upsert",
                params={"scope": "https://s1.test", "username": "u1", "secret": secret_val},
                token=token, req_id=31,
            )
            st_sens, p_sens, raw_sens, _ = http_rpc(
                port2, "/rpc/sensitive", method="sec.vault.upsert",
                params={"scope": "https://s1.test", "username": "u1", "note": "stage1", "secret": secret_val},
                token=token, req_id=32,
            )
            ref_id = p_sens["result"].get("ref_id", "") if (st_sens == 200 and p_sens and p_sens.get("ok")) else ""
            # Give DB worker 30ms to flush async vault metadata upsert
            time.sleep(0.05)
            st_vl, p_vl, raw_vl, _ = http_rpc(
                port2, "/rpc", method="sec.vault.list", params={}, token=token, req_id=33
            )
            st_vd, p_vd, _, _ = http_rpc(
                port2, "/rpc", method="sec.vault.delete", params={"ref_id": ref_id}, token=token, req_id=34
            )
            ms = (time.monotonic() - t0) * 1000.0
            ec_plain = self._err_code(p_plain)
            zero_echo = (secret_val not in raw_sens) and (secret_val not in raw_vl)
            ok_vault = (
                st_plain == 400 and ec_plain == -202004
                and st_sens == 200 and bool(ref_id)
                and st_vl == 200 and bool(p_vl and p_vl.get("ok")) and (ref_id in raw_vl)
                and zero_echo
                and st_vd == 200 and bool(p_vd and p_vd.get("ok"))
            )
            self.record(
                "D11",
                "http-sensitive",
                "sec.vault.upsert (/rpc blocked, /rpc/sensitive OK, list 0 plaintext, delete OK)",
                ok_vault,
                ms,
                f"plain_http={st_plain}/err={ec_plain}, ref_id={ref_id}, in_list={ref_id in raw_vl}, zero_echo={zero_echo}, del_ok={bool(p_vd and p_vd.get('ok'))}",
                http_status=st_sens,
                error_code=ec_plain,
            )

            # D12: Live /ws unauthenticated frame rejected & closed
            t0 = time.monotonic()
            ws_unauth = SimpleWsClient("127.0.0.1", port2, "/ws")
            try:
                ws_unauth.send_text(json.dumps({"id": 100, "method": "dev.cluster.status", "params": {}}))
                reply_raw = ws_unauth.recv_text(timeout_s=3.0)
                reply_obj = json.loads(reply_raw)
                ec_ws = self._err_code(reply_obj)
                # Expect server closes socket right after
                closed_after = False
                try:
                    ws_unauth.recv_text(timeout_s=1.0)
                except (EOFError, OSError):
                    closed_after = True
                ok_ws_u = reply_obj.get("ok") is False and ec_ws == -100008 and closed_after
                det_ws_u = f"err={ec_ws}, closed_after={closed_after}"
            finally:
                ws_unauth.close()
            self.record(
                "D12",
                "ws-auth",
                "Live /ws rejects unauthenticated non-hello frame (-100008) & closes",
                ok_ws_u,
                (time.monotonic() - t0) * 1000.0,
                det_ws_u,
                error_code=ec_ws,
            )

            # D13: Live /ws first-frame dm.hello auth (no URL query token) + real M2 push delivery
            t0 = time.monotonic()
            ws_live = SimpleWsClient("127.0.0.1", port2, "/ws")
            ws_live.send_text(
                json.dumps(
                    {
                        "id": 200,
                        "method": "dm.hello",
                        "params": {
                            "role": "ui",
                            "device_form_factor": "desktop",
                            "role_tier": 20,
                            "token": token,
                        },
                    }
                )
            )
            hello_raw = ws_live.recv_text(timeout_s=3.0)
            hello_obj = json.loads(hello_raw)
            hello_ok = hello_obj.get("ok") is True and hello_obj.get("id") == 200

            # Trigger M2 push via HTTP chat.msg.send -> expect topic=4 (TOPIC_MSG) push frame on ws_live
            http_rpc(
                port2,
                "/rpc",
                link_id=5910,
                params={"conv_id": conv_id, "bot_id": bot_id, "client_msg_id": "s1-ws-push", "text": "Push Trigger"},
                token=token,
                req_id=35,
            )
            push_obj: dict[str, Any] | None = None
            deadline = time.monotonic() + 3.0
            while time.monotonic() < deadline:
                try:
                    fraw = ws_live.recv_text(timeout_s=1.5)
                    fobj = json.loads(fraw)
                    if "topic" in fobj and "seq" in fobj:
                        push_obj = fobj
                        break
                except (socket.timeout, TimeoutError):
                    break
            ws_live.close()
            ws_live = None
            ok_ws_push = hello_ok and push_obj is not None and int(push_obj.get("seq", 0)) >= 1
            self.record(
                "D13",
                "ws-push",
                "Live /ws dm.hello auth (in-frame token) + live M2 push frame received",
                ok_ws_push,
                (time.monotonic() - t0) * 1000.0,
                f"hello_ok={hello_ok}, push_topic={push_obj.get('topic') if push_obj else None}, push_seq={push_obj.get('seq') if push_obj else None}",
            )

            # D14: Serve real packages/ui/dist/ over HTTP & verify HTML, strict CSP, and all JS/CSS assets
            t0 = time.monotonic()
            dist_port = pick_free_port()
            handler_cls = functools.partial(_QuietHandler, directory=str(self.dist_dir))
            static_srv = http.server.ThreadingHTTPServer(("127.0.0.1", dist_port), handler_cls)
            srv_thread = threading.Thread(target=static_srv.serve_forever, daemon=True)
            srv_thread.start()

            conn = http.client.HTTPConnection("127.0.0.1", dist_port, timeout=5.0)
            try:
                conn.request("GET", "/index.html")
                r_idx = conn.getresponse()
                html = r_idx.read().decode("utf-8", errors="replace")
                idx_status = r_idx.status
            finally:
                conn.close()

            csp_m = re.search(r'http-equiv="Content-Security-Policy"\s+content="([^"]+)"', html, re.IGNORECASE)
            csp = csp_m.group(1) if csp_m else ""
            csp_ok = (
                bool(csp)
                and "unsafe-eval" not in csp.lower()
                and "default-src 'self'" in csp
                and "script-src 'self'" in csp
                and "object-src 'none'" in csp
            )
            asset_refs = re.findall(r'(?:src|href)="(\.?/assets/[^"]+)"', html)
            loaded_assets: list[str] = []
            missing_assets: list[str] = []
            for ref in asset_refs:
                req_path = "/" + ref.lstrip("./")
                c2 = http.client.HTTPConnection("127.0.0.1", dist_port, timeout=5.0)
                try:
                    c2.request("GET", req_path)
                    ra = c2.getresponse()
                    abytes = ra.read()
                    if ra.status == 200 and len(abytes) > 0:
                        loaded_assets.append(f"{req_path}({len(abytes)}B)")
                    else:
                        missing_assets.append(f"{req_path}(status={ra.status})")
                finally:
                    c2.close()

            ok_dist = (
                idx_status == 200
                and '<div id="app">' in html
                and csp_ok
                and len(asset_refs) >= 2
                and len(missing_assets) == 0
            )
            if not self.browser_probe["available"]:
                self.record(
                    "D14",
                    "desktop-browser",
                    "Headless browser render & strict CSP verification of packages/ui/dist/",
                    False,
                    (time.monotonic() - t0) * 1000.0,
                    (
                        f"BLOCKED: missing browser driver {self.browser_probe['missing']}; "
                        f"silent downgrade to static dist audit is forbidden "
                        f"(observed static_ok={ok_dist}, csp_ok={csp_ok}, assets={len(loaded_assets)}, missing={missing_assets})"
                    ),
                    blocked=True,
                    http_status=idx_status,
                )
            else:
                chrome_bin = str(self.browser_probe["tools"]["chromium"])
                try:
                    dom_proc = subprocess.run(
                        [
                            chrome_bin,
                            "--headless=new",
                            "--disable-gpu",
                            "--no-sandbox",
                            "--dump-dom",
                            f"http://127.0.0.1:{dist_port}/index.html",
                        ],
                        capture_output=True,
                        text=True,
                        timeout=20.0,
                    )
                    rendered_dom = dom_proc.stdout
                    dom_ok = dom_proc.returncode == 0 and 'id="app"' in rendered_dom and len(rendered_dom.strip()) > 120
                    self.record(
                        "D14",
                        "desktop-browser",
                        "Headless browser render & strict CSP verification of packages/ui/dist/",
                        ok_dist and dom_ok,
                        (time.monotonic() - t0) * 1000.0,
                        (
                            f"browser_rc={dom_proc.returncode}, dom_bytes={len(rendered_dom)}, "
                            f"csp_ok={csp_ok}, assets={loaded_assets}, missing={missing_assets}"
                        ),
                        http_status=idx_status,
                    )
                except (OSError, subprocess.SubprocessError) as exc:
                    self.record(
                        "D14",
                        "desktop-browser",
                        "Headless browser render & strict CSP verification of packages/ui/dist/",
                        False,
                        (time.monotonic() - t0) * 1000.0,
                        f"BLOCKED: browser launch failed ({exc})",
                        blocked=True,
                        http_status=idx_status,
                    )

            # D15: HTTP UI role cannot invoke dm.shutdown (DM_PERM), then graceful CLI dm.shutdown -> exit 0 & leaked_bytes=0
            st_ui_sd, p_ui_sd, _, ms_ui = http_rpc(port2, "/rpc", method="dm.shutdown", token=token, req_id=99)
            ec_ui_sd = self._err_code(p_ui_sd)
            rc_sd2, p_sd2, ms_cli = self.cli_shutdown(sock2, token)
            info2_end = d2.wait_exit()
            self.daemons.append(info2_end)
            ok_sd = (
                ec_ui_sd == -100008
                and rc_sd2 == 0
                and bool(p_sd2 and p_sd2.get("ok"))
                and info2_end.exit_code == 0
                and info2_end.leaked_bytes == 0
            )
            self.record(
                "D15",
                "lifecycle",
                "UI HTTP dm.shutdown rejected (DM_PERM) & CLI dm.shutdown clean exit (leaked_bytes=0)",
                ok_sd,
                ms_ui + ms_cli,
                f"ui_http={st_ui_sd}/err={ec_ui_sd}, cli_rc={rc_sd2}, daemon_rc={info2_end.exit_code}, leaked_bytes={info2_end.leaked_bytes}",
                http_status=st_ui_sd,
                error_code=ec_ui_sd,
            )

            # D16: Zero orphan botflow-core PIDs
            t0 = time.monotonic()
            alive = [pid for pid in self.pids if _pid_exists(pid)]
            self.record(
                "D16",
                "lifecycle",
                "Zero orphan botflow-core processes remain",
                len(alive) == 0,
                (time.monotonic() - t0) * 1000.0,
                f"pids={self.pids}, alive={alive}",
            )

        finally:
            if ws_live is not None:
                ws_live.close()
            if static_srv is not None:
                static_srv.shutdown()
                static_srv.server_close()
            if d1 is not None:
                d1.force_cleanup()
            if d2 is not None:
                d2.force_cleanup()
            shutil.rmtree(tmp_dir, ignore_errors=True)


def resolve_first_existing(candidates: tuple[Path, ...]) -> Path:
    for c in candidates:
        if c.exists():
            return c
    return candidates[0]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="BotFlow W4 Entry 2 Stage 1 Desktop HTTP/WS/dist live E2E suite"
    )
    parser.add_argument("--core-bin", type=Path, default=None)
    parser.add_argument("--cli-bin", type=Path, default=None)
    parser.add_argument("--dist-dir", type=Path, default=None)
    parser.add_argument("--out-json", type=Path, default=DEFAULT_OUT_JSON)
    args = parser.parse_args(argv)

    core_bin = (args.core_bin or resolve_first_existing(DEFAULT_CORE_CANDIDATES)).resolve()
    cli_bin = (args.cli_bin or resolve_first_existing(DEFAULT_CLI_CANDIDATES)).resolve()
    dist_dir = (args.dist_dir or resolve_first_existing(DEFAULT_DIST_CANDIDATES)).resolve()

    missing_deps: list[str] = []
    if not core_bin.is_file():
        missing_deps.append(f"botflow-core not found: {core_bin}")
    if not cli_bin.is_file():
        missing_deps.append(f"botflow-cli not found: {cli_bin}")
    if not dist_dir.is_dir():
        missing_deps.append(f"desktop UI dist dir not found: {dist_dir}")
    if missing_deps:
        reason = "; ".join(missing_deps)
        blocked_payload = {
            "stage": "Entry 2 Stage 1 — Desktop Automated Injection & Live Core HTTP/WS/Dist E2E (NOT Stage 2 physical device sign-off)",
            "generated_at_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "status": "BLOCKED",
            "blocked_reason": reason,
            "core_bin": str(core_bin),
            "dist_dir": str(dist_dir),
            "browser_probe": Stage1DesktopRunner._detect_headless_browser(),
            "summary": {
                "status": "BLOCKED",
                "total": 0,
                "passed": 0,
                "failed": 0,
                "blocked": 1,
                "pass_rate_pct": 0.0,
                "total_duration_ms": 0.0,
            },
            "daemons": [],
            "cases": [],
        }
        args.out_json.parent.mkdir(parents=True, exist_ok=True)
        args.out_json.write_text(json.dumps(blocked_payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(f"[entry2-stage1-desktop] BLOCKED: {reason}", file=sys.stderr)
        return EXIT_BLOCKED

    runner = Stage1DesktopRunner(core_bin=core_bin, cli_bin=cli_bin, dist_dir=dist_dir)
    t0 = time.monotonic()
    runner.run()
    total_ms = (time.monotonic() - t0) * 1000.0

    passed = sum(1 for c in runner.cases if c.passed and not c.blocked)
    blocked = sum(1 for c in runner.cases if c.blocked)
    failed = sum(1 for c in runner.cases if not c.passed and not c.blocked)
    total = len(runner.cases)

    if failed > 0:
        overall_status = "FAIL"
        exit_code = EXIT_FAIL
    elif blocked > 0 or not runner.browser_probe["available"] or total == 0:
        overall_status = "BLOCKED"
        exit_code = EXIT_BLOCKED
    else:
        overall_status = "PASS"
        exit_code = EXIT_PASS

    payload = {
        "stage": "Entry 2 Stage 1 — Desktop Automated Injection & Live Core HTTP/WS/Dist E2E (NOT Stage 2 physical device sign-off)",
        "generated_at_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "status": overall_status,
        "core_bin": str(core_bin),
        "dist_dir": str(dist_dir),
        "browser_probe": runner.browser_probe,
        "summary": {
            "status": overall_status,
            "total": total,
            "passed": passed,
            "failed": failed,
            "blocked": blocked,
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
            for d in runner.daemons
        ],
        "cases": [c.to_dict() for c in runner.cases],
    }
    args.out_json.parent.mkdir(parents=True, exist_ok=True)
    args.out_json.write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    print(
        f"\n[entry2-stage1-desktop] {overall_status} "
        f"(passed={passed}, failed={failed}, blocked={blocked}, total={total}, {total_ms:.1f}ms)"
    )
    print(f"[entry2-stage1-desktop] json: {args.out_json}")
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
