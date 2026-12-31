#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Stage and cryptographically verify the bundled cua-driver binary (BF-761 / BF-261).

Fail-closed guarantees:
  - Reads pinned version, architecture, min_bytes, and SHA-256 from
    third/cua-driver/source-lock.json.
  - Resolves candidate from --local-cache / BOTFLOW_CUA_LOCAL_CACHE / lock
    local_cache_candidates, or downloads from pinned URL when --allow-download
    is explicitly passed.
  - Verifies size >= min_bytes, Mach-O / PE / ELF architecture header, and
    exact SHA-256 digest before staging atomically to --out.
  - Emits JSON metadata to stdout (and optional --meta-out) for inclusion in
    release-manifest.json ("cua_driver": {...}).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import stat
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_LOCK = ROOT / "third/cua-driver/source-lock.json"

PE_MACHINE_EXPECTED = {"pe-x86-64": 0x8664, "pe-arm64": 0xAA64}
ELF_MACHINE_EXPECTED = {"elf-x86-64": 0x003E, "elf-arm64": 0x00B7}
MACHO_CPUTYPE_EXPECTED = {"macho-arm64": 0x0100000C, "macho-x86-64": 0x01000007}


def die(msg: str, code: int = 1) -> None:
    print(f"[stage-cua] ERROR: {msg}", file=sys.stderr)
    sys.exit(code)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_binary_arch(path: Path, arch: str) -> None:
    with path.open("rb") as fh:
        hdr = fh.read(4096)
    if arch in PE_MACHINE_EXPECTED:
        if len(hdr) < 0x40 or hdr[:2] != b"MZ":
            die(f"Invalid PE header (missing MZ) for {path}")
        pe_off = int.from_bytes(hdr[0x3C:0x40], "little")
        if pe_off + 6 > len(hdr) or hdr[pe_off : pe_off + 4] != b"PE\x00\x00":
            die(f"Invalid PE COFF signature for {path}")
        machine = int.from_bytes(hdr[pe_off + 4 : pe_off + 6], "little")
        if machine != PE_MACHINE_EXPECTED[arch]:
            die(f"PE machine mismatch for {arch}: got 0x{machine:04x}")
    elif arch in ELF_MACHINE_EXPECTED:
        if len(hdr) < 20 or hdr[:4] != b"\x7fELF":
            die(f"Invalid ELF header for {path}")
        ei_data = hdr[5]
        endian = "little" if ei_data == 1 else ("big" if ei_data == 2 else None)
        if endian is None:
            die(f"Invalid ELF endianness byte {ei_data} for {path}")
        e_machine = int.from_bytes(hdr[18:20], endian)
        if e_machine != ELF_MACHINE_EXPECTED[arch]:
            die(f"ELF e_machine mismatch for {arch}: got 0x{e_machine:04x}")
    elif arch in MACHO_CPUTYPE_EXPECTED:
        if len(hdr) < 8:
            die(f"Truncated Mach-O header for {path}")
        magic = hdr[:4]
        if magic in (b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca"):
            return
        if magic == b"\xcf\xfa\xed\xfe":
            cputype = int.from_bytes(hdr[4:8], "little")
        elif magic == b"\xfe\xed\xfa\xcf":
            cputype = int.from_bytes(hdr[4:8], "big")
        else:
            die(f"Invalid Mach-O magic for {path}")
        if cputype != MACHO_CPUTYPE_EXPECTED[arch]:
            die(f"Mach-O cputype mismatch for {arch}: got 0x{cputype:08x}")
    else:
        die(f"Unsupported arch '{arch}'")


def host_platform_id() -> str:
    sys_name = platform.system().lower()
    mach = platform.machine().lower()
    if sys_name == "darwin" and mach in ("arm64", "aarch64"):
        return "darwin-arm64"
    if sys_name == "windows" and mach in ("amd64", "x86_64"):
        return "win32-x64"
    if sys_name == "linux" and mach in ("x86_64", "amd64"):
        return "linux-x64"
    return f"{sys_name}-{mach}"


def candidate_paths(
    plat: str,
    target: dict[str, Any],
    local_cache: str | None,
) -> list[Path]:
    bin_name = str(target["binary_name"])
    cands: list[Path] = []
    cache_sources = []
    if local_cache:
        cache_sources.append(local_cache)
    env_cache = os.environ.get("BOTFLOW_CUA_LOCAL_CACHE", "").strip()
    if env_cache:
        cache_sources.append(env_cache)
    for raw in cache_sources:
        p = Path(os.path.expanduser(raw))
        if p.is_file():
            cands.append(p)
        elif p.is_dir():
            cands.extend(
                [
                    p / plat / bin_name,
                    p / bin_name,
                    p / f"{bin_name}-{plat}",
                ]
            )
    if not local_cache:
        for raw in target.get("local_cache_candidates", []):
            cands.append(Path(os.path.expanduser(str(raw))))
    return cands


def resolve_source_binary(
    plat: str,
    target: dict[str, Any],
    local_cache: str | None,
    allow_download: bool,
    tmp_dir: Path,
) -> Path:
    for cand in candidate_paths(plat, target, local_cache):
        if cand.is_file():
            return cand
    if allow_download:
        url = str(target.get("url", "")).strip()
        if not url.startswith("https://"):
            die(f"Refusing non-HTTPS download URL for {plat}: {url}")
        dl_path = tmp_dir / str(target["binary_name"])
        try:
            with urllib.request.urlopen(url, timeout=60) as resp, dl_path.open("wb") as out_fh:
                shutil.copyfileobj(resp, out_fh)
        except Exception as exc:
            die(f"Failed downloading {url}: {exc}")
        return dl_path
    die(
        f"Missing cua-driver binary for {plat}. Supply --local-cache / BOTFLOW_CUA_LOCAL_CACHE "
        f"or pass --allow-download."
    )
    raise AssertionError("unreachable")


def probe_version_if_native(bin_path: Path, plat: str, skip_exec: bool) -> str:
    if skip_exec or host_platform_id() != plat:
        return ""
    try:
        proc = subprocess.run(
            [str(bin_path), "--version"],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
    except Exception as exc:
        die(f"Failed executing {bin_path} --version: {exc}")
    if proc.returncode != 0:
        die(f"{bin_path} --version exited {proc.returncode}: {proc.stderr.strip()}")
    return (proc.stdout or proc.stderr).strip()


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Stage & SHA-256 verify bundled cua-driver binary")
    p.add_argument("--platform", required=True, choices=["darwin-arm64", "win32-x64", "linux-x64"])
    p.add_argument("--out", required=True, help="Destination file path for staged cua-driver")
    p.add_argument("--local-cache", default=None, help="Local cache file or directory")
    p.add_argument("--lock", default=str(DEFAULT_LOCK), help="Path to source-lock.json")
    p.add_argument("--meta-out", default=None, help="Optional JSON file path to write metadata")
    p.add_argument("--allow-download", action="store_true", help="Allow HTTPS download from lock URL")
    p.add_argument("--skip-exec-check", action="store_true", help="Skip native --version smoke check")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    lock_path = Path(args.lock)
    if not lock_path.is_file():
        die(f"Lock file not found: {lock_path}")
    try:
        lock = json.loads(lock_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        die(f"Invalid JSON in {lock_path}: {exc}")

    targets = lock.get("targets", {})
    if args.platform not in targets:
        die(f"Platform '{args.platform}' missing from {lock_path}")
    target = targets[args.platform]

    expected_sha = str(target.get("sha256", "")).strip().lower()
    if len(expected_sha) != 64:
        die(f"Invalid pinned sha256 for {args.platform} in {lock_path}")
    min_bytes = int(target.get("min_bytes", 65536))
    arch = str(target.get("arch", ""))
    version = str(target.get("version") or lock.get("version", ""))

    out_path = Path(args.out).resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="stage_cua_") as td:
        tmp_dir = Path(td)
        src = resolve_source_binary(args.platform, target, args.local_cache, args.allow_download, tmp_dir)
        size_bytes = src.stat().st_size
        if size_bytes < min_bytes:
            die(f"Candidate {src} too small: {size_bytes} < {min_bytes} bytes")
        verify_binary_arch(src, arch)
        actual_sha = sha256_file(src)
        if actual_sha != expected_sha:
            die(
                f"SHA-256 mismatch for {args.platform} ({src}): "
                f"got {actual_sha}, expected {expected_sha}"
            )

        tmp_out = out_path.parent / f".{out_path.name}.tmp.{os.getpid()}"
        probed_version = probe_version_if_native(src, args.platform, args.skip_exec_check)
        shutil.copy2(src, tmp_out)
        if os.name != "nt":
            os.chmod(tmp_out, stat.S_IRWXU | stat.S_IRGRP | stat.S_IXGRP | stat.S_IROTH | stat.S_IXOTH)
        os.replace(tmp_out, out_path)

    meta = {
        "name": "cua-driver",
        "version": version,
        "probed_version": probed_version,
        "platform": args.platform,
        "arch": arch,
        "path": str(target.get("embed_path", "")),
        "staged_file": str(out_path),
        "sha256": actual_sha,
        "size_bytes": size_bytes,
        "license": str(lock.get("license", "MIT")),
    }
    meta_json = json.dumps(meta, indent=2, sort_keys=True) + "\n"
    if args.meta_out:
        meta_p = Path(args.meta_out)
        meta_p.parent.mkdir(parents=True, exist_ok=True)
        meta_p.write_text(meta_json, encoding="utf-8")
    sys.stdout.write(meta_json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
