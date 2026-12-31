#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow BF-733 One-Command 3-Host Concurrent Packager (6-Platform Ledger).

Orchestrates parallel builds across 3 hosts (tracker id=1003):
  - POWERPC (local Windows): win
  - macpc   (remote macOS):  mac, ios, android (and optional harmony)
  - localpc (remote Linux):  linux

Key optimizations:
  - Zero-push git bundle distribution (`git bundle create` -> `scp` -> remote
    `git fetch` + checkout into isolated persistent dirs; 0 `git push`).
  - Builds shared Desktop UI (+ Shell) once on POWERPC and ships one tarball
    to remote hosts so macOS/Linux/iOS/Android skip JS/TS rebuilds.
  - Preserves persistent isolated build dirs, ccache, iOS DerivedData, Android
    Gradle build-cache/parallel, and BF-709 `layer_fingerprint.py` unchanged-
    layer skip across runs unless --clean.
  - Supports `--rev <SHA>` (alias `--ref`), `--mode auto|dev|rc|release`
    (DAO-148 tier-aligned: proj/* -> dev `<base>-dev`/short7, trunk -> rc
    `v<base>-rc.N`, main -> release `v<base>`; `--fast`/`--no-fast` aliases).
  - Enforces S1227-234318 6-platform ledger (`harmony` WAIVED per S1227-234451
    when omitted), pulls artifacts back via scp, and emits SHA256SUMS.txt +
    TIMING_REPORT.json.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import datetime
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

_COMMON_DIR = str(Path(__file__).resolve().parent / "common")
if _COMMON_DIR not in sys.path:
    sys.path.insert(0, _COMMON_DIR)
import version_label as _vl  # noqa: E402

ALL_SIX_PLATFORMS: tuple[str, ...] = ("win", "mac", "linux", "android", "ios", "harmony")
DEFAULT_PLATFORMS: tuple[str, ...] = ("win", "mac", "ios", "android", "linux")
HARMONY_WAIVER_REASON = "WAIVED (S1227-234451: R1 HarmonyOS waiver)"
BASELINE_REF = "origin/feat/bf609-win-parity"
SSH_BASE_OPTS: tuple[str, ...] = (
    "-o", "ConnectTimeout=5",
    "-o", "BatchMode=yes",
    "-o", "ServerAliveInterval=15",
    "-o", "ServerAliveCountMax=20",
)
SSH_EXEC_OPTS: tuple[str, ...] = ("-n", *SSH_BASE_OPTS)
TIMING_LINE_RE = re.compile(r"\[[^\]]+\]\[TIMING\].*")
_GIT_REF_LOCK = threading.Lock()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def run_cmd(
    cmd: list[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    timeout: int = 900,
    capture: bool = True,
) -> tuple[int, str, float]:
    t0 = time.monotonic()
    proc = subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.STDOUT if capture else None,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    elapsed = round(time.monotonic() - t0, 2)
    return proc.returncode, proc.stdout or "", elapsed


def resolve_git_ref(repo_root: Path, rev: str) -> tuple[str, str, str]:
    rc, out, _ = run_cmd(["git", "-C", str(repo_root), "rev-parse", "--verify", f"{rev}^{{commit}}"], timeout=15)
    if rc != 0:
        raise RuntimeError(f"Unable to resolve git rev '{rev}': {out.strip()}")
    full_sha = out.strip().splitlines()[0].strip()
    rc2, remote_out, _ = run_cmd(["git", "-C", str(repo_root), "remote", "get-url", "origin"], timeout=15)
    remote_url = remote_out.strip().splitlines()[0].strip() if rc2 == 0 and remote_out.strip() else ""
    return full_sha, full_sha[:8], remote_url


_KNOWN_TIER_REF_RE = re.compile(
    r"^(?:main|trunk|proj/.+|origin/.+|refs/heads/.+|refs/remotes/.+|rc/.+|feat/bf-[^/\s]*-rc[^/\s]*)$"
)


def resolve_rev_branch_hint(repo_root: Path, rev: str) -> str:
    """Resolve --rev to a symbolic branch/ref for DAO-148 tier detection when --branch is omitted."""
    rev_clean = (rev or "").strip()
    if not rev_clean or rev_clean == "HEAD":
        return ""
    rc, out, _ = run_cmd(
        ["git", "-C", str(repo_root), "rev-parse", "--symbolic-full-name", rev_clean],
        timeout=15,
    )
    if rc == 0 and out.strip():
        sym = out.strip().splitlines()[0].strip()
        if sym and sym != "HEAD":
            return sym
    if _KNOWN_TIER_REF_RE.fullmatch(rev_clean):
        return rev_clean
    return ""


def parse_platforms(raw: str) -> list[str]:
    text = raw.strip().lower()
    if text == "all":
        return list(ALL_SIX_PLATFORMS)
    items = [p.strip() for p in text.split(",") if p.strip()]
    unknown = [p for p in items if p not in ALL_SIX_PLATFORMS]
    if unknown:
        raise ValueError(f"Unknown platform(s): {', '.join(unknown)}. Allowed: {', '.join(ALL_SIX_PLATFORMS)} or 'all'")
    dedup: list[str] = []
    for p in items:
        if p not in dedup:
            dedup.append(p)
    if not dedup:
        raise ValueError("--platforms cannot be empty")
    return dedup


def find_local_win_electron_dist(repo_root: Path) -> Path | None:
    env_override = os.environ.get("BOTFLOW_ELECTRON_DIST_DIR", "").strip()
    if env_override and (Path(env_override) / "electron.exe").is_file():
        return Path(env_override)
    search_roots = [repo_root, repo_root.parent / "BotFlow_C"]
    for root in search_roots:
        pnpm_dir = root / "node_modules" / ".pnpm"
        if pnpm_dir.is_dir():
            for pkg in sorted(pnpm_dir.glob("electron@*"), reverse=True):
                dist = pkg / "node_modules" / "electron" / "dist"
                if (dist / "electron.exe").is_file():
                    return dist
    return None


def find_local_afar_host(repo_root: Path, plat: str) -> Path | None:
    env_override = os.environ.get("BOTFLOW_AFAR_HOST_BIN", "").strip()
    if plat == "win" and env_override and Path(env_override).is_file():
        return Path(env_override)
    rel_map: dict[str, list[str]] = {
        "win": [
            "third/afar-host/bin/win32-x64/afar-host.exe",
            "third/afar-host/win32-x64/afar-host.exe",
            "build/release/v3.1.0-r1/sidecars/afar-host.exe",
        ],
        "mac": [
            "third/afar-host/bin/darwin-arm64/afar-host",
            "third/afar-host/darwin-arm64/afar-host",
            "build/release/v3.1.0-r1/sidecars/afar-host",
        ],
        "linux": [
            "third/afar-host/bin/linux-x64/afar-host",
            "third/afar-host/linux-x64/afar-host",
            "build/release/v3.1.0-r1/sidecars/afar-host-linux-x64",
        ],
    }
    for rel in rel_map.get(plat, ()):
        cand = repo_root / rel
        if cand.is_file():
            return cand
    return None


def seed_remote_afar_host(repo_root: Path, host: str, pack_dir: str, plat: str) -> None:
    local_bin = find_local_afar_host(repo_root, plat)
    if local_bin is None:
        return
    target_dir = "darwin-arm64" if plat == "mac" else "linux-x64"
    remote_path = f"{pack_dir}/third/afar-host/bin/{target_dir}/afar-host"
    check_cmd = f"[ -f {shlex.quote(remote_path)} ] || mkdir -p {shlex.quote(f'{pack_dir}/third/afar-host/bin/{target_dir}')}"
    rc_chk, _, _ = run_cmd(["ssh", *SSH_EXEC_OPTS, host, f"[ -f {shlex.quote(remote_path)} ]"], timeout=20)
    if rc_chk == 0:
        return
    run_cmd(["ssh", *SSH_EXEC_OPTS, host, check_cmd], timeout=20)
    run_cmd(["scp", *SSH_BASE_OPTS, str(local_bin), f"{host}:{remote_path}"], timeout=60)
    run_cmd(["ssh", *SSH_EXEC_OPTS, host, f"chmod 755 {shlex.quote(remote_path)}"], timeout=20)


def _afar_viewer_magic_matches(path: Path, plat: str) -> bool:
    try:
        hdr = path.read_bytes()[:4]
    except OSError:
        return False
    if plat == "win":
        return hdr[:2] == b"MZ"
    if plat == "linux":
        return hdr == b"\x7fELF"
    if plat == "mac":
        return hdr in (
            b"\xcf\xfa\xed\xfe",
            b"\xfe\xed\xfa\xcf",
            b"\xca\xfe\xba\xbe",
            b"\xbe\xba\xfe\xca",
        )
    return False


def find_local_afar_viewer(repo_root: Path, plat: str, viewer_dir: str = "") -> Path | None:
    target_dir_map = {"win": "win32-x64", "mac": "darwin-arm64", "linux": "linux-x64"}
    bin_name_map = {"win": "afar-viewer.exe", "mac": "afar-viewer", "linux": "afar-viewer"}
    plat_env_map = {
        "win": "BOTFLOW_AFAR_VIEWER_BIN_WIN",
        "mac": "BOTFLOW_AFAR_VIEWER_BIN_MAC",
        "linux": "BOTFLOW_AFAR_VIEWER_BIN_LINUX",
    }
    target_dir = target_dir_map.get(plat, "")
    bin_name = bin_name_map.get(plat, "")
    if not target_dir:
        return None

    # 1. Platform-specific env override (highest precedence)
    plat_env = os.environ.get(plat_env_map[plat], "").strip()
    if plat_env:
        p = Path(plat_env)
        if p.is_file():
            return p

    # 2. Generic BOTFLOW_AFAR_VIEWER_BIN (works across all 3 desktop platforms: file matching OS magic or staging dir)
    env_override = os.environ.get("BOTFLOW_AFAR_VIEWER_BIN", "").strip()
    if env_override:
        ep = Path(env_override)
        if ep.is_file() and _afar_viewer_magic_matches(ep, plat):
            return ep
        if ep.is_dir():
            for cand in (ep / target_dir / bin_name, ep / "bin" / target_dir / bin_name, ep / bin_name):
                if cand.is_file():
                    return cand

    # 3. Optional --afar-viewer-dir / BOTFLOW_AFAR_VIEWER_DIR staging directory
    eff_dir = viewer_dir.strip() or os.environ.get("BOTFLOW_AFAR_VIEWER_DIR", "").strip()
    if eff_dir:
        dp = Path(eff_dir)
        for cand in (dp / target_dir / bin_name, dp / "bin" / target_dir / bin_name, dp / bin_name):
            if cand.is_file():
                return cand

    # 4. Standard repository candidate paths
    rel_map: dict[str, list[str]] = {
        "win": [
            "third/afar-viewer/bin/win32-x64/afar-viewer.exe",
            "third/afar-viewer/win32-x64/afar-viewer.exe",
        ],
        "mac": [
            "third/afar-viewer/bin/darwin-arm64/afar-viewer",
            "third/afar-viewer/darwin-arm64/afar-viewer",
        ],
        "linux": [
            "third/afar-viewer/bin/linux-x64/afar-viewer",
            "third/afar-viewer/linux-x64/afar-viewer",
        ],
    }
    for rel in rel_map.get(plat, ()):
        cand = repo_root / rel
        if cand.is_file():
            return cand
    return None


def seed_remote_afar_viewer(
    repo_root: Path,
    host: str,
    pack_dir: str,
    plat: str,
    viewer_dir: str = "",
    allow_missing: bool = False,
) -> str:
    target_dir = "darwin-arm64" if plat == "mac" else "linux-x64"
    remote_path = f"{pack_dir}/third/afar-viewer/bin/{target_dir}/afar-viewer"
    alt_remote_path = f"{pack_dir}/third/afar-viewer/{target_dir}/afar-viewer"
    rc_chk, _, _ = run_cmd(["ssh", *SSH_EXEC_OPTS, host, f"[ -f {shlex.quote(remote_path)} ]"], timeout=20)
    if rc_chk == 0:
        return remote_path
    rc_alt, _, _ = run_cmd(["ssh", *SSH_EXEC_OPTS, host, f"[ -f {shlex.quote(alt_remote_path)} ]"], timeout=20)
    if rc_alt == 0:
        return alt_remote_path

    local_bin = find_local_afar_viewer(repo_root, plat, viewer_dir)
    if local_bin is not None:
        mk_cmd = f"mkdir -p {shlex.quote(f'{pack_dir}/third/afar-viewer/bin/{target_dir}')}"
        run_cmd(["ssh", *SSH_EXEC_OPTS, host, mk_cmd], timeout=20)
        rc_scp, out_scp, _ = run_cmd(["scp", *SSH_BASE_OPTS, str(local_bin), f"{host}:{remote_path}"], timeout=60)
        if rc_scp != 0:
            raise RuntimeError(f"[BE-AUD-04] scp afar-viewer ({plat}) to {host}:{remote_path} failed: {out_scp[-400:]}")
        run_cmd(["ssh", *SSH_EXEC_OPTS, host, f"chmod 755 {shlex.quote(remote_path)}"], timeout=20)
        return remote_path

    lock_exists = (repo_root / "third" / "afar-viewer" / "source-lock.json").is_file()
    if lock_exists and not allow_missing:
        raise RuntimeError(
            f"[BE-AUD-04] Missing {plat} afar-viewer binary both locally and on {host}:{pack_dir} "
            f"(locked by third/afar-viewer/source-lock.json). Pass --afar-viewer-dir <dir>, "
            f"set BOTFLOW_AFAR_VIEWER_BIN / BOTFLOW_AFAR_VIEWER_BIN_{plat.upper()}, "
            "or pass --allow-missing-afar-viewer (dev only)."
        )
    return ""


def extract_timing_lines(output: str) -> list[str]:
    return [m.group(0).strip() for m in TIMING_LINE_RE.finditer(output)]


def create_git_bundle(
    repo_root: Path,
    full_sha: str,
    bundle_path: Path,
    remote_base_sha: str = "",
    need_baseline_ref: bool = False,
) -> tuple[str, int]:
    """Create a zero-push git bundle (incremental when remote_base_sha is an ancestor)."""
    bundle_path.parent.mkdir(parents=True, exist_ok=True)
    if bundle_path.exists():
        bundle_path.unlink()
    temp_ref = f"refs/botflow-pack/rev-{full_sha[:8]}-{os.getpid()}"
    mode = "full"
    with _GIT_REF_LOCK:
        rc_u, out_u, _ = run_cmd(["git", "-C", str(repo_root), "update-ref", temp_ref, full_sha], timeout=15)
        if rc_u != 0:
            raise RuntimeError(f"git update-ref failed: {out_u.strip()}")
        try:
            rev_args: list[str] = []
            if remote_base_sha and re.fullmatch(r"[0-9a-fA-F]{40}", remote_base_sha):
                rc_chk, _, _ = run_cmd(
                    ["git", "-C", str(repo_root), "cat-file", "-e", f"{remote_base_sha}^{{commit}}"],
                    timeout=15,
                )
                if rc_chk == 0:
                    rc_anc, _, _ = run_cmd(
                        ["git", "-C", str(repo_root), "merge-base", "--is-ancestor", remote_base_sha, full_sha],
                        timeout=15,
                    )
                    if rc_anc == 0:
                        rev_args = [f"{remote_base_sha}..{temp_ref}"]
                        mode = "incremental"
            if not rev_args:
                rev_args = [temp_ref]
            if need_baseline_ref:
                rc_b, _, _ = run_cmd(
                    ["git", "-C", str(repo_root), "rev-parse", "--verify", f"{BASELINE_REF}^{{commit}}"],
                    timeout=15,
                )
                if rc_b == 0:
                    rev_args.append(BASELINE_REF)
            rc_b, out_b, _ = run_cmd(
                ["git", "-C", str(repo_root), "bundle", "create", str(bundle_path), *rev_args],
                timeout=180,
            )
            if rc_b != 0:
                raise RuntimeError(f"git bundle create ({mode}) failed: {out_b[-1000:]}")
        finally:
            run_cmd(["git", "-C", str(repo_root), "update-ref", "-d", temp_ref], timeout=15)
    return mode, bundle_path.stat().st_size


def sync_remote_submodules_via_bundle(
    repo_root: Path,
    host: str,
    pack_dir: str,
    tmp_dir: Path,
) -> None:
    """Zero-network LAN submodule sync via local git bundles for missing CMake submodules."""
    submods = (
        ("public/core/libuv", "CMakeLists.txt"),
        ("public/core/mbedtls", "CMakeLists.txt"),
        ("public/core/mbedtls/framework", "CMakeLists.txt"),
    )
    for rel, sentinel in submods:
        local_dir = repo_root / rel
        if not (local_dir / sentinel).is_file():
            continue
        remote_dir = f"{pack_dir}/{rel}"
        rc_chk, _, _ = run_cmd(
            ["ssh", *SSH_EXEC_OPTS, host, f"[ -f {shlex.quote(remote_dir + '/' + sentinel)} ]"],
            timeout=20,
        )
        if rc_chk == 0:
            continue
        rc_sha, out_sha, _ = run_cmd(["git", "-C", str(local_dir), "rev-parse", "HEAD"], timeout=15)
        if rc_sha != 0 or not out_sha.strip():
            raise RuntimeError(f"Unable to read local submodule HEAD for {rel}: {out_sha.strip()}")
        sub_sha = out_sha.strip().splitlines()[0].strip()
        safe_name = rel.replace("/", "_")
        local_bundle = tmp_dir / f"submod_{host}_{safe_name}.bundle"
        local_bundle.unlink(missing_ok=True)
        rc_b, out_b, _ = run_cmd(
            ["git", "-C", str(local_dir), "bundle", "create", str(local_bundle), "HEAD"],
            timeout=120,
        )
        if rc_b != 0:
            raise RuntimeError(f"git bundle create for submodule {rel} failed: {out_b[-800:]}")
        remote_bundle = f"{pack_dir}/.submod_{safe_name}.bundle"
        rc_scp, out_scp, _ = run_cmd(
            ["scp", *SSH_BASE_OPTS, str(local_bundle), f"{host}:{remote_bundle}"],
            timeout=120,
        )
        local_bundle.unlink(missing_ok=True)
        if rc_scp != 0:
            raise RuntimeError(f"scp submodule bundle {rel} to {host} failed: {out_scp[-800:]}")
        install_cmd = "\n".join([
            "set -euo pipefail",
            f"rm -rf {shlex.quote(remote_dir)}",
            f"mkdir -p {shlex.quote(str(Path(remote_dir).parent).replace(chr(92), '/'))}",
            f"git clone --quiet {shlex.quote(remote_bundle)} {shlex.quote(remote_dir)}",
            f"git -C {shlex.quote(remote_dir)} checkout --quiet --force {shlex.quote(sub_sha)}",
            f"rm -f {shlex.quote(remote_bundle)}",
        ])
        rc_i, out_i, _ = run_cmd(["ssh", *SSH_EXEC_OPTS, host, install_cmd], timeout=120)
        if rc_i != 0:
            raise RuntimeError(f"Remote submodule install {rel} on {host} failed: {out_i[-800:]}")


def sync_remote_via_bundle(
    repo_root: Path,
    host: str,
    preamble: str,
    remote_url: str,
    full_sha: str,
    sha8: str,
    is_mac: bool,
    tmp_dir: Path,
) -> tuple[str, dict[str, Any]]:
    """Zero-push remote sync: probe persistent dir -> git bundle create -> scp -> remote fetch & checkout."""
    ref_hint = (
        "REF_ARG=''; [ -d \"${DEV_ROOT:-}/Projects/BotFlow_C/.git\" ] && REF_ARG=\"--reference-if-able $DEV_ROOT/Projects/BotFlow_C\""
        if is_mac else
        "REF_ARG=''"
    )
    probe_script = "\n".join([
        preamble,
        "mkdir -p \"$(dirname \"$PACK_DIR\")\"",
        ref_hint,
        f"if [ ! -d \"$PACK_DIR/.git\" ]; then",
        f"  if [ -n {shlex.quote(remote_url)} ]; then",
        f"    git clone $REF_ARG {shlex.quote(remote_url)} \"$PACK_DIR\" || git init \"$PACK_DIR\"",
        "  else",
        "    git init \"$PACK_DIR\"",
        "  fi",
        "fi",
        "echo \"PACK_DIR=$PACK_DIR\"",
        "echo \"REMOTE_HEAD=$(git -C \"$PACK_DIR\" rev-parse HEAD 2>/dev/null || true)\"",
        f"if git -C \"$PACK_DIR\" cat-file -e {shlex.quote(full_sha + '^{commit}')} 2>/dev/null; then echo HAS_SHA=1; else echo HAS_SHA=0; fi",
        f"if git -C \"$PACK_DIR\" rev-parse --verify {shlex.quote(BASELINE_REF + '^{commit}')} >/dev/null 2>&1; then echo HAS_BASE=1; else echo HAS_BASE=0; fi",
    ])
    rc, out, el_probe = run_cmd(["ssh", *SSH_EXEC_OPTS, host, probe_script], timeout=180)
    if rc != 0:
        raise RuntimeError(f"Remote probe failed on {host}: {out[-1200:]}")

    kv: dict[str, str] = {}
    for line in out.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            if k in ("PACK_DIR", "REMOTE_HEAD", "HAS_SHA", "HAS_BASE"):
                kv[k] = v.strip()
    pack_dir = kv.get("PACK_DIR", "")
    if not pack_dir:
        raise RuntimeError(f"Failed to parse PACK_DIR on {host}")

    has_sha = kv.get("HAS_SHA") == "1"
    has_base = kv.get("HAS_BASE") == "1"
    remote_head = kv.get("REMOTE_HEAD", "")
    bundle_mode = "cached"
    bundle_bytes = 0

    if not has_sha or not has_base:
        local_bundle = tmp_dir / f"botflow_{host}_{sha8}.bundle"
        bundle_mode, bundle_bytes = create_git_bundle(
            repo_root, full_sha, local_bundle, remote_base_sha=remote_head, need_baseline_ref=not has_base
        )
        remote_bundle = f"{pack_dir}/.bf_pack_{sha8}.bundle"
        rc_scp, out_scp, _ = run_cmd(["scp", *SSH_BASE_OPTS, str(local_bundle), f"{host}:{remote_bundle}"], timeout=180)
        local_bundle.unlink(missing_ok=True)
        if rc_scp != 0:
            raise RuntimeError(f"scp git bundle to {host} failed: {out_scp[-800:]}")
        fetch_script = "\n".join([
            preamble,
            f"git -C {shlex.quote(pack_dir)} fetch --no-tags --force {shlex.quote(remote_bundle)} 'refs/botflow-pack/*:refs/botflow-pack/*'",
            f"git -C {shlex.quote(pack_dir)} fetch --no-tags --force {shlex.quote(remote_bundle)} 'refs/remotes/origin/feat/bf609-win-parity:refs/remotes/origin/feat/bf609-win-parity' 2>/dev/null || true",
            f"rm -f {shlex.quote(remote_bundle)}",
            f"git -C {shlex.quote(pack_dir)} checkout --force {shlex.quote(full_sha)}",
        ])
        rc_f, out_f, _ = run_cmd(["ssh", *SSH_EXEC_OPTS, host, fetch_script], timeout=180)
        if rc_f != 0:
            raise RuntimeError(f"Remote bundle fetch/checkout on {host} failed: {out_f[-1200:]}")
    else:
        co_cmd = "\n".join([
            preamble,
            f"git -C {shlex.quote(pack_dir)} checkout --force {shlex.quote(full_sha)}",
        ])
        rc_c, out_c, _ = run_cmd(["ssh", *SSH_EXEC_OPTS, host, co_cmd], timeout=180)
        if rc_c != 0:
            raise RuntimeError(f"Remote checkout on {host} failed: {out_c[-800:]}")

    sync_remote_submodules_via_bundle(repo_root, host, pack_dir, tmp_dir)

    return pack_dir, {
        "pack_dir": pack_dir,
        "bundle_mode": bundle_mode,
        "bundle_bytes": bundle_bytes,
        "probe_sec": el_probe,
    }


def build_shared_ui_once(
    repo_root: Path,
    selected: list[str],
    fast: bool,
    skip_ui_build: bool,
    bundle_path: Path,
    dry_run: bool,
) -> dict[str, Any]:
    need_ui = any(p in selected for p in ("win", "mac", "linux", "android", "ios"))
    need_shell = any(p in selected for p in ("win", "mac", "linux"))
    if not need_ui:
        return {"skipped": True, "reason": "no_ui_platform", "elapsed_sec": 0.0, "bundle": ""}

    lock_src = repo_root / "pnpm-lock.yaml"
    lock_installed = repo_root / "node_modules" / ".pnpm" / "lock.yaml"
    lock_matches = (
        lock_src.is_file()
        and lock_installed.is_file()
        and lock_src.read_bytes() == lock_installed.read_bytes()
    )

    cmds: list[str] = []
    if not skip_ui_build:
        if not lock_matches:
            cmds.append("pnpm install --frozen-lockfile --prefer-offline")
        cmds.append("pnpm --dir packages/ui run build")
        if need_shell:
            cmds.append("pnpm --dir clients/desktop/shell run build")

    if dry_run:
        return {
            "skipped": skip_ui_build,
            "lockfile_unchanged": lock_matches,
            "commands": cmds,
            "bundle": str(bundle_path),
            "elapsed_sec": 0.0,
        }

    t0 = time.monotonic()
    pnpm_bin = shutil.which("pnpm") or "pnpm"
    if not skip_ui_build:
        if not lock_matches:
            rc, out, _ = run_cmd([pnpm_bin, "install", "--frozen-lockfile", "--prefer-offline"], cwd=repo_root, timeout=300)
            if rc != 0:
                raise RuntimeError(f"Shared pnpm install failed (exit={rc}):\n{out[-2000:]}")
        rc, out, _ = run_cmd([pnpm_bin, "--dir", "packages/ui", "run", "build"], cwd=repo_root, timeout=300)
        if rc != 0:
            raise RuntimeError(f"Shared UI build failed (exit={rc}):\n{out[-2000:]}")
        if need_shell:
            rc, out, _ = run_cmd([pnpm_bin, "--dir", "clients/desktop/shell", "run", "build"], cwd=repo_root, timeout=300)
            if rc != 0:
                raise RuntimeError(f"Shared Shell build failed (exit={rc}):\n{out[-2000:]}")

    ui_dist = repo_root / "packages" / "ui" / "dist"
    shell_dist = repo_root / "clients" / "desktop" / "shell" / "dist"
    if not (ui_dist / "index.html").is_file():
        raise RuntimeError(f"Missing shared UI dist after build: {ui_dist / 'index.html'}")
    if need_shell and not (shell_dist / "common" / "electron-entry.js").is_file():
        raise RuntimeError(f"Missing shared Shell dist after build: {shell_dist / 'common' / 'electron-entry.js'}")

    bundle_path.parent.mkdir(parents=True, exist_ok=True)
    comp_level = 1 if fast else 6
    with tarfile.open(bundle_path, mode="w:gz", compresslevel=comp_level) as tf:
        tf.add(ui_dist, arcname="packages/ui/dist")
        if need_shell and shell_dist.is_dir():
            tf.add(shell_dist, arcname="clients/desktop/shell/dist")

    return {
        "skipped": skip_ui_build,
        "lockfile_unchanged": lock_matches,
        "commands": cmds,
        "bundle": str(bundle_path),
        "bundle_bytes": bundle_path.stat().st_size,
        "elapsed_sec": round(time.monotonic() - t0, 2),
    }


def make_remote_env_preamble(is_mac: bool, explicit_dir: str, fast: bool, team_id: str) -> str:
    fast_val = "1" if fast else "0"
    lines = ["set -euo pipefail", f"export BOTFLOW_FAST_PACK={fast_val}"]
    if team_id:
        lines.append(f"export BOTFLOW_APPLE_TEAM_ID={shlex.quote(team_id)}")
        lines.append(f"export BOTFLOW_MAC_TEAM_ID={shlex.quote(team_id)}")
    if is_mac:
        lines.extend([
            "DEV_ROOT=''",
            "for vol in /Volumes/*; do",
            "  if [ -d \"$vol/Developer/Projects\" ]; then DEV_ROOT=\"$vol/Developer\"; break; fi",
            "done",
            "if [ -n \"$DEV_ROOT\" ]; then",
            "  export PATH=\"$DEV_ROOT/bin:$DEV_ROOT/Homebrew/bin:$PATH\"",
            "  for nd in \"$DEV_ROOT\"/Toolchains/node-*/bin; do [ -d \"$nd\" ] && export PATH=\"$nd:$PATH\"; done",
            "  [ -d \"$DEV_ROOT/Toolchains/android-sdk\" ] && export ANDROID_HOME=\"$DEV_ROOT/Toolchains/android-sdk\" ANDROID_SDK_ROOT=\"$DEV_ROOT/Toolchains/android-sdk\"",
            "  [ -d \"$DEV_ROOT/Toolchains/gradle-home\" ] && export GRADLE_USER_HOME=\"$DEV_ROOT/Toolchains/gradle-home\"",
            "  [ -d \"$DEV_ROOT/Toolchains/jdk-17/Contents/Home\" ] && export JAVA_HOME=\"$DEV_ROOT/Toolchains/jdk-17/Contents/Home\"",
            "fi",
        ])
        if explicit_dir:
            lines.append(f"PACK_DIR={shlex.quote(explicit_dir)}")
        else:
            lines.append("PACK_DIR=\"${DEV_ROOT:+$DEV_ROOT/Projects/BotFlow_fast_pack}\"")
            lines.append("PACK_DIR=\"${PACK_DIR:-$HOME/BotFlow_fast_pack}\"")
    else:
        lines.append("export PATH=\"$HOME/.local/bin:/usr/local/bin:$PATH\"")
        if explicit_dir:
            lines.append(f"PACK_DIR={shlex.quote(explicit_dir)}")
        else:
            lines.append("PACK_DIR=\"$HOME/BotFlow_fast_pack\"")
    return "\n".join(lines)


