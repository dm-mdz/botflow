#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow Phase 3 Static Architecture Gate & Packaging/Role-Diff Verifier.

Implements BF-ARCH-01 .. BF-ARCH-15 (per docx/p3_detail/00 §5, 06 §5, 07 §3-4,
and docx/开源许可清单_v1.md):

  BF-ARCH-01  Layered unidirectional #include dependency check, svc DAG check & UI store 0-cycle check
  BF-ARCH-02  55-table exclusive SQL write isolation & main*/api cross-layer SELECT ratchet (incl. api/proxy 3 tables, ws_bot_work_dir)
  BF-ARCH-03  Zero OS conditional compilation macros & OS headers in src/
  BF-ARCH-04  Zero raw malloc/calloc/realloc/strdup/free & unsafe C APIs in src/
  BF-ARCH-05  File & module line-count budgets (main.c<=250, main*.c<=596 ratchet, C<=1500 [C skirting>1450 & anti-parasite default FAIL], ui svelte<=600/ts<=650 [warn>500], shell<=2200 [skirting>95%] & file<=350, dart<=800)
  BF-ARCH-06  Sensitive RPC frame flag (DM_FRAME_F_SENSITIVE) & dm_json_read_sensitive enforcement
  BF-ARCH-07  Schema single-source-of-truth zero-drift check via tools/gen_schema.py --check
  BF-ARCH-08  Frontend localStorage whitelist (UI prefs/drafts only; zero business state)
  BF-ARCH-09  Portable client AUD-15 isolation (zero tool.cu.lease.release / 5665 & zero local harness)
  BF-ARCH-10  DM core cleanliness (zero business words; zero OS/3rd-party header leaks in public headers)
  BF-ARCH-11  Open-source license redlines & banned closed-source/copyleft dependency scan
  BF-ARCH-12  Zero legacy dead tracks & fake controls (6402, dev.route.resolve, DM_EV_READY, etc.)
  BF-ARCH-13  Multi-client security boundary (Electron contextIsolation/nodeIntegration, portable role_tier=1)
  BF-ARCH-14  BF-261 dual-stage packaging manifest / version / SHA-256 / 6-OS completeness framework
  BF-ARCH-15  Zero test/mock hooks in production src/ & all clients (ui, shell, portable, native)
  BF-ARCH-16  Zero orphan public C functions in src/ (ratchet baseline with mandatory issue keys)
  BF-ARCH-17  Periodic task M5 sched_schedule registration check against tools/arch_periodic_tasks.json
  BF-ARCH-18  C function length (<=150), control nesting (<=4), and clang-format (ColumnLimit=100) ratchet

Additional CLI modes:
  --all                               Run BF-ARCH-01 .. BF-ARCH-18
  --strict-orphans                    Ignore orphan ratchet baseline (negative/audit verification)
  --strict-periodic                   Treat pending periodic tasks as active (negative/audit verification)
  --strict-style                      Ignore complexity/clang-format ratchet baseline (audit verification)
  --strict-reads                      BF-ARCH-02 strict mode: treat cross-layer SELECT ratchet baseline as 0
  --strict-skirting                   BF-ARCH-05 strict mode: also fail on >95% module budget ceiling-skirting (C >1450L is enforced by default)
  --strict-parasite                   BF-ARCH-05 compatibility flag (anti-parasite comments now FAIL by default; 0 allowed)
  --root <dir>                        Target repository root (default: parent of tools/)
  --check-packaging <all|os>          Enforce BF-ARCH-14 dual-stage BF-261 check
  --check-role-diff <role> [--base R] Verify git diff stays inside role exclusive whitelist (07 §3-4)
  --json                              Emit machine-readable JSON report
"""

from __future__ import annotations

import argparse
import fnmatch
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any


# ---------------------------------------------------------------------------
# Constants & Canonical Tables (Single Source of Truth from Design Specs)
# ---------------------------------------------------------------------------

# 55-table exclusive ownership whitelist (00 §5 + 01/02/03/04/05详设 + W2 ws_bot_work_dir)
# Key: table_name (lowercase), Value: canonical owner module tag
TABLE_OWNERS: dict[str, str] = {
    # DM (1 table)
    "dm_schema_version": "dm",
    # M3 svc/sync (3 tables)
    "sync_tombstone": "svc/sync",
    "sync_peer_cursor": "svc/sync",
    "sync_entity_hash": "svc/sync",
    # M4 svc/gate & svc/sec (5 tables)
    "sec_gate_pending": "svc/gate",
    "sec_grant": "svc/gate",
    "sec_delegate_rule": "svc/gate",
    "sec_vault_item": "svc/gate",
    "sec_audit_log": "svc/gate",
    # M5 svc/sched (1 table)
    "sched_cooldown": "svc/sched",
    # M6 svc/catalog & svc/usage (5 tables)
    "acct_provider": "svc/catalog",
    "acct_usage": "svc/catalog",
    "acct_budget": "svc/catalog",
    "acct_asset": "svc/catalog",
    "acct_asset_assign": "svc/catalog",
    # M7 svc/blob (1 table)
    "blob_index": "svc/blob",
    # B1 biz/workspace (5 tables)
    "chat_proj": "biz/workspace",
    "dev_proj_workspace": "biz/workspace",
    "ws_bot_work_dir": "biz/workspace",
    "bot_extra_dir": "biz/workspace",
    "proj_ui_pref": "biz/workspace",
    # B2 biz/chat (14 tables)
    "chat_role": "biz/chat",
    "chat_group": "biz/chat",
    "chat_bot": "biz/chat",
    "chat_bot_device_binding": "biz/chat",
    "chat_conv": "biz/chat",
    "chat_conv_member": "biz/chat",
    "chat_msg": "biz/chat",
    "chat_turn": "biz/chat",
    "chat_unread_pending": "biz/chat",
    "chat_session_ref": "biz/chat",
    "chat_mem_global": "biz/chat",
    "chat_mem_bot": "biz/chat",
    "chat_legacy_map": "biz/chat",
    "chat_import_log": "biz/chat",
    # B3 biz/task (5 tables)
    "task_item": "biz/task",
    "task_batch": "biz/task",
    "task_decision": "biz/task",
    "task_schedule": "biz/task",
    "task_pause": "biz/task",
    # B4 biz/tool (6 tables)
    "tool_browser_acl": "biz/tool",
    "tool_cu_audit": "biz/tool",
    "tool_review_comment": "biz/tool",
    "tool_attach_idx": "biz/tool",
    "tool_attach_policy": "biz/tool",
    "tool_attach_dir": "biz/tool",
    # B5 biz/cluster (6 tables)
    "dev_node": "biz/cluster",
    "dev_cluster_state": "biz/cluster",
    "dev_account_state": "biz/cluster",
    "dev_cluster_allowlist": "biz/cluster",
    "bot_managed_device": "biz/cluster",
    "dev_proj_sync_policy": "biz/cluster",
    # api/proxy (3 tables)
    "proxy_config": "api/proxy",
    "proxy_upstream": "api/proxy",
    "proxy_req_log": "api/proxy",
}

assert len(TABLE_OWNERS) == 55, f"Expected 55 tables, got {len(TABLE_OWNERS)}"

# Logical alias normalization for src/svc/ subdirectories
SVC_ALIAS: dict[str, str] = {
    "sec": "gate",
    "usage": "catalog",
}

# Allowed unidirectional dependencies inside L2 src/svc/ (00 §1.2)
SVC_ALLOWED_DEPS: dict[str, set[str]] = {
    "proc": set(),
    "sched": set(),
    "blob": set(),
    "push": {"sched"},
    "sync": {"sched"},
    "gate": {"push", "sync"},
    "catalog": {"proc", "push", "sched"},
}

# Allowed localStorage keys in desktop UI (06 §2.2)
LOCAL_STORAGE_WHITELIST_KEYS: set[str] = {
    "theme",
    "lang",
    "zoomFactor",
    "sidebarWidth",
    "workbenchWidth",
    "fileViewMode",
    "foldThinking",
    "spellcheck",
    "showCompanion",
    "minimizeToTray",
    "collapsedGroupIds",
}

LOCAL_STORAGE_WHITELIST_PREFIXES: tuple[str, ...] = (
    "bf.prefs.",
    "bf.draft.v3.",
)

LOCAL_STORAGE_FORBIDDEN_KEY_FRAGMENTS: tuple[str, ...] = (
    "pausedtaskids",
    "chat_",
    "bot_",
    "token",
    "session",
    "stages",
    "homemodules",
    "botuimeta",
    "handoff",
    "memory",
    "mcp_",
    "skill_",
    "prompt_",
    "secret",
    "password",
    "apikey",
    "api_key",
    "credential",
    "vault",
)

# 6-OS packaging target names (06 §5)
PACKAGING_TARGETS: tuple[str, ...] = (
    "win",
    "mac",
    "linux",
    "android",
    "ios",
    "harmony",
)

# Role exclusive writable path matrix (07 §3 & §4)
ROLE_WRITABLE_PREFIXES: dict[str, tuple[str, ...]] = {
    "C0": ("schema/", "docx/"),
    "P1": (
        "public/core/dm/",
        "public/core/libuv/",
        "public/core/mbedtls/",
        "public/core/mbedtls_user_config.h",
        "public/ext/",
        "public/plug/",
        "public/CMakeLists.txt",
        "CMakeLists.txt",
        "src/bf_mem_tags.h",
        "tools/",
        "test/unit/dm/",
    ),
    "P1-A": (
        "public/ext/proc_ext/",
        "public/ext/screen/",
        "test/unit/dm/proc/",
        "test/unit/dm/test_dm_proc*.c",
        "test/unit/dm/test_dm_pty*.c",
        "public/core/dm/test/test_dm_proc*.c",
        "public/core/dm/test/test_dm_pty*.c",
    ),
    "P1-B": (
        "public/ext/proto_http/",
        "public/ext/crypto/",
        "public/ext/third_party/monocypher/",
        "public/ext/third_party/llhttp/",
        "test/unit/dm/net_crypto/",
        "test/unit/dm/test_dm_http*.c",
        "test/unit/dm/test_dm_ws*.c",
        "test/unit/dm/test_dm_crypto*.c",
        "public/core/dm/test/test_dm_http*.c",
        "public/core/dm/test/test_dm_ws*.c",
        "public/core/dm/test/test_dm_crypto*.c",
    ),
    "P1-C": (
        "public/ext/db_sqlite/",
        "public/ext/json/",
        "public/ext/third_party/sqlite3/",
        "public/ext/third_party/yyjson/",
        "public/CMakeLists.txt",
        "public/core/dm/CMakeLists.txt",
        "public/ext/CMakeLists.txt",
        "CMakeLists.txt",
        "tools/",
        "test/unit/dm/db_json/",
        "test/unit/dm/test_dm_db*.c",
        "test/unit/dm/test_dm_sqlite*.c",
        "test/unit/dm/test_dm_json*.c",
        "public/core/dm/test/test_dm_db*.c",
        "public/core/dm/test/test_dm_sqlite*.c",
        "public/core/dm/test/test_dm_json*.c",
    ),
    "P2": ("src/svc/", "test/unit/svc/"),
    "P2-A": ("src/svc/proc/", "src/svc/sched/", "test/unit/svc/proc/", "test/unit/svc/sched/"),
    "P2-B": ("src/svc/push/", "src/svc/blob/", "test/unit/svc/push/", "test/unit/svc/blob/"),
    "P2-C": ("src/svc/sync/", "test/unit/svc/sync/"),
    "P2-D": (
        "src/svc/gate/",
        "src/svc/sec/",
        "src/svc/catalog/",
        "src/svc/usage/",
        "test/unit/svc/gate/",
        "test/unit/svc/sec/",
        "test/unit/svc/catalog/",
        "test/unit/svc/usage/",
    ),
    "P3": ("src/biz/", "src/main.c", "test/unit/biz/"),
    "P3-A": (
        "src/biz/workspace/",
        "src/biz/task/",
        "test/unit/biz/biz_workspace/",
        "test/unit/biz/biz_task/",
        "test/unit/biz_workspace/",
        "test/unit/biz_task/",
    ),
    "P3-B": ("src/biz/chat/", "test/unit/biz/biz_chat/", "test/unit/biz_chat/"),
    "P3-C": ("src/biz/tool/", "test/unit/biz/biz_tool/", "test/unit/biz_tool/"),
    "P3-D": ("src/biz/cluster/", "test/unit/biz/biz_cluster/", "test/unit/biz_cluster/"),
    "P4": ("src/api/", "public/plug/cmddm/", "test/unit/api/"),
    "P4-A": (
        "src/api/local_rpc/",
        "src/api/cli/",
        "public/plug/cmddm/",
        "test/unit/api/local_rpc/",
        "test/unit/api/cli/",
    ),
    "P4-B": (
        "src/api/agent_acp/",
        "src/api/mcp_server/",
        "test/unit/api/agent_acp/",
        "test/unit/api/mcp_server/",
    ),
    "P4-C": ("src/api/proxy/", "test/unit/api/proxy/"),
    "P5": ("clients/desktop/ui/", "clients/desktop/shell/"),
    "P5-A": (
        "clients/desktop/ui/src/rpc/",
        "clients/desktop/ui/src/stores/",
        "clients/desktop/ui/src/view/chrome/",
        "clients/desktop/ui/src/view/home/",
        "clients/desktop/ui/src/view/sidebar/",
        "clients/desktop/ui/src/view/chat/",
        "clients/desktop/ui/src/view/modals/",
    ),
    "P5-B": ("clients/desktop/ui/src/view/workbench/", "clients/desktop/ui/src/view/files/"),
    "P5-C": (
        "clients/desktop/ui/src/view/tasks/",
        "clients/desktop/ui/src/view/usage/",
        "clients/desktop/ui/src/view/tools/",
        "clients/desktop/ui/src/view/settings/",
        "clients/desktop/ui/src/lib/",
    ),
    "P5-D": ("clients/desktop/shell/",),
    "P6": ("clients/portable/lib/", "clients/portable/pubspec.yaml", "clients/portable/test/"),
    "P6-A": (
        "clients/portable/lib/shared/proto/",
        "clients/portable/lib/shared/state/",
        "clients/portable/lib/shared/media/",
        "clients/portable/lib/plat/",
        "clients/portable/pubspec.yaml",
    ),
    "P6-B": ("clients/portable/lib/shared/widgets/", "clients/portable/lib/layouts/phone/"),
    "P6-C": ("clients/portable/lib/layouts/tablet/",),
    "P7": (
        "clients/portable/plat/android/",
        "clients/portable/plat/ios/",
        "clients/portable/plat/harmony/",
        "packaging/",
    ),
    "P7-A": ("clients/portable/plat/android/", "packaging/android/", "packaging/linux/"),
    "P7-B": ("clients/portable/plat/ios/", "packaging/ios/", "packaging/mac/"),
    "P7-C": ("clients/portable/plat/harmony/", "packaging/harmony/", "packaging/win/"),
    "P8": (
        "tools/check_arch.py",
        "test/gates/",
        "test/cli/",
        "test/e2e_desktop/",
        "test/e2e_portable/",
        "test/real_devices/",
        "test/reports/",
        "test/README.md",
    ),
    "P8-A": (
        "tools/check_arch.py",
        "test/gates/",
        "test/cli/",
        "test/e2e_desktop/",
        "test/e2e_portable/",
        "test/real_devices/",
        "test/reports/",
        "test/README.md",
    ),
    "P8-B": ("test/e2e_desktop/", "test/e2e_portable/", "test/reports/"),
    "P8-C": ("test/real_devices/", "test/reports/"),
}


# ---------------------------------------------------------------------------
# Data Structures
# ---------------------------------------------------------------------------

@dataclass
class Finding:
    gate: str
    file: str
    line: int
    message: str

    def to_dict(self) -> dict[str, Any]:
        return {
            "gate": self.gate,
            "file": self.file,
            "line": self.line,
            "message": self.message,
        }


@dataclass
class GateResult:
    gate: str
    name: str
    passed: bool
    summary: str
    skipped: bool = False
    findings: list[Finding] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    extra: dict[str, Any] = field(default_factory=dict)

    def to_dict(self) -> dict[str, Any]:
        d: dict[str, Any] = {
            "gate": self.gate,
            "name": self.name,
            "passed": self.passed,
            "skipped": self.skipped,
            "summary": self.summary,
            "findings": [f.to_dict() for f in self.findings],
        }
        if self.warnings:
            d["warnings"] = list(self.warnings)
        if self.extra:
            d.update(self.extra)
        return d


@dataclass
class CheckContext:
    root: Path
    packaging_target: str | None = None
    staging_dir: Path | None = None
    artifact_path: Path | None = None
    strict_orphans: bool = False
    strict_periodic: bool = False
    strict_style: bool = False
    strict_reads: bool = False
    strict_skirting: bool = False
    strict_parasite: bool = False
    report_bloat: bool = False


# ---------------------------------------------------------------------------
# File & Text Scanning Utilities
# ---------------------------------------------------------------------------

IGNORE_DIRS: set[str] = {
    ".git",
    "node_modules",
    "build",
    "dist",
    ".dart_tool",
    ".gradle",
    "__pycache__",
    ".pytest_cache",
    ".venv",
    "venv",
    "Pods",
    "oh_modules",
}


def rel_posix(root: Path, path: Path) -> str:
    try:
        return path.relative_to(root).as_posix()
    except ValueError:
        return path.as_posix()


def iter_files(
    base_dir: Path,
    exts: set[str] | None = None,
    filenames: set[str] | None = None,
    exclude_subpaths: tuple[str, ...] = (),
) -> list[Path]:
    """Deterministically enumerate files under base_dir."""
    if not base_dir.exists():
        return []
    result: list[Path] = []
    for dirpath, dirnames, fnames in os.walk(base_dir):
        dirnames[:] = sorted(d for d in dirnames if d not in IGNORE_DIRS)
        cur_dir = Path(dirpath)
        for fname in sorted(fnames):
            fpath = cur_dir / fname
            if exts is not None or filenames is not None:
                ext_ok = exts is not None and fpath.suffix.lower() in exts
                name_ok = filenames is not None and fname in filenames
                if not (ext_ok or name_ok):
                    continue
            posix_str = fpath.as_posix()
            if any(sub in posix_str for sub in exclude_subpaths):
                continue
            result.append(fpath)
    return result


def read_text_safe(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except UnicodeDecodeError:
        return path.read_text(encoding="utf-8", errors="ignore")


def strip_c_like_comments(text: str, strip_strings: bool = False) -> str:
    """Strip /* */ and // comments (and optionally string/char literals) while preserving line numbers."""
    out: list[str] = []
    i = 0
    n = len(text)
    state = "NORMAL"
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "NORMAL":
            if ch == "/" and nxt == "/":
                state = "LINE_COMMENT"
                out.append("  ")
                i += 2
                continue
            if ch == "/" and nxt == "*":
                state = "BLOCK_COMMENT"
                out.append("  ")
                i += 2
                continue
            if ch == '"':
                state = "DQUOTE"
                out.append(" " if strip_strings else ch)
                i += 1
                continue
            if ch == "'":
                state = "SQUOTE"
                out.append(" " if strip_strings else ch)
                i += 1
                continue
            out.append(ch)
            i += 1
        elif state == "LINE_COMMENT":
            if ch == "\n":
                state = "NORMAL"
                out.append("\n")
            else:
                out.append(" ")
            i += 1
        elif state == "BLOCK_COMMENT":
            if ch == "*" and nxt == "/":
                state = "NORMAL"
                out.append("  ")
                i += 2
                continue
            out.append("\n" if ch == "\n" else " ")
            i += 1
        elif state == "DQUOTE":
            if ch == "\\" and i + 1 < n:
                out.append("  " if strip_strings else text[i : i + 2])
                if text[i + 1] == "\n":
                    out[-1] = " \n" if strip_strings else "\\\n"
                i += 2
                continue
            if ch == '"':
                state = "NORMAL"
                out.append(" " if strip_strings else ch)
                i += 1
                continue
            out.append("\n" if ch == "\n" else (" " if strip_strings else ch))
            i += 1
        elif state == "SQUOTE":
            if ch == "\\" and i + 1 < n:
                out.append("  " if strip_strings else text[i : i + 2])
                i += 2
                continue
            if ch == "'":
                state = "NORMAL"
                out.append(" " if strip_strings else ch)
                i += 1
                continue
            out.append("\n" if ch == "\n" else (" " if strip_strings else ch))
            i += 1
    return "".join(out)


