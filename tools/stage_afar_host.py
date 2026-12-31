#!/usr/bin/env python3
"""Fail-closed Afar_C host sidecar (afar-host) staging & integrity verifier (BF-652)."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import stat
import struct
import sys
import tempfile
from pathlib import Path


def _is_macho_arm64(buf: bytes) -> bool:
    if len(buf) < 8:
        return False
    magic = buf[:4]
    if magic == b"\xcf\xfa\xed\xfe":
        return struct.unpack("<I", buf[4:8])[0] == 0x0100000C
    if magic == b"\xfe\xed\xfa\xcf":
        return struct.unpack(">I", buf[4:8])[0] == 0x0100000C
    if magic == b"\xca\xfe\xba\xbe":
        nfat = struct.unpack(">I", buf[4:8])[0]
        if nfat == 0 or nfat > 16 or len(buf) < 8 + nfat * 20:
            return False
        for i in range(nfat):
            cputype = struct.unpack(">I", buf[8 + i * 20 : 12 + i * 20])[0]
            if cputype == 0x0100000C:
                return True
    return False


def _is_pe_x64(buf: bytes) -> bool:
    if len(buf) < 64 or buf[:2] != b"MZ":
        return False
    pe_off = struct.unpack("<I", buf[60:64])[0]
    if pe_off + 6 > len(buf):
        return False
    return (
        buf[pe_off : pe_off + 4] == b"PE\x00\x00"
        and struct.unpack("<H", buf[pe_off + 4 : pe_off + 6])[0] == 0x8664
    )


def _is_elf_x64(buf: bytes) -> bool:
    return (
        len(buf) >= 20
        and buf[:4] == b"\x7fELF"
        and buf[4] == 2
        and struct.unpack("<H", buf[18:20])[0] == 0x3E
    )


MAGIC_CHECKERS = {
    "macho_arm64": _is_macho_arm64,
    "pe_x64": _is_pe_x64,
    "elf_x64": _is_elf_x64,
}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def verify_binary(bin_path: Path, entry: dict, allow_placeholder_hash: bool = False) -> tuple[bool, str]:
    if not bin_path.is_file():
        return False, f"missing binary: {bin_path}"
    data = bin_path.read_bytes()
    min_bytes = int(entry.get("min_bytes", 1))
    if len(data) < min_bytes:
        return False, f"binary too small: {len(data)} < {min_bytes}"
    fmt = str(entry.get("binary_format", ""))
    checker = MAGIC_CHECKERS.get(fmt)
    if checker is None or not checker(data[:4096]):
        return False, f"binary magic/arch mismatch for {fmt}"
    expected = str(entry.get("sha256", "")).lower()
    actual = sha256_file(bin_path)
    is_placeholder = expected == ("0" * 64)
    if is_placeholder and not allow_placeholder_hash:
        return False, "placeholder sha256 in source-lock.json refused (fail-closed)"
    if not is_placeholder and actual != expected:
        return False, f"sha256 mismatch: actual={actual} expected={expected}"
    return True, actual


def _write_text_atomic(out_path: Path, content: str, mode: int = 0o644) -> None:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path: Path | None = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w",
            encoding="utf-8",
            newline="\n",
            dir=out_path.parent,
            prefix=f".{out_path.name}.",
            suffix=".tmp",
            delete=False,
        ) as tf:
            tmp_path = Path(tf.name)
            tf.write(content)
        os.chmod(tmp_path, mode)
        os.replace(tmp_path, out_path)
        tmp_path = None
    finally:
        if tmp_path is not None and tmp_path.exists():
            tmp_path.unlink(missing_ok=True)


def sidecar_sha256_path(bin_path: Path) -> Path:
    return Path(f"{bin_path}.sha256")


def stage_binary(
    lock_path: Path,
    platform: str,
    src_bin: Path,
    out_path: Path,
    allow_placeholder_hash: bool = False,
    meta_out: Path | None = None,
) -> tuple[bool, str]:
    lock = json.loads(lock_path.read_text(encoding="utf-8"))
    version = str(lock.get("version", "")).strip()
    if not version:
        return False, "missing top-level 'version' in source-lock.json (fail-closed)"
    targets = lock.get("targets", {})
    if platform not in targets:
        return False, f"unsupported platform: {platform}"
    entry = targets[platform]
    ok, msg = verify_binary(src_bin, entry, allow_placeholder_hash)
    if not ok:
        return False, msg
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path: Path | None = None
    try:
        with tempfile.NamedTemporaryFile(
            dir=out_path.parent,
            prefix=f".{out_path.name}.",
            suffix=".tmp",
            delete=False,
        ) as tf:
            tmp_path = Path(tf.name)
            with src_bin.open("rb") as sf:
                shutil.copyfileobj(sf, tf)
        os.chmod(tmp_path, os.stat(tmp_path).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        os.replace(tmp_path, out_path)
        tmp_path = None
    finally:
        if tmp_path is not None and tmp_path.exists():
            tmp_path.unlink(missing_ok=True)

    sha_path = sidecar_sha256_path(out_path)
    _write_text_atomic(sha_path, f"{msg}  {out_path.name}\n", mode=0o644)

    if meta_out is not None:
        meta = {
            "version": version,
            "license": str(lock.get("license", "Apache-2.0")),
            "protocol": str(lock.get("protocol", "af_direct_proto_v6")),
            "source_commit": str(lock.get("source_commit", "")),
            "platform": platform,
            "bundle_relpath": str(entry.get("bundle_relpath", "")),
            "out_path": str(out_path),
            "sha256_sidecar": str(sha_path),
            "sha256": msg,
        }
        _write_text_atomic(meta_out, json.dumps(meta, indent=2, sort_keys=True) + "\n", mode=0o644)

    return True, msg


def _make_valid_elf_x64() -> bytes:
    buf = bytearray(70000)
    buf[0:4] = b"\x7fELF"
    buf[4] = 2
    struct.pack_into("<H", buf, 18, 0x3E)
    return bytes(buf)


def _make_valid_macho_arm64() -> bytes:
    buf = bytearray(70000)
    buf[0:4] = b"\xcf\xfa\xed\xfe"
    struct.pack_into("<I", buf, 4, 0x0100000C)
    return bytes(buf)


def _make_valid_pe_x64() -> bytes:
    buf = bytearray(70000)
    buf[0:2] = b"MZ"
    struct.pack_into("<I", buf, 60, 0x80)
    buf[0x80:0x84] = b"PE\x00\x00"
    struct.pack_into("<H", buf, 0x84, 0x8664)
    return bytes(buf)


def run_self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="bf_stage_afar_test_") as td:
        root = Path(td)
        samples = {
            "linux-x64": ("elf_x64", _make_valid_elf_x64(), "afar-host"),
            "darwin-arm64": ("macho_arm64", _make_valid_macho_arm64(), "afar-host"),
            "win32-x64": ("pe_x64", _make_valid_pe_x64(), "afar-host.exe"),
        }
        targets = {}
        src_paths: dict[str, Path] = {}
        digests: dict[str, str] = {}
        for plat, (fmt, blob, name) in samples.items():
            p = root / f"src_{plat}_{name}"
            p.write_bytes(blob)
            d = sha256_file(p)
            src_paths[plat] = p
            digests[plat] = d
            targets[plat] = {"binary_format": fmt, "min_bytes": 65536, "sha256": d}

        lock_file = root / "source-lock.json"
        lock_file.write_text(
            json.dumps(
                {
                    "schema_version": 1,
                    "version": "0.6.4",
                    "license": "Apache-2.0",
                    "protocol": "af_direct_proto_v6",
                    "targets": targets,
                }
            ),
            encoding="utf-8",
        )

        # 1) Positive staging for all 3 platforms (ELF x64, Mach-O arm64, PE x64) + .sha256 sidecar + meta
        for plat, (_, _, name) in samples.items():
            out_bin = root / "staged" / plat / name
            meta_file = root / "staged" / plat / ".afar_meta.json"
            ok, msg = stage_binary(lock_file, plat, src_paths[plat], out_bin, meta_out=meta_file)
            sha_file = sidecar_sha256_path(out_bin)
            if not ok or not out_bin.is_file() or msg != digests[plat]:
                print(f"[FAIL] positive stage {plat} failed: ok={ok} msg={msg}", file=sys.stderr)
                return 1
            if not sha_file.is_file():
                print(f"[FAIL] missing .sha256 sidecar for {plat}: {sha_file}", file=sys.stderr)
                return 1
            sha_txt = sha_file.read_text(encoding="utf-8").strip()
            if len(sha_txt) < 64 or not sha_txt.startswith(digests[plat]):
                print(f"[FAIL] invalid .sha256 sidecar for {plat}: {sha_txt!r}", file=sys.stderr)
                return 1
            meta_obj = json.loads(meta_file.read_text(encoding="utf-8"))
            if meta_obj.get("version") != "0.6.4" or meta_obj.get("sha256") != digests[plat]:
                print(f"[FAIL] invalid meta json for {plat}: {meta_obj}", file=sys.stderr)
                return 1

        # 2) Tamper test: flip 1 byte -> must fail-closed
        tampered = bytearray(samples["linux-x64"][1])
        tampered[-1] ^= 0xFF
        bad_elf = root / "bad_elf"
        bad_elf.write_bytes(bytes(tampered))
        ok_t, msg_t = stage_binary(lock_file, "linux-x64", bad_elf, root / "out_t" / "afar-host")
        if ok_t or "sha256 mismatch" not in msg_t:
            print(f"[FAIL] tamper check failed: ok={ok_t} msg={msg_t}", file=sys.stderr)
            return 1

        # 3) Negative Mach-O x86_64 (0x01000007) against darwin-arm64 -> must fail-closed
        macho_x64 = bytearray(70000)
        macho_x64[0:4] = b"\xcf\xfa\xed\xfe"
        struct.pack_into("<I", macho_x64, 4, 0x01000007)
        bad_macho = root / "bad_macho_x64"
        bad_macho.write_bytes(bytes(macho_x64))
        ok_m, msg_m = stage_binary(lock_file, "darwin-arm64", bad_macho, root / "out_m" / "afar-host")
        if ok_m or "magic/arch mismatch" not in msg_m:
            print(f"[FAIL] macho x86_64 check failed: ok={ok_m} msg={msg_m}", file=sys.stderr)
            return 1

        # 4) Negative PE x86 32-bit (0x014C) against win32-x64 -> must fail-closed
        pe32 = bytearray(70000)
        pe32[0:2] = b"MZ"
        struct.pack_into("<I", pe32, 60, 0x80)
        pe32[0x80:0x84] = b"PE\x00\x00"
        struct.pack_into("<H", pe32, 0x84, 0x014C)
        bad_pe = root / "bad_pe32.exe"
        bad_pe.write_bytes(bytes(pe32))
        ok_p, msg_p = stage_binary(lock_file, "win32-x64", bad_pe, root / "out_p" / "afar-host.exe")
        if ok_p or "magic/arch mismatch" not in msg_p:
            print(f"[FAIL] pe32 check failed: ok={ok_p} msg={msg_p}", file=sys.stderr)
            return 1

        # 5) Placeholder 0*64 hash -> must fail-closed
        ph_lock = root / "placeholder-lock.json"
        ph_lock.write_text(
            json.dumps(
                {
                    "schema_version": 1,
                    "version": "0.6.4",
                    "targets": {
                        "linux-x64": {
                            "binary_format": "elf_x64",
                            "min_bytes": 65536,
                            "sha256": "0" * 64,
                        }
                    },
                }
            ),
            encoding="utf-8",
        )
        out_ph = root / "out_ph" / "afar-host"
        ok_ph, msg_ph = stage_binary(ph_lock, "linux-x64", src_paths["linux-x64"], out_ph)
        if ok_ph or "placeholder sha256" not in msg_ph or sidecar_sha256_path(out_ph).exists():
            print(f"[FAIL] placeholder check failed: ok={ok_ph} msg={msg_ph}", file=sys.stderr)
            return 1

    print("[PASS] stage_afar_host.py self-test (ELF/MachO-arm64/PE-x64 + .sha256 sidecar + tamper + arch-mismatch + placeholder fail-closed)")
    return 0


def main() -> int:
    default_lock = Path(__file__).resolve().parent.parent / "third" / "afar-host" / "source-lock.json"
    ap = argparse.ArgumentParser(description="Stage & verify afar-host sidecar (BF-652 / BF-823)")
    ap.add_argument("--self-test", action="store_true", help="Run built-in positive & negative self-test")
    ap.add_argument("--lock", type=Path, default=default_lock)
    ap.add_argument("--platform", choices=("darwin-arm64", "win32-x64", "linux-x64"))
    ap.add_argument("--src", type=Path, help="Local built afar-host binary path")
    ap.add_argument("--out", type=Path, help="Output staged path (also writes <out>.sha256 sidecar)")
    ap.add_argument("--meta-out", type=Path, default=None, help="Optional JSON metadata output path")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()
    if not args.platform or not args.src or not args.out:
        ap.error("--platform, --src, and --out are required unless --self-test is set")
    ok, msg = stage_binary(args.lock, args.platform, args.src, args.out, meta_out=args.meta_out)
    if not ok:
        print(f"[FAIL] stage_afar_host: {msg}", file=sys.stderr)
        return 1
    print(f"[PASS] staged {args.platform} -> {args.out} + {sidecar_sha256_path(args.out)} (sha256={msg})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