def run_win_host(
    repo_root: Path,
    out_dir: Path,
    version: str,
    package_label: str,
    branch_ref: str,
    fast: bool,
    clean: bool,
    skip_ui: bool,
    dry_run: bool,
    viewer_dir: str = "",
    allow_missing_afar_viewer: bool = False,
) -> dict[str, Any]:
    win_out = out_dir / "_win"
    core_dir = repo_root / "build" / "win-x64-release"
    fp_cache = repo_root / "build" / ".fp_cache_win"
    pwsh = shutil.which("pwsh") or shutil.which("powershell") or "pwsh"
    cmd = [
        pwsh, "-NoProfile", "-ExecutionPolicy", "Bypass",
        "-File", str(repo_root / "packaging" / "win" / "build_win.ps1"),
        "-Version", version,
        "-PackageLabel", package_label,
        "-BranchRef", branch_ref,
        "-OutDir", str(win_out),
        "-CoreBuildDir", str(core_dir),
        "-FingerprintCacheDir", str(fp_cache),
        "-PythonBin", sys.executable,
    ]
    if fast:
        cmd.append("-FastPack")
    if clean:
        cmd.append("-Clean")
    if skip_ui:
        cmd.append("-SkipUiBuild")
    afar_win = find_local_afar_host(repo_root, "win")
    if afar_win is not None:
        cmd.extend(["-AfarHostBin", str(afar_win)])
    afar_viewer_win = find_local_afar_viewer(repo_root, "win", viewer_dir)
    if afar_viewer_win is not None:
        cmd.extend(["-AfarViewerBin", str(afar_viewer_win)])
    elif allow_missing_afar_viewer:
        cmd.append("-AllowMissingAfarViewer")
    elif not dry_run and (repo_root / "third" / "afar-viewer" / "source-lock.json").is_file():
        err_msg = (
            "[BE-AUD-04] Missing win32-x64 afar-viewer.exe (locked by third/afar-viewer/source-lock.json). "
            "Pass --afar-viewer-dir <dir>, set BOTFLOW_AFAR_VIEWER_BIN / BOTFLOW_AFAR_VIEWER_BIN_WIN, "
            "or pass --allow-missing-afar-viewer (dev only)."
        )
        return {
            "host": "powerpc",
            "status": "FAIL",
            "error": err_msg,
            "elapsed_sec": 0.0,
            "platforms": {"win": {"status": "FAILED", "exit_code": 1, "elapsed_sec": 0.0, "artifacts": [], "tail": err_msg}},
        }
    electron_win = find_local_win_electron_dist(repo_root)
    if electron_win is not None:
        cmd.extend(["-ElectronDistDir", str(electron_win)])

    if dry_run:
        return {
            "host": "powerpc",
            "status": "DRY_RUN",
            "elapsed_sec": 0.0,
            "platforms": {"win": {"status": "DRY_RUN", "command": " ".join(cmd), "artifacts": [], "elapsed_sec": 0.0}},
        }

    if clean and fp_cache.exists():
        shutil.rmtree(fp_cache, ignore_errors=True)
    env = os.environ.copy()
    env["BOTFLOW_FAST_PACK"] = "1" if fast else "0"
    if skip_ui:
        env["BOTFLOW_SKIP_UI_BUILD"] = "1"
    win_out.mkdir(parents=True, exist_ok=True)
    rc, out, elapsed = run_cmd(cmd, cwd=repo_root, env=env, timeout=900)
    artifacts: list[str] = []
    if rc == 0:
        for fp in sorted(win_out.glob("BotFlow-Setup-*.exe")):
            dst = out_dir / fp.name
            shutil.copy2(fp, dst)
            artifacts.append(dst.name)
    return {
        "host": "powerpc",
        "status": "PASS" if rc == 0 and artifacts else "FAIL",
        "elapsed_sec": elapsed,
        "timing_lines": extract_timing_lines(out),
        "platforms": {
            "win": {
                "status": "PACKED" if rc == 0 and artifacts else "FAILED",
                "exit_code": rc,
                "elapsed_sec": elapsed,
                "artifacts": artifacts,
                "tail": "\n".join(out.splitlines()[-20:]) if rc != 0 else "",
            }
        },
    }