def line_number_at(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def extract_c_string_chunks(text_no_comments: str) -> list[tuple[int, str]]:
    """
    Extract concatenated adjacent C string literals with their starting line number.
    e.g. "INSERT INTO " \n "chat_msg VALUES(?)" -> (line_no, "INSERT INTO chat_msg VALUES(?)")
    """
    token_re = re.compile(r'"((?:\\.|[^"\\])*)"')
    chunks: list[tuple[int, str]] = []
    pos = 0
    n = len(text_no_comments)
    while pos < n:
        m = token_re.search(text_no_comments, pos)
        if not m:
            break
        start_line = line_number_at(text_no_comments, m.start())
        parts = [m.group(1)]
        end_pos = m.end()
        while True:
            ws_pos = end_pos
            while ws_pos < n and text_no_comments[ws_pos] in " \t\r\n\\":
                ws_pos += 1
            m2 = token_re.match(text_no_comments, ws_pos)
            if not m2:
                break
            parts.append(m2.group(1))
            end_pos = m2.end()
        combined = "".join(parts)
        combined = (
            combined.replace("\\n", " ")
            .replace("\\r", " ")
            .replace("\\t", " ")
            .replace('\\"', '"')
        )
        chunks.append((start_line, combined))
        pos = end_pos
    return chunks


def extract_c_functions(raw_text: str) -> list[tuple[str, int, int, int, str]]:
    """
    Extract top-level C functions as (func_name, start_line, body_start, body_end, body_with_strings).
    Uses comment-and-string-stripped copy (same length) for exact brace matching,
    and slices comment-stripped copy (strings preserved) for body inspection.
    """
    cleaned = strip_c_like_comments(raw_text, strip_strings=False)
    stripped = strip_c_like_comments(raw_text, strip_strings=True)
    assert len(cleaned) == len(stripped)

    non_func_kw = {"if", "for", "while", "switch", "else", "do", "struct", "union", "enum", "typedef"}
    funcs: list[tuple[str, int, int, int, str]] = []

    depth = 0
    cur_start = -1
    cur_name = ""
    cur_line = 1
    n = len(stripped)
    i = 0
    while i < n:
        ch = stripped[i]
        if ch == "{":
            if depth == 0:
                # Inspect header immediately preceding '{' back to previous ';', '}', or start
                j = i - 1
                while j >= 0 and stripped[j] in " \t\r\n":
                    j -= 1
                if j >= 0 and stripped[j] == ")":
                    # Find matching '(' for parameter list
                    pdepth = 1
                    k = j - 1
                    while k >= 0 and pdepth > 0:
                        if stripped[k] == ")":
                            pdepth += 1
                        elif stripped[k] == "(":
                            pdepth -= 1
                        k -= 1
                    # Identifier immediately before '(' is the function name
                    id_end = k
                    while id_end >= 0 and stripped[id_end] in " \t\r\n":
                        id_end -= 1
                    id_start = id_end
                    while id_start >= 0 and (stripped[id_start].isalnum() or stripped[id_start] == "_"):
                        id_start -= 1
                    cand_name = stripped[id_start + 1 : id_end + 1]
                    # Reject struct/macro/assignment initializers
                    sig_prefix_start = max(
                        stripped.rfind(";", 0, id_start + 1),
                        stripped.rfind("}", 0, id_start + 1),
                    )
                    sig_prefix = stripped[sig_prefix_start + 1 : id_start + 1]
                    last_sig_line = sig_prefix.splitlines()[-1] if sig_prefix.splitlines() else ""
                    if (
                        cand_name
                        and cand_name not in non_func_kw
                        and "=" not in sig_prefix
                        and "#" not in last_sig_line
                    ):
                        cur_name = cand_name
                        cur_start = i
                        cur_line = line_number_at(stripped, id_start + 1)
                    else:
                        cur_name = ""
                        cur_start = -1
                else:
                    cur_name = ""
                    cur_start = -1
            depth += 1
        elif ch == "}":
            if depth > 0:
                depth -= 1
                if depth == 0 and cur_start >= 0 and cur_name:
                    funcs.append((cur_name, cur_line, cur_start, i + 1, cleaned[cur_start : i + 1]))
                    cur_name = ""
                    cur_start = -1
        i += 1
    return funcs


def normalize_svc_module(mod: str) -> str:
    return SVC_ALIAS.get(mod, mod)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


# ---------------------------------------------------------------------------
# BF-ARCH-01: Layered Unidirectional Dependency Check
# ---------------------------------------------------------------------------

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]', re.MULTILINE)
UI_STORE_SCRIPT_BLOCK_RE = re.compile(
    r"<script\b[^>]*>(.*?)</script>", re.IGNORECASE | re.DOTALL
)
UI_STORE_FROM_IMPORT_RE = re.compile(
    r"""^\s*(import|export)\b([^;]*?)\bfrom\s*['"]([^'"]+)['"]""",
    re.MULTILINE,
)
UI_STORE_SIDE_EFFECT_IMPORT_RE = re.compile(
    r"""^\s*import\s+['"]([^'"]+)['"]""",
    re.MULTILINE,
)


def _is_type_only_es_clause(clause: str) -> bool:
    c = clause.strip()
    if re.match(r"^type\b", c):
        return True
    if c.startswith("{") and c.endswith("}"):
        inner = c[1:-1].strip()
        if not inner:
            return True
        specs = [s.strip() for s in inner.split(",") if s.strip()]
        if specs and all(re.match(r"^type\b", s) for s in specs):
            return True
    return False


def _resolve_ui_store_import(
    stores_resolved: Path, src_file: Path, spec: str
) -> Path | None:
    if not spec.startswith("."):
        return None
    raw_target = (src_file.parent / spec).resolve()
    candidates: list[Path] = [raw_target]
    if raw_target.suffix in (".js", ".mjs"):
        stem_base = raw_target.with_suffix("")
        candidates.extend(
            [
                Path(f"{stem_base}.ts"),
                Path(f"{stem_base}.svelte.ts"),
                Path(f"{stem_base}.svelte"),
            ]
        )
    candidates.extend(
        [
            Path(f"{raw_target}.ts"),
            Path(f"{raw_target}.svelte"),
            Path(f"{raw_target}.svelte.ts"),
            raw_target / "index.ts",
            raw_target / "index.svelte",
        ]
    )
    for cand in candidates:
        if cand.is_file():
            try:
                cand.relative_to(stores_resolved)
            except ValueError:
                return None
            return cand
    return None


def detect_ui_store_import_cycles(root: Path) -> tuple[int, list[tuple[str, int, str]]]:
    """Static ES/TS circular value-import detector for clients/desktop/ui/src/stores/**/*.{ts,svelte}.

    Returns (store_file_count, [(rel_file, line_no, cycle_chain), ...]).
    """
    stores_dir = root / "clients/desktop/ui/src/stores"
    if not stores_dir.is_dir():
        return 0, []
    stores_resolved = stores_dir.resolve()

    store_files: list[Path] = []
    for fpath in iter_files(stores_dir, exts={".ts", ".svelte"}):
        rel_parts = fpath.relative_to(stores_dir).parts
        if "__tests__" in rel_parts[:-1]:
            continue
        lname = fpath.name.lower()
        if lname.endswith((".test.ts", ".spec.ts")):
            continue
        store_files.append(fpath)

    # node (rel to stores_dir) -> {target_rel: first_lineno}
    graph: dict[str, dict[str, int]] = {}
    node_to_repo_rel: dict[str, str] = {}
    for fpath in store_files:
        node = fpath.resolve().relative_to(stores_resolved).as_posix()
        graph[node] = {}
        node_to_repo_rel[node] = rel_posix(root, fpath)
        raw = read_text_safe(fpath)
        if fpath.suffix.lower() == ".svelte":
            # Replace non-script regions with newlines to preserve line numbers
            pieces: list[str] = []
            last = 0
            for sm in UI_STORE_SCRIPT_BLOCK_RE.finditer(raw):
                pieces.append("\n" * raw[last : sm.start(1)].count("\n"))
                pieces.append(sm.group(1))
                last = sm.end(1)
            source_text = "".join(pieces)
        else:
            source_text = raw

        cleaned = strip_c_like_comments(source_text, strip_strings=False)

        for m in UI_STORE_FROM_IMPORT_RE.finditer(cleaned):
            clause = m.group(2)
            spec = m.group(3)
            if _is_type_only_es_clause(clause):
                continue
            target = _resolve_ui_store_import(stores_resolved, fpath, spec)
            if target is not None:
                tnode = target.resolve().relative_to(stores_resolved).as_posix()
                ln = line_number_at(cleaned, m.start())
                if tnode not in graph[node]:
                    graph[node][tnode] = ln

        for m in UI_STORE_SIDE_EFFECT_IMPORT_RE.finditer(cleaned):
            spec = m.group(1)
            target = _resolve_ui_store_import(stores_resolved, fpath, spec)
            if target is not None:
                tnode = target.resolve().relative_to(stores_resolved).as_posix()
                ln = line_number_at(cleaned, m.start())
                if tnode not in graph[node]:
                    graph[node][tnode] = ln

    visited: set[str] = set()
    in_stack: set[str] = set()
    seen_cycles: set[tuple[str, ...]] = set()
    cycles: list[tuple[str, int, str]] = []

    def dfs(u: str, path: list[str]) -> None:
        visited.add(u)
        in_stack.add(u)
        for v in sorted(graph.get(u, ())):
            if v in in_stack:
                idx = path.index(v)
                cyc_nodes = path[idx:]
                min_i = min(range(len(cyc_nodes)), key=lambda i: cyc_nodes[i])
                canon = tuple(cyc_nodes[min_i:] + cyc_nodes[:min_i])
                if canon not in seen_cycles:
                    seen_cycles.add(canon)
                    chain = " -> ".join(list(canon) + [canon[0]])
                    cycles.append((node_to_repo_rel[u], graph[u][v], chain))
            elif v not in visited:
                dfs(v, path + [v])
        in_stack.remove(u)

    for node in sorted(graph):
        if node not in visited:
            dfs(node, [node])

    return len(store_files), cycles


def check_bf_arch_01(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-01"
    name = "Layered unidirectional dependency matrix, svc DAG & UI store 0-cycle check"
    findings: list[Finding] = []
    root = ctx.root

    # 1. L1 public/core/dm/ and public/ext/ (excl. third_party/) must never include upper layers
    dm_files = iter_files(root / "public/core/dm", exts={".c", ".h"})
    ext_root = root / "public/ext"
    if ext_root.is_dir():
        for fpath in iter_files(ext_root, exts={".c", ".h"}):
            if not rel_posix(root, fpath).startswith("public/ext/third_party/"):
                dm_files.append(fpath)
    for fpath in dm_files:
        rel = rel_posix(root, fpath)
        cleaned = strip_c_like_comments(read_text_safe(fpath))
        for m in INCLUDE_RE.finditer(cleaned):
            inc = m.group(2).replace("\\", "/")
            if any(
                seg in inc
                for seg in ("src/", "svc/", "biz/", "api/", "clients/", "bf_")
            ):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        line_number_at(cleaned, m.start()),
                        f"L1 DM/ext must not include upper-layer header: {inc}",
                    )
                )

    # 2. L2~L4 src/ include rules + svc DAG cycle detection
    svc_graph: dict[str, set[str]] = {}
    src_files = iter_files(root / "src", exts={".c", ".h"})
    for fpath in src_files:
        rel = rel_posix(root, fpath)
        parts = rel.split("/")  # e.g. ['src', 'svc', 'proc', 'bf_svc_proc.h']
        cleaned = strip_c_like_comments(read_text_safe(fpath))
        layer = parts[1] if len(parts) > 2 else ""
        mod = parts[2] if len(parts) > 3 else ""

        for m in INCLUDE_RE.finditer(cleaned):
            inc = m.group(2).replace("\\", "/")
            lineno = line_number_at(cleaned, m.start())

            # Resolve relative include to src-relative path if possible
            resolved_rel = ""
            if m.group(1) == '"':
                cand = (fpath.parent / inc).resolve()
                try:
                    resolved_rel = cand.relative_to(root.resolve()).as_posix()
                except ValueError:
                    resolved_rel = ""
                if not resolved_rel.startswith("src/"):
                    cand2 = (root / "src" / inc).resolve()
                    try:
                        r2 = cand2.relative_to(root.resolve()).as_posix()
                        if r2.startswith("src/"):
                            resolved_rel = r2
                    except ValueError:
                        pass

            inc_lower = inc.lower()
            target_parts = resolved_rel.split("/") if resolved_rel.startswith("src/") else []
            target_layer = target_parts[1] if len(target_parts) > 2 else ""
            target_mod = target_parts[2] if len(target_parts) > 3 else ""

            # Fallback textual layer detection if file doesn't exist yet on disk
            if not target_layer:
                for lyr in ("svc", "biz", "api"):
                    m_lyr = re.search(rf'(?:^|/){lyr}/([a-zA-Z0-9_]+)/', inc)
                    if m_lyr:
                        target_layer = lyr
                        target_mod = m_lyr.group(1)
                        break

            # Forbid src/ from including DM/ext private internal sources
            if re.search(r"public/(?:core/dm|ext/[^/]+)/src/", inc):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        lineno,
                        f"src/ must not include DM/ext private source header: {inc}",
                    )
                )

            # Cross-module internal header ban (*_internal.h, *_priv.h)
            inc_base = Path(inc).name.lower()
            is_internal_hdr = inc_base.endswith("_internal.h") or inc_base.endswith("_priv.h")
            if is_internal_hdr and target_layer in ("svc", "biz", "api"):
                if (target_layer != layer) or (
                    normalize_svc_module(target_mod) != normalize_svc_module(mod)
                ):
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            lineno,
                            f"Cross-module internal header include forbidden: {inc}",
                        )
                    )

            if layer == "common":
                if target_layer in ("svc", "biz", "api") or any(
                    k in inc_lower for k in ("svc/", "biz/", "api/", "bf_svc_", "bf_biz_", "bf_api_", "bf_rpc_")
                ):
                    findings.append(
                        Finding(gate, rel, lineno, f"L1 src/common/ must not include svc/biz/api header: {inc}")
                    )

            elif layer == "svc":
                if target_layer in ("biz", "api") or any(
                    k in inc_lower for k in ("biz/", "api/", "bf_biz_", "bf_api_", "bf_rpc_")
                ):
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            lineno,
                            f"L2 src/svc/{mod} must not include L3/L4 header: {inc}",
                        )
                    )
                elif target_layer == "svc" and target_mod:
                    src_norm = normalize_svc_module(mod)
                    dst_norm = normalize_svc_module(target_mod)
                    if src_norm != dst_norm:
                        svc_graph.setdefault(src_norm, set()).add(dst_norm)
                        allowed = SVC_ALLOWED_DEPS.get(src_norm, set())
                        if dst_norm not in allowed:
                            findings.append(
                                Finding(
                                    gate,
                                    rel,
                                    lineno,
                                    f"L2 src/svc/{mod} ({src_norm}) forbidden dependency on svc/{target_mod} ({dst_norm}); allowed: {sorted(allowed)}",
                                )
                            )

            elif layer == "biz":
                if target_layer == "api" or any(
                    k in inc_lower for k in ("api/", "bf_api_")
                ):
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            lineno,
                            f"L3 src/biz/{mod} must not include L4 header: {inc}",
                        )
                    )

            elif layer == "api":
                if target_layer == "api" and target_mod and target_mod != mod:
                    # Generated contract header (*_gen.h, e.g. api/local_rpc/bf_rpc_gen.h) is allowed
                    if not inc_base.endswith("_gen.h"):
                        findings.append(
                            Finding(
                                gate,
                                rel,
                                lineno,
                                f"L4 src/api/{mod} must not include sibling api/{target_mod} header: {inc}",
                            )
                        )

    # Cycle detection in svc_graph
    visited: set[str] = set()
    in_stack: set[str] = set()

    def dfs(node: str, path: list[str]) -> None:
        visited.add(node)
        in_stack.add(node)
        for nxt in sorted(svc_graph.get(node, set())):
            if nxt in in_stack:
                cycle = " -> ".join(path + [nxt])
                findings.append(
                    Finding(gate, "src/svc/", 0, f"Cyclic L2 svc dependency detected: {cycle}")
                )
            elif nxt not in visited:
                dfs(nxt, path + [nxt])
        in_stack.remove(node)

    for node in sorted(svc_graph):
        if node not in visited:
            dfs(node, [node])

    # 3. L5 clients/ must not import backend C implementation layers
    l5_import_re = re.compile(
        r"""(?:import|export|from|require|#include)\s*[\(\s'"<]*([^'"\)\n>]+)"""
    )
    for l5_dir in (root / "clients",):
        for fpath in iter_files(
            l5_dir, exts={".ts", ".js", ".svelte", ".dart", ".c", ".h"}
        ):
            rel = rel_posix(root, fpath)
            cleaned = strip_c_like_comments(read_text_safe(fpath))
            for m in l5_import_re.finditer(cleaned):
                target = m.group(1).replace("\\", "/")
                if any(
                    bad in target
                    for bad in (
                        "src/svc/",
                        "src/biz/",
                        "src/api/",
                        "public/core/dm/src/",
                        "public/ext/",
                    )
                ):
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            line_number_at(cleaned, m.start()),
                            f"L5 client must not reference backend internals: {target}",
                        )
                    )

    # 4. L5 Desktop UI stores 0-circular-import DAG check
    ui_store_count, ui_store_cycles = detect_ui_store_import_cycles(root)
    for cyc_file, cyc_line, cyc_chain in ui_store_cycles:
        findings.append(
            Finding(
                gate,
                cyc_file,
                cyc_line,
                f"[UI_STORE_CYCLE] Circular ES/TS import in clients/desktop/ui/src/stores/: {cyc_chain}",
            )
        )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=(
            f"0 layer/DAG violations (UI store cycles=0 across {ui_store_count} files)"
            if passed
            else f"{len(findings)} dependency violation(s) (UI store cycles={len(ui_store_cycles)})"
        ),
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-02: 55-Table Exclusive SQL Write Isolation
# ---------------------------------------------------------------------------

SQL_SCHEMA_PREFIX = r"(?:(?:main|temp)\s*\.\s*)?"

SQL_WRITE_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    (
        "INSERT",
        re.compile(
            r"\bINSERT\s+(?:OR\s+(?:ABORT|FAIL|IGNORE|REPLACE|ROLLBACK)\s+)?INTO\s+"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?",
            re.IGNORECASE,
        ),
    ),
    (
        "REPLACE",
        re.compile(
            r"\bREPLACE\s+INTO\s+"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?",
            re.IGNORECASE,
        ),
    ),
    (
        "UPDATE",
        re.compile(
            r"\bUPDATE\s+(?:OR\s+(?:ABORT|FAIL|IGNORE|REPLACE|ROLLBACK)\s+)?"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?"
            + r"(?:\s+(?:AS\s+)?[A-Za-z_][A-Za-z0-9_]*)?\s+SET\b",
            re.IGNORECASE,
        ),
    ),
    (
        "DELETE",
        re.compile(
            r"\bDELETE\s+FROM\s+"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?"
            + r"(?:\s+(?:AS\s+)?[A-Za-z_][A-Za-z0-9_]*)?",
            re.IGNORECASE,
        ),
    ),
    (
        "CREATE TABLE",
        re.compile(
            r"\bCREATE\s+(?:TEMP\s+|TEMPORARY\s+)?TABLE\s+(?:IF\s+NOT\s+EXISTS\s+)?"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?",
            re.IGNORECASE,
        ),
    ),
    (
        "ALTER TABLE",
        re.compile(
            r"\bALTER\s+TABLE\s+"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?",
            re.IGNORECASE,
        ),
    ),
    (
        "DROP TABLE",
        re.compile(
            r"\bDROP\s+TABLE\s+(?:IF\s+EXISTS\s+)?"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?",
            re.IGNORECASE,
        ),
    ),
)


SQL_SELECT_KW_RE = re.compile(r"\bSELECT\b", re.IGNORECASE)
SQL_READ_TABLE_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    (
        "SELECT FROM",
        re.compile(
            r"\bFROM\s+"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?",
            re.IGNORECASE,
        ),
    ),
    (
        "JOIN",
        re.compile(
            r"\bJOIN\s+"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?",
            re.IGNORECASE,
        ),
    ),
    (
        "FROM COMMA",
        re.compile(
            r"\bFROM\s+"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?[A-Za-z_][A-Za-z0-9_]*[`\"'\]]?"
            + r"(?:\s+(?:AS\s+)?[A-Za-z_][A-Za-z0-9_]*)?\s*,\s*"
            + SQL_SCHEMA_PREFIX
            + r"[`\"'\[]?([A-Za-z_][A-Za-z0-9_]*)[`\"'\]]?",
            re.IGNORECASE,
        ),
    ),
)

SQL_READ_BASELINE_REL = "tools/arch_sql_read_baseline.json"


def _load_sql_read_baseline(root: Path) -> tuple[dict[str, int], str | None]:
    """Load BF-ARCH-02 cross-layer SELECT ratchet baseline (fallback to tool dir for isolated repos)."""
    cand = root / SQL_READ_BASELINE_REL
    if not cand.is_file():
        fallback = Path(__file__).resolve().parent / "arch_sql_read_baseline.json"
        if fallback.is_file():
            cand = fallback
        else:
            return {}, None
    try:
        raw = json.loads(read_text_safe(cand))
    except (OSError, json.JSONDecodeError, ValueError) as exc:
        return {}, f"Invalid JSON in {SQL_READ_BASELINE_REL}: {exc}"
    entries = raw.get("cross_layer_reads", {})
    if not isinstance(entries, dict):
        return {}, f"{SQL_READ_BASELINE_REL} missing dict 'cross_layer_reads'"
    limits: dict[str, int] = {}
    for key, val in entries.items():
        if isinstance(val, dict) and isinstance(val.get("max_count"), int) and val["max_count"] >= 0:
            limits[str(key)] = int(val["max_count"])
        else:
            return {}, f"{SQL_READ_BASELINE_REL} entry '{key}' missing non-negative int 'max_count'"
    return limits, None


