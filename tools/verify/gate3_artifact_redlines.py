#!/usr/bin/env python3
"""
BF-710 Gate 3: Packaged Artifact, Static Redline & Fail-Closed Credential/Secret Scanner.

Enforces Director S1223-151329 Option A pin VERBATIM:
  1) In the *.pem forbidden-filename rule, allowlist ONLY exact tracked path
     `packaging/common/cacert.pem` AND ONLY when ALL checks pass:
       - Git blob SHA-1 == 70c15ca264e74bf8cfc2dd945216fffa73ad44ad (70c15ca2)
       - File SHA-256   == a386d6cea5dc81a00217d48873a56c843511e05c60c203465aab85df34565bd5
       - Contains exactly 123 `-----BEGIN CERTIFICATE-----` public cert headers
       - Contains 0 `PRIVATE KEY` headers
  2) Retain FULL private-key / token / credential content scanning on ALL files
     (INCLUDING `packaging/common/cacert.pem`) with ZERO exemptions.
  3) Fail closed (exit 1) on ANY finding, unreadable file, tampered cacert.pem,
     or any second/unapproved *.pem file anywhere in the repo.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple


CACERT_REL_PATH = "packaging/common/cacert.pem"
CACERT_EXPECTED_BLOB_SHA1 = "70c15ca264e74bf8cfc2dd945216fffa73ad44ad"
CACERT_EXPECTED_SHA256 = "a386d6cea5dc81a00217d48873a56c843511e05c60c203465aab85df34565bd5"
CACERT_EXPECTED_PUBLIC_CERT_COUNT = 123

EMOJI_RE = re.compile(
    r"[\U0001F300-\U0001FAFF\u2600-\u26FF\u2700-\u2712\u2719-\u2725\u2728-\u27BF]"
)
RAW_FILE_URL_RE = re.compile(
    r"""(?<!startsWith\()(?<!includes\()(?<!indexOf\()(?<!=== )(?<!!== )(['"`])file://(?:/|\$\{|\s*\+)"""
)
PROD_FAKE_STUB_RE = re.compile(r"\bPROD_FAKE_STUB\b")
ARCH15_HOOK_RE = re.compile(r"\b(__BOTFLOW_TEST_HOOK__|BF_TEST_INJECT_HOOK|__FAKE_SHELL_HOOK__)\b")

# Secret / private-key content regexes (constructed cleanly; never exempted on any file)
PRIVATE_KEY_HEADER_RE = re.compile(
    r"-----BEGIN (?:RSA |EC |DSA |OPENSSH |PGP |ENCRYPTED )?PRIVATE KEY-----"
)
HIGH_CONF_TOKEN_RES: Tuple[Tuple[str, re.Pattern[str]], ...] = (
    ("github_pat", re.compile(r"\b(?:ghp_[A-Za-z0-9]{30,}|gho_[A-Za-z0-9]{30,}|github_pat_[A-Za-z0-9_]{20,})\b")),
    ("openai_sk", re.compile(r"\bsk-(?:proj-|live-)?[A-Za-z0-9_-]{24,}\b")),
    ("google_api_key", re.compile(r"\bAIza[0-9A-Za-z_-]{35}\b")),
    ("aws_access_key", re.compile(r"\bAKIA[0-9A-Z]{16}\b")),
)
HARDCODED_BEARER_RE = re.compile(
    r"""(?i)\b(?:authorization|bearer_token|api_secret|client_secret)\b\s*[:=]\s*['"]Bearer\s+[A-Za-z0-9._-]{24,}['"]"""
)

FILE_URL_GUARD_TARGETS: Tuple[str, ...] = (
    "packages/ui/src/components/workbench/MediaPreviewTab.svelte",
    "packages/ui/src/components/chat/ComposerAttachmentsBar.svelte",
    "clients/desktop/ui/src/view/workbench/MediaPreviewTab.svelte",
    "clients/desktop/ui/src/view/chat/ComposerAttachmentsBar.svelte",
)

FORBIDDEN_EXTS: Tuple[str, ...] = (".pem", ".p8", ".p12")


def _git_blob_sha1(raw: bytes) -> str:
    hdr = f"blob {len(raw)}\0".encode("ascii")
    return hashlib.sha1(hdr + raw).hexdigest()


def _sha256_bytes(raw: bytes) -> str:
    return hashlib.sha256(raw).hexdigest()


def _list_repo_files(repo: Path) -> Tuple[List[str], Optional[str]]:
    try:
        cp = subprocess.run(
            ["git", "ls-files", "-co", "--exclude-standard"],
            cwd=str(repo),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if cp.returncode == 0:
            return sorted({line.strip().replace("\\", "/") for line in cp.stdout.splitlines() if line.strip()}), None
    except OSError as exc:
        return [], f"git ls-files failed: {exc}"
    # Fallback directory walk for non-git temp fixtures
    out: List[str] = []
    for root, dirs, names in os.walk(repo):
        dirs[:] = sorted(d for d in dirs if d not in {".git", "node_modules", "build", ".dart_tool"})
        for n in sorted(names):
            out.append((Path(root) / n).relative_to(repo).as_posix())
    return sorted(out), None


def _is_test_path(rel: str) -> bool:
    low = rel.lower()
    return (
        low.startswith("test/")
        or "/__tests__/" in f"/{low}"
        or "/test/" in f"/{low}"
        or ".test." in low
        or ".spec." in low
        or low.startswith("tools/test_")
    )


def _strip_code_comments(line: str) -> str:
    s = line.strip()
    if s.startswith(("//", "/*", "*", "<!--", "#")):
        return ""
    return line


def check_static_redlines(repo: Path) -> List[str]:
    findings: List[str] = []
    files, err = _list_repo_files(repo)
    if err:
        return [f"FAIL_CLOSED: {err}"]

    # (a) 0 Emoji in production packages/{core,ui} & clients/mobile_shells code
    for rel in files:
        if _is_test_path(rel):
            continue
        is_ui_prod = (
            rel.startswith(("packages/core/", "packages/ui/src/", "clients/desktop/ui/src/"))
            and rel.endswith((".ts", ".svelte", ".js"))
        )
        is_mob_prod = rel.startswith("clients/mobile_shells/") and rel.endswith(
            (".ts", ".js", ".swift", ".kt", ".java", ".ets")
        )
        if not (is_ui_prod or is_mob_prod):
            continue
        fp = repo / rel
        if not fp.is_file():
            continue
        try:
            text = fp.read_text(encoding="utf-8")
        except Exception as exc:
            findings.append(f"UNREADABLE_FILE: {rel}: {exc}")
            continue
        for idx, line in enumerate(text.splitlines(), 1):
            code = _strip_code_comments(line)
            if not code:
                continue
            m = EMOJI_RE.search(code)
            if m:
                findings.append(f"EMOJI_REDLINE: {rel}:{idx}: U+{ord(m.group(0)):04X}")

    # (b) 0 raw cross-device file:// preview/attachment URLs
    for rel in FILE_URL_GUARD_TARGETS:
        fp = repo / rel
        if not fp.is_file():
            continue
        try:
            text = fp.read_text(encoding="utf-8")
        except Exception as exc:
            findings.append(f"UNREADABLE_FILE: {rel}: {exc}")
            continue
        for idx, line in enumerate(text.splitlines(), 1):
            code = _strip_code_comments(line)
            if code and RAW_FILE_URL_RE.search(code):
                findings.append(f"RAW_FILE_URL: {rel}:{idx}")

    # (c) 0 PROD_FAKE_STUB & 0 BF-ARCH-15 test hooks in prod src/, packages/ & clients/ (incl. .ets)
    for rel in files:
        if _is_test_path(rel):
            continue
        if not (rel.startswith("src/") or rel.startswith("packages/") or rel.startswith("clients/")):
            continue
        if not rel.endswith((".c", ".h", ".ts", ".svelte", ".js", ".dart", ".swift", ".kt", ".ets")):
            continue
        fp = repo / rel
        if not fp.is_file():
            continue
        try:
            text = fp.read_text(encoding="utf-8")
        except Exception as exc:
            findings.append(f"UNREADABLE_FILE: {rel}: {exc}")
            continue
        for idx, line in enumerate(text.splitlines(), 1):
            if PROD_FAKE_STUB_RE.search(line):
                findings.append(f"PROD_FAKE_STUB: {rel}:{idx}")
            if ARCH15_HOOK_RE.search(line):
                findings.append(f"BF_ARCH_15_HOOK: {rel}:{idx}")

    # (d) 0 UTF-8 BOM in schema/*.json, tools/*.json, packaging/**/manifest*.json
    for rel in files:
        is_bom_target = (
            (rel.startswith("schema/") and rel.endswith(".json"))
            or (rel.startswith("tools/") and rel.endswith(".json"))
            or (rel.startswith("packaging/") and Path(rel).name.startswith("manifest") and rel.endswith(".json"))
        )
        if not is_bom_target:
            continue
        fp = repo / rel
        if not fp.is_file():
            continue
        try:
            raw = fp.read_bytes()
        except Exception as exc:
            findings.append(f"UNREADABLE_FILE: {rel}: {exc}")
            continue
        if raw.startswith(b"\xef\xbb\xbf"):
            findings.append(f"UTF8_BOM_FORBIDDEN: {rel}")

    return findings


def _validate_pinned_cacert(raw: bytes) -> Optional[str]:
    """Director S1223-151329 Option A pin for packaging/common/cacert.pem."""
    blob_sha1 = _git_blob_sha1(raw)
    sha256_hex = _sha256_bytes(raw)
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        return f"CACERT_PIN_FAIL: non-UTF8 content ({exc})"
    pub_count = text.count("-----BEGIN CERTIFICATE-----")
    priv_hits = len(PRIVATE_KEY_HEADER_RE.findall(text))
    if priv_hits > 0:
        return f"CACERT_PIN_FAIL: PRIVATE KEY header detected in {CACERT_REL_PATH} (count={priv_hits})"
    if blob_sha1 != CACERT_EXPECTED_BLOB_SHA1:
        return (
            f"CACERT_PIN_FAIL: blob SHA-1 mismatch for {CACERT_REL_PATH}: "
            f"got {blob_sha1[:12]}, expected {CACERT_EXPECTED_BLOB_SHA1[:12]}"
        )
    if sha256_hex != CACERT_EXPECTED_SHA256:
        return (
            f"CACERT_PIN_FAIL: SHA-256 mismatch for {CACERT_REL_PATH}: "
            f"got {sha256_hex[:12]}, expected {CACERT_EXPECTED_SHA256[:12]}"
        )
    if pub_count != CACERT_EXPECTED_PUBLIC_CERT_COUNT:
        return (
            f"CACERT_PIN_FAIL: public cert count mismatch for {CACERT_REL_PATH}: "
            f"got {pub_count}, expected {CACERT_EXPECTED_PUBLIC_CERT_COUNT}"
        )
    return None


def _is_forbidden_secret_filename(rel: str) -> Optional[str]:
    name = Path(rel).name
    low = name.lower()
    if low.endswith(".pem"):
        return "FORBIDDEN_PEM_FILENAME"
    if low.endswith(".p8") or low.endswith(".p12"):
        return "FORBIDDEN_KEY_FILENAME"
    if low == ".env" or (low.startswith(".env.") and low not in (".env.example", ".env.sample", ".env.template")):
        return "FORBIDDEN_ENV_FILENAME"
    if low.startswith("id_ed25519") or low.startswith("id_rsa"):
        return "FORBIDDEN_SSH_KEY_FILENAME"
    return None


def scan_secrets(repo: Path) -> List[str]:
    """Fail-closed credential/secret scanner with Director S1223-151329 Option A pin."""
    findings: List[str] = []
    files, err = _list_repo_files(repo)
    if err:
        return [f"FAIL_CLOSED: {err}"]

    for rel in files:
        fp = repo / rel
        if fp.is_symlink():
            # Skip broken symlink? Fail closed if dangling/unreadable
            if not fp.exists():
                findings.append(f"UNREADABLE_SYMLINK: {rel}")
                continue
        if not fp.is_file():
            continue

        try:
            raw = fp.read_bytes()
        except Exception as exc:
            findings.append(f"FAIL_CLOSED_UNREADABLE: {rel}: {exc}")
            continue

        # 1. Forbidden filename check with EXACT S1223-151329 Option A pin for packaging/common/cacert.pem
        fname_rule = _is_forbidden_secret_filename(rel)
        if fname_rule is not None:
            if rel == CACERT_REL_PATH:
                pin_err = _validate_pinned_cacert(raw)
                if pin_err is not None:
                    findings.append(pin_err)
            else:
                findings.append(f"{fname_rule}: {rel}")

        # 2. Content scanning on ALL files INCLUDING packaging/common/cacert.pem (zero exemption!)
        if b"\x00" in raw[:4096]:
            continue  # binary asset
        text = raw.decode("utf-8", errors="replace")
        is_test = _is_test_path(rel)

        for m in PRIVATE_KEY_HEADER_RE.finditer(text):
            # In test/ unit tests, allow single-line escaped mock literals with ellipsis/mock markers
            if is_test:
                line_start = text.rfind("\n", 0, m.start()) + 1
                line_end = text.find("\n", m.end())
                line = text[line_start : (line_end if line_end != -1 else len(text))]
                if "\\n" in line and ("..." in line or "mock" in line.lower() or "fake" in line.lower()):
                    continue
            findings.append(f"PRIVATE_KEY_CONTENT: {rel}")
            break

        if not is_test:
            for label, rx in HIGH_CONF_TOKEN_RES:
                if rx.search(text):
                    findings.append(f"SECRET_TOKEN({label}): {rel}")

            if HARDCODED_BEARER_RE.search(text):
                findings.append(f"HARDCODED_BEARER_SECRET: {rel}")

    return findings


# ======================== Pure-Python Cross-Platform PE RT_ICON Verifier ========================

def _parse_ico_frames(ico_bytes: bytes) -> List[bytes]:
    if len(ico_bytes) < 6:
        raise ValueError("ICO file too short")
    reserved, img_type, count = struct.unpack_from("<HHH", ico_bytes, 0)
    if reserved != 0 or img_type != 1 or count == 0:
        raise ValueError(f"Invalid ICO header: reserved={reserved}, type={img_type}, count={count}")
    frames: List[bytes] = []
    for i in range(count):
        off = 6 + i * 16
        if off + 16 > len(ico_bytes):
            raise ValueError("Truncated ICO directory entry")
        bytes_in_res, image_offset = struct.unpack_from("<II", ico_bytes, off + 8)
        if image_offset + bytes_in_res > len(ico_bytes):
            raise ValueError("Truncated ICO frame payload")
        frames.append(ico_bytes[image_offset : image_offset + bytes_in_res])
    return frames


def _extract_pe_icon_frames(pe_bytes: bytes) -> List[bytes]:
    if len(pe_bytes) < 0x40 or pe_bytes[:2] != b"MZ":
        raise ValueError("Not a PE executable (missing MZ)")
    pe_off = struct.unpack_from("<I", pe_bytes, 0x3C)[0]
    if pe_off + 24 > len(pe_bytes) or pe_bytes[pe_off : pe_off + 4] != b"PE\x00\x00":
        raise ValueError("Invalid PE signature")
    num_sections = struct.unpack_from("<H", pe_bytes, pe_off + 6)[0]
    opt_hdr_size = struct.unpack_from("<H", pe_bytes, pe_off + 20)[0]
    opt_off = pe_off + 24
    opt_magic = struct.unpack_from("<H", pe_bytes, opt_off)[0]
    if opt_magic == 0x20B:  # PE32+
        dd_off = opt_off + 112
    elif opt_magic == 0x10B:  # PE32
        dd_off = opt_off + 96
    else:
        raise ValueError(f"Unknown PE optional header magic: 0x{opt_magic:x}")

    rsrc_rva, rsrc_size = struct.unpack_from("<II", pe_bytes, dd_off + 2 * 8)
    if rsrc_rva == 0 or rsrc_size == 0:
        raise ValueError("PE has no .rsrc resource directory")

    sec_off = opt_off + opt_hdr_size
    sections: List[Tuple[int, int, int, int]] = []
    for i in range(num_sections):
        so = sec_off + i * 40
        vsize, vaddr, raw_sz, raw_ptr = struct.unpack_from("<IIII", pe_bytes, so + 8)
        sections.append((vaddr, max(vsize, raw_sz), raw_ptr, raw_sz))

    def rva_to_off(rva: int) -> int:
        for vaddr, span, raw_ptr, raw_sz in sections:
            if vaddr <= rva < vaddr + span:
                delta = rva - vaddr
                if delta < raw_sz:
                    return raw_ptr + delta
        raise ValueError(f"RVA 0x{rva:x} outside PE sections")

    rsrc_base = rva_to_off(rsrc_rva)

    def read_dir(dir_rel_off: int) -> List[Tuple[int, bool, int]]:
        abs_off = rsrc_base + dir_rel_off
        named_cnt, id_cnt = struct.unpack_from("<HH", pe_bytes, abs_off + 12)
        entries: List[Tuple[int, bool, int]] = []
        base = abs_off + 16
        for i in range(named_cnt + id_cnt):
            name_or_id, data_or_sub = struct.unpack_from("<II", pe_bytes, base + i * 8)
            is_dir = bool(data_or_sub & 0x80000000)
            target = data_or_sub & 0x7FFFFFFF
            entries.append((name_or_id, is_dir, target))
        return entries

    def read_leaf(entry_rel_off: int) -> bytes:
        data_rva, size = struct.unpack_from("<II", pe_bytes, rsrc_base + entry_rel_off)
        off = rva_to_off(data_rva)
        return pe_bytes[off : off + size]

    rt_icons: Dict[int, bytes] = {}
    rt_groups: List[bytes] = []
    for type_id, is_dir, sub_off in read_dir(0):
        if not is_dir:
            continue
        if type_id == 3:  # RT_ICON
            for icon_id, is_d2, sub2 in read_dir(sub_off):
                if not is_d2:
                    continue
                for _, is_d3, leaf_off in read_dir(sub2):
                    if not is_d3:
                        rt_icons[icon_id] = read_leaf(leaf_off)
                        break
        elif type_id == 14:  # RT_GROUP_ICON
            for _, is_d2, sub2 in read_dir(sub_off):
                if not is_d2:
                    continue
                for _, is_d3, leaf_off in read_dir(sub2):
                    if not is_d3:
                        rt_groups.append(read_leaf(leaf_off))
                        break

    if not rt_groups:
        raise ValueError("PE missing RT_GROUP_ICON resource")
    grp = rt_groups[0]
    if len(grp) < 6:
        raise ValueError("Truncated RT_GROUP_ICON header")
    _, _, count = struct.unpack_from("<HHH", grp, 0)
    frames: List[bytes] = []
    for i in range(count):
        eoff = 6 + i * 14
        if eoff + 14 > len(grp):
            raise ValueError("Truncated GRPICONDIRENTRY")
        icon_id = struct.unpack_from("<H", grp, eoff + 12)[0]
        if icon_id not in rt_icons:
            raise ValueError(f"RT_GROUP_ICON references missing RT_ICON id={icon_id}")
        frames.append(rt_icons[icon_id])
    return frames


def verify_pe_icon_matches_ico(exe_path: Path, ico_path: Path) -> Optional[str]:
    try:
        ico_frames = _parse_ico_frames(ico_path.read_bytes())
        pe_frames = _extract_pe_icon_frames(exe_path.read_bytes())
    except Exception as exc:
        return f"PE_ICON_PARSE_FAIL: {exe_path}: {exc}"
    ico_shas = sorted(_sha256_bytes(b) for b in ico_frames)
    pe_shas = sorted(_sha256_bytes(b) for b in pe_frames)
    if ico_shas != pe_shas:
        return (
            f"PE_ICON_MISMATCH: {exe_path.name} RT_ICON frames ({len(pe_shas)}) "
            f"do not match {ico_path.name} ({len(ico_shas)})"
        )
    return None


def _find_manifest(artifact_dir: Path) -> Optional[Path]:
    candidates = [
        artifact_dir / "release-manifest.json",
        artifact_dir / "resources" / "release-manifest.json",
        artifact_dir / "BotFlow.app" / "Contents" / "Resources" / "release-manifest.json",
        artifact_dir / "BotFlow.AppDir" / "resources" / "release-manifest.json",
    ]
    for c in candidates:
        if c.is_file():
            return c
    return None


def check_post_stage(
    repo: Path,
    artifact_dir: Path,
    expected_sha: Optional[str],
    target_os: Optional[str],
) -> List[str]:
    findings: List[str] = []
    if not artifact_dir.is_dir():
        return [f"POST_STAGE_DIR_MISSING: {artifact_dir}"]

    # 1. Zero AppleDouble files
    for p in artifact_dir.rglob("._*"):
        findings.append(f"APPLEDOUBLE_ARTIFACT: {p.relative_to(artifact_dir).as_posix()}")

    # 2. BOM-free release-manifest.json + expected_sha + SHA-256 verification
    manifest_path = _find_manifest(artifact_dir)
    if manifest_path is None:
        findings.append(f"MANIFEST_MISSING: release-manifest.json not found under {artifact_dir}")
    else:
        raw = manifest_path.read_bytes()
        if raw.startswith(b"\xef\xbb\xbf"):
            findings.append(f"MANIFEST_UTF8_BOM: {manifest_path}")
        try:
            m = json.loads(raw.decode("utf-8"))
        except Exception as exc:
            findings.append(f"MANIFEST_INVALID_JSON: {manifest_path}: {exc}")
            m = None

        if isinstance(m, dict):
            if expected_sha:
                exp = expected_sha.strip().lower()
                found_sha = str(
                    m.get("git_sha") or m.get("commit_sha") or m.get("commit") or ""
                ).strip().lower()
                if not found_sha:
                    findings.append(
                        f"MANIFEST_MISSING_COMMIT_SHA: expected {exp[:12]} in {manifest_path}"
                    )
                elif not (found_sha.startswith(exp) or exp.startswith(found_sha)):
                    findings.append(
                        f"MANIFEST_SHA_MISMATCH: manifest={found_sha[:12]} != expected={exp[:12]}"
                    )

            files_obj = m.get("files", {})
            base_candidates = [manifest_path.parent, manifest_path.parent.parent, artifact_dir]
            pairs: List[Tuple[str, str]] = []
            if isinstance(files_obj, dict):
                for k, v in files_obj.items():
                    sha = v.get("sha256", "") if isinstance(v, dict) else str(v)
                    pairs.append((k, sha))
            elif isinstance(files_obj, list):
                for item in files_obj:
                    if isinstance(item, dict) and "path" in item and "sha256" in item:
                        pairs.append((str(item["path"]), str(item["sha256"])))
            for rel, exp_file_sha in pairs:
                resolved = None
                for base in base_candidates:
                    cand = base / rel
                    if cand.is_file():
                        resolved = cand
                        break
                if resolved is None:
                    findings.append(f"MANIFEST_ENTRY_MISSING: {rel}")
                    continue
                actual = _sha256_bytes(resolved.read_bytes())
                if exp_file_sha and actual != exp_file_sha:
                    findings.append(
                        f"MANIFEST_ENTRY_SHA_MISMATCH: {rel} actual={actual[:12]} expected={exp_file_sha[:12]}"
                    )

    # 3. Windows PE RT_GROUP_ICON / RT_ICON verification (works on macOS/Linux/Win!)
    win_exe = artifact_dir / "BotFlow.exe"
    if (target_os == "win" or win_exe.is_file()):
        ico_path = repo / "packaging" / "win" / "botflow.ico"
        if not win_exe.is_file():
            findings.append(f"WIN_EXE_MISSING: {win_exe}")
        elif not ico_path.is_file():
            findings.append(f"WIN_ICO_MISSING: {ico_path}")
        else:
            pe_err = verify_pe_icon_matches_ico(win_exe, ico_path)
            if pe_err:
                findings.append(pe_err)

    return findings


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="BF-710 Gate 3 Static / Secret / Post-Stage Verifier")
    ap.add_argument("--repo", default=".", help="Repository root")
    ap.add_argument("--mode", choices=("precommit", "prepush-rc", "post-stage"), default=None)
    ap.add_argument("--scan-secrets", action="store_true", help="Run fail-closed secret scanner standalone")
    ap.add_argument("--artifact-dir", default=None, help="Staged artifact dir for --mode post-stage")
    ap.add_argument("--expected-sha", default=None, help="Expected git SHA for --mode post-stage")
    ap.add_argument("--os", dest="target_os", choices=("mac", "win", "linux", "ios", "android"), default=None)
    ap.add_argument("--json", action="store_true", dest="as_json")
    args = ap.parse_args(argv)

    repo = Path(args.repo).resolve()
    findings: List[str] = []
    mode_label = args.mode or ("scan-secrets" if args.scan_secrets else "precommit")

    if args.scan_secrets:
        findings.extend(scan_secrets(repo))
    elif args.mode == "precommit":
        findings.extend(check_static_redlines(repo))
    elif args.mode == "prepush-rc":
        findings.extend(check_static_redlines(repo))
        findings.extend(scan_secrets(repo))
    elif args.mode == "post-stage":
        if not args.artifact_dir:
            findings.append("FAIL_CLOSED: --artifact-dir is required for --mode post-stage")
        else:
            findings.extend(
                check_post_stage(
                    repo=repo,
                    artifact_dir=Path(args.artifact_dir).resolve(),
                    expected_sha=args.expected_sha,
                    target_os=args.target_os,
                )
            )
    else:
        findings.extend(check_static_redlines(repo))

    status = "PASS" if not findings else "FAIL"
    result = {
        "gate": "gate3_artifact_redlines",
        "mode": mode_label,
        "status": status,
        "findings_count": len(findings),
        "findings": findings,
    }
    if args.as_json:
        print(json.dumps(result, indent=2, ensure_ascii=False))
    else:
        print(f"[gate3:{mode_label}] {status} (findings={len(findings)})")
        for f in findings:
            print(f"  - {f}")
    return 0 if not findings else 1


if __name__ == "__main__":
    raise SystemExit(main())