def run_mac_host(
    repo_root: Path,
    args: argparse.Namespace,
    mac_platforms: list[str],
    full_sha: str,
    sha8: str,
    remote_url: str,
    ui_bundle: Path,
    out_dir: Path,
    tmp_dir: Path,
) -> dict[str, Any]:
    preamble = make_remote_env_preamble(True, args.mac_dir, args.fast, args.team_id)
    fast_flag = "--fast" if args.fast else "--no-fast"
    clean_flag = "--clean" if args.clean else ""
    skip_sign_mac = "--skip-sign" if args.skip_sign else ""
    skip_sign_ios = "--skip-codesign" if args.skip_sign else ""

    plan_steps: list[str] = [
        f"zero-push git bundle -> scp -> {args.mac_host}:<isolated_pack_dir> @ {sha8}",
        f"scp {ui_bundle.name} -> {args.mac_host}",
        "layer_fingerprint.py cache skip + persistent DerivedData + Gradle --build-cache --parallel",
    ]
    for p in mac_platforms:
        plan_steps.append(f"build_{p}.sh ({fast_flag} {clean_flag})".strip())

    if args.dry_run:
        return {
            "host": args.mac_host,
            "status": "DRY_RUN",
            "elapsed_sec": 0.0,
            "plan": plan_steps,
            "platforms": {p: {"status": "DRY_RUN", "artifacts": [], "elapsed_sec": 0.0} for p in mac_platforms},
        }

    t_host = time.monotonic()
    pack_dir, sync_info = sync_remote_via_bundle(
        repo_root, args.mac_host, preamble, remote_url, full_sha, sha8, True, tmp_dir
    )
    remote_out = f"{pack_dir}/out/{sha8}"

    if ui_bundle.is_file():
        remote_tgz = f"{pack_dir}/.ui_dist_{sha8}.tar.gz"
        rc_scp, out_scp, _ = run_cmd(["scp", *SSH_BASE_OPTS, str(ui_bundle), f"{args.mac_host}:{remote_tgz}"], timeout=120)
        if rc_scp != 0:
            raise RuntimeError(f"scp UI bundle to {args.mac_host} failed: {out_scp[-800:]}")
        unpack_cmd = f"tar -xzf {shlex.quote(remote_tgz)} -C {shlex.quote(pack_dir)} && rm -f {shlex.quote(remote_tgz)}"
        rc_u, out_u, _ = run_cmd(["ssh", *SSH_EXEC_OPTS, args.mac_host, unpack_cmd], timeout=180)
        if rc_u != 0:
            raise RuntimeError(f"Unpack UI bundle on {args.mac_host} failed: {out_u[-800:]}")

    seeded_mac_viewer = ""
    if "mac" in mac_platforms:
        seed_remote_afar_host(repo_root, args.mac_host, pack_dir, "mac")
        seeded_mac_viewer = seed_remote_afar_viewer(
            repo_root,
            args.mac_host,
            pack_dir,
            "mac",
            viewer_dir=args.afar_viewer_dir,
            allow_missing=args.allow_missing_afar_viewer,
        )

    clean_mobile_ui_cmd = (
        f"rm -rf {shlex.quote(pack_dir + '/clients/mobile_shells/android/app/src/main/assets/desktop_ui')} "
        f"{shlex.quote(pack_dir + '/clients/mobile_shells/ios/BotFlowTablet/Resources/desktop_ui')}"
    )
    run_cmd(["ssh", *SSH_EXEC_OPTS, args.mac_host, clean_mobile_ui_cmd], timeout=30)

    def _run_one_mac_plat(plat: str) -> tuple[str, dict[str, Any], list[str], bool]:
        sub_out = f"{remote_out}/{plat}"
        plat_fp_cache = f"{pack_dir}/.fp_cache_{plat}"
        cmds: list[str] = [preamble, f"mkdir -p {shlex.quote(sub_out)}"]
        if args.clean:
            cmds.append(f"rm -rf {shlex.quote(plat_fp_cache)}")
        if plat == "mac":
            core_build = f"{pack_dir}/build-mac-release"
            if args.clean:
                cmds.append(f"rm -rf {shlex.quote(core_build)}")
            cmds.extend([
                f"if [ -f {shlex.quote(pack_dir + '/tools/layer_fingerprint.py')} ] && "
                f"python3 {shlex.quote(pack_dir + '/tools/layer_fingerprint.py')} --repo {shlex.quote(pack_dir)} "
                f"--os darwin --arch arm64 --check-cache core --cache-dir {shlex.quote(plat_fp_cache)} "
                f"--artifact-dir {shlex.quote(plat_fp_cache + '/core')} "
                f"--require-artifact botflow-core --require-artifact botflow-cli --require-artifact codex-acp; then",
                "  echo '[build_all_6][mac] core layer unchanged (layer_fingerprint CACHE_HIT); skipping CMake'",
                "else",
                f"  cmake -S {shlex.quote(pack_dir)} -B {shlex.quote(core_build)} -G Ninja -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_BUILD_TYPE=Release",
                f"  cmake --build {shlex.quote(core_build)} --target botflow-core botflow-cli --parallel",
                f"  if [ ! -f {shlex.quote(core_build + '/codex-acp')} ] && [ -n \"${{DEV_ROOT:-}}\" ] && [ -f \"$DEV_ROOT/Projects/BotFlow_C/staging/bin/codex-acp\" ]; then",
                f"    cp \"$DEV_ROOT/Projects/BotFlow_C/staging/bin/codex-acp\" {shlex.quote(core_build + '/codex-acp')}",
                "  fi",
                "fi",
                f"bash {shlex.quote(pack_dir + '/packaging/mac/build_mac.sh')} {fast_flag} {clean_flag} {skip_sign_mac} "
                f"{('--afar-viewer ' + shlex.quote(seeded_mac_viewer) + ' ') if seeded_mac_viewer else ''}"
                f"{'--allow-missing-afar-viewer ' if args.allow_missing_afar_viewer else ''}"
                f"--version {shlex.quote(args.version)} --package-label {shlex.quote(args.package_label)} "
                f"--branch-ref {shlex.quote(args.branch_ref)} --core-build-dir {shlex.quote(core_build)} "
                f"--ui-dist-dir {shlex.quote(pack_dir + '/packages/ui/dist')} "
                f"--shell-dist-dir {shlex.quote(pack_dir + '/clients/desktop/shell/dist')} "
                f"--fingerprint-cache {shlex.quote(plat_fp_cache)} --out-dir {shlex.quote(sub_out)}",
            ])
            pull_globs = [f"BotFlow-{args.package_label}-arm64.dmg", f"BotFlow-{args.package_label}-arm64.zip"]
        elif plat == "ios":
            derived = f"{pack_dir}/derived-ios"
            team_arg = f"--team-id {shlex.quote(args.team_id)}" if args.team_id else ""
            cmds.append(
                f"bash {shlex.quote(pack_dir + '/packaging/ios/build_ios.sh')} {fast_flag} {clean_flag} {skip_sign_ios} "
                f"{team_arg} --version {shlex.quote(args.version)} "
                f"--ui-dist {shlex.quote(pack_dir + '/packages/ui/dist')} "
                f"--derived-data {shlex.quote(derived)} --fingerprint-cache {shlex.quote(plat_fp_cache)} "
                f"--out-dir {shlex.quote(sub_out)}"
            )
            pull_globs = [f"BotFlow-{args.version}-ios.ipa"]
        elif plat == "android":
            cmds.append(
                f"bash {shlex.quote(pack_dir + '/packaging/android/build_android.sh')} {fast_flag} {clean_flag} "
                f"--version {shlex.quote(args.version)} --ui-dist {shlex.quote(pack_dir + '/packages/ui/dist')} "
                f"--fingerprint-cache {shlex.quote(plat_fp_cache)} --out-dir {shlex.quote(sub_out)}"
            )
            pull_globs = [f"BotFlow-{args.version}-android.apk"]
        else:
            cmds.append(
                f"bash {shlex.quote(pack_dir + '/packaging/harmony/build_harmony.sh')} "
                f"--version {shlex.quote(args.version)} --out-dir {shlex.quote(sub_out)}"
            )
            pull_globs = [f"BotFlow-{args.version}-harmony*.hap"]

        rc_p, out_p, el_p = run_cmd(["ssh", *SSH_EXEC_OPTS, args.mac_host, "\n".join(cmds)], timeout=900)
        pulled: list[str] = []
        if rc_p == 0:
            for pattern in pull_globs:
                rc_cp, _, _ = run_cmd(
                    ["scp", *SSH_BASE_OPTS, f"{args.mac_host}:{sub_out}/{pattern}", str(out_dir) + "/"],
                    timeout=180,
                )
                if rc_cp == 0:
                    for matched in sorted(out_dir.glob(pattern)):
                        final_path = matched
                        if plat in ("ios", "android", "harmony") and args.package_label != args.version:
                            renamed = out_dir / matched.name.replace(
                                f"BotFlow-{args.version}-", f"BotFlow-{args.package_label}-", 1
                            )
                            if renamed != matched:
                                matched.replace(renamed)
                                final_path = renamed
                        if final_path.name not in pulled:
                            pulled.append(final_path.name)
        ok_p = rc_p == 0 and bool(pulled)
        info = {
            "status": "PACKED" if ok_p else "FAILED",
            "exit_code": rc_p,
            "elapsed_sec": el_p,
            "artifacts": pulled,
            "tail": "\n".join(out_p.splitlines()[-20:]) if not ok_p else "",
        }
        return plat, info, extract_timing_lines(out_p), ok_p

    plat_results: dict[str, Any] = {}
    all_timing_lines: list[str] = []
    overall_ok = True

    def _run_mobile_seq(plats: list[str]) -> list[tuple[str, dict[str, Any], list[str], bool]]:
        out_list: list[tuple[str, dict[str, Any], list[str], bool]] = []
        for mp in plats:
            run_cmd(["ssh", *SSH_EXEC_OPTS, args.mac_host, clean_mobile_ui_cmd], timeout=30)
            out_list.append(_run_one_mac_plat(mp))
        return out_list

    desktop_mac = [p for p in mac_platforms if p == "mac"]
    mobile_mac = [p for p in mac_platforms if p != "mac"]
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as mpool:
        mfuts: list[concurrent.futures.Future[list[tuple[str, dict[str, Any], list[str], bool]]]] = []
        if desktop_mac:
            mfuts.append(mpool.submit(lambda: [_run_one_mac_plat("mac")]))
        if mobile_mac:
            mfuts.append(mpool.submit(_run_mobile_seq, mobile_mac))
        for mfut in concurrent.futures.as_completed(mfuts):
            for plat, info, tlines, ok_p in mfut.result():
                plat_results[plat] = info
                all_timing_lines.extend(tlines)
                if not ok_p:
                    overall_ok = False

    return {
        "host": args.mac_host,
        "status": "PASS" if overall_ok else "FAIL",
        "elapsed_sec": round(time.monotonic() - t_host, 2),
        "sync": sync_info,
        "timing_lines": all_timing_lines,
        "platforms": plat_results,
    }