def _is_cross_layer_read_scope(rel: str) -> bool:
    """Return True if path is under src/main* or src/api/."""
    parts = rel.split("/")
    if len(parts) == 2 and parts[0] == "src" and parts[1].startswith("main"):
        return True
    if len(parts) >= 3 and parts[0] == "src" and parts[1] == "api":
        return True
    return False


def module_owner_for_src_file(rel: str) -> str:
    """Return canonical module owner tag for a path under src/."""
    parts = rel.split("/")
    if len(parts) == 2 and parts[0] == "src" and parts[1].startswith("main"):
        return "main"
    if len(parts) >= 3:
        layer, mod = parts[1], parts[2]
        if layer == "svc":
            return f"svc/{normalize_svc_module(mod)}"
        if layer in ("biz", "api"):
            return f"{layer}/{mod}"
    return "unknown"


def check_bf_arch_02(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-02"
    name = "55-table exclusive SQL write isolation & cross-layer SELECT ratchet"
    findings: list[Finding] = []
    root = ctx.root

    read_baseline, baseline_err = _load_sql_read_baseline(root)
    if baseline_err:
        findings.append(Finding(gate, SQL_READ_BASELINE_REL, 0, baseline_err))

    cross_reads: list[dict[str, Any]] = []
    reads_by_key: dict[str, list[dict[str, Any]]] = {}

    src_files = iter_files(root / "src", exts={".c", ".h"})
    for fpath in src_files:
        rel = rel_posix(root, fpath)
        caller_owner = module_owner_for_src_file(rel)
        check_reads = _is_cross_layer_read_scope(rel)
        cleaned = strip_c_like_comments(read_text_safe(fpath))
        for start_line, chunk in extract_c_string_chunks(cleaned):
            for op_name, pat in SQL_WRITE_PATTERNS:
                for m in pat.finditer(chunk):
                    table = m.group(1).lower()
                    # Ignore SQL placeholder tokens like %s or sqlite internal pragma/temp helpers
                    if table.startswith("sqlite_"):
                        continue
                    expected_owner = TABLE_OWNERS.get(table)
                    if expected_owner is None:
                        findings.append(
                            Finding(
                                gate,
                                rel,
                                start_line,
                                f"SQL {op_name} targets unregistered table '{table}' (not in 55-table whitelist)",
                            )
                        )
                    elif expected_owner != caller_owner:
                        findings.append(
                            Finding(
                                gate,
                                rel,
                                start_line,
                                f"Cross-module SQL {op_name} on '{table}' by '{caller_owner}' (exclusive owner: '{expected_owner}')",
                            )
                        )

            # BF-361: Cross-layer raw SELECT / JOIN read guard in src/main* & src/api/
            if check_reads:
                sel_m = SQL_SELECT_KW_RE.search(chunk)
                if sel_m is not None:
                    sub = chunk[sel_m.start() :]
                    hit_tables: dict[str, str] = {}
                    for _rop, rpat in SQL_READ_TABLE_PATTERNS:
                        for rm in rpat.finditer(sub):
                            tbl = rm.group(1).lower()
                            if tbl.startswith("sqlite_"):
                                continue
                            expected_owner = TABLE_OWNERS.get(tbl)
                            if expected_owner is None or expected_owner == caller_owner:
                                continue
                            hit_tables[tbl] = expected_owner
                    if hit_tables:
                        tables_sorted = sorted(hit_tables.keys())
                        key = f"{rel}::{'+'.join(tables_sorted)}"
                        snippet = " ".join(chunk.strip().split())
                        if len(snippet) > 120:
                            snippet = snippet[:117] + "..."
                        rec = {
                            "key": key,
                            "file": rel,
                            "line": start_line,
                            "caller": caller_owner,
                            "tables": tables_sorted,
                            "owners": {t: hit_tables[t] for t in tables_sorted},
                            "snippet": snippet,
                        }
                        cross_reads.append(rec)
                        reads_by_key.setdefault(key, []).append(rec)

    # Evaluate cross-layer reads against ratchet baseline (or 0 under --strict-reads)
    baseline_total = sum(read_baseline.values())
    if ctx.strict_reads:
        for rec in cross_reads:
            tbl_desc = ", ".join(f"{t}({rec['owners'][t]})" for t in rec["tables"])
            findings.append(
                Finding(
                    gate,
                    rec["file"],
                    rec["line"],
                    f"[--strict-reads] Cross-layer raw SELECT on {tbl_desc} by '{rec['caller']}' (BF-362): {rec['snippet']}",
                )
            )
    else:
        for key, recs in sorted(reads_by_key.items()):
            allowed = read_baseline.get(key, 0)
            if len(recs) > allowed:
                excess = recs[allowed:] if allowed > 0 else recs
                for rec in excess:
                    tbl_desc = ", ".join(f"{t}({rec['owners'][t]})" for t in rec["tables"])
                    findings.append(
                        Finding(
                            gate,
                            rec["file"],
                            rec["line"],
                            f"Cross-layer raw SELECT on {tbl_desc} by '{rec['caller']}' exceeds ratchet baseline "
                            f"({len(recs)} > {allowed} for '{key}', tracked by BF-362): {rec['snippet']}",
                        )
                    )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=(
            f"0 cross-table writes across {len(TABLE_OWNERS)}-table whitelist; "
            f"cross-layer raw SELECTs ratcheted={len(cross_reads)}/{baseline_total} (BF-362)"
            if passed
            else f"{len(findings)} table isolation violation(s) "
            f"(cross-layer raw SELECTs={len(cross_reads)}, strict_reads={ctx.strict_reads})"
        ),
        findings=findings,
        extra={"cross_layer_reads": cross_reads},
    )


# ---------------------------------------------------------------------------
# BF-ARCH-03: Zero OS Conditional Compilation & OS Headers in src/
# ---------------------------------------------------------------------------

OS_MACRO_RE = re.compile(
    r"^\s*#\s*(?:if|ifdef|ifndef|elif)\b.*\b"
    r"(_WIN32|WIN32|_WIN64|__WIN32__|__APPLE__|__MACH__|__linux__|__unix__|"
    r"_MSC_VER|__MINGW32__|__MINGW64__|__ANDROID__|__OHOS__)\b",
    re.MULTILINE,
)

OS_HEADER_RE = re.compile(
    r'^\s*#\s*include\s*[<"]\s*'
    r"(windows\.h|winsock2\.h|ws2tcpip\.h|unistd\.h|pthread\.h|dlfcn\.h|fcntl\.h|"
    r"termios\.h|pty\.h|util\.h|execinfo\.h|sys/socket\.h|sys/types\.h|sys/wait\.h|"
    r"sys/ioctl\.h|sys/mman\.h|mach/mach\.h|arpa/inet\.h|netinet/in\.h)"
    r'\s*[>"]',
    re.MULTILINE | re.IGNORECASE,
)


def check_bf_arch_03(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-03"
    name = "Zero OS conditional macros & OS headers in src/"
    findings: list[Finding] = []
    root = ctx.root

    for fpath in iter_files(root / "src", exts={".c", ".h"}):
        rel = rel_posix(root, fpath)
        cleaned = strip_c_like_comments(read_text_safe(fpath))
        for m in OS_MACRO_RE.finditer(cleaned):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(cleaned, m.start()),
                    f"Forbidden OS conditional macro '{m.group(1)}' in src/ (must live in DM plat/)",
                )
            )
        for m in OS_HEADER_RE.finditer(cleaned):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(cleaned, m.start()),
                    f"Forbidden OS header '<{m.group(1)}>' in src/ (must live in DM plat/)",
                )
            )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary="0 OS macros/headers in src/" if passed else f"{len(findings)} OS leakage(s) in src/",
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-04: Zero Raw Allocators & Dangerous C Functions in src/
# ---------------------------------------------------------------------------

RAW_ALLOC_RE = re.compile(
    r"(?<![A-Za-z0-9_>.-])\b(malloc|calloc|realloc|strdup|strndup|free)\s*\("
)
DANGEROUS_C_RE = re.compile(
    r"(?<![A-Za-z0-9_>.-])\b(strcpy|strcat|sprintf|vsprintf|gets)\s*\("
)
SNPRINTF_ACCUM_RE = re.compile(r"\+=\s*snprintf\s*\(")
BITWISE_LOWER_RE = re.compile(r"\|\s*0x20\b")


def check_bf_arch_04(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-04"
    name = "Zero raw malloc/free & unsafe C functions in src/"
    findings: list[Finding] = []
    root = ctx.root

    for fpath in iter_files(root / "src", exts={".c", ".h"}):
        rel = rel_posix(root, fpath)
        stripped = strip_c_like_comments(read_text_safe(fpath), strip_strings=True)
        for m in RAW_ALLOC_RE.finditer(stripped):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(stripped, m.start()),
                    f"Forbidden raw allocator '{m.group(1)}()' in src/ (use dm_malloc_tag/dm_free_tag)",
                )
            )
        for m in DANGEROUS_C_RE.finditer(stripped):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(stripped, m.start()),
                    f"Forbidden unsafe C function '{m.group(1)}()' in src/",
                )
            )
        for m in SNPRINTF_ACCUM_RE.finditer(stripped):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(stripped, m.start()),
                    "Forbidden '+= snprintf(...)' truncation bug pattern in src/",
                )
            )
        for m in BITWISE_LOWER_RE.finditer(stripped):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(stripped, m.start()),
                    "Forbidden '| 0x20' unsafe ASCII case-folding in src/",
                )
            )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary="0 raw allocators/unsafe calls in src/" if passed else f"{len(findings)} violation(s)",
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-05: Line Count & Volume Budgets
# ---------------------------------------------------------------------------

MAIN_C_MAX_LINES = 250
# BF-361/BF-362: src/main*.c combined ratchet (compressed from 2860L -> 596L across 2 files) & spillover lock
MAIN_GROUP_ALLOWED_FILES: frozenset[str] = frozenset(
    {
        "src/main.c",
        "src/main_hooks.c",
    }
)
MAIN_GROUP_MAX_LINES = 596
MAIN_GROUP_TARGET_LINES = 600
C_FILE_MAX_LINES = 1500
C_FILE_SKIRTING_LINES = 1450  # > 96.7% of 1500L hard limit (default budget for non-whitelisted C files)
C_FILE_SOFT_WARN_LINES = 1250
C_FILE_SKIRTING_BAND_LOW = 1350
C_FILE_WHITELIST_CEILING_MAX = 1800
FE_FILE_WHITELIST_CEILING_MAX = 950
DART_FILE_WHITELIST_CEILING_MAX = 1150
C_FILE_WHITELIST_REQUIRED_FIELDS: tuple[str, ...] = (
    "approved_max_lines",
    "reason",
    "cohesion_domain",
    "owner_audit_ref",
    "max_complexity_ratchets",
)
PARASITE_COMMENT_RE = re.compile(
    r"(?:自[^\r\n]{1,80}?外移|外提自|拆出控行|控行\s*<=?\s*1450)"
)
C_COMMENT_BLOCK_RE = re.compile(r"//[^\n]*|/\*[\s\S]*?\*/")
MODULE_SKIRTING_RATIO = 0.95  # > 95% of module/entry budget (e.g. desktop-shell > 2090/2200L)
# Desktop UI production code (.ts/.js/.svelte, excl. /src/gen/, /__tests__/, /assets/):
# BF-717 (S1223-143021): aligned to qi-code-build-gates v11 canon
# (Web/TS/Svelte 800L hard / 680L warn, CSS 1200L hard, Dart 1000L hard / 850L warn).
DESKTOP_UI_SVELTE_WARN_LINES = 680
DESKTOP_UI_SVELTE_MAX_LINES = 800
DESKTOP_UI_SCRIPT_WARN_LINES = 680
DESKTOP_UI_SCRIPT_MAX_LINES = 800
DESKTOP_UI_CSS_MAX_LINES = 1200
# Desktop shell production code (excl. /test/, /dist/, /__tests__/): UNCHANGED by BF-717
DESKTOP_SHELL_MAX_LINES = 2200
DESKTOP_SHELL_FILE_MAX_LINES = 350
PORTABLE_DART_MAX_LINES = 1000
PORTABLE_DART_SOFT_WARN_LINES = 850

SYNC_DB_CALL_RE = re.compile(r"(?<![A-Za-z0-9_>.-])\b(dm_db_exec|dm_db_prep)\s*\(")
BLOCKING_PROC_CALL_RE = re.compile(r"(?<![A-Za-z0-9_>.-])\b(dm_proc_run_isolated|proc_run_isolated)\s*\(")
DB_THREAD_FUNC_RE = re.compile(
    r"(?:_db(?:_|$)|_job(?:_|$)|pfjob|_worker(?:_|$)|_migrate(?:_|$)|_init(?:_|$))",
    re.IGNORECASE,
)
WORKER_THREAD_FUNC_RE = re.compile(
    r"(?:_worker(?:_|$)|_work(?:_|$)|_thread(?:_|$)|_pool(?:_|$)|pfwork)",
    re.IGNORECASE,
)


def count_lines(path: Path) -> int:
    text = read_text_safe(path)
    if not text:
        return 0
    return len(text.splitlines())


def _load_complexity_baseline_file_counts(root: Path) -> tuple[dict[str, int], str | None]:
    """Return per-file entry counts from tools/arch_complexity_baseline.json."""
    baseline_path = root / "tools" / "arch_complexity_baseline.json"
    if not baseline_path.is_file():
        return {}, None
    try:
        data = json.loads(read_text_safe(baseline_path))
    except (json.JSONDecodeError, OSError) as exc:
        return {}, f"Failed to parse tools/arch_complexity_baseline.json: {exc}"
    if not isinstance(data, dict):
        return {}, "tools/arch_complexity_baseline.json root must be a JSON object"
    counts: dict[str, int] = {}
    for section in ("long_functions", "deep_functions", "clang_format_warnings"):
        sec_map = data.get(section)
        if not isinstance(sec_map, dict):
            continue
        for key in sec_map:
            if not isinstance(key, str):
                continue
            file_rel = key.split(":", 1)[0]
            counts[file_rel] = counts.get(file_rel, 0) + 1
    return counts, None


def _validate_whitelist_section(
    raw_entries: Any,
    section_name: str,
    ceiling_max: int,
    wl_rel: str,
    gate: str,
    findings: list[Finding],
    complexity_counts: dict[str, int] | None,
) -> dict[str, dict[str, Any]]:
    """Validate one whitelist map (`entries`, `fe_entries`, or `dart_entries`)."""
    if not isinstance(raw_entries, dict):
        findings.append(
            Finding(
                gate,
                wl_rel,
                0,
                f"[WHITELIST_INVALID] {wl_rel} '{section_name}' must be a JSON object",
            )
        )
        return {}

    approved: dict[str, dict[str, Any]] = {}
    for rel_path, entry in sorted(raw_entries.items()):
        if not isinstance(rel_path, str) or not rel_path.strip():
            findings.append(
                Finding(gate, wl_rel, 0, "[WHITELIST_INVALID] Whitelist key must be a non-empty path")
            )
            continue
        if not isinstance(entry, dict):
            findings.append(
                Finding(gate, wl_rel, 0, f"[WHITELIST_INVALID] Entry '{rel_path}' must be an object")
            )
            continue

        entry_ok = True
        missing = [f for f in C_FILE_WHITELIST_REQUIRED_FIELDS if f not in entry]
        if missing:
            findings.append(
                Finding(
                    gate,
                    wl_rel,
                    0,
                    f"[WHITELIST_INVALID] Entry '{rel_path}' missing required audit field(s): "
                    f"{', '.join(missing)}",
                )
            )
            entry_ok = False

        if "approved_max_lines" in entry:
            max_l = entry["approved_max_lines"]
            if isinstance(max_l, bool) or not isinstance(max_l, int) or max_l <= 0:
                findings.append(
                    Finding(
                        gate,
                        wl_rel,
                        0,
                        f"[WHITELIST_INVALID] Entry '{rel_path}' approved_max_lines must be a positive int",
                    )
                )
                entry_ok = False
            elif max_l > ceiling_max:
                findings.append(
                    Finding(
                        gate,
                        wl_rel,
                        0,
                        f"[WHITELIST_CEILING] Entry '{rel_path}' approved_max_lines={max_l} "
                        f"exceeds hard ceiling {ceiling_max}L",
                    )
                )
                entry_ok = False

        for str_field in ("reason", "cohesion_domain", "owner_audit_ref"):
            if str_field in entry:
                val = entry[str_field]
                if not isinstance(val, str) or not val.strip():
                    findings.append(
                        Finding(
                            gate,
                            wl_rel,
                            0,
                            f"[WHITELIST_INVALID] Entry '{rel_path}' field '{str_field}' "
                            "must be a non-empty string",
                        )
                    )
                    entry_ok = False

        if "max_complexity_ratchets" in entry:
            mcr = entry["max_complexity_ratchets"]
            if isinstance(mcr, bool) or not isinstance(mcr, int) or mcr != 0:
                findings.append(
                    Finding(
                        gate,
                        wl_rel,
                        0,
                        f"[WHITELIST_COMPLEXITY] Entry '{rel_path}' max_complexity_ratchets "
                        f"must be 0 (got {mcr!r})",
                    )
                )
                entry_ok = False

        if complexity_counts is not None:
            comp_cnt = complexity_counts.get(rel_path, 0)
            if comp_cnt > 0:
                findings.append(
                    Finding(
                        gate,
                        wl_rel,
                        0,
                        f"[WHITELIST_COMPLEXITY] Whitelisted file '{rel_path}' has {comp_cnt} "
                        "entry/entries in tools/arch_complexity_baseline.json (must be 0)",
                    )
                )
                entry_ok = False

        if entry_ok:
            approved[rel_path] = entry

    return approved


def _load_arch_line_whitelist(
    root: Path,
    gate: str,
    findings: list[Finding],
) -> tuple[dict[str, dict[str, Any]], dict[str, dict[str, Any]], dict[str, dict[str, Any]]]:
    """Load & strictly validate tools/arch_line_whitelist.json (v1/v2 cohesion-gated)."""
    wl_rel = "tools/arch_line_whitelist.json"
    wl_path = root / wl_rel
    if not wl_path.is_file():
        return {}, {}, {}
    try:
        raw_data = json.loads(read_text_safe(wl_path))
    except (json.JSONDecodeError, OSError) as exc:
        findings.append(
            Finding(gate, wl_rel, 0, f"[WHITELIST_INVALID] Failed to parse {wl_rel}: {exc}")
        )
        return {}, {}, {}
    if not isinstance(raw_data, dict):
        findings.append(
            Finding(gate, wl_rel, 0, f"[WHITELIST_INVALID] {wl_rel} root must be a JSON object")
        )
        return {}, {}, {}
    if "entries" not in raw_data or not isinstance(raw_data.get("entries"), dict):
        findings.append(
            Finding(gate, wl_rel, 0, f"[WHITELIST_INVALID] {wl_rel} must contain an 'entries' object")
        )
        return {}, {}, {}

    complexity_counts, comp_err = _load_complexity_baseline_file_counts(root)
    if comp_err:
        findings.append(Finding(gate, wl_rel, 0, f"[WHITELIST_COMPLEXITY] {comp_err}"))

    c_approved = _validate_whitelist_section(
        raw_data.get("entries"),
        "entries",
        C_FILE_WHITELIST_CEILING_MAX,
        wl_rel,
        gate,
        findings,
        complexity_counts,
    )
    fe_approved: dict[str, dict[str, Any]] = {}
    if "fe_entries" in raw_data:
        fe_approved = _validate_whitelist_section(
            raw_data.get("fe_entries"),
            "fe_entries",
            FE_FILE_WHITELIST_CEILING_MAX,
            wl_rel,
            gate,
            findings,
            None,
        )
    dart_approved: dict[str, dict[str, Any]] = {}
    if "dart_entries" in raw_data:
        dart_approved = _validate_whitelist_section(
            raw_data.get("dart_entries"),
            "dart_entries",
            DART_FILE_WHITELIST_CEILING_MAX,
            wl_rel,
            gate,
            findings,
            None,
        )
    return c_approved, fe_approved, dart_approved


def _load_c_line_whitelist(
    root: Path,
    gate: str,
    findings: list[Finding],
) -> dict[str, dict[str, Any]]:
    c_approved, _, _ = _load_arch_line_whitelist(root, gate, findings)
    return c_approved


