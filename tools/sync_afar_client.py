#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
One-way verified sync & SHA-256 lock verifier for BotFlow_C/third/afar-client/
sourced from Afar_C (Apache-2.0, zero-dependency pure C11 protocol + touch/layout).

Usage:
  python3 tools/sync_afar_client.py --sync --from /path/to/Afar_C
  python3 tools/sync_afar_client.py --check
"""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
CLIENT_DIR = REPO_ROOT / "third" / "afar-client"
LOCK_FILE = CLIENT_DIR / "source-lock.json"

AFAR_VERSION = "0.6.4"
AFAR_PROTOCOL = "af_direct_proto_v6"
AFAR_LICENSE = "Apache-2.0"

# (src_rel_in_Afar_C, dst_rel_in_third_afar_client)
SYNC_MAP: list[tuple[str, str]] = [
    ("public/proto/af_direct_proto/af_direct_proto.h", "include/af_direct_proto.h"),
    ("public/proto/af_direct_proto/af_direct_proto.c", "src/af_direct_proto.c"),
    ("public/proto/af_direct_proto/af_vid_udp.h", "include/af_vid_udp.h"),
    ("public/proto/af_direct_proto/af_vid_udp.c", "src/af_vid_udp.c"),
    ("public/proto/af_direct_proto/af_aud_udp.h", "include/af_aud_udp.h"),
    ("public/proto/af_direct_proto/af_aud_udp.c", "src/af_aud_udp.c"),
    ("ipad/core/af_ipad_touch.h", "include/af_ipad_touch.h"),
    ("ipad/core/af_ipad_touch.c", "src/af_ipad_touch.c"),
    ("ipad/core/af_ipad_layout.h", "include/af_ipad_layout.h"),
    ("ipad/core/af_ipad_layout.c", "src/af_ipad_layout.c"),
    ("public/proto/af_direct_proto/LICENSE", "LICENSE"),
]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def git_head_commit(repo: Path) -> str:
    out = subprocess.check_output(
        ["git", "-C", str(repo), "rev-parse", "HEAD"],
        text=True,
    ).strip()
    if len(out) != 40:
        raise RuntimeError(f"Unexpected git HEAD sha in {repo}: {out!r}")
    return out


def do_sync(afar_root: Path) -> int:
    afar_root = afar_root.resolve()
    if not afar_root.is_dir():
        print(f"[sync_afar_client] ERROR: Afar_C root not found: {afar_root}", file=sys.stderr)
        return 2

    commit = git_head_commit(afar_root)
    files_lock: dict[str, str] = {}

    for src_rel, dst_rel in SYNC_MAP:
        src = afar_root / src_rel
        dst = CLIENT_DIR / dst_rel
        if not src.is_file():
            print(f"[sync_afar_client] ERROR: missing upstream file: {src}", file=sys.stderr)
            return 2
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        files_lock[dst_rel] = sha256_file(dst)

    lock_payload = {
        "source_repo": "Afar_C",
        "source_commit": commit,
        "version": AFAR_VERSION,
        "protocol": AFAR_PROTOCOL,
        "license": AFAR_LICENSE,
        "files": files_lock,
    }
    LOCK_FILE.write_text(json.dumps(lock_payload, indent=2) + "\n", encoding="utf-8")
    print(
        f"[sync_afar_client] SYNCED {len(files_lock)} file(s) from Afar_C@{commit[:7]} "
        f"-> {LOCK_FILE.relative_to(REPO_ROOT)}"
    )
    return 0


def do_check() -> int:
    if not LOCK_FILE.is_file():
        print(f"[sync_afar_client] FAIL: missing {LOCK_FILE}", file=sys.stderr)
        return 1

    try:
        lock = json.loads(LOCK_FILE.read_text(encoding="utf-8"))
    except Exception as exc:
        print(f"[sync_afar_client] FAIL: invalid JSON in {LOCK_FILE}: {exc}", file=sys.stderr)
        return 1

    errors: list[str] = []
    if lock.get("source_repo") != "Afar_C":
        errors.append(f"unexpected source_repo={lock.get('source_repo')!r}")
    commit = str(lock.get("source_commit", ""))
    if len(commit) != 40 or any(c not in "0123456789abcdef" for c in commit):
        errors.append(f"invalid source_commit={commit!r}")
    if lock.get("protocol") != AFAR_PROTOCOL:
        errors.append(f"unexpected protocol={lock.get('protocol')!r}")
    if lock.get("license") != AFAR_LICENSE:
        errors.append(f"unexpected license={lock.get('license')!r}")

    files = lock.get("files")
    if not isinstance(files, dict) or not files:
        errors.append("missing or empty 'files' map in source-lock.json")
    else:
        expected_keys = {dst_rel for _, dst_rel in SYNC_MAP}
        actual_keys = set(files.keys())
        if actual_keys != expected_keys:
            missing = sorted(expected_keys - actual_keys)
            extra = sorted(actual_keys - expected_keys)
            errors.append(f"file set mismatch: missing={missing} extra={extra}")
        for rel, want_sha in sorted(files.items()):
            fpath = CLIENT_DIR / rel
            if not fpath.is_file():
                errors.append(f"missing locked file: third/afar-client/{rel}")
                continue
            got_sha = sha256_file(fpath)
            if got_sha != want_sha:
                errors.append(
                    f"SHA-256 mismatch on third/afar-client/{rel}: want={want_sha[:12]} got={got_sha[:12]}"
                )

    if errors:
        for e in errors:
            print(f"[sync_afar_client] FAIL: {e}", file=sys.stderr)
        return 1

    print(
        f"[sync_afar_client] OK ({len(files)} file(s) verified, "
        f"Afar_C@{commit[:7]}, {lock.get('version')}, {lock.get('protocol')})"
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Sync & verify third/afar-client/ from Afar_C")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--sync", action="store_true", help="Copy files from --from Afar_C and update source-lock.json")
    mode.add_argument("--check", action="store_true", help="Verify third/afar-client/ files against source-lock.json")
    parser.add_argument("--from", dest="afar_from", type=Path, default=None, help="Path to local Afar_C repo")
    args = parser.parse_args()

    if args.sync:
        if args.afar_from is None:
            print("[sync_afar_client] ERROR: --sync requires --from <Afar_C_path>", file=sys.stderr)
            return 2
        return do_sync(args.afar_from)
    return do_check()


if __name__ == "__main__":
    raise SystemExit(main())