def run_linux_host(
    repo_root: Path,
    args: argparse.Namespace,
    full_sha: str,
    sha8: str,
    remote_url: str,
    ui_bundle: Path,
    out_dir: Path,
    tmp_dir: Path,
) -> dict[str, Any]:
    preamble = make_remote_env_preamble(False, args.linux_dir, args.fast, "")
    fast_flag = "--fast" if args.fast else "--no-fast"
    clean_flag = "--clean" if args.clean else ""

    if args.dry_run:
        return {
            "host": args.linux_host,
            "status": "DRY_RUN",
            "elapsed_sec": 0.0,
            "plan": [
                f"zero-push git bundle -> scp -> {args.linux_host}:{args.linux_dir or '~/BotFlow_fast_pack'} @ {sha8}",
                f"scp {ui_bundle.name} -> {args.linux_host}",
                f"build_linux.sh ({fast_flag} {clean_flag} --fingerprint-cache)".strip(),
            ],
            "platforms": {"linux": {"status": "DRY_RUN", "artifacts": [], "elapsed_sec": 0.0}},
        }

    t_host = time.monotonic()
    pack_dir, sync_info = sync_remote_via_bundle(
        repo_root, args.linux_host, preamble, remote_url, full_sha, sha8, False, tmp_dir
    )

    if ui_bundle.is_file():
        remote_tgz = f"{pack_dir}/.ui_dist_{sha8}.tar.gz"
        rc_scp, out_scp, _ = run_cmd(["scp", *SSH_BASE_OPTS, str(ui_bundle), f"{args.linux_host}:{remote_tgz}"], timeout=120)
        if rc_scp != 0:
            raise RuntimeError(f"scp UI bundle to {args.linux_host} failed: {out_scp[-800:]}")
        unpack_cmd = f"tar -xzf {shlex.quote(remote_tgz)} -C {shlex.quote(pack_dir)} && rm -f {shlex.quote(remote_tgz)}"
        rc_u, out_u, _ = run_cmd(["ssh", *SSH_EXEC_OPTS, args.linux_host, unpack_cmd], timeout=180)
        if rc_u != 0:
            raise RuntimeError(f"Unpack UI bundle on {args.linux_host} failed: {out_u[-800:]}")

    seed_remote_afar_host(repo_root, args.linux_host, pack_dir, "linux")
    seeded_linux_viewer = seed_remote_afar_viewer(
        repo_root,
        args.linux_host,
        pack_dir,
        "linux",
        viewer_dir=args.afar_viewer_dir,
        allow_missing=args.allow_missing_afar_viewer,
    )

    sub_out = f"{pack_dir}/out/{sha8}/linux"
    build_dir = f"{pack_dir}/build-linux-release"
    fp_cache = f"{pack_dir}/.fp_cache_linux"
    build_lines = [
        preamble,
        "if [ -z \"${CC:-}\" ] && command -v clang >/dev/null 2>&1; then export CC=clang; fi",
        f"mkdir -p {shlex.quote(sub_out)}",
    ]
    if args.clean:
        build_lines.append(f"rm -rf {shlex.quote(fp_cache)}")
    build_lines.extend([
        "EXTRA_LINUX_FLAGS=''",
        f"if [ -z \"${{BOTFLOW_ELECTRON_DIST_DIR:-}}\" ] && [ ! -x {shlex.quote(pack_dir + '/node_modules/electron/dist/electron')} ] && "
        " ! find \"$HOME/.cache/electron\" -maxdepth 3 -type f -name 'electron-v*-linux-x64.zip' 2>/dev/null | grep -q .; then",
        "  echo '[build_all_6][linux] Electron Linux x64 runtime not cached on host; building verified --headless-only core tarball'",
        "  EXTRA_LINUX_FLAGS='--headless-only'",
        "fi",
        f"bash {shlex.quote(pack_dir + '/packaging/linux/build_linux.sh')} {fast_flag} {clean_flag} $EXTRA_LINUX_FLAGS "
        f"{('--afar-viewer ' + shlex.quote(seeded_linux_viewer) + ' ') if seeded_linux_viewer else ''}"
        f"{'--allow-missing-afar-viewer ' if args.allow_missing_afar_viewer else ''}"
        f"--version {shlex.quote(args.version)} --package-label {shlex.quote(args.package_label)} "
        f"--branch-ref {shlex.quote(args.branch_ref)} --build-dir {shlex.quote(build_dir)} "
        f"--ui-dist-dir {shlex.quote(pack_dir + '/packages/ui/dist')} "
        f"--shell-dist-dir {shlex.quote(pack_dir + '/clients/desktop/shell/dist')} "
        f"--fingerprint-cache {shlex.quote(fp_cache)} --out-dir {shlex.quote(sub_out)}",
    ])
    rc_l, out_l, el_l = run_cmd(["ssh", *SSH_EXEC_OPTS, args.linux_host, "\n".join(build_lines)], timeout=900)
    pulled: list[str] = []
    if rc_l == 0:
        for pattern in (
            f"BotFlow-{args.package_label}-x86_64.AppImage",
            f"BotFlow-{args.package_label}-x86_64-appdir.tar.gz",
            f"botflow-core-{args.package_label}-linux-x64.tar.gz",
        ):
            rc_cp, _, _ = run_cmd(
                ["scp", *SSH_BASE_OPTS, f"{args.linux_host}:{sub_out}/{pattern}", str(out_dir) + "/"],
                timeout=180,
            )
            if rc_cp == 0:
                for matched in sorted(out_dir.glob(pattern)):
                    if matched.name not in pulled:
                        pulled.append(matched.name)

    ok_l = rc_l == 0 and bool(pulled)
    return {
        "host": args.linux_host,
        "status": "PASS" if ok_l else "FAIL",
        "elapsed_sec": round(time.monotonic() - t_host, 2),
        "sync": sync_info,
        "timing_lines": extract_timing_lines(out_l),
        "platforms": {
            "linux": {
                "status": "PACKED" if ok_l else "FAILED",
                "exit_code": rc_l,
                "elapsed_sec": el_l,
                "artifacts": pulled,
                "tail": "\n".join(out_l.splitlines()[-20:]) if not ok_l else "",
            }
        },
    }