def _scan_parasite_comments(root: Path) -> list[dict[str, Any]]:
    """Scan src/ C/H comments for ceiling-dodge parasite markers."""
    hits: list[dict[str, Any]] = []
    for fpath in iter_files(root / "src", exts={".c", ".h"}):
        rel = rel_posix(root, fpath)
        raw = read_text_safe(fpath)
        if not raw:
            continue
        lines_cache = raw.splitlines()
        seen_lines: set[int] = set()
        for cm in C_COMMENT_BLOCK_RE.finditer(raw):
            for m in PARASITE_COMMENT_RE.finditer(cm.group(0)):
                ln = line_number_at(raw, cm.start() + m.start())
                if ln in seen_lines:
                    continue
                seen_lines.add(ln)
                snippet = lines_cache[ln - 1].strip()[:120] if 0 < ln <= len(lines_cache) else ""
                hits.append(
                    {
                        "file": rel,
                        "line": ln,
                        "match": m.group(0),
                        "snippet": snippet,
                    }
                )
    return hits


def _format_bloat_report(bloat: dict[str, Any]) -> str:
    """Render concise top-bloat & ceiling-skirting table for --report-bloat."""
    lines_out: list[str] = []
    lines_out.append("")
    lines_out.append("[bloat-report] Top-bloat & ceiling-skirting summary")
    lines_out.append(
        "  Metrics: "
        f"C_non_wl(>1250L)={bloat['c_non_wl_over_1250_count']}, "
        f"C_skirting(1350..1450L)={bloat['c_skirting_band_count']}, "
        f"C_whitelisted={bloat['c_whitelisted_count']}, "
        f"known_parasites={bloat['known_parasites']}, "
        f"UI_soft_warn={bloat['ui_soft_warn_count']}, "
        f"Shell={bloat['shell_total']}/{DESKTOP_SHELL_MAX_LINES}L, "
        f"Portable(>700L)={bloat['portable_over_700_count']}"
    )

    top_c = bloat.get("top_c_non_whitelisted", [])
    if top_c:
        lines_out.append("  Top non-whitelisted C files (>1250L):")
        lines_out.append(f"    {'Lines':>6}  {'Budget':>6}  {'Pct':>6}  File")
        for item in top_c[:10]:
            pct = (item["lines"] / item["limit"]) * 100.0 if item["limit"] else 0.0
            lines_out.append(
                f"    {item['lines']:>6}  {item['limit']:>6}  {pct:>5.1f}%  {item['file']}"
            )

    wl_items = bloat.get("whitelisted_c_files", [])
    if wl_items:
        lines_out.append("  Cohesion-gated whitelisted C files:")
        lines_out.append(f"    {'Lines':>6}  {'Budget':>6}  {'Pct':>6}  {'Domain':<28}  File")
        for item in wl_items:
            pct = (item["lines"] / item["limit"]) * 100.0 if item["limit"] else 0.0
            lines_out.append(
                f"    {item['lines']:>6}  {item['limit']:>6}  {pct:>5.1f}%  "
                f"{item['domain']:<28}  {item['file']}"
            )

    sk_items = bloat.get("ceiling_skirting", [])
    if sk_items:
        lines_out.append("  Ceiling-skirting targets:")
        lines_out.append(f"    {'Lines':>6}  {'Limit':>6}  {'Pct':>6}  {'Kind':<14}  Target")
        for item in sk_items:
            pct = float(item["ratio"]) * 100.0
            lines_out.append(
                f"    {item['lines']:>6}  {item['limit']:>6}  {pct:>5.1f}%  "
                f"{item['kind']:<14}  {item['target']}"
            )

    top_ui = bloat.get("top_ui_soft_warns", [])
    if top_ui:
        lines_out.append("  Top Desktop UI soft-warn files (>500L):")
        lines_out.append(f"    {'Lines':>6}  {'Cap':>6}  File")
        for item in top_ui[:8]:
            lines_out.append(f"    {item['lines']:>6}  {item['cap']:>6}  {item['file']}")

    top_port = bloat.get("top_portable_over_700", [])
    if top_port:
        lines_out.append("  Top Portable Dart files (>700L / 800L cap):")
        lines_out.append(f"    {'Lines':>6}  {'Cap':>6}  File")
        for item in top_port[:5]:
            lines_out.append(f"    {item['lines']:>6}  {item['cap']:>6}  {item['file']}")

    return "\n".join(lines_out)


def check_bf_arch_05(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-05"
    name = "Line-count budgets & main-thread non-blocking DB/proc guard"
    findings: list[Finding] = []
    warnings: list[str] = []
    ceiling_skirting: list[dict[str, Any]] = []
    root = ctx.root

    # 1. src/main.c <= 250 lines
    main_c = root / "src/main.c"
    main_c_lines = 0
    if main_c.is_file():
        main_c_lines = count_lines(main_c)
        if main_c_lines > MAIN_C_MAX_LINES:
            findings.append(
                Finding(
                    gate,
                    "src/main.c",
                    main_c_lines,
                    f"src/main.c has {main_c_lines} lines (limit <= {MAIN_C_MAX_LINES})",
                )
            )
        main_c_skirt_thresh = int(MAIN_C_MAX_LINES * MODULE_SKIRTING_RATIO)
        if main_c_lines > main_c_skirt_thresh:
            ceiling_skirting.append(
                {
                    "kind": "module_total",
                    "target": "src/main.c",
                    "lines": main_c_lines,
                    "limit": MAIN_C_MAX_LINES,
                    "threshold": main_c_skirt_thresh,
                    "ratio": round(main_c_lines / MAIN_C_MAX_LINES, 4),
                }
            )

    # 1b. BF-361: src/main*.c combined ratchet (<= 2860L, BF-362 target <= 600L) & spillover file-set lock
    src_root = root / "src"
    main_group_files = sorted(p for p in src_root.glob("main*.c") if p.is_file()) if src_root.is_dir() else []
    main_group_total = 0
    main_group_breakdown: list[str] = []
    for mf in main_group_files:
        mrel = rel_posix(root, mf)
        mlines = count_lines(mf)
        main_group_total += mlines
        main_group_breakdown.append(f"{mrel}={mlines}L")
        if mrel not in MAIN_GROUP_ALLOWED_FILES:
            findings.append(
                Finding(
                    gate,
                    mrel,
                    mlines,
                    f"Forbidden new spillover file '{mrel}' under src/main*.c file-set lock "
                    f"(BF-361/BF-362; allowed: {', '.join(sorted(MAIN_GROUP_ALLOWED_FILES))})",
                )
            )
    if main_group_total > MAIN_GROUP_MAX_LINES:
        findings.append(
            Finding(
                gate,
                "src/main*.c",
                main_group_total,
                f"Combined src/main*.c total {main_group_total} lines exceeds ratchet <= {MAIN_GROUP_MAX_LINES} "
                f"(BF-362 target <= {MAIN_GROUP_TARGET_LINES}; {', '.join(main_group_breakdown)})",
            )
        )

    # 2. Any .c file under src/ <= 1,450L (or approved_max_lines <= 1,800L via cohesion-gated whitelist)
    #    + main-thread sync DB / blocking proc check
    c_whitelist, fe_whitelist, dart_whitelist = _load_arch_line_whitelist(root, gate, findings)
    c_non_wl_over_1250: list[dict[str, Any]] = []
    c_whitelisted_usage: list[dict[str, Any]] = []
    for fpath in iter_files(root / "src", exts={".c"}):
        rel = rel_posix(root, fpath)
        raw = read_text_safe(fpath)
        lines = len(raw.splitlines()) if raw else 0
        if rel in c_whitelist:
            wl_entry = c_whitelist[rel]
            approved_max = int(wl_entry["approved_max_lines"])
            c_whitelisted_usage.append(
                {
                    "file": rel,
                    "lines": lines,
                    "limit": approved_max,
                    "domain": str(wl_entry["cohesion_domain"]),
                }
            )
            if lines > approved_max:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        lines,
                        f"[WHITELIST_OVER_BUDGET] Whitelisted C file exceeds approved_max_lines="
                        f"{approved_max}L ({lines} lines)",
                    )
                )
        else:
            if lines > C_FILE_MAX_LINES:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        lines,
                        f"C file exceeds {C_FILE_MAX_LINES}-line limit ({lines} lines)",
                    )
                )
            if lines > C_FILE_SKIRTING_LINES:
                ceiling_skirting.append(
                    {
                        "kind": "c_file",
                        "target": rel,
                        "lines": lines,
                        "limit": C_FILE_MAX_LINES,
                        "threshold": C_FILE_SKIRTING_LINES,
                        "ratio": round(lines / C_FILE_MAX_LINES, 4),
                    }
                )
            if lines > C_FILE_SOFT_WARN_LINES:
                c_non_wl_over_1250.append(
                    {
                        "file": rel,
                        "lines": lines,
                        "limit": C_FILE_SKIRTING_LINES,
                    }
                )
        # Main-thread sync DB & blocking process execution guard (00 §5 BF-ARCH-05)
        for func_name, _fline, body_start, _body_end, body in extract_c_functions(raw):
            body_no_str = strip_c_like_comments(body, strip_strings=True)
            if not DB_THREAD_FUNC_RE.search(func_name):
                for m in SYNC_DB_CALL_RE.finditer(body_no_str):
                    call_line = line_number_at(raw, body_start + m.start())
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            call_line,
                            f"Direct sync DB call '{m.group(1)}()' in non-DB/non-pfJob function '{func_name}()' (must submit via dm_db_submit)",
                        )
                    )
            if not WORKER_THREAD_FUNC_RE.search(func_name):
                for m in BLOCKING_PROC_CALL_RE.finditer(body_no_str):
                    call_line = line_number_at(raw, body_start + m.start())
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            call_line,
                            f"Blocking '{m.group(1)}()' in non-worker function '{func_name}()' (must run on thread pool)",
                        )
                    )

    # 3. clients/desktop/ui/src/ production code (.ts/.js/.svelte <= 800L / warn 680L,
    #    .css <= 1,200L; optional cohesion-gated fe_entries <= 950L):
    ui_dir = root / "clients/desktop/ui/src"
    ui_total = 0
    ui_files = 0
    ui_warns: list[str] = []
    ui_soft_warn_items: list[dict[str, Any]] = []
    for fpath in iter_files(
        ui_dir,
        exts={".ts", ".js", ".svelte", ".css"},
    ):
        ui_rel_dirs = fpath.relative_to(ui_dir).parts[:-1]
        if (ui_rel_dirs and ui_rel_dirs[0] == "gen") or any(
            d in ("__tests__", "assets") for d in ui_rel_dirs
        ):
            continue
        rel = rel_posix(root, fpath)
        lines = count_lines(fpath)
        suffix = fpath.suffix.lower()
        if suffix == ".css":
            if lines > DESKTOP_UI_CSS_MAX_LINES:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        lines,
                        f"Desktop UI CSS file exceeds {DESKTOP_UI_CSS_MAX_LINES}-line limit ({lines} lines)",
                    )
                )
            continue
        ui_total += lines
        ui_files += 1
        if rel in fe_whitelist:
            approved_max = int(fe_whitelist[rel]["approved_max_lines"])
            if lines > approved_max:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        lines,
                        f"[WHITELIST_OVER_BUDGET] Whitelisted Desktop UI file exceeds approved_max_lines="
                        f"{approved_max}L ({lines} lines)",
                    )
                )
            continue
        if suffix == ".svelte":
            if lines > DESKTOP_UI_SVELTE_MAX_LINES:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        lines,
                        f"Desktop UI Svelte file exceeds {DESKTOP_UI_SVELTE_MAX_LINES}-line limit ({lines} lines)",
                    )
                )
            elif lines > DESKTOP_UI_SVELTE_WARN_LINES:
                ui_warns.append(f"{rel}({lines}>{DESKTOP_UI_SVELTE_WARN_LINES})")
                ui_soft_warn_items.append(
                    {"file": rel, "lines": lines, "cap": DESKTOP_UI_SVELTE_MAX_LINES}
                )
        else:
            if lines > DESKTOP_UI_SCRIPT_MAX_LINES:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        lines,
                        f"Desktop UI script file exceeds {DESKTOP_UI_SCRIPT_MAX_LINES}-line limit ({lines} lines)",
                    )
                )
            elif lines > DESKTOP_UI_SCRIPT_WARN_LINES:
                ui_warns.append(f"{rel}({lines}>{DESKTOP_UI_SCRIPT_WARN_LINES})")
                ui_soft_warn_items.append(
                    {"file": rel, "lines": lines, "cap": DESKTOP_UI_SCRIPT_MAX_LINES}
                )

    # 4. clients/desktop/shell/ production code <= 2,200 total & <= 350/file
    # (explicitly excluding /test/, /dist/, /__tests__/)
    shell_dir = root / "clients/desktop/shell"
    shell_total = 0
    shell_files = 0
    for fpath in iter_files(
        shell_dir,
        exts={".ts", ".js", ".cjs", ".mjs"},
    ):
        shell_rel_dirs = fpath.relative_to(shell_dir).parts[:-1]
        if any(d in ("test", "dist", "__tests__") for d in shell_rel_dirs):
            continue
        rel = rel_posix(root, fpath)
        lines = count_lines(fpath)
        shell_total += lines
        shell_files += 1
        if lines > DESKTOP_SHELL_FILE_MAX_LINES:
            findings.append(
                Finding(
                    gate,
                    rel,
                    lines,
                    f"Desktop shell file exceeds {DESKTOP_SHELL_FILE_MAX_LINES}-line limit ({lines} lines)",
                )
            )
    if shell_total > DESKTOP_SHELL_MAX_LINES:
        findings.append(
            Finding(
                gate,
                "clients/desktop/shell/",
                shell_total,
                f"Desktop shell total {shell_total} lines exceeds limit <= {DESKTOP_SHELL_MAX_LINES}",
            )
        )
    shell_skirt_thresh = int(DESKTOP_SHELL_MAX_LINES * MODULE_SKIRTING_RATIO)
    if shell_total > shell_skirt_thresh:
        ceiling_skirting.append(
            {
                "kind": "module_total",
                "target": "clients/desktop/shell/",
                "lines": shell_total,
                "limit": DESKTOP_SHELL_MAX_LINES,
                "threshold": shell_skirt_thresh,
                "ratio": round(shell_total / DESKTOP_SHELL_MAX_LINES, 4),
            }
        )

    # 5. clients/portable/lib/ single .dart file <= 1,000 lines (warn 850L; optional dart_entries <= 1,150L)
    portable_dir = root / "clients/portable/lib"
    portable_over_700: list[dict[str, Any]] = []
    for fpath in iter_files(
        portable_dir,
        exts={".dart"},
        exclude_subpaths=("/shared/proto/gen/",),
    ):
        rel = rel_posix(root, fpath)
        lines = count_lines(fpath)
        if rel in dart_whitelist:
            approved_max = int(dart_whitelist[rel]["approved_max_lines"])
            if lines > approved_max:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        lines,
                        f"[WHITELIST_OVER_BUDGET] Whitelisted Portable Dart file exceeds approved_max_lines="
                        f"{approved_max}L ({lines} lines)",
                    )
                )
            continue
        if lines > PORTABLE_DART_MAX_LINES:
            findings.append(
                Finding(
                    gate,
                    rel,
                    lines,
                    f"Portable Dart file exceeds {PORTABLE_DART_MAX_LINES}-line limit ({lines} lines)",
                )
            )
        elif lines > PORTABLE_DART_SOFT_WARN_LINES:
            portable_over_700.append(
                {"file": rel, "lines": lines, "cap": PORTABLE_DART_MAX_LINES}
            )

    # 5b. BF-628 W4B: Anti-Parasite comment lint (default hard FAIL: 0 allowed;
    # --strict-parasite remains accepted as a compatible no-op flag).
    parasite_hits = _scan_parasite_comments(root)
    for hit in parasite_hits:
        findings.append(
            Finding(
                gate,
                str(hit["file"]),
                int(hit["line"]),
                f"[ANTI_PARASITE] Ceiling-dodge parasite comment '{hit['match']}': "
                f"{hit['snippet']}",
            )
        )

    # 6. BF-361 / DE-S3C: C file ceiling-skirting (>1450L) is a default hard FAIL;
    # module_total (>95%) remains a warning unless --strict-skirting is enabled.
    ceiling_skirting.sort(key=lambda item: (-float(item["ratio"]), str(item["target"])))
    warn_skirting: list[dict[str, Any]] = []
    for item in ceiling_skirting:
        pct = item["ratio"] * 100.0
        if item["kind"] == "c_file":
            findings.append(
                Finding(
                    gate,
                    str(item["target"]),
                    int(item["lines"]),
                    f"[C_CEILING_SKIRTING] Ceiling-skirting c_file "
                    f"{item['lines']}/{item['limit']}L ({pct:.1f}% > threshold {item['threshold']}L; "
                    "split by responsibility)",
                )
            )
        elif ctx.strict_skirting:
            findings.append(
                Finding(
                    gate,
                    str(item["target"]),
                    int(item["lines"]),
                    f"[--strict-skirting] Ceiling-skirting {item['kind']} "
                    f"{item['lines']}/{item['limit']}L ({pct:.1f}% > threshold {item['threshold']}L)",
                )
            )
        else:
            warn_skirting.append(item)
    if warn_skirting:
        m_cnt = sum(1 for x in warn_skirting if x["kind"] == "module_total")
        warnings.append(
            f"ceiling-skirting ({len(warn_skirting)} item(s): "
            f"0 C file(s) >{C_FILE_SKIRTING_LINES}L, {m_cnt} module(s) >{int(MODULE_SKIRTING_RATIO * 100)}%):"
        )
        for item in warn_skirting:
            pct = item["ratio"] * 100.0
            warnings.append(
                f"  {item['target']}: {item['lines']}/{item['limit']}L ({pct:.1f}%, kind={item['kind']})"
            )

    c_non_wl_over_1250.sort(key=lambda x: (-int(x["lines"]), str(x["file"])))
    c_whitelisted_usage.sort(key=lambda x: (-int(x["lines"]), str(x["file"])))
    ui_soft_warn_items.sort(key=lambda x: (-int(x["lines"]), str(x["file"])))
    portable_over_700.sort(key=lambda x: (-int(x["lines"]), str(x["file"])))
    c_skirting_band_cnt = sum(
        1 for x in c_non_wl_over_1250 if C_FILE_SKIRTING_BAND_LOW <= int(x["lines"]) <= C_FILE_SKIRTING_LINES
    )
    bloat_report: dict[str, Any] = {
        "c_non_wl_over_1250_count": len(c_non_wl_over_1250),
        "c_skirting_band_count": c_skirting_band_cnt,
        "c_whitelisted_count": len(c_whitelist),
        "known_parasites": len(parasite_hits),
        "ui_soft_warn_count": len(ui_soft_warn_items),
        "shell_total": shell_total,
        "shell_limit": DESKTOP_SHELL_MAX_LINES,
        "portable_over_700_count": len(portable_over_700),
        "top_c_non_whitelisted": c_non_wl_over_1250[:10],
        "whitelisted_c_files": c_whitelisted_usage,
        "ceiling_skirting": ceiling_skirting,
        "top_ui_soft_warns": ui_soft_warn_items[:8],
        "top_portable_over_700": portable_over_700[:5],
    }

    passed = len(findings) == 0
    if passed:
        summary = (
            f"All budgets OK (main_group={main_group_total}/{MAIN_GROUP_MAX_LINES}L/{len(main_group_files)} files, "
            f"ceiling-skirting={len(ceiling_skirting)}, "
            f"whitelist={len(c_whitelist)}, "
            f"ui_prod={ui_total} lines/{ui_files} files, "
            f"shell_prod={shell_total}/{DESKTOP_SHELL_MAX_LINES} lines/{shell_files} files)"
        )
        if ui_warns:
            summary += f" [WARN] consider splitting: {', '.join(ui_warns)}"
        if warn_skirting:
            summary += f" [WARN] ceiling-skirting={len(warn_skirting)}"
    else:
        summary = f"{len(findings)} volume budget violation(s)"
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=summary,
        findings=findings,
        warnings=warnings,
        extra={
            "ceiling_skirting": ceiling_skirting,
            "whitelist_count": len(c_whitelist),
            "known_parasites": len(parasite_hits),
            "parasite_hits": parasite_hits,
            "bloat_report": bloat_report,
        },
    )


# ---------------------------------------------------------------------------
# BF-ARCH-06: Sensitive Frame Flag & Zeroization Check
# ---------------------------------------------------------------------------

def _rpc_ident_upper(name: str) -> str:
    return "BF_RPC_" + "".join(ch.upper() if ch.isalnum() else "_" for ch in name)


def _load_sensitive_rpcs(root: Path) -> list[tuple[int, str, str]]:
    rpc_file = root / "schema/rpc_api.json"
    if not rpc_file.is_file():
        return []
    data = json.loads(read_text_safe(rpc_file))
    out: list[tuple[int, str, str]] = []
    for rpc in data.get("rpcs", []):
        flags = rpc.get("flags", [])
        is_sens = ("DM_IFACE_SENSITIVE" in flags) or bool(rpc.get("sensitive"))
        if not is_sens:
            req = rpc.get("req_schema") or {}
            if isinstance(req, dict):
                is_sens = any(
                    isinstance(v, dict) and bool(v.get("sensitive")) for v in req.values()
                )
        if is_sens:
            rpc_id = int(rpc["id"])
            rpc_name = str(rpc["name"])
            out.append((rpc_id, rpc_name, _rpc_ident_upper(rpc_name)))
    return out


def check_bf_arch_06(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-06"
    name = "Sensitive RPC DM_FRAME_F_SENSITIVE & dm_json_read_sensitive check"
    findings: list[Finding] = []
    root = ctx.root

    sens_rpcs = _load_sensitive_rpcs(root)
    if not sens_rpcs:
        return GateResult(
            gate=gate,
            name=name,
            passed=True,
            summary="No sensitive RPCs declared in schema/rpc_api.json",
        )

    # Server-side handler directories (exclude CLI client src/api/cli/)
    handler_files = iter_files(
        root / "src",
        exts={".c"},
        exclude_subpaths=("src/api/cli/",),
    )
    checked_handlers = 0
    for fpath in handler_files:
        rel = rel_posix(root, fpath)
        if rel == "src/main.c":
            continue
        raw = read_text_safe(fpath)
        funcs = extract_c_functions(raw)
        func_map = {fn_name: (fn_line, b_start, body) for fn_name, fn_line, b_start, _, body in funcs}

        # Check each function independently so a compliant handler cannot mask a broken sibling
        for fn_name, _fn_line, b_start, _b_end, body in funcs:
            # Central router compatibility: dispatcher using bf_rpc_is_sensitive() + DM_FRAME_F_SENSITIVE
            is_central_router = (
                "bf_rpc_is_sensitive" in body and "DM_FRAME_F_SENSITIVE" in body
            )
            if is_central_router:
                checked_handlers += 1
                continue

            for _rpc_id, rpc_name, rpc_const in sens_rpcs:
                pat = re.compile(rf'(?:"{re.escape(rpc_name)}"|\b{re.escape(rpc_const)}\b)')
                m = pat.search(body)
                if not m:
                    continue
                checked_handlers += 1
                lineno = line_number_at(raw, b_start + m.start())
                has_flag = "DM_FRAME_F_SENSITIVE" in body
                has_sens_json = "dm_json_read_sensitive" in body
                if not has_flag:
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            lineno,
                            f"Sensitive RPC '{rpc_name}' in '{fn_name}()' missing explicit DM_FRAME_F_SENSITIVE check",
                        )
                    )
                if not has_sens_json:
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            lineno,
                            f"Sensitive RPC '{rpc_name}' in '{fn_name}()' missing dm_json_read_sensitive() parsing",
                        )
                    )

        # Also inspect static dispatch tables binding sensitive RPC -> local handler function
        cleaned = strip_c_like_comments(raw)
        for _rpc_id, rpc_name, rpc_const in sens_rpcs:
            tbl_pat = re.compile(
                rf'(?:\{{\s*(?:"{re.escape(rpc_name)}"|\b{re.escape(rpc_const)}\b)\s*,\s*([A-Za-z_][A-Za-z0-9_]*))'
            )
            for m in tbl_pat.finditer(cleaned):
                target_fn = m.group(1)
                if target_fn in func_map:
                    fn_line, _bs, body = func_map[target_fn]
                    checked_handlers += 1
                    if "DM_FRAME_F_SENSITIVE" not in body:
                        findings.append(
                            Finding(
                                gate,
                                rel,
                                fn_line,
                                f"Sensitive RPC '{rpc_name}' bound to '{target_fn}()' missing explicit DM_FRAME_F_SENSITIVE check",
                            )
                        )
                    if "dm_json_read_sensitive" not in body:
                        findings.append(
                            Finding(
                                gate,
                                rel,
                                fn_line,
                                f"Sensitive RPC '{rpc_name}' bound to '{target_fn}()' missing dm_json_read_sensitive() parsing",
                            )
                        )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=(
            f"0 violations ({len(sens_rpcs)} sensitive RPCs in schema, {checked_handlers} handler(s) verified)"
            if passed
            else f"{len(findings)} sensitive-frame violation(s)"
        ),
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-07: Schema Zero-Drift Check via tools/gen_schema.py --check
# ---------------------------------------------------------------------------

def check_bf_arch_07(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-07"
    name = "Schema zero-drift check (gen_schema.py --check)"
    root = ctx.root
    gen_script = root / "tools/gen_schema.py"
    if not gen_script.is_file():
        return GateResult(
            gate=gate,
            name=name,
            passed=False,
            summary="tools/gen_schema.py missing",
            findings=[Finding(gate, "tools/gen_schema.py", 0, "Missing tools/gen_schema.py")],
        )

    proc = subprocess.run(
        [sys.executable, str(gen_script), "--check"],
        cwd=str(root),
        capture_output=True,
        text=True,
        timeout=30,
    )
    if proc.returncode == 0:
        msg = (proc.stdout or "").strip().splitlines()
        summary = msg[-1] if msg else "gen_schema.py --check OK"
        return GateResult(gate=gate, name=name, passed=True, summary=summary)

    findings: list[Finding] = []
    combined = ((proc.stderr or "") + "\n" + (proc.stdout or "")).strip()
    for line in combined.splitlines():
        line = line.strip()
        if line:
            findings.append(Finding(gate, "schema/", 0, line))
    if not findings:
        findings.append(
            Finding(gate, "schema/", 0, f"gen_schema.py --check exited with code {proc.returncode}")
        )
    return GateResult(
        gate=gate,
        name=name,
        passed=False,
        summary=f"Schema drift detected (exit {proc.returncode})",
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-08: Frontend localStorage Pure-UI-Pref Whitelist
# ---------------------------------------------------------------------------

LS_ACCESS_RE = re.compile(r"\blocalStorage\b")
LS_KEY_CALL_RE = re.compile(
    r"""\blocalStorage\s*\.\s*(?:setItem|getItem)\s*\(\s*['"`]([^'"`]+)['"`]"""
)
LS_INDEX_RE = re.compile(r"""\blocalStorage\s*\[\s*['"`]([^'"`]+)['"`]\s*\]""")
PORTABLE_PREFS_SET_RE = re.compile(
    r"""\b(?:prefs|sharedPreferences|SharedPreferences)[^\n;]*\.\s*set(?:String|Int|Bool|Double|StringList)\s*\(\s*['"]([^'"]+)['"]"""
)


def _is_allowed_local_storage_key(key: str) -> bool:
    key_l = key.lower()
    if any(frag in key_l for frag in LOCAL_STORAGE_FORBIDDEN_KEY_FRAGMENTS):
        return False
    if key in LOCAL_STORAGE_WHITELIST_KEYS:
        return True
    if any(key.startswith(pref) for pref in LOCAL_STORAGE_WHITELIST_PREFIXES):
        return True
    return False


def check_bf_arch_08(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-08"
    name = "Frontend localStorage whitelist (zero business state)"
    findings: list[Finding] = []
    root = ctx.root

    ui_dir = root / "clients/desktop/ui/src"
    allowed_ls_files = {
        "clients/desktop/ui/src/stores/prefs.svelte.ts",
        "clients/desktop/ui/src/stores/drafts.svelte.ts",
    }

    for fpath in iter_files(
        ui_dir,
        exts={".ts", ".js", ".svelte"},
        exclude_subpaths=("/src/gen/",),
    ):
        rel = rel_posix(root, fpath)
        cleaned = strip_c_like_comments(read_text_safe(fpath))
        if not LS_ACCESS_RE.search(cleaned):
            continue

        # Check explicit key literals first
        key_matches = list(LS_KEY_CALL_RE.finditer(cleaned)) + list(LS_INDEX_RE.finditer(cleaned))
        for m in key_matches:
            key = m.group(1)
            lineno = line_number_at(cleaned, m.start())
            if not _is_allowed_local_storage_key(key):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        lineno,
                        f"Forbidden non-whitelist/business localStorage key '{key}'",
                    )
                )

        # Outside prefs.svelte.ts / drafts.svelte.ts, localStorage access is forbidden
        if rel not in allowed_ls_files:
            m0 = LS_ACCESS_RE.search(cleaned)
            lineno = line_number_at(cleaned, m0.start()) if m0 else 1
            findings.append(
                Finding(
                    gate,
                    rel,
                    lineno,
                    f"localStorage access outside prefs.svelte.ts/drafts.svelte.ts is forbidden",
                )
            )

    # Portable SharedPreferences forbidden business keys
    for fpath in iter_files(
        root / "clients/portable/lib",
        exts={".dart"},
        exclude_subpaths=("/shared/proto/gen/",),
    ):
        rel = rel_posix(root, fpath)
        cleaned = strip_c_like_comments(read_text_safe(fpath))
        for m in PORTABLE_PREFS_SET_RE.finditer(cleaned):
            key = m.group(1)
            if not _is_allowed_local_storage_key(key):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        line_number_at(cleaned, m.start()),
                        f"Forbidden business key '{key}' written to portable local prefs",
                    )
                )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary="0 forbidden localStorage usages" if passed else f"{len(findings)} localStorage violation(s)",
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-09: Portable AUD-15 Isolation & Zero Local Harness
# ---------------------------------------------------------------------------

PORTABLE_AUD15_RE = re.compile(
    r"tool\.cu\.lease\.release|\btoolCuLeaseRelease\b|\b5665\b"
)
PORTABLE_LOCAL_HARNESS_RE = re.compile(
    r"\bProcess\.(?:start|run|runSync)\s*\(|\bbotflow-core\b|\bclaude-agent-acp\b|\bagy\s+acp\b"
)


PORTABLE_ALERT_DIALOG_RE = re.compile(r"\bAlertDialog\s*\(")
PORTABLE_DEBUG_PRINT_RE = re.compile(r"\bdebugPrint\s*\(")


def check_bf_arch_09(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-09"
    name = "Portable zero tool.cu.lease.release/5665 (AUD-15) & zero local harness"
    findings: list[Finding] = []
    root = ctx.root

    portable_dir = root / "clients/portable"
    for fpath in iter_files(
        portable_dir,
        exts={".dart", ".kt", ".java", ".swift", ".ets", ".ts"},
        exclude_subpaths=("/shared/proto/gen/",),
    ):
        rel = rel_posix(root, fpath)
        raw = read_text_safe(fpath)
        cleaned = strip_c_like_comments(raw)
        for m in PORTABLE_AUD15_RE.finditer(cleaned):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(cleaned, m.start()),
                    f"AUD-15 violation: portable client must never reference '{m.group(0)}' (use 0x04 MEDIA_KILL)",
                )
            )
        if not rel.startswith("clients/portable/test/"):
            for m in PORTABLE_LOCAL_HARNESS_RE.finditer(cleaned):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        line_number_at(cleaned, m.start()),
                        f"Portable client must not spawn local process/harness: '{m.group(0)}'",
                    )
                )
        if rel.startswith("clients/portable/lib/") and fpath.suffix == ".dart":
            stripped = strip_c_like_comments(raw, strip_strings=True)
            for m in PORTABLE_ALERT_DIALOG_RE.finditer(stripped):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        line_number_at(stripped, m.start()),
                        "B-9 violation: portable lib must not use raw AlertDialog( (use unified BotFlowDialog)",
                    )
                )
            for m in PORTABLE_DEBUG_PRINT_RE.finditer(stripped):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        line_number_at(stripped, m.start()),
                        "B-9 violation: portable lib must not use raw debugPrint( (use clientDiagRing)",
                    )
                )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary="0 AUD-15 / local-harness violations" if passed else f"{len(findings)} portable isolation violation(s)",
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-10: DM Core Cleanliness & Public Header Purity
# ---------------------------------------------------------------------------

DM_BIZ_WORDS_RE = re.compile(
    r"\bbotflow\b|\bsec_gate\b|\bbf_[a-zA-Z0-9_]*|\bchat_[a-zA-Z0-9_]*",
    re.IGNORECASE,
)

DM_PUB_FORBIDDEN_INCLUDES_RE = re.compile(
    r'^\s*#\s*include\s*[<"]\s*'
    r"(yyjson\.h|sqlite3\.h|llhttp\.h|monocypher\.h|monocypher-ed25519\.h|mbedtls/[^>\"]+|"
    r"windows\.h|winsock2\.h|ws2tcpip\.h|unistd\.h|pthread\.h|dlfcn\.h|fcntl\.h|"
    r"termios\.h|pty\.h|execinfo\.h|sys/socket\.h|sys/types\.h|sys/wait\.h|mach/mach\.h)"
    r'\s*[>"]',
    re.MULTILINE | re.IGNORECASE,
)


def check_bf_arch_10(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-10"
    name = "DM core & ext cleanliness (0 business words, 0 OS/3rd-party public header leaks)"
    findings: list[Finding] = []
    root = ctx.root
    dm_dir = root / "public/core/dm"
    ext_dir = root / "public/ext"

    # 1. Zero business words anywhere in public/core/dm/ and public/ext/ (excl. third_party/)
    scan_files = iter_files(dm_dir, exts={".c", ".h", ".txt", ".cmake", ".md"})
    if ext_dir.is_dir():
        for fpath in iter_files(ext_dir, exts={".c", ".h", ".txt", ".cmake", ".md"}):
            if not rel_posix(root, fpath).startswith("public/ext/third_party/"):
                scan_files.append(fpath)
    for fpath in scan_files:
        rel = rel_posix(root, fpath)
        text = read_text_safe(fpath)
        for m in DM_BIZ_WORDS_RE.finditer(text):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(text, m.start()),
                    f"Business term '{m.group(0)}' forbidden inside DM core/ext",
                )
            )

    # 2. Public headers public/core/dm/include/ and public/ext/*/include/ zero OS & 3rd-party leaks
    pub_hdr_dirs = [dm_dir / "include"]
    if ext_dir.is_dir():
        for child in sorted(ext_dir.iterdir()):
            if child.is_dir() and child.name != "third_party" and (child / "include").is_dir():
                pub_hdr_dirs.append(child / "include")
    for hdr_dir in pub_hdr_dirs:
        for fpath in iter_files(hdr_dir, exts={".h"}):
            rel = rel_posix(root, fpath)
            cleaned = strip_c_like_comments(read_text_safe(fpath))
            for m in DM_PUB_FORBIDDEN_INCLUDES_RE.finditer(cleaned):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        line_number_at(cleaned, m.start()),
                        f"DM public header leaks forbidden OS/3rd-party include '{m.group(1)}'",
                    )
                )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary="DM core & ext clean (0 leaks)" if passed else f"{len(findings)} DM cleanliness violation(s)",
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-11: Open-Source License Redlines & Banned Closed-Source Dependencies
# ---------------------------------------------------------------------------

BANNED_LICENSE_DEPS_RE = re.compile(
    r"com\.google\.mlkit|google_mlkit|\bmlkit\b|flutter_markdown|"
    r"\bQTermWidget\b|\blibx264\b|\blibx265\b|--enable-gpl|--enable-nonfree|"
    r"\bQtCharts\b|\bQtVirtualKeyboard\b",
    re.IGNORECASE,
)

LICENSE_SCAN_EXTS: set[str] = {
    ".c",
    ".h",
    ".cpp",
    ".hpp",
    ".cc",
    ".ts",
    ".js",
    ".svelte",
    ".dart",
    ".kt",
    ".java",
    ".swift",
    ".ets",
    ".go",
    ".yaml",
    ".yml",
    ".json",
    ".json5",
    ".gradle",
    ".kts",
    ".cmake",
    ".sh",
    ".ps1",
    ".podspec",
}

LICENSE_SCAN_NAMES: set[str] = {
    "CMakeLists.txt",
    "Podfile",
    "go.mod",
    "pubspec.yaml",
    "package.json",
    "build.gradle",
    "build.gradle.kts",
    "oh-package.json5",
}


def check_bf_arch_11(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-11"
    name = "Open-source license redlines & banned closed-source dependencies"
    findings: list[Finding] = []
    root = ctx.root

    scan_roots = [
        root / "src",
        root / "public",
        root / "clients",
        root / "packaging",
        root / "schema",
    ]
    top_cmakelists = root / "CMakeLists.txt"

    files_to_scan: list[Path] = []
    if top_cmakelists.is_file():
        files_to_scan.append(top_cmakelists)
    for sr in scan_roots:
        files_to_scan.extend(
            iter_files(sr, exts=LICENSE_SCAN_EXTS, filenames=LICENSE_SCAN_NAMES)
        )

    for fpath in files_to_scan:
        rel = rel_posix(root, fpath)
        text = read_text_safe(fpath)
        for m in BANNED_LICENSE_DEPS_RE.finditer(text):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(text, m.start()),
                    f"Banned closed-source/copyleft dependency '{m.group(0)}' detected",
                )
            )

    # Verify license registry exists (never silently PASS when missing) and covers public/core/*
    lic_candidates = [
        root / "docx/开源许可清单_v1.md",
        root / "packaging/license_manifest.json",
        root / "NOTICE",
        root.parent / "docx/开源许可清单_v1.md",
    ]
    license_doc = next((p for p in lic_candidates if p.is_file()), None)
    core_dir = root / "public/core"
    if license_doc is None:
        findings.append(
            Finding(
                gate,
                "NOTICE",
                0,
                "Missing open-source license registry (expected docx/开源许可清单_v1.md, packaging/license_manifest.json, or NOTICE)",
            )
        )
    elif core_dir.is_dir():
        lic_text = read_text_safe(license_doc).lower()
        tp_dirs: list[tuple[str, Path]] = []
        for child in sorted(core_dir.iterdir()):
            if child.is_dir() and child.name not in ("dm",):
                tp_dirs.append((f"public/core/{child.name}", child))
        ext_tp_dir = root / "public/ext/third_party"
        if ext_tp_dir.is_dir():
            for child in sorted(ext_tp_dir.iterdir()):
                if child.is_dir():
                    tp_dirs.append((f"public/ext/third_party/{child.name}", child))
        for rel_dir, child in tp_dirs:
            cname = child.name.lower()
            # sqlite3 is documented as sqlite / sqlite3
            aliases = [cname]
            if cname == "sqlite3":
                aliases.append("sqlite")
            if not any(a in lic_text for a in aliases):
                findings.append(
                    Finding(
                        gate,
                        rel_dir,
                        0,
                        f"Third-party dir '{rel_dir}' not registered in {rel_posix(root, license_doc)}",
                    )
                )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary="0 banned dependencies; all public/core/ libs registered" if passed else f"{len(findings)} license violation(s)",
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-12: Zero Legacy Dead Tracks & Fake Controls
# ---------------------------------------------------------------------------

DEAD_TRACK_RE = re.compile(
    r"dev\.route\.resolve|\b6402\b|"
    r"\bDM_EV_READY\b|\bDM_LANE_HEAVY\b|\bDM_FORBIDDEN\b|\bDM_TOO_BIG\b|"
    r"\bHeavyQueueCard\b|\bbusySendMode\b|\bpausedTaskIds\b|\bbotUiMetaStore\b|"
    r"bot-ui-meta-storage|home-stages\.ts|\bDEFAULT_PLUGINS\b"
)


def check_bf_arch_12(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-12"
    name = "Zero legacy dead tracks & fake controls"
    findings: list[Finding] = []
    root = ctx.root

    scan_dirs = [root / "src", root / "clients"]
    for sd in scan_dirs:
        for fpath in iter_files(
            sd,
            exts={".c", ".h", ".ts", ".js", ".svelte", ".dart", ".go"},
            exclude_subpaths=("/src/gen/", "/shared/proto/gen/"),
        ):
            rel = rel_posix(root, fpath)
            # Also catch forbidden legacy filenames
            if fpath.name in ("HeavyQueueCard.svelte", "bot-ui-meta-storage.ts", "home-stages.ts"):
                findings.append(
                    Finding(gate, rel, 0, f"Forbidden legacy fake-control file '{fpath.name}'")
                )
            cleaned = strip_c_like_comments(read_text_safe(fpath))
            for m in DEAD_TRACK_RE.finditer(cleaned):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        line_number_at(cleaned, m.start()),
                        f"Forbidden legacy dead-track/fake-control symbol '{m.group(0)}'",
                    )
                )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary="0 legacy dead-track or fake-control symbols" if passed else f"{len(findings)} legacy symbol(s)",
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-13: Multi-Client Protocol Consistency & Security Boundaries
# ---------------------------------------------------------------------------

ELECTRON_UNSAFE_RE = re.compile(
    r"\bnodeIntegration\s*:\s*true\b|"
    r"\bcontextIsolation\s*:\s*false\b|"
    r"\bsandbox\s*:\s*false\b|"
    r"\bwebSecurity\s*:\s*false\b|"
    r"\ballowRunningInsecureContent\s*:\s*true\b"
)

PORTABLE_PRIV_ESC_RE = re.compile(
    r"""(?:['"]role_tier['"]|\broleTier|\brole_tier)\s*[:=]\s*(?:10|20|30|RoleTier\.(?:laptop|workstation|alwaysOnServer))\b|"""
    r"""(?:['"]device_form_factor['"]|\bdeviceFormFactor|\bdevice_form_factor)\s*[:=]\s*['"]desktop['"]"""
)