def build_six_platform_ledger(
    selected: list[str],
    host_reports: dict[str, dict[str, Any]],
    args: argparse.Namespace,
) -> list[dict[str, Any]]:
    host_map = {
        "win": "powerpc",
        "mac": args.mac_host,
        "ios": args.mac_host,
        "android": args.mac_host,
        "harmony": args.mac_host,
        "linux": args.linux_host,
    }
    ledger: list[dict[str, Any]] = []
    for plat in ALL_SIX_PLATFORMS:
        host = host_map[plat]
        if plat not in selected:
            if plat == "harmony":
                ledger.append({
                    "platform": plat,
                    "host": host,
                    "status": "WAIVED",
                    "reason": HARMONY_WAIVER_REASON,
                    "elapsed_sec": 0.0,
                    "artifacts": [],
                })
            else:
                ledger.append({
                    "platform": plat,
                    "host": host,
                    "status": "OMITTED",
                    "reason": "excluded by --platforms filter",
                    "elapsed_sec": 0.0,
                    "artifacts": [],
                })
            continue
        pinfo = (host_reports.get(host, {}).get("platforms") or {}).get(plat, {})
        ledger.append({
            "platform": plat,
            "host": host,
            "status": pinfo.get("status", "FAILED"),
            "reason": "",
            "elapsed_sec": pinfo.get("elapsed_sec", 0.0),
            "artifacts": pinfo.get("artifacts", []),
        })
    return ledger