HARDCODED_SECRET_PATH_RE = re.compile(
    r"-----BEGIN (?:RSA |EC |OPENSSH |DSA )?PRIVATE KEY-----|"
    r"\bsk-[A-Za-z0-9_-]{16,}\b|"
    r"""['"](?:/Users/[^'"\n]+|[A-Za-z]:(?:\\\\|/)[^'"\n]{2,})['"]"""
)


HARDCODED_APPLE_TEAM_RE = re.compile(
    r'\b(?:DEVELOPMENT_TEAM|APPLE_TEAM_ID|BOTFLOW_APPLE_TEAM_ID|BOTFLOW_MAC_TEAM_ID)\s*[:=]\s*["\']?[A-Z0-9]{10}["\']?(?:\s*;|\b)|'
    r'\b(?:TEAM_ID|team)\s*[:=]\s*["\']?(?=[A-Z0-9]{10}\b)(?=[A-Z0-9]*\d)[A-Z0-9]{10}["\']?(?:\s*;|\b)|'
    r'(?:Apple\s+(?:Development|Distribution)|Developer\s+ID\s+(?:Application|Installer))[^\n"\']*\([A-Z0-9]{10}\)',
    re.MULTILINE,
)
APPLE_TEAM_SCAN_EXTS = {
    ".pbxproj",
    ".xcconfig",
    ".plist",
    ".ts",
    ".js",
    ".mjs",
    ".py",
    ".sh",
    ".ps1",
    ".md",
    ".json",
    ".yaml",
    ".yml",
}


def check_bf_arch_13(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-13"
    name = "Multi-client protocol consistency & security boundaries"
    findings: list[Finding] = []
    root = ctx.root

    # 1. Electron shell security flags
    for fpath in iter_files(
        root / "clients/desktop/shell", exts={".ts", ".js", ".cjs", ".mjs"}
    ):
        rel = rel_posix(root, fpath)
        cleaned = strip_c_like_comments(read_text_safe(fpath))
        for m in ELECTRON_UNSAFE_RE.finditer(cleaned):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(cleaned, m.start()),
                    f"Unsafe Electron BrowserWindow/WebPreferences flag: '{m.group(0)}'",
                )
            )

    # 2. Portable client must never self-escalate role_tier > 1 or claim desktop form factor
    for fpath in iter_files(
        root / "clients/portable/lib",
        exts={".dart"},
        exclude_subpaths=("/shared/proto/gen/",),
    ):
        rel = rel_posix(root, fpath)
        cleaned = strip_c_like_comments(read_text_safe(fpath))
        for m in PORTABLE_PRIV_ESC_RE.finditer(cleaned):
            findings.append(
                Finding(
                    gate,
                    rel,
                    line_number_at(cleaned, m.start()),
                    f"Portable client role_tier/form_factor escalation forbidden: '{m.group(0)}'",
                )
            )

    # 3. Hardcoded private key PEM or host absolute user paths in src/ & clients/
    for scan_dir in (root / "src", root / "clients"):
        for fpath in iter_files(
            scan_dir,
            exts={".c", ".h", ".ts", ".js", ".svelte", ".dart"},
            exclude_subpaths=("/src/gen/", "/shared/proto/gen/"),
        ):
            rel = rel_posix(root, fpath)
            text = read_text_safe(fpath)
            for m in HARDCODED_SECRET_PATH_RE.finditer(text):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        line_number_at(text, m.start()),
                        f"Hardcoded private key or host-local path forbidden: '{m.group(0)[:48]}'",
                    )
                )

    # 4. B-9 Guard 1: Personal Apple Team ID / hardcoded DEVELOPMENT_TEAM leak guard
    forbidden_apple_team_id = os.environ.get("BOTFLOW_FORBIDDEN_APPLE_TEAM_ID", "").strip()
    for scan_dir in (root / "clients", root / "packaging", root / "docs", root / "docx"):
        for fpath in iter_files(scan_dir, exts=APPLE_TEAM_SCAN_EXTS):
            rel = rel_posix(root, fpath)
            if any(seg in {"test", "__tests__"} for seg in rel.split("/")) or fpath.name.endswith(
                (".test.ts", ".test.js", ".spec.ts", ".spec.js")
            ):
                continue
            text = read_text_safe(fpath)
            if forbidden_apple_team_id:
                for m in re.finditer(re.escape(forbidden_apple_team_id), text):
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            line_number_at(text, m.start()),
                            "B-9 violation: forbidden Apple Team ID env literal detected (use $(BOTFLOW_APPLE_TEAM_ID))",
                        )
                    )
            for m in HARDCODED_APPLE_TEAM_RE.finditer(text):
                findings.append(
                    Finding(
                        gate,
                        rel,
                        line_number_at(text, m.start()),
                        f"B-9 violation: hardcoded Apple Team ID / signing identity forbidden: '{m.group(0).strip()}' (use $(BOTFLOW_APPLE_TEAM_ID))",
                    )
                )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary="0 client security/protocol boundary violations" if passed else f"{len(findings)} security violation(s)",
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-14: BF-261 Dual-Stage Packaging Completeness & SHA-256 Verifier
# ---------------------------------------------------------------------------

PE_MACHINE_EXPECTED: dict[str, int] = {
    "pe-x86-64": 0x8664,
    "pe-arm64": 0xAA64,
}
ELF_MACHINE_EXPECTED: dict[str, int] = {
    "elf-x86-64": 0x003E,
    "elf-arm64": 0x00B7,
}
MACHO_CPUTYPE_EXPECTED: dict[str, int] = {
    "macho-arm64": 0x0100000C,
    "macho-x86-64": 0x01000007,
}


def _check_binary_arch(
    gate: str,
    label: str,
    data: bytes,
    arch: str,
    findings: list[Finding],
) -> None:
    if arch in PE_MACHINE_EXPECTED:
        expected = PE_MACHINE_EXPECTED[arch]
        if len(data) < 0x40 or data[:2] != b"MZ":
            findings.append(Finding(gate, label, 0, f"Invalid PE header for arch '{arch}' (missing MZ)"))
            return
        pe_off = int.from_bytes(data[0x3C:0x40], "little")
        if pe_off + 6 > len(data) or data[pe_off : pe_off + 4] != b"PE\x00\x00":
            findings.append(
                Finding(gate, label, 0, f"Invalid PE COFF signature for arch '{arch}' at offset 0x{pe_off:x}")
            )
            return
        machine = int.from_bytes(data[pe_off + 4 : pe_off + 6], "little")
        if machine != expected:
            findings.append(
                Finding(
                    gate,
                    label,
                    0,
                    f"PE COFF Machine mismatch for '{arch}': got 0x{machine:04x}, expected 0x{expected:04x}",
                )
            )
    elif arch in ELF_MACHINE_EXPECTED:
        expected = ELF_MACHINE_EXPECTED[arch]
        if len(data) < 20 or data[:4] != b"\x7fELF":
            findings.append(Finding(gate, label, 0, f"Invalid ELF header for arch '{arch}'"))
            return
        ei_data = data[5]
        endian = "little" if ei_data == 1 else ("big" if ei_data == 2 else None)
        if endian is None:
            findings.append(Finding(gate, label, 0, f"Invalid ELF EI_DATA byte {ei_data} for arch '{arch}'"))
            return
        e_machine = int.from_bytes(data[18:20], endian)
        if e_machine != expected:
            findings.append(
                Finding(
                    gate,
                    label,
                    0,
                    f"ELF e_machine mismatch for '{arch}': got 0x{e_machine:04x}, expected 0x{expected:04x}",
                )
            )
    elif arch in MACHO_CPUTYPE_EXPECTED:
        expected = MACHO_CPUTYPE_EXPECTED[arch]
        if len(data) < 8:
            findings.append(Finding(gate, label, 0, f"Truncated Mach-O header for arch '{arch}'"))
            return
        magic = data[:4]
        if magic in (b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca"):
            return  # Universal Mach-O fat binary
        if magic == b"\xcf\xfa\xed\xfe":
            cputype = int.from_bytes(data[4:8], "little")
        elif magic == b"\xfe\xed\xfa\xcf":
            cputype = int.from_bytes(data[4:8], "big")
        else:
            findings.append(Finding(gate, label, 0, f"Invalid Mach-O magic for arch '{arch}'"))
            return
        if cputype != expected:
            findings.append(
                Finding(
                    gate,
                    label,
                    0,
                    f"Mach-O cputype mismatch for '{arch}': got 0x{cputype:08x}, expected 0x{expected:08x}",
                )
            )


def _verify_binary_entry(
    gate: str,
    label: str,
    data: bytes,
    entry: dict[str, Any],
    findings: list[Finding],
) -> None:
    min_bytes = int(entry.get("min_bytes", 1))
    if len(data) < min_bytes:
        findings.append(
            Finding(
                gate,
                label,
                0,
                f"Entry too small: {len(data)} bytes < required min_bytes {min_bytes}",
            )
        )
    arch = entry.get("arch")
    if arch:
        _check_binary_arch(gate, label, data, str(arch), findings)
    for dll in entry.get("forbid_dlls", []):
        if dll.encode("ascii").lower() in data.lower():
            findings.append(
                Finding(
                    gate,
                    label,
                    0,
                    f"Forbidden dynamic library dependency leaked in binary: '{dll}'",
                )
            )


def _verify_single_packaging_target(
    ctx: CheckContext,
    target: str,
    strict: bool,
    findings: list[Finding],
) -> bool:
    """Return True if target was verified (False if skipped in non-strict mode)."""
    gate = "BF-ARCH-14"
    root = ctx.root
    spec_path = root / "packaging" / target / "manifest.spec.json"
    if not spec_path.is_file():
        if strict:
            findings.append(
                Finding(
                    gate,
                    f"packaging/{target}/manifest.spec.json",
                    0,
                    f"BF-261 missing packaging manifest spec for target '{target}'",
                )
            )
            return True
        return False

    try:
        spec = json.loads(read_text_safe(spec_path))
    except json.JSONDecodeError as exc:
        findings.append(
            Finding(gate, rel_posix(root, spec_path), 0, f"Invalid JSON in manifest.spec.json: {exc}")
        )
        return True

    req_entries = spec.get("required_entries")
    if not isinstance(req_entries, list) or not req_entries:
        findings.append(
            Finding(gate, rel_posix(root, spec_path), 0, "manifest.spec.json missing non-empty required_entries")
        )
        return True

    expected_ver = spec.get("version")

    # Stage 1: Staging directory verification
    staging_dir = ctx.staging_dir
    if staging_dir is None:
        if spec.get("staging_dir"):
            staging_dir = root / spec["staging_dir"]
        else:
            staging_dir = root / "packaging" / target / "staging"

    if not staging_dir.is_dir():
        if strict:
            findings.append(
                Finding(
                    gate,
                    rel_posix(root, staging_dir),
                    0,
                    f"Stage 1 staging directory missing for target '{target}'",
                )
            )
        return True

    stage1_hashes: dict[str, str] = {}
    for entry in req_entries:
        epath = str(entry.get("path", ""))
        if not epath:
            findings.append(
                Finding(gate, rel_posix(root, spec_path), 0, "required_entries item missing 'path'")
            )
            continue
        fpath = staging_dir / epath
        if not fpath.is_file():
            findings.append(
                Finding(
                    gate,
                    rel_posix(root, fpath),
                    0,
                    f"Stage 1 missing required entry '{epath}' for target '{target}'",
                )
            )
            continue
        raw = fpath.read_bytes()
        _verify_binary_entry(gate, f"stage1:{target}:{epath}", raw, entry, findings)
        stage1_hashes[epath] = sha256_bytes(raw)

    # Check Stage 1 release-manifest.json
    manifest_rel = str(spec.get("release_manifest", "release-manifest.json"))
    stage1_manifest_path = staging_dir / manifest_rel
    if not stage1_manifest_path.is_file():
        findings.append(
            Finding(
                gate,
                rel_posix(root, stage1_manifest_path),
                0,
                f"Stage 1 missing '{manifest_rel}' for target '{target}'",
            )
        )
    else:
        try:
            rm = json.loads(read_text_safe(stage1_manifest_path))
        except json.JSONDecodeError as exc:
            findings.append(
                Finding(gate, rel_posix(root, stage1_manifest_path), 0, f"Invalid release-manifest.json: {exc}")
            )
            rm = {}
        if expected_ver and rm.get("version") != expected_ver:
            findings.append(
                Finding(
                    gate,
                    rel_posix(root, stage1_manifest_path),
                    0,
                    f"Version mismatch in release-manifest.json: got '{rm.get('version')}', expected '{expected_ver}'",
                )
            )
        rm_files = rm.get("files", {})
        if not isinstance(rm_files, dict):
            findings.append(
                Finding(
                    gate,
                    rel_posix(root, stage1_manifest_path),
                    0,
                    "release-manifest.json missing 'files' SHA-256 map",
                )
            )
        else:
            for epath, actual_sha in stage1_hashes.items():
                rec_sha = rm_files.get(epath)
                if rec_sha != actual_sha:
                    findings.append(
                        Finding(
                            gate,
                            rel_posix(root, stage1_manifest_path),
                            0,
                            f"Stage 1 SHA-256 mismatch for '{epath}': manifest={rec_sha} actual={actual_sha}",
                        )
                    )

    # Stage 2: Final packaged artifact verification (required in strict --check-packaging mode)
    art_path = ctx.artifact_path
    if art_path is None and spec.get("artifact_path"):
        art_path = root / spec["artifact_path"]

    if art_path is None:
        if strict:
            findings.append(
                Finding(
                    gate,
                    rel_posix(root, spec_path),
                    0,
                    f"Stage 2 artifact_path missing in manifest.spec.json (and --artifact not passed) for strict target '{target}'",
                )
            )
        return True

    if art_path is not None:
        if not art_path.exists():
            findings.append(
                Finding(
                    gate,
                    rel_posix(root, art_path),
                    0,
                    f"Stage 2 packaged artifact missing for target '{target}'",
                )
            )
            return True

        # Extract reader for zip/apk/ipa/hap, tar.gz/tgz, or directory
        art_files: dict[str, bytes] = {}
        if art_path.is_dir():
            needed_rels = [manifest_rel] + [
                str(entry.get("path", ""))
                for entry in req_entries
                if entry.get("path")
            ]
            for rel in dict.fromkeys(needed_rels):
                cand = art_path / rel
                if cand.is_file():
                    art_files[rel] = cand.read_bytes()
        elif art_path.suffix.lower() in (".zip", ".apk", ".ipa", ".hap"):
            try:
                with zipfile.ZipFile(art_path, "r") as zf:
                    for info in zf.infolist():
                        if not info.is_dir():
                            art_files[info.filename.lstrip("./")] = zf.read(info.filename)
            except zipfile.BadZipFile as exc:
                findings.append(Finding(gate, rel_posix(root, art_path), 0, f"Corrupt archive: {exc}"))
                return True
        elif art_path.name.endswith((".tar.gz", ".tgz")):
            try:
                with tarfile.open(art_path, "r:gz") as tf:
                    for mem in tf.getmembers():
                        if mem.isfile():
                            fobj = tf.extractfile(mem)
                            if fobj is not None:
                                art_files[mem.name.lstrip("./")] = fobj.read()
            except tarfile.TarError as exc:
                findings.append(Finding(gate, rel_posix(root, art_path), 0, f"Corrupt tar.gz: {exc}"))
                return True
        else:
            findings.append(
                Finding(
                    gate,
                    rel_posix(root, art_path),
                    0,
                    f"Unsupported Stage 2 artifact format for inspection: {art_path.name}",
                )
            )
            return True

        if manifest_rel not in art_files:
            findings.append(
                Finding(
                    gate,
                    rel_posix(root, art_path),
                    0,
                    f"Stage 2 artifact missing '{manifest_rel}'",
                )
            )
            return True

        try:
            art_rm = json.loads(art_files[manifest_rel].decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            findings.append(
                Finding(gate, rel_posix(root, art_path), 0, f"Stage 2 invalid '{manifest_rel}': {exc}")
            )
            return True

        if expected_ver and art_rm.get("version") != expected_ver:
            findings.append(
                Finding(
                    gate,
                    rel_posix(root, art_path),
                    0,
                    f"Stage 2 version mismatch: got '{art_rm.get('version')}', expected '{expected_ver}'",
                )
            )
        art_rm_files = art_rm.get("files", {})
        for entry in req_entries:
            epath = str(entry.get("path", ""))
            if epath not in art_files:
                findings.append(
                    Finding(
                        gate,
                        rel_posix(root, art_path),
                        0,
                        f"Stage 2 artifact missing required entry '{epath}'",
                    )
                )
                continue
            raw = art_files[epath]
            _verify_binary_entry(gate, f"stage2:{target}:{epath}", raw, entry, findings)
            actual_sha = sha256_bytes(raw)
            if art_rm_files.get(epath) != actual_sha:
                findings.append(
                    Finding(
                        gate,
                        rel_posix(root, art_path),
                        0,
                        f"Stage 2 SHA-256 mismatch for '{epath}': manifest={art_rm_files.get(epath)} actual={actual_sha}",
                    )
                )
            if epath in stage1_hashes and stage1_hashes[epath] != actual_sha:
                findings.append(
                    Finding(
                        gate,
                        rel_posix(root, art_path),
                        0,
                        f"Stage 1 vs Stage 2 SHA-256 drift for '{epath}'",
                    )
                )

    return True


def check_bf_arch_14(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-14"
    name = "BF-261 dual-stage packaging completeness & SHA-256 check"
    findings: list[Finding] = []

    strict = ctx.packaging_target is not None
    if strict:
        if ctx.packaging_target == "all":
            targets = list(PACKAGING_TARGETS)
        elif ctx.packaging_target in PACKAGING_TARGETS:
            targets = [ctx.packaging_target]
        else:
            return GateResult(
                gate=gate,
                name=name,
                passed=False,
                summary=f"Unknown packaging target '{ctx.packaging_target}'",
                findings=[
                    Finding(
                        gate,
                        "packaging/",
                        0,
                        f"Unknown packaging target '{ctx.packaging_target}'; expected all or one of {PACKAGING_TARGETS}",
                    )
                ],
            )
    else:
        targets = list(PACKAGING_TARGETS)

    verified_count = 0
    for t in targets:
        if _verify_single_packaging_target(ctx, t, strict=strict, findings=findings):
            verified_count += 1

    if not strict and verified_count == 0:
        return GateResult(
            gate=gate,
            name=name,
            passed=True,
            skipped=True,
            summary="Skipped in W0 (no packaging/<os>/manifest.spec.json yet; use --check-packaging <all|os> to enforce)",
        )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=(
            f"BF-261 verified {verified_count} target(s), 0 omissions"
            if passed
            else f"{len(findings)} packaging violation(s)"
        ),
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-15: Zero Test/Mock Hooks in Production Code (src/ + all clients)
# ---------------------------------------------------------------------------

TEST_MOCK_HOOK_RE = re.compile(
    r"(?:set_mock_exe|test_sink|BF_ACP_MOCK|pcOverrideExe|for_test|"
    r"MOCK_MAX|mock_exe|bf_acp_mock_ent|astMocks|"
    r"resetForTest|setTransportForTest|setHostBridgeForTest|ForTest|forTest)"
)

FAKE_SHELL_HOOK_RE = re.compile(
    r"(?:Default\w*RpcClient|_?Default\w*Socket|_?Default\w*Transport|"
    r"Fake\w*(?:Client|Transport|Socket)|seed_data|demoFallback|fixtureData)"
)

BF_ARCH_15_EXCLUDED_DIR_PARTS: set[str] = {
    "__tests__",
    "test",
    "tests",
    "androidTest",
    "RunnerTests",
    "ohosTest",
    "dist",
    "build",
    "node_modules",
    ".dart_tool",
    ".gradle",
    "Pods",
    "oh_modules",
}

BF_ARCH_15_TEST_FILE_RE = re.compile(
    r"(?:\.(?:test|spec)\.[^.]+$|_test\.dart$|Tests?\.kt$|Tests?\.swift$|Tests?\.java$|Tests?\.ets$)"
)

BF_ARCH_15_TARGETS: tuple[tuple[str, set[str]], ...] = (
    ("src", {".c", ".h"}),
    ("clients/desktop/ui/src", {".ts", ".js", ".svelte", ".mts", ".cts", ".mjs", ".cjs"}),
    ("clients/desktop/shell", {".ts", ".js", ".mts", ".cts", ".mjs", ".cjs"}),
    ("clients/portable/lib", {".dart"}),
    ("clients/portable/android/app/src/main", {".kt", ".java", ".c", ".h", ".cpp"}),
    ("clients/portable/plat/android/app/src/main", {".kt", ".java", ".c", ".h", ".cpp"}),
    ("clients/portable/ios/Runner", {".swift", ".m", ".mm", ".h", ".c"}),
    ("clients/portable/plat/ios/Runner", {".swift", ".m", ".mm", ".h", ".c"}),
    ("clients/portable/harmony", {".ets", ".ts", ".js", ".c", ".h", ".cpp"}),
    ("clients/portable/plat/harmony", {".ets", ".ts", ".js", ".c", ".h", ".cpp"}),
)


def _strip_html_comments_preserve_lines(text: str) -> str:
    return re.sub(
        r"<!--[\s\S]*?-->",
        lambda m: "\n" * m.group(0).count("\n"),
        text,
    )


def _is_bf_arch_15_excluded_path(rel_path: str) -> bool:
    parts = rel_path.split("/")
    if any(part in BF_ARCH_15_EXCLUDED_DIR_PARTS for part in parts[:-1]):
        return True
    if BF_ARCH_15_TEST_FILE_RE.search(parts[-1]):
        return True
    return False


def check_bf_arch_15(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-15"
    name = "Zero test/mock hooks in production code (src/ & all clients)"
    findings: list[Finding] = []
    root = ctx.root
    scanned_files = 0
    seen_paths: set[str] = set()

    for rel_base, exts in BF_ARCH_15_TARGETS:
        base_dir = root / rel_base
        if not base_dir.is_dir():
            continue
        for fpath in iter_files(base_dir, exts=exts):
            rel = rel_posix(root, fpath)
            if rel in seen_paths or _is_bf_arch_15_excluded_path(rel):
                continue
            seen_paths.add(rel)
            scanned_files += 1
            raw = read_text_safe(fpath)
            if fpath.suffix.lower() == ".svelte":
                raw = _strip_html_comments_preserve_lines(raw)
            cleaned = strip_c_like_comments(raw, strip_strings=False)
            for pattern in (TEST_MOCK_HOOK_RE, FAKE_SHELL_HOOK_RE):
                for m in pattern.finditer(cleaned):
                    findings.append(
                        Finding(
                            gate,
                            rel,
                            line_number_at(cleaned, m.start()),
                            f"Forbidden test/mock hook identifier '{m.group(0)}' in production file '{rel}'",
                        )
                    )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=(
            f"0 test/mock hooks across {scanned_files} production file(s) (src/ & clients)"
            if passed
            else f"{len(findings)} test/mock hook violation(s) across production files"
        ),
        findings=findings,
    )


# ---------------------------------------------------------------------------
# Role Diff Whitelist Check (--check-role-diff <role> [--base <ref>])
# ---------------------------------------------------------------------------

def _is_path_allowed_for_role(path_str: str, allowed_prefixes: tuple[str, ...]) -> bool:
    norm = path_str.lstrip("./")
    for pref in allowed_prefixes:
        if "*" in pref or "?" in pref:
            if fnmatch.fnmatchcase(norm, pref):
                return True
        elif pref.endswith("/"):
            if norm.startswith(pref):
                return True
        else:
            if norm == pref:
                return True
    return False


def _collect_git_changed_files(root: Path, base_ref: str | None) -> tuple[list[str], str | None]:
    changed: set[str] = set()
    if base_ref:
        p = subprocess.run(
            ["git", "diff", "--name-only", base_ref],
            cwd=str(root),
            capture_output=True,
            text=True,
            timeout=15,
        )
        if p.returncode != 0:
            return [], f"git diff --name-only {base_ref} failed: {(p.stderr or p.stdout).strip()}"
        for line in p.stdout.splitlines():
            if line.strip():
                changed.add(line.strip())
        # Also include untracked files in working tree
        p_un = subprocess.run(
            ["git", "ls-files", "--others", "--exclude-standard"],
            cwd=str(root),
            capture_output=True,
            text=True,
            timeout=15,
        )
        if p_un.returncode == 0:
            for line in p_un.stdout.splitlines():
                if line.strip():
                    changed.add(line.strip())
        return sorted(changed), None

    # No --base specified: check working tree (modified + staged + untracked)
    p_st = subprocess.run(
        ["git", "status", "--porcelain", "-uall"],
        cwd=str(root),
        capture_output=True,
        text=True,
        timeout=15,
    )
    if p_st.returncode != 0:
        return [], f"git status failed: {(p_st.stderr or p_st.stdout).strip()}"
    for line in p_st.stdout.splitlines():
        if len(line) >= 4:
            raw_path = line[3:].strip()
            if " -> " in raw_path:
                raw_path = raw_path.split(" -> ", 1)[1].strip()
            raw_path = raw_path.strip('"')
            if raw_path:
                changed.add(raw_path)
    if changed:
        return sorted(changed), None

    # Working tree clean: inspect HEAD vs HEAD~1 if available
    p_last = subprocess.run(
        ["git", "diff", "--name-only", "HEAD~1", "HEAD"],
        cwd=str(root),
        capture_output=True,
        text=True,
        timeout=15,
    )
    if p_last.returncode == 0:
        for line in p_last.stdout.splitlines():
            if line.strip():
                changed.add(line.strip())
    return sorted(changed), None


def check_role_diff(
    root: Path,
    role: str,
    base_ref: str | None = None,
    explicit_files: list[str] | None = None,
) -> GateResult:
    gate = "BF-ROLE-DIFF"
    role_key = role.upper()
    name = f"Role write-whitelist diff check ({role_key})"

    if role_key not in ROLE_WRITABLE_PREFIXES:
        return GateResult(
            gate=gate,
            name=name,
            passed=False,
            summary=f"Unknown role '{role}'",
            findings=[
                Finding(
                    gate,
                    ".",
                    0,
                    f"Unknown role '{role}'; valid roles: {', '.join(sorted(ROLE_WRITABLE_PREFIXES))}",
                )
            ],
        )

    allowed = ROLE_WRITABLE_PREFIXES[role_key]
    if explicit_files is not None:
        files = sorted({f.replace("\\", "/").lstrip("./") for f in explicit_files if f.strip()})
    else:
        files, err = _collect_git_changed_files(root, base_ref)
        if err:
            return GateResult(
                gate=gate,
                name=name,
                passed=False,
                summary=err,
                findings=[Finding(gate, ".git", 0, err)],
            )

    findings: list[Finding] = []
    for f in files:
        if not _is_path_allowed_for_role(f, allowed):
            findings.append(
                Finding(
                    gate,
                    f,
                    0,
                    f"Out-of-bounds modification for role {role_key}: '{f}' (allowed: {', '.join(allowed)})",
                )
            )

    passed = len(findings) == 0
    return GateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=(
            f"All {len(files)} changed file(s) within {role_key} whitelist"
            if passed
            else f"{len(findings)} out-of-bounds file(s) for role {role_key}"
        ),
        findings=findings,
    )


# ---------------------------------------------------------------------------
# BF-ARCH-16: Zero Orphan Public C Functions (Ratchet Baseline)
# ---------------------------------------------------------------------------

RE_ISSUE_KEY = re.compile(r"^[A-Z][A-Z0-9_]*-[0-9]+$")
C_PROTO_KEYWORDS: frozenset[str] = frozenset({
    "if", "while", "for", "return", "sizeof", "switch", "typeof",
    "typedef", "struct", "enum", "union", "extern",
})
RE_C_IDENT = re.compile(r"\b[a-zA-Z_]\w*\b")


def _extract_header_public_protos(clean_text: str) -> list[tuple[str, int]]:
    """
    Extract public (non-static, non-typedef) C function prototype names declared
    at brace depth 0 in a comment/string-stripped header file.
    Returns list of (func_name, 1-based line_no).
    """
    lines: list[str] = []
    cont = False
    for ln in clean_text.splitlines():
        s = ln.lstrip()
        if cont:
            lines.append("")
            cont = ln.rstrip().endswith("\\")
            continue
        if s.startswith("#"):
            lines.append("")
            cont = ln.rstrip().endswith("\\")
            continue
        lines.append(ln)

    body = "\n".join(lines)
    # Strip extern "C" { wrapper (string already blanked -> `extern   {`)
    body = re.sub(
        r"\bextern\s+\{",
        lambda m: " " * len(m.group(0)),
        body,
    )

    depth = 0
    buf: list[str] = []
    stmt_start_line = 1
    line_no = 1
    stmts: list[tuple[str, int]] = []

    for ch in body:
        if ch == "\n":
            line_no += 1
        if ch == "{":
            depth += 1
            buf = []
        elif ch == "}":
            if depth > 0:
                depth -= 1
            buf = []
        elif ch == ";" and depth == 0:
            st = "".join(buf).strip()
            if st:
                stmts.append((st, stmt_start_line))
            buf = []
        elif depth == 0:
            if not buf and not ch.isspace():
                stmt_start_line = line_no
            buf.append(ch)

    results: list[tuple[str, int]] = []
    for st, ln in stmts:
        if "(" not in st or ")" not in st or "(*" in st:
            continue
        if re.search(r"\b(typedef|static)\b", st):
            continue
        pidx = st.find("(")
        if pidx <= 0 or not st.endswith(")"):
            continue
        hm = re.search(r"\b([a-zA-Z_]\w*)$", st[:pidx].strip())
        if not hm:
            continue
        nm = hm.group(1)
        if nm in C_PROTO_KEYWORDS or nm.startswith("DM_") or nm.isupper():
            continue
        results.append((nm, ln))
    return results


def _scan_orphan_public_c_functions(
    root: Path,
) -> tuple[int, dict[str, tuple[str, int, str]]]:
    """
    Scan all public C functions declared in src/**/*.h (excluding *_gen.h / *_inc.h)
    and return (total_declared, {func_name: (header_rel, line_no, kind)}).
    kind is 'test_only' if referenced under test/, else 'zero_uses'.
    """
    src_dir = root / "src"
    if not src_dir.is_dir():
        return 0, {}

    decls: dict[str, tuple[str, int]] = {}
    c_stripped: dict[str, str] = {}

    for fpath in iter_files(src_dir, {".c", ".h"}):
        rel = rel_posix(root, fpath)
        raw = read_text_safe(fpath)
        stripped = strip_c_like_comments(raw, strip_strings=True)
        if fpath.suffix == ".h" and not fpath.name.endswith(("_gen.h", "_inc.h")):
            for nm, ln in _extract_header_public_protos(stripped):
                decls.setdefault(nm, (rel, ln))
        if fpath.suffix == ".c" or fpath.name.endswith("_inc.h"):
            c_stripped[rel] = stripped

    if not decls:
        return 0, {}

    decl_set = set(decls.keys())
    tok_counts: dict[str, int] = {}
    def_counts: dict[str, int] = {}

    for rel, stripped in c_stripped.items():
        for tok in RE_C_IDENT.findall(stripped):
            if tok in decl_set:
                tok_counts[tok] = tok_counts.get(tok, 0) + 1
        # Count top-level definitions of declared symbols
        raw = read_text_safe(root / rel)
        for fn_name, _ln, _bs, _be, _body in extract_c_functions(raw):
            if fn_name in decl_set:
                def_counts[fn_name] = def_counts.get(fn_name, 0) + 1

    test_toks: set[str] = set()
    test_dir = root / "test"
    if test_dir.is_dir():
        for fpath in iter_files(test_dir, {".c", ".h"}):
            stripped = strip_c_like_comments(read_text_safe(fpath), strip_strings=True)
            for tok in RE_C_IDENT.findall(stripped):
                if tok in decl_set:
                    test_toks.add(tok)

    orphans: dict[str, tuple[str, int, str]] = {}
    for nm, (hdr, ln) in sorted(decls.items()):
        prod_uses = tok_counts.get(nm, 0) - def_counts.get(nm, 0)
        if prod_uses <= 0:
            kind = "test_only" if nm in test_toks else "zero_uses"
            orphans[nm] = (hdr, ln, kind)

    return len(decls), orphans


def check_bf_arch_16(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-16"
    name = "Zero orphan public C functions in src/ (ratchet baseline)"
    findings: list[Finding] = []

    total_decls, orphans = _scan_orphan_public_c_functions(ctx.root)
    baseline_path = ctx.root / "tools" / "arch_orphan_baseline.json"
    baseline_rel = "tools/arch_orphan_baseline.json"

    baseline_entries: dict[str, Any] = {}
    if not ctx.strict_orphans:
        if baseline_path.is_file():
            try:
                data = json.loads(read_text_safe(baseline_path))
                raw_orphans = data.get("orphans", {})
                if not isinstance(raw_orphans, dict):
                    findings.append(
                        Finding(gate, baseline_rel, 0, "Invalid baseline format: 'orphans' must be an object")
                    )
                else:
                    baseline_entries = raw_orphans
            except (json.JSONDecodeError, OSError) as exc:
                findings.append(Finding(gate, baseline_rel, 0, f"Failed to parse baseline JSON: {exc}"))
        elif orphans:
            findings.append(
                Finding(
                    gate,
                    baseline_rel,
                    0,
                    f"Missing orphan ratchet baseline ({len(orphans)} orphan function(s) found)",
                )
            )

    # Validate baseline entry schema (every ratcheted orphan MUST carry a valid issue key + reason)
    if not ctx.strict_orphans:
        for fn_name, meta in sorted(baseline_entries.items()):
            if not isinstance(meta, dict):
                findings.append(
                    Finding(gate, baseline_rel, 0, f"Baseline entry '{fn_name}' must be an object")
                )
                continue
            issue = str(meta.get("issue", "")).strip()
            reason = str(meta.get("reason", "")).strip()
            if not RE_ISSUE_KEY.match(issue):
                findings.append(
                    Finding(
                        gate,
                        baseline_rel,
                        0,
                        f"Baseline entry '{fn_name}' missing valid issue key (got '{issue}')",
                    )
                )
            if not reason:
                findings.append(
                    Finding(
                        gate,
                        baseline_rel,
                        0,
                        f"Baseline entry '{fn_name}' missing non-empty reason",
                    )
                )

    # Check for newly introduced orphans (or all orphans in strict mode)
    for fn_name, (hdr, ln, kind) in sorted(orphans.items()):
        if ctx.strict_orphans or fn_name not in baseline_entries:
            tag = "STRICT_ORPHAN" if ctx.strict_orphans else "NEW_ORPHAN"
            findings.append(
                Finding(
                    gate,
                    hdr,
                    ln,
                    f"[{tag}] Public C function '{fn_name}' has 0 production callers ({kind}); "
                    "wire it into runtime or delete dead code (unit-test-only calls do not count)",
                )
            )

    # Ratchet enforcement: stale baseline entries MUST be removed once wired/deleted
    if not ctx.strict_orphans:
        for fn_name in sorted(baseline_entries.keys()):
            if fn_name not in orphans:
                findings.append(
                    Finding(
                        gate,
                        baseline_rel,
                        0,
                        f"[STALE_BASELINE] '{fn_name}' is now called in production or removed; "
                        "shrink tools/arch_orphan_baseline.json to tighten the ratchet",
                    )
                )

    zero_n = sum(1 for _h, _l, k in orphans.values() if k == "zero_uses")
    test_n = sum(1 for _h, _l, k in orphans.values() if k == "test_only")
    passed = len(findings) == 0
    mode_tag = "strict" if ctx.strict_orphans else "ratchet"
    summary = (
        f"0 new orphan public C functions ({total_decls} declared; "
        f"ratcheted={len(orphans)} [zero={zero_n}, test_only={test_n}])"
        if passed
        else f"{len(findings)} orphan-gate violation(s) [mode={mode_tag}, "
        f"current_orphans={len(orphans)} (zero={zero_n}, test_only={test_n})]"
    )
    return GateResult(gate=gate, name=name, passed=passed, summary=summary, findings=findings)


# ---------------------------------------------------------------------------
# BF-ARCH-17: Periodic Task M5 Registration Verification
# ---------------------------------------------------------------------------

VALID_SCHED_SCOPES: frozenset[str] = frozenset({"ALL", "PRIMARY_ONLY", "LOCAL_ONLY"})


def _verify_periodic_task_registration(
    root: Path,
    task: dict[str, Any],
) -> tuple[bool, list[str]]:
    """
    Verify that a periodic task is actually registered via M5 sched_schedule()
    in its declared register_file / register_func with matching callback, scope, and period.
    Returns (is_registered_cleanly, reasons).
    """
    reasons: list[str] = []
    reg_file_rel = str(task.get("register_file", "")).strip()
    reg_func = str(task.get("register_func", "")).strip()
    cb_func = str(task.get("callback_func", "")).strip()
    scope = str(task.get("scope", "")).strip()
    task_key = str(task.get("task_key", "")).strip()
    period_ms = task.get("period_ms")

    reg_path = root / reg_file_rel
    if not reg_file_rel or not reg_path.is_file():
        return False, [f"register_file not found: '{reg_file_rel}'"]

    raw = read_text_safe(reg_path)
    no_comments = strip_c_like_comments(raw, strip_strings=False)

    # Narrow to register_func body if specified, while keeping file context for static helper callbacks
    target_scope_text = no_comments
    if reg_func:
        matched_body = None
        for fn_name, _ln, _bs, _be, body in extract_c_functions(raw):
            if fn_name == reg_func:
                matched_body = body
                break
        if matched_body is None:
            reasons.append(f"register_func '{reg_func}' not found in {reg_file_rel}")
        else:
            target_scope_text = matched_body

    # 1. Must call sched_schedule( inside register_func (or file if reg_func omitted)
    if not re.search(r"\bsched_schedule\s*\(", target_scope_text):
        reasons.append(
            f"no sched_schedule(...) call found in {reg_file_rel}"
            + (f":{reg_func}()" if reg_func else "")
        )

    # 2. Must bind callback_func (directly or via a static wrapper called from sched_schedule)
    if cb_func:
        # Check callback_func appears in target_scope_text OR inside a static callback in the same file
        in_reg = bool(re.search(r"\b" + re.escape(cb_func) + r"\b", target_scope_text))
        in_file_cb = False
        if not in_reg:
            # Find any callback symbol assigned to .pfCb in target_scope_text and inspect its body in same file
            cb_assigns = re.findall(r"\.pfCb\s*=\s*([a-zA-Z_]\w*)", target_scope_text)
            if cb_assigns:
                file_funcs = {fn: body for fn, _ln, _bs, _be, body in extract_c_functions(raw)}
                for wrapper in cb_assigns:
                    wbody = file_funcs.get(wrapper, "")
                    if re.search(r"\b" + re.escape(cb_func) + r"\b", wbody):
                        in_file_cb = True
                        break
        if not in_reg and not in_file_cb:
            reasons.append(
                f"callback '{cb_func}' is not bound in sched_schedule registration at {reg_file_rel}"
                + (f":{reg_func}()" if reg_func else "")
            )

    # 3. Scope check (BF_SCHED_SCOPE_<scope>)
    if scope:
        expected_scope = f"BF_SCHED_SCOPE_{scope}"
        if expected_scope not in target_scope_text:
            reasons.append(
                f"expected scope '{expected_scope}' not found in {reg_file_rel}"
                + (f":{reg_func}()" if reg_func else "")
            )

    # 4. Task key check (literal string or macro containing task_key)
    if task_key and f'"{task_key}"' not in no_comments:
        reasons.append(f'task_key literal "{task_key}" not found in {reg_file_rel}')

    # 5. Period check (u32RepeatMs set in registration block; if numeric literal present, must match period_ms)
    if isinstance(period_ms, int) and period_ms > 0:
        repeat_matches = re.findall(r"\.u32RepeatMs\s*=\s*([^,;}\n]+)", target_scope_text)
        if not repeat_matches:
            reasons.append(
                f".u32RepeatMs assignment not found in {reg_file_rel}"
                + (f":{reg_func}()" if reg_func else "")
            )
        else:
            # If literal integer is used, verify it matches period_ms
            lit_vals: list[int] = []
            for expr in repeat_matches:
                m_lit = re.match(r"^\s*(\d+)[uUlL]*\s*$", expr.strip())
                if m_lit:
                    lit_vals.append(int(m_lit.group(1)))
            if lit_vals and period_ms not in lit_vals:
                reasons.append(
                    f"u32RepeatMs literal(s) {lit_vals} do not match declared period_ms={period_ms}"
                )

    return len(reasons) == 0, reasons


def check_bf_arch_17(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-17"
    name = "Periodic task M5 sched_schedule registration check"
    findings: list[Finding] = []

    manifest_path = ctx.root / "tools" / "arch_periodic_tasks.json"
    manifest_rel = "tools/arch_periodic_tasks.json"
    if not manifest_path.is_file():
        return GateResult(
            gate=gate,
            name=name,
            passed=False,
            summary="Missing periodic task manifest tools/arch_periodic_tasks.json",
            findings=[Finding(gate, manifest_rel, 0, "Missing tools/arch_periodic_tasks.json")],
        )

    try:
        data = json.loads(read_text_safe(manifest_path))
        tasks = data.get("tasks", [])
        if not isinstance(tasks, list):
            raise ValueError("'tasks' must be a list")
    except (json.JSONDecodeError, ValueError, OSError) as exc:
        return GateResult(
            gate=gate,
            name=name,
            passed=False,
            summary=f"Invalid manifest JSON: {exc}",
            findings=[Finding(gate, manifest_rel, 0, f"Invalid JSON: {exc}")],
        )

    active_count = 0
    pending_count = 0
    seen_keys: set[str] = set()

    for idx, task in enumerate(tasks):
        if not isinstance(task, dict):
            findings.append(Finding(gate, manifest_rel, 0, f"tasks[{idx}] must be an object"))
            continue

        task_key = str(task.get("task_key", "")).strip()
        status = str(task.get("status", "active")).strip().lower()
        scope = str(task.get("scope", "")).strip()
        period_ms = task.get("period_ms")
        reg_file = str(task.get("register_file", "")).strip()
        cb_func = str(task.get("callback_func", "")).strip()
        issue = str(task.get("issue", "")).strip()

        if not task_key:
            findings.append(Finding(gate, manifest_rel, 0, f"tasks[{idx}] missing task_key"))
            continue
        if task_key in seen_keys:
            findings.append(Finding(gate, manifest_rel, 0, f"Duplicate task_key '{task_key}'"))
            continue
        seen_keys.add(task_key)

        if scope not in VALID_SCHED_SCOPES:
            findings.append(
                Finding(
                    gate,
                    manifest_rel,
                    0,
                    f"Task '{task_key}' has invalid scope '{scope}' (allowed: {sorted(VALID_SCHED_SCOPES)})",
                )
            )
        if not isinstance(period_ms, int) or period_ms <= 0:
            findings.append(
                Finding(gate, manifest_rel, 0, f"Task '{task_key}' must specify positive integer period_ms")
            )
        if not reg_file or not cb_func:
            findings.append(
                Finding(gate, manifest_rel, 0, f"Task '{task_key}' must specify register_file and callback_func")
            )
        if status not in ("active", "pending"):
            findings.append(
                Finding(gate, manifest_rel, 0, f"Task '{task_key}' has invalid status '{status}' (active|pending)")
            )
            continue

        is_reg, reasons = _verify_periodic_task_registration(ctx.root, task)

        if status == "active" or ctx.strict_periodic:
            active_count += 1
            if not is_reg:
                prefix = "STRICT_PERIODIC" if (status == "pending" and ctx.strict_periodic) else "UNREGISTERED_TASK"
                findings.append(
                    Finding(
                        gate,
                        reg_file or manifest_rel,
                        0,
                        f"[{prefix}] Periodic task '{task_key}' ({period_ms}ms {scope}, cb={cb_func}) "
                        f"failed M5 registration check: {'; '.join(reasons)}",
                    )
                )
        else:
            pending_count += 1
            if not RE_ISSUE_KEY.match(issue):
                findings.append(
                    Finding(
                        gate,
                        manifest_rel,
                        0,
                        f"Pending periodic task '{task_key}' missing valid tracking issue key (got '{issue}')",
                    )
                )
            if is_reg:
                findings.append(
                    Finding(
                        gate,
                        manifest_rel,
                        0,
                        f"[STALE_PENDING] Periodic task '{task_key}' is now registered in M5; "
                        "promote status from 'pending' to 'active' in tools/arch_periodic_tasks.json",
                    )
                )

    passed = len(findings) == 0
    mode_tag = "strict" if ctx.strict_periodic else "ratchet"
    summary = (
        f"Periodic task manifest verified (total={len(tasks)}, active={active_count}, pending={pending_count})"
        if passed
        else f"{len(findings)} periodic-task registration violation(s) [mode={mode_tag}, total={len(tasks)}]"
    )
    return GateResult(gate=gate, name=name, passed=passed, summary=summary, findings=findings)


# ---------------------------------------------------------------------------
# BF-ARCH-18: C Function Length (<=150), Control Nesting (<=4) & clang-format Ratchet
# ---------------------------------------------------------------------------

MAX_C_FUNC_LINES = 150
MAX_C_CTRL_NESTING = 4
MAX_C_COL_LIMIT = 100
RE_CLANG_FMT_WARN = re.compile(
    r"^(.+?):(\d+):\d+:\s+(?:warning|error):\s+code should be clang-formatted"
)


def _compute_c_ctrl_nesting(stripped_body: str) -> int:
    """Compute max control-flow brace nesting depth inside a comment/string-stripped C function body."""
    if len(stripped_body) < 2:
        return 0
    inner = stripped_body[1:-1]
    ctrl_depth = 0
    max_depth = 0
    stack: list[bool] = []
    buf: list[str] = []
    for ch in inner:
        if ch == "{":
            ctx = "".join(buf).strip()
            last_c = ctx[-1] if ctx else ""
            is_init = last_c in ("=", ",", "(", "{", "?", ":") and not ctx.endswith("default:")
            if last_c == ")" and re.search(r"(?:^|[=,\(\?]|return)\s*\([^()]*\)\s*$", ctx):
                is_init = True
            if is_init:
                stack.append(False)
            else:
                stack.append(True)
                ctrl_depth += 1
                if ctrl_depth > max_depth:
                    max_depth = ctrl_depth
            buf = []
        elif ch == "}":
            if stack:
                if stack.pop():
                    ctrl_depth -= 1
            buf = []
        elif ch == ";":
            buf = []
        else:
            buf.append(ch)
            if len(buf) > 120:
                buf = buf[-80:]
    return max_depth


def check_bf_arch_18(ctx: CheckContext) -> GateResult:
    gate = "BF-ARCH-18"
    name = "C function <=150 lines, nesting <=4, clang-format (ColumnLimit=100) ratchet"
    findings: list[Finding] = []

    src_dir = ctx.root / "src"
    if not src_dir.is_dir():
        return GateResult(gate=gate, name=name, passed=True, summary="No src/ directory to check")

    baseline_path = ctx.root / "tools" / "arch_complexity_baseline.json"
    baseline_rel = "tools/arch_complexity_baseline.json"
    base_long: dict[str, Any] = {}
    base_deep: dict[str, Any] = {}
    base_fmt: dict[str, Any] = {}

    if not ctx.strict_style and baseline_path.is_file():
        try:
            data = json.loads(read_text_safe(baseline_path))
            base_long = data.get("long_functions", {}) or {}
            base_deep = data.get("deep_functions", {}) or {}
            base_fmt = data.get("clang_format_warnings", {}) or {}
        except (json.JSONDecodeError, OSError) as exc:
            findings.append(Finding(gate, baseline_rel, 0, f"Failed to parse baseline JSON: {exc}"))

    # 1 & 2. Scan function line counts (>150) and control-flow nesting (>4)
    cur_long: dict[str, tuple[str, int, int]] = {}
    cur_deep: dict[str, tuple[str, int, int]] = {}
    for fpath in iter_files(src_dir, {".c"}):
        if fpath.name.endswith("_gen.c"):
            continue
        rel = rel_posix(ctx.root, fpath)
        raw = read_text_safe(fpath)
        stripped = strip_c_like_comments(raw, strip_strings=True)
        for fn_name, start_ln, bs, be, _body in extract_c_functions(raw):
            end_ln = line_number_at(stripped, be - 1)
            fn_lines = end_ln - start_ln + 1
            key = f"{rel}:{fn_name}"
            if fn_lines > MAX_C_FUNC_LINES:
                cur_long[key] = (rel, start_ln, fn_lines)
            depth = _compute_c_ctrl_nesting(stripped[bs:be])
            if depth > MAX_C_CTRL_NESTING:
                cur_deep[key] = (rel, start_ln, depth)

    for key, (rel, ln, fn_lines) in sorted(cur_long.items()):
        if ctx.strict_style or key not in base_long:
            tag = "STRICT_LONG_FUNC" if ctx.strict_style else "NEW_LONG_FUNC"
            findings.append(
                Finding(
                    gate,
                    rel,
                    ln,
                    f"[{tag}] Function '{key.split(':', 1)[1]}' is {fn_lines} lines (limit <= {MAX_C_FUNC_LINES}); "
                    "split by responsibility (no single-line compression)",
                )
            )
        else:
            limit = int(base_long[key].get("max_lines", MAX_C_FUNC_LINES))
            if fn_lines > limit:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        ln,
                        f"[RATCHET_REGRESSION] Function '{key.split(':', 1)[1]}' grew to {fn_lines} lines "
                        f"(frozen ratchet max={limit})",
                    )
                )

    for key, (rel, ln, depth) in sorted(cur_deep.items()):
        if ctx.strict_style or key not in base_deep:
            tag = "STRICT_DEEP_NESTING" if ctx.strict_style else "NEW_DEEP_NESTING"
            findings.append(
                Finding(
                    gate,
                    rel,
                    ln,
                    f"[{tag}] Function '{key.split(':', 1)[1]}' has control nesting depth {depth} "
                    f"(limit <= {MAX_C_CTRL_NESTING}); extract helper or use early returns",
                )
            )
        else:
            limit = int(base_deep[key].get("max_depth", MAX_C_CTRL_NESTING))
            if depth > limit:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        ln,
                        f"[RATCHET_REGRESSION] Function '{key.split(':', 1)[1]}' nesting deepened to {depth} "
                        f"(frozen ratchet max={limit})",
                    )
                )

    # 3. clang-format --dry-run -Werror check (enforces .clang-format ColumnLimit=100 & anti-compression)
    c_h_files = [
        fpath
        for fpath in iter_files(src_dir, {".c", ".h"})
        if not fpath.name.endswith(("_gen.c", "_gen.h"))
    ]
    cf_bin = shutil.which("clang-format")
    cf_mode = "clang-format"
    cur_fmt_warns: dict[str, tuple[int, int]] = {}  # rel -> (warn_count, first_line)

    if cf_bin and c_h_files and (ctx.root / ".clang-format").is_file():
        rel_map = {str(p.resolve()): rel_posix(ctx.root, p) for p in c_h_files}
        proc = subprocess.run(
            [cf_bin, "--dry-run", "-Werror", *(str(p) for p in c_h_files)],
            cwd=str(ctx.root),
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )
        for err_ln in proc.stderr.splitlines():
            m = RE_CLANG_FMT_WARN.match(err_ln)
            if m:
                fp = str(Path(m.group(1)).resolve())
                rel = rel_map.get(fp) or rel_posix(ctx.root, Path(m.group(1)))
                ln_no = int(m.group(2))
                prev_cnt, prev_ln = cur_fmt_warns.get(rel, (0, ln_no))
                cur_fmt_warns[rel] = (prev_cnt + 1, min(prev_ln, ln_no))
    elif c_h_files:
        # Fallback if clang-format binary or .clang-format is absent: check ColumnLimit=100 directly
        cf_mode = "col-limit-fallback"
        for fpath in c_h_files:
            rel = rel_posix(ctx.root, fpath)
            raw = read_text_safe(fpath)
            cnt = 0
            first_ln = 0
            for idx, ln_txt in enumerate(raw.splitlines(), 1):
                if len(ln_txt) > MAX_C_COL_LIMIT:
                    cnt += 1
                    if first_ln == 0:
                        first_ln = idx
            if cnt > 0:
                cur_fmt_warns[rel] = (cnt, first_ln)

    for rel, (cnt, first_ln) in sorted(cur_fmt_warns.items()):
        if ctx.strict_style or rel not in base_fmt:
            tag = "STRICT_FORMAT" if ctx.strict_style else "NEW_FORMAT_VIOLATION"
            findings.append(
                Finding(
                    gate,
                    rel,
                    first_ln,
                    f"[{tag}] {cnt} {cf_mode} violation(s) (ColumnLimit={MAX_C_COL_LIMIT} / .clang-format); "
                    "run clang-format -i on new/clean files",
                )
            )
        else:
            limit = int(base_fmt[rel].get("max_warnings", 0))
            if cnt > limit:
                findings.append(
                    Finding(
                        gate,
                        rel,
                        first_ln,
                        f"[FORMAT_REGRESSION] {rel} {cf_mode} warnings grew to {cnt} "
                        f"(frozen ratchet max={limit})",
                    )
                )

    # Ratchet tightening: stale entries in baseline MUST be removed once resolved
    if not ctx.strict_style and baseline_path.is_file():
        for key in sorted(base_long.keys()):
            if key not in cur_long:
                findings.append(
                    Finding(
                        gate,
                        baseline_rel,
                        0,
                        f"[STALE_BASELINE] long_functions['{key}'] is now <= {MAX_C_FUNC_LINES} lines or removed; shrink baseline",
                    )
                )
        for key in sorted(base_deep.keys()):
            if key not in cur_deep:
                findings.append(
                    Finding(
                        gate,
                        baseline_rel,
                        0,
                        f"[STALE_BASELINE] deep_functions['{key}'] is now <= {MAX_C_CTRL_NESTING} nesting or removed; shrink baseline",
                    )
                )
        if cf_mode == "clang-format":
            for rel in sorted(base_fmt.keys()):
                if rel not in cur_fmt_warns:
                    findings.append(
                        Finding(
                            gate,
                            baseline_rel,
                            0,
                            f"[STALE_BASELINE] clang_format_warnings['{rel}'] now has 0 warnings or removed; shrink baseline",
                        )
                    )

    passed = len(findings) == 0
    total_fmt_warns = sum(c for c, _ in cur_fmt_warns.values())
    summary = (
        f"0 new C complexity/format violations "
        f"(ratcheted: >150L={len(cur_long)}, depth>4={len(cur_deep)}, {cf_mode}_files={len(cur_fmt_warns)}/{len(c_h_files)} [{total_fmt_warns}w])"
        if passed
        else f"{len(findings)} C complexity/format violation(s) "
        f"(>150L={len(cur_long)}, depth>4={len(cur_deep)}, {cf_mode}_files={len(cur_fmt_warns)})"
    )
    return GateResult(gate=gate, name=name, passed=passed, summary=summary, findings=findings)