def write_checksums_and_report(
    out_dir: Path,
    full_sha: str,
    args: argparse.Namespace,
    ui_info: dict[str, Any],
    host_reports: dict[str, dict[str, Any]],
    ledger: list[dict[str, Any]],
    total_wall: float,
) -> tuple[Path, Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    artifact_names = sorted({a for row in ledger for a in row.get("artifacts", [])})
    sums_path = out_dir / "SHA256SUMS.txt"
    sum_lines: list[str] = []
    sha_map: dict[str, str] = {}
    for name in artifact_names:
        fp = out_dir / name
        if fp.is_file():
            digest = sha256_file(fp)
            sha_map[name] = digest
            sum_lines.append(f"{digest}  {name}")
    sums_path.write_text("\n".join(sum_lines) + ("\n" if sum_lines else ""), encoding="utf-8")

    report = {
        "generated_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "git_sha": full_sha,
        "version": args.version,
        "package_label": args.package_label,
        "branch_tier": args.branch_tier,
        "branch_ref": args.branch_ref,
        "mode": args.mode,
        "fast": args.fast,
        "clean": args.clean,
        "dry_run": args.dry_run,
        "total_wall_sec": round(total_wall, 2),
        "target_budget_sec": 300,
        "within_5min_budget": total_wall <= 300.0,
        "shared_ui": ui_info,
        "hosts": host_reports,
        "platform_ledger_S1227_234318": ledger,
        "sha256": sha_map,
    }
    report_path = out_dir / "TIMING_REPORT.json"
    report_path.write_text(json.dumps(report, indent=2, sort_keys=False) + "\n", encoding="utf-8")
    return sums_path, report_path


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="BotFlow BF-733 3-host concurrent packager (tracker id=1003, S1227-234318 6-platform ledger)"
    )
    parser.add_argument(
        "--platforms",
        default=",".join(DEFAULT_PLATFORMS),
        help="Comma-separated platforms from win,mac,linux,android,ios,harmony or 'all' (default: win,mac,ios,android,linux)",
    )
    parser.add_argument(
        "--rev", "--ref",
        dest="rev",
        default="HEAD",
        help="Git revision/SHA to package via zero-push git bundle (default: HEAD)",
    )
    parser.add_argument(
        "--mode",
        choices=("auto", "dev", "rc", "release"),
        default="auto",
        help="Build mode: auto (DAO-148 tier default), dev (proj/*), rc (trunk), or release (main)",
    )
    parser.add_argument("--fast", dest="fast_override", action="store_true", default=None, help="Alias forcing BOTFLOW_FAST_PACK=1")
    parser.add_argument("--no-fast", dest="fast_override", action="store_false", help="Alias forcing formal full compression")
    parser.add_argument("--out-dir", default="", help="Output directory (default: build/release/pack-<sha8>)")
    parser.add_argument("--clean", action="store_true", default=False, help="Wipe persistent build/DerivedData/fingerprint caches")
    parser.add_argument("--version", default="", help="Frozen base semver (auto-read from CMakeLists.txt/package.json; never bumped outside main)")
    parser.add_argument("--package-label", "--label", dest="package_label", default="", help="Explicit DAO-148 tier package label")
    parser.add_argument("--branch", "--branch-ref", dest="branch", default="", help="Optional branch/ref hint for DAO-148 tier resolution")
    parser.add_argument("--rc-num", type=int, default=int(os.environ.get("BOTFLOW_RC_NUM", "1") or "1"), help="Trunk RC number N >= 1 (default: 1)")
    parser.add_argument("--short-sha", action="store_true", default=False, help="Use 7-char HEAD short SHA label on proj/* tier")
    parser.add_argument("--team-id", default=os.environ.get("BOTFLOW_APPLE_TEAM_ID", ""), help="Apple Team ID (or BOTFLOW_APPLE_TEAM_ID)")
    parser.add_argument("--mac-host", default="macpc", help="SSH host for macOS/iOS/Android (default: macpc)")
    parser.add_argument("--linux-host", default="localpc", help="SSH host for Linux (default: localpc)")
    parser.add_argument("--mac-dir", default=os.environ.get("BOTFLOW_MAC_PACK_DIR", ""), help="Isolated persistent dir on macpc")
    parser.add_argument("--linux-dir", default=os.environ.get("BOTFLOW_LINUX_PACK_DIR", ""), help="Isolated persistent dir on localpc")
    parser.add_argument("--remote-url", default="", help="Optional initial bootstrap clone URL (default: origin; sync uses zero-push git bundle)")
    parser.add_argument("--afar-viewer-dir", default=os.environ.get("BOTFLOW_AFAR_VIEWER_DIR", ""), help="Optional staging dir containing {darwin-arm64,win32-x64,linux-x64}/afar-viewer")
    parser.add_argument("--allow-missing-afar-viewer", action="store_true", default=False, help="Dev-only opt-out allowing missing desktop afar-viewer when source-lock.json exists")
    parser.add_argument("--skip-ui-build", action="store_true", default=False, help="Reuse existing packages/ui/dist and shell/dist")
    parser.add_argument("--skip-sign", action="store_true", default=False, help="Pass --skip-sign / --skip-codesign for dev testing")
    parser.add_argument("--dry-run", action="store_true", default=False, help="Print 3-host plan & 6-platform ledger without running builds")
    args = parser.parse_args(argv)
    args.fast = False
    args.branch_tier = ""
    args.branch_ref = ""
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv if argv is not None else sys.argv[1:])
    repo_root = Path(__file__).resolve().parent.parent
    effective_branch = args.branch.strip() if args.branch else resolve_rev_branch_hint(repo_root, args.rev)
    try:
        vl = _vl.resolve_version_label(
            repo_root,
            branch_hint=effective_branch,
            mode=args.mode,
            explicit_label=args.package_label,
            base_version_arg=args.version,
            rc_num=args.rc_num,
            short_sha=args.short_sha,
            check_semver_bump=True,
        )
    except _vl.Dao148Error as exc:
        print(str(exc), file=sys.stderr)
        return 1

    args.version = vl["base_version"]
    args.package_label = vl["package_label"]
    args.branch_tier = vl["branch_tier"]
    args.branch_ref = vl["branch_ref"]
    args.mode = vl["mode"]
    if args.fast_override is None:
        args.fast = args.mode in ("dev", "rc")
    else:
        args.fast = bool(args.fast_override)

    selected = parse_platforms(args.platforms)
    full_sha, sha8, detected_remote = resolve_git_ref(repo_root, args.rev)
    remote_url = args.remote_url or detected_remote
    out_dir = Path(args.out_dir).resolve() if args.out_dir else (repo_root / "build" / "release" / f"pack-{sha8}").resolve()

    t_total = time.monotonic()
    tmp_dir = Path(tempfile.gettempdir()) / f"botflow_pack_{sha8}"
    tmp_dir.mkdir(parents=True, exist_ok=True)
    ui_bundle = tmp_dir / f"ui_shell_dist_{sha8}.tar.gz"

    print(
        f"[build_all_6] rev={args.rev} ({sha8}) tier={args.branch_tier} branch={args.branch_ref} "
        f"base_version={args.version} package_label={args.package_label} mode={args.mode} "
        f"fast={args.fast} clean={args.clean} dry_run={args.dry_run}"
    )
    print(f"[build_all_6] platforms={','.join(selected)} out_dir={out_dir} sync=zero-push-git-bundle")

    ui_info = build_shared_ui_once(repo_root, selected, args.fast, args.skip_ui_build, ui_bundle, args.dry_run)
    print(f"[build_all_6] shared_ui elapsed={ui_info.get('elapsed_sec', 0.0)}s lockfile_unchanged={ui_info.get('lockfile_unchanged', False)}")

    mac_platforms = [p for p in ("mac", "ios", "android", "harmony") if p in selected]
    host_reports: dict[str, dict[str, Any]] = {}

    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        futures: dict[concurrent.futures.Future[dict[str, Any]], str] = {}
        if "win" in selected:
            futures[pool.submit(
                run_win_host,
                repo_root,
                out_dir,
                args.version,
                args.package_label,
                args.branch_ref,
                args.fast,
                args.clean,
                True,
                args.dry_run,
                args.afar_viewer_dir,
                args.allow_missing_afar_viewer,
            )] = "powerpc"
        if mac_platforms:
            futures[pool.submit(
                run_mac_host, repo_root, args, mac_platforms, full_sha, sha8, remote_url, ui_bundle, out_dir, tmp_dir
            )] = args.mac_host
        if "linux" in selected:
            futures[pool.submit(
                run_linux_host, repo_root, args, full_sha, sha8, remote_url, ui_bundle, out_dir, tmp_dir
            )] = args.linux_host

        for fut in concurrent.futures.as_completed(futures):
            hname = futures[fut]
            try:
                host_reports[hname] = fut.result()
            except Exception as exc:  # noqa: BLE001
                host_reports[hname] = {"host": hname, "status": "FAIL", "error": str(exc), "platforms": {}}

    if not args.dry_run and ui_bundle.is_file():
        ui_bundle.unlink(missing_ok=True)

    total_wall = round(time.monotonic() - t_total, 2)
    ledger = build_six_platform_ledger(selected, host_reports, args)

    print("[build_all_6] === S1227-234318 6-Platform Ledger ===")
    for row in ledger:
        arts = ",".join(row["artifacts"]) if row["artifacts"] else (row["reason"] or "-")
        print(f"  {row['platform']:8s} | host={row['host']:8s} | status={row['status']:8s} | elapsed={row['elapsed_sec']:6.2f}s | {arts}")

    if args.dry_run:
        print(f"[build_all_6] DRY-RUN PASS (total={total_wall}s, 0 remote mutations, 0 git push)")
        return 0

    sums_path, report_path = write_checksums_and_report(
        out_dir, full_sha, args, ui_info, host_reports, ledger, total_wall
    )
    print(f"[build_all_6][TIMING] mode={args.mode} fast={args.fast} clean={args.clean} total={total_wall}s budget=300s within_budget={total_wall <= 300.0}")
    print(f"[build_all_6] Wrote {sums_path} and {report_path}")

    failed = [r["platform"] for r in ledger if r["status"] == "FAILED"]
    if failed:
        print(f"[build_all_6] ERROR: failed platform(s): {', '.join(failed)}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