# ---------------------------------------------------------------------------
# Gate Registry & CLI Driver
# ---------------------------------------------------------------------------

ALL_GATES = (
    check_bf_arch_01,
    check_bf_arch_02,
    check_bf_arch_03,
    check_bf_arch_04,
    check_bf_arch_05,
    check_bf_arch_06,
    check_bf_arch_07,
    check_bf_arch_08,
    check_bf_arch_09,
    check_bf_arch_10,
    check_bf_arch_11,
    check_bf_arch_12,
    check_bf_arch_13,
    check_bf_arch_14,
    check_bf_arch_15,
    check_bf_arch_16,
    check_bf_arch_17,
    check_bf_arch_18,
)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="BotFlow Phase 3 static architecture gate & packaging/role-diff verifier"
    )
    parser.add_argument(
        "--all",
        action="store_true",
        help="Run all 18 architecture gates (BF-ARCH-01 .. BF-ARCH-18)",
    )
    parser.add_argument(
        "--strict-orphans",
        action="store_true",
        help="BF-ARCH-16 strict mode: fail on every orphan public C function ignoring ratchet baseline",
    )
    parser.add_argument(
        "--strict-periodic",
        action="store_true",
        help="BF-ARCH-17 strict mode: treat all pending periodic tasks as active and fail if unregistered",
    )
    parser.add_argument(
        "--strict-style",
        action="store_true",
        help="BF-ARCH-18 strict mode: fail on every C function >150L, nesting >4, or clang-format violation",
    )
    parser.add_argument(
        "--strict-reads",
        action="store_true",
        help="BF-ARCH-02 strict mode: treat cross-layer SELECT ratchet baseline as 0 and list all historical violations",
    )
    parser.add_argument(
        "--strict-skirting",
        action="store_true",
        help="BF-ARCH-05 strict mode: also fail on >95%% module budget ceiling-skirting (C >1450L is enforced by default)",
    )
    parser.add_argument(
        "--strict-parasite",
        action="store_true",
        help="BF-ARCH-05 compatibility flag (ceiling-dodge parasite comments in src/ now FAIL by default; 0 allowed)",
    )
    parser.add_argument(
        "--report-bloat",
        action="store_true",
        help="Print a concise top-bloat & ceiling-skirting summary table without altering default output",
    )
    parser.add_argument(
        "--root",
        type=str,
        default=None,
        help="Repository root directory (defaults to parent of tools/)",
    )
    parser.add_argument(
        "--check-packaging",
        type=str,
        default=None,
        metavar="TARGET",
        help="Enforce BF-261 dual-stage packaging verification for 'all' or win|mac|linux|android|ios|harmony",
    )
    parser.add_argument(
        "--staging-dir",
        type=str,
        default=None,
        help="Optional explicit staging directory for single-target --check-packaging",
    )
    parser.add_argument(
        "--artifact",
        type=str,
        default=None,
        help="Optional explicit Stage 2 packaged artifact (.zip/.apk/.ipa/.hap/.tar.gz/dir)",
    )
    parser.add_argument(
        "--check-role-diff",
        type=str,
        default=None,
        metavar="ROLE",
        help="Verify git diff files stay inside exclusive writable whitelist for ROLE (C0, P1..P8, P1-A..P8-C)",
    )
    parser.add_argument(
        "--base",
        type=str,
        default=None,
        metavar="REF",
        help="Base git ref for --check-role-diff (e.g. HEAD~1 or origin/main)",
    )
    parser.add_argument(
        "--files",
        nargs="*",
        default=None,
        help="Optional explicit file list for --check-role-diff instead of git diff",
    )
    parser.add_argument(
        "--check-desktop-ui",
        action="store_true",
        help="Run desktop UI focused gates (BF-ARCH-05, BF-ARCH-08, BF-ARCH-12)",
    )
    parser.add_argument(
        "--check-desktop-shell",
        action="store_true",
        help="Run desktop shell focused gates (BF-ARCH-05, BF-ARCH-13)",
    )
    parser.add_argument(
        "--check-portable",
        action="store_true",
        help="Run portable focused gates (BF-ARCH-05, BF-ARCH-08, BF-ARCH-09, BF-ARCH-11, BF-ARCH-13)",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Output machine-readable JSON report",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    default_root = Path(__file__).resolve().parent.parent
    root = Path(args.root).resolve() if args.root else default_root

    ctx = CheckContext(
        root=root,
        packaging_target=args.check_packaging,
        staging_dir=Path(args.staging_dir).resolve() if args.staging_dir else None,
        artifact_path=Path(args.artifact).resolve() if args.artifact else None,
        strict_orphans=args.strict_orphans,
        strict_periodic=args.strict_periodic,
        strict_style=args.strict_style,
        strict_reads=args.strict_reads,
        strict_skirting=args.strict_skirting,
        strict_parasite=args.strict_parasite,
        report_bloat=args.report_bloat,
    )

    results: list[GateResult] = []

    run_specific = any(
        [
            args.all,
            args.check_packaging is not None,
            args.check_role_diff is not None,
            args.check_desktop_ui,
            args.check_desktop_shell,
            args.check_portable,
        ]
    )

    if args.all or not run_specific:
        for fn in ALL_GATES:
            results.append(fn(ctx))
    else:
        selected: list[Any] = []
        if args.check_desktop_ui:
            selected.extend([check_bf_arch_05, check_bf_arch_08, check_bf_arch_12, check_bf_arch_15])
        if args.check_desktop_shell:
            selected.extend([check_bf_arch_05, check_bf_arch_13, check_bf_arch_15])
        if args.check_portable:
            selected.extend(
                [check_bf_arch_05, check_bf_arch_08, check_bf_arch_09, check_bf_arch_11, check_bf_arch_13, check_bf_arch_15]
            )
        if args.check_packaging is not None:
            selected.append(check_bf_arch_14)

        seen: set[Any] = set()
        for fn in selected:
            if fn not in seen:
                seen.add(fn)
                results.append(fn(ctx))

    if args.check_role_diff is not None:
        results.append(
            check_role_diff(
                root=root,
                role=args.check_role_diff,
                base_ref=args.base,
                explicit_files=args.files,
            )
        )

    all_ok = all(r.passed for r in results)

    if args.json:
        skirting_items: list[dict[str, Any]] = []
        bloat_summary: dict[str, Any] | None = None
        for r in results:
            if isinstance(r.extra.get("ceiling_skirting"), list):
                skirting_items = list(r.extra["ceiling_skirting"])
            if isinstance(r.extra.get("bloat_report"), dict):
                bloat_summary = r.extra["bloat_report"]
        payload = {
            "ok": all_ok,
            "root": root.as_posix(),
            "passed_count": sum(1 for r in results if r.passed),
            "total_count": len(results),
            "ceiling_skirting": skirting_items,
            "gates": [r.to_dict() for r in results],
        }
        if args.report_bloat and bloat_summary is not None:
            payload["bloat_report"] = bloat_summary
        print(json.dumps(payload, ensure_ascii=False, indent=2))
    else:
        bloat_summary_txt: dict[str, Any] | None = None
        for r in results:
            status = "SKIP" if r.skipped else ("PASS" if r.passed else "FAIL")
            print(f"[{status}] {r.gate} ({r.name}): {r.summary}")
            for w in r.warnings:
                print(f"       [WARN] {w}")
            for f in r.findings:
                loc = f"{f.file}:{f.line}" if f.line > 0 else f.file
                print(f"       - [{f.gate}] {loc}: {f.message}")
            if isinstance(r.extra.get("bloat_report"), dict):
                bloat_summary_txt = r.extra["bloat_report"]
        if args.report_bloat and bloat_summary_txt is not None:
            print(_format_bloat_report(bloat_summary_txt))
        passed_n = sum(1 for r in results if r.passed)
        total_n = len(results)
        verdict = "PASS" if all_ok else "FAIL"
        print(f"\n[check_arch] {verdict} ({passed_n}/{total_n} gates passed)")

    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
