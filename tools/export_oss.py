#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow Open-Source Whitelist Exporter & Compliance Verifier.

Strictly enforces the open-source / internal-docs isolation boundary:
  - Exports ONLY explicitly whitelisted top-level files and directories.
  - Hard-rejects any internal docs (docx/, roster.json, *.internal.*, test/reports/,
    test/real_devices/), secrets/keys (.env*, *.pem except verified public CA bundle,
    *.key, *.p12, *.keystore, *.jks, *.mobileprovision, *.p8, *secret*, SSH private keys).
  - Excludes build/cache artifacts (build/, node_modules/, dist/, .dart_tool/,
    __pycache__/, .DS_Store) from export output and verifies zero presence in output.
  - Performs content-level sensitive scanning (--verify):
      1. Closed-source banned dependency (com.google.mlkit)
      2. Portable forbidden RPC (tool.cu.lease.release) in clients/portable/
      3. Plaintext private key headers (BEGIN ... PRIVATE KEY)
      4. Hardcoded personal/host absolute paths
"""

from __future__ import annotations

import argparse
import fnmatch
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

# =============================================================================
# Strict Export Whitelist
# =============================================================================
WHITELIST_FILES: tuple[str, ...] = (
    "CMakeLists.txt",
    "package.json",
    "pnpm-workspace.yaml",
    "pnpm-lock.yaml",
    "README.md",
    "README.zh-CN.md",
    "LICENSE",
    "NOTICE",
    "TRADEMARKS.md",
    "CONTRIBUTING.md",
    "PRIVACY.md",
    "SECURITY.md",
    ".gitignore",
    ".gitmodules",
    ".clang-format",
    ".gitattributes",
    ".github/workflows/ci.yml",
    ".github/workflows/release.yml",
    "oss/assets/hero.png",
    "oss/assets/showcase.png",
    "third/cua-driver/LICENSE-MIT.txt",
    "third/cua-driver/source-lock.json",
    "third/afar-host/source-lock.json",
    "third/afar-viewer/source-lock.json",
)

WHITELIST_DIRS: tuple[str, ...] = (
    "schema",
    "src",
    "public",
    "packages",
    "clients",
    "packaging",
    "third/miniaudio",
    "third/afar-client",
    "tools",
    "test/unit",
    "test/gates",
    "test/cli",
    "test/e2e_desktop",
    "test/e2e_portable",
)

OPTIONAL_WHITELIST_DIRS: tuple[str, ...] = (
    "test/contracts",
)

# =============================================================================
# Dual-Defense Hard-Reject Blacklist
# =============================================================================
# Any hit inside the whitelisted scope immediately fails the export (exit 1).
BLACKLIST_PATH_PREFIXES: tuple[str, ...] = (
    "docx",
    "test/reports",
    "test/real_devices",
)

BLACKLIST_EXACT_RELPATHS: tuple[str, ...] = ()

BLACKLIST_DIR_NAMES: frozenset[str] = frozenset({
    "docx",
})

ALLOWLIST_PEM_RELPATHS: frozenset[str] = frozenset({
    "packaging/common/cacert.pem",
})

BLACKLIST_FILE_GLOBS: tuple[str, ...] = (
    "roster.json",
    "*.internal.*",
    ".env",
    ".env.*",
    "*.pem",
    "*.key",
    "*.p12",
    "*.keystore",
    "*.jks",
    "*.mobileprovision",
    "*.p8",
    "*secret*",
    "id_" + "rsa*",
    "id_" + "ed25519*",
)

# Build/cache directories & OS junk skipped during tree walk and asserted absent in output.
SKIP_DIR_NAMES: frozenset[str] = frozenset({
    ".git",
    "build",
    "node_modules",
    "dist",
    ".dart_tool",
    "__pycache__",
    ".gradle",
    ".cxx",
    "Pods",
    "oh_modules",
    ".hvigor",
    "staging",
    ".staging",
    ".pytest_cache",
    ".venv",
    "venv",
})

SKIP_FILE_NAMES: frozenset[str] = frozenset({
    ".DS_Store",
    ".flutter-plugins",
    ".flutter-plugins-dependencies",
    "local.properties",
})

SKIP_FILE_SUFFIXES: frozenset[str] = frozenset({
    ".a",
    ".stamp",
    ".so",
    ".dylib",
    ".o",
    ".obj",
})

# Generated platform build artifacts ignored by .gitignore (excluded from OSS export)
SKIP_EXACT_RELPATHS: frozenset[str] = frozenset({
    "clients/portable/ios/Flutter/Generated.xcconfig",
    "clients/portable/ios/Flutter/flutter_export_environment.sh",
    "clients/portable/ios/Flutter/ephemeral",
    "clients/portable/ios/Flutter/ephemeral/flutter_native_integration.env",
    "clients/portable/ios/Frameworks",
})

# =============================================================================
# Content Sensitive Scan Rules (constructed dynamically to avoid self-hits)
# =============================================================================
RULE_GATE_EXEMPT_FILES: frozenset[str] = frozenset({
    "tools/check_arch.py",
    "tools/test_check_arch.py",
    "tools/check_client_reuse.py",
    "tools/test_check_client_reuse.py",
    "tools/export_oss.py",
    "test/gates/test_check_arch.py",
})

BANNED_MLKIT_TOKEN = "com." + "google." + "mlkit"
PORTABLE_FORBIDDEN_RPC = "tool." + "cu.lease.release"

RE_PRIVATE_KEY = re.compile(
    r"-----BEGIN " + r"(?:[A-Z0-9 ]* )?" + r"PRIVATE KEY-----"
)
PUBLIC_CERT_MARKER = "-----BEGIN " + "CERTIFICATE-----"
RE_PERSONAL_PATHS = re.compile(
    r"(?:/Users/[A-Za-z0-9._-]+/|/Volumes/[A-Za-z0-9._-]+/)"
)
RE_APPLE_UDID = re.compile(r"\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{16}\b")
ALLOWED_PLACEHOLDER_UDIDS: frozenset[str] = frozenset({
    "00000000-0000000000000000",
})
RE_LOCAL_EMAIL = re.compile(
    r"\b[A-Za-z0-9._-]+@[A-Za-z0-9.-]+\.(?:local|localhost)\b",
    re.IGNORECASE,
)
ALLOWED_PLACEHOLDER_LOCAL_EMAILS: frozenset[str] = frozenset({
    "test@botflow.local",
    "tester@botflow.local",
    "dev@example.local",
    "test@example.local",
})
RE_WORKFLOW_SECRETS = re.compile(r"\bsecrets\.")
RE_WORKFLOW_PR_TARGET = re.compile(r"\bpull_request_target\b")
RE_WORKFLOW_USES_LINE = re.compile(r"^\s*(?:-\s*)?uses\s*:\s*(.+?)\s*$")
RE_WORKFLOW_ALLOWED_USES = re.compile(
    r"^actions/(?:checkout|upload-artifact|download-artifact)@v\d+$"
)
RE_WORKFLOW_SIGNING_PARAMS = re.compile(
    r"(?:--pfx\b|--thumbprint\b|--notarize\b|\bsigntool\b|\bapksigner\b|\bkeystore\b)",
    re.IGNORECASE,
)
RE_WORKFLOW_SIGN_FLAG = re.compile(r"--sign\b", re.IGNORECASE)
RE_WORKFLOW_CODESIGN = re.compile(r"\bcodesign\b", re.IGNORECASE)
RE_WORKFLOW_CODESIGN_SAFE = re.compile(
    r"\bcodesign\b[^\n]*(?:--verify\b|(?:--sign|-s)\s+-(?:\s|$))",
    re.IGNORECASE,
)
RE_GH_RELEASE_CREATE = re.compile(r"\bgh\s+release\s+create\b")
RE_GH_RELEASE_VIEW_DRAFT = re.compile(r"\bgh\s+release\s+view\b[^\n]*\bisDraft\b")
RE_DRAFT_NOT_TRUE = re.compile(r"!=\s*[\"']?true[\"']?")
RE_EXIT_NONZERO = re.compile(r"\bexit\s+[1-9]\d*\b")
RE_GH_RELEASE_MUTATE = re.compile(r"\bgh\s+release\s+(?:upload|edit)\b")
PRIVATE_TERMS_ENV_VAR = "BOTFLOW_OSS_PRIVATE_TERMS_FILE"
ALLOWED_PLACEHOLDER_PATHS: frozenset[str] = frozenset({
    "/Users/example/",
    "/Users/user/",
    "/Users/me/",
    "/Volumes/Example/",
    "/Volumes/SSD/",
})


def load_private_terms_patterns() -> list[tuple[str, re.Pattern[str]]]:
    """Load optional runtime-only local denylist patterns from env var (never committed)."""
    raw_path = os.environ.get(PRIVATE_TERMS_ENV_VAR, "").strip()
    if not raw_path:
        return []
    fpath = Path(raw_path)
    if not fpath.is_file():
        raise RuntimeError(
            f"[PRIVATE_TERMS_CONFIG] {PRIVATE_TERMS_ENV_VAR} points to missing or non-file path"
        )
    patterns: list[tuple[str, re.Pattern[str]]] = []
    try:
        lines = fpath.read_text(encoding="utf-8", errors="ignore").splitlines()
    except OSError as exc:
        detail = exc.strerror or type(exc).__name__
        raise RuntimeError(
            f"[PRIVATE_TERMS_CONFIG] failed to read {PRIVATE_TERMS_ENV_VAR}: {detail}"
        ) from exc
    for raw_line in lines:
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        try:
            pat = re.compile(line, re.IGNORECASE)
        except re.error:
            pat = re.compile(re.escape(line), re.IGNORECASE)
        patterns.append((line, pat))
    return patterns


def scan_workflow_content(rel: str, text: str) -> list[str]:
    """Enforce closed-whitelist security rules on .github/workflows/*.yml files."""
    findings: list[str] = []
    uncommented: list[tuple[int, str]] = []
    for line_no, raw_line in enumerate(text.splitlines(), start=1):
        code_line = raw_line.split("#", 1)[0]
        uncommented.append((line_no, code_line))
        if RE_WORKFLOW_SECRETS.search(code_line):
            findings.append(
                f"[CONTENT_WORKFLOW_SECRET] {rel}:{line_no}: workflow must not reference secrets.*"
            )
        if RE_WORKFLOW_PR_TARGET.search(code_line):
            findings.append(
                f"[CONTENT_WORKFLOW_PR_TARGET] {rel}:{line_no}: pull_request_target is forbidden"
            )
        m_uses = RE_WORKFLOW_USES_LINE.match(code_line)
        if m_uses:
            target = m_uses.group(1).strip().strip('"').strip("'")
            if not RE_WORKFLOW_ALLOWED_USES.match(target):
                findings.append(
                    f"[CONTENT_WORKFLOW_USES] {rel}:{line_no}: action '{target}' not in closed 3-action allowlist"
                )
        if RE_WORKFLOW_SIGNING_PARAMS.search(code_line):
            findings.append(
                f"[CONTENT_WORKFLOW_SIGNING] {rel}:{line_no}: signing certificate/key parameter forbidden in cloud workflow"
            )
        elif RE_WORKFLOW_CODESIGN.search(code_line):
            if not RE_WORKFLOW_CODESIGN_SAFE.search(code_line):
                findings.append(
                    f"[CONTENT_WORKFLOW_SIGNING] {rel}:{line_no}: non-adhoc codesign invocation forbidden in cloud workflow"
                )
        elif RE_WORKFLOW_SIGN_FLAG.search(code_line):
            findings.append(
                f"[CONTENT_WORKFLOW_SIGNING] {rel}:{line_no}: --sign flag forbidden in cloud workflow"
            )

    if Path(rel).name == "release.yml":
        has_create_draft = False
        for idx, (_ln, line) in enumerate(uncommented):
            if RE_GH_RELEASE_CREATE.search(line):
                cmd_parts = [line]
                cur = idx
                while cmd_parts[-1].rstrip().endswith("\\") and cur + 1 < len(uncommented):
                    cur += 1
                    cmd_parts.append(uncommented[cur][1])
                if "--draft" in " ".join(cmd_parts):
                    has_create_draft = True
                    break
        if not has_create_draft:
            findings.append(
                f"[CONTENT_WORKFLOW_RELEASE_DRAFT] {rel}: release.yml must run uncommented 'gh release create ... --draft'"
            )

        first_mutate: int | None = None
        for idx, (_ln, line) in enumerate(uncommented):
            if RE_GH_RELEASE_MUTATE.search(line):
                first_mutate = idx
                break

        view_idx: int | None = None
        cmp_idx: int | None = None
        exit_idx: int | None = None
        for idx, (_ln, line) in enumerate(uncommented):
            if view_idx is None and RE_GH_RELEASE_VIEW_DRAFT.search(line):
                view_idx = idx
            if view_idx is not None and cmp_idx is None and RE_DRAFT_NOT_TRUE.search(line):
                cmp_idx = idx
            if cmp_idx is not None and exit_idx is None and RE_EXIT_NONZERO.search(line):
                exit_idx = idx
                break

        guard_operative = (
            view_idx is not None
            and cmp_idx is not None
            and exit_idx is not None
            and (first_mutate is None or exit_idx < first_mutate)
        )
        if not guard_operative:
            findings.append(
                f"[CONTENT_WORKFLOW_RELEASE_DRAFT] {rel}: release.yml must enforce operative 'gh release view ... isDraft' != true -> exit 1 guard before gh release upload/edit"
            )
    return findings

RE_C_BLOCK_COMMENT = re.compile(r"/\*.*?\*/", re.DOTALL)
RE_LINE_COMMENT = re.compile(r"//[^\n]*")

TEXT_EXTENSIONS: frozenset[str] = frozenset({
    ".c", ".h", ".cc", ".cpp", ".hpp", ".m", ".mm", ".s", ".S",
    ".py", ".sh", ".bash", ".zsh", ".ps1", ".bat", ".cmd",
    ".js", ".jsx", ".ts", ".tsx", ".mjs", ".cjs", ".json", ".jsonc",
    ".dart", ".go", ".mod", ".sum", ".work",
    ".md", ".txt", ".rst", ".yml", ".yaml", ".toml", ".ini", ".cfg",
    ".cmake", ".xml", ".html", ".htm", ".css", ".scss", ".svg",
    ".gradle", ".kts", ".plist", ".entitlements", ".xcconfig", ".pbxproj",
    ".properties", ".pro", ".iss", ".nsi", ".desktop", ".service", ".spec",
    ".sql", ".proto", ".gitignore", ".gitmodules", ".gitattributes",
    ".clang-format", ".clang-tidy", ".editorconfig",
})

TEXT_FILENAMES: frozenset[str] = frozenset({
    "CMakeLists.txt",
    "Makefile",
    "Dockerfile",
    "LICENSE",
    "NOTICE",
    "README",
    "Podfile",
})


BINARY_EXTENSIONS: frozenset[str] = frozenset({
    ".png", ".jpg", ".jpeg", ".webp", ".gif", ".ico", ".icns",
    ".pdf", ".zip", ".gz", ".tar", ".dmg", ".apk", ".ipa",
})


def is_text_candidate(path: Path) -> bool:
    """Return True if path should be scanned as UTF-8/ASCII text."""
    if path.suffix.lower() in BINARY_EXTENSIONS:
        return False
    if path.name in TEXT_FILENAMES:
        return True
    if path.suffix.lower() in TEXT_EXTENSIONS:
        return True
    try:
        with path.open("rb") as fh:
            sample = fh.read(4096)
        return b"\x00" not in sample
    except OSError:
        return False


def match_blacklist_relpath(rel_posix: str) -> str | None:
    """Return a reason string if rel_posix hits any hard-reject blacklist rule."""
    parts = rel_posix.split("/")
    for prefix in BLACKLIST_PATH_PREFIXES:
        if rel_posix == prefix or rel_posix.startswith(prefix + "/"):
            return f"blacklisted path prefix '{prefix}'"
    if rel_posix in BLACKLIST_EXACT_RELPATHS:
        return f"blacklisted binary/path '{rel_posix}'"
    for part in parts[:-1]:
        if part in BLACKLIST_DIR_NAMES:
            return f"blacklisted directory segment '{part}'"
    fname = parts[-1]
    fname_lower = fname.lower()
    if fname in BLACKLIST_DIR_NAMES:
        return f"blacklisted directory/file name '{fname}'"
    for pattern in BLACKLIST_FILE_GLOBS:
        if pattern == "*.pem" and rel_posix in ALLOWLIST_PEM_RELPATHS:
            continue
        if fnmatch.fnmatch(fname_lower, pattern.lower()):
            return f"blacklisted filename pattern '{pattern}'"
    return None


def is_whitelisted_relpath(rel_posix: str) -> bool:
    """Verify a relative POSIX path is strictly covered by the export whitelist."""
    if rel_posix in WHITELIST_FILES:
        return True
    for d in (*WHITELIST_DIRS, *OPTIONAL_WHITELIST_DIRS):
        if rel_posix == d or rel_posix.startswith(d + "/"):
            return True
    return False


def parse_gitmodules_paths(repo_root: Path) -> frozenset[str]:
    """Parse submodule paths declared in .gitmodules (POSIX relative paths)."""
    gm = repo_root / ".gitmodules"
    if not gm.is_file():
        return frozenset()
    paths: set[str] = set()
    try:
        text = gm.read_text(encoding="utf-8", errors="ignore")
    except OSError:
        return frozenset()
    for line in text.splitlines():
        m = re.match(r"^\s*path\s*=\s*(.+?)\s*$", line)
        if m:
            raw = m.group(1).strip().strip('"').strip("'").replace("\\", "/").strip("/")
            if raw:
                paths.add(raw)
    return frozenset(paths)


def collect_whitelist(
    repo_root: Path,
) -> tuple[list[str], list[str], list[str], list[str]]:
    """
    Collect whitelisted files and empty placeholder dirs from repo_root.

    External upstream submodules declared in .gitmodules are exported strictly
    as empty placeholder directories regardless of whether they are initialized
    locally, so third-party upstream test fixtures are never mixed into first-
    party source verification.

    Returns:
      (files, empty_dirs, skipped_junk, violations)
    """
    files: list[str] = []
    empty_dirs: list[str] = []
    skipped_junk: list[str] = []
    violations: list[str] = []
    submodule_paths = parse_gitmodules_paths(repo_root)

    for rel in WHITELIST_FILES:
        p = repo_root / rel
        if os.path.islink(p):
            violations.append(f"[SYMLINK_REJECTED] {rel}: symlink not allowed in open-source export")
            continue
        if not p.is_file():
            violations.append(f"[WHITELIST_MISSING] required root file missing: {rel}")
            continue
        reason = match_blacklist_relpath(rel)
        if reason:
            violations.append(f"[BLACKLIST_HIT] {rel}: {reason}")
            continue
        files.append(rel)

    active_dirs = list(WHITELIST_DIRS)
    for opt_dir in OPTIONAL_WHITELIST_DIRS:
        if (repo_root / opt_dir).exists():
            active_dirs.append(opt_dir)

    for rel_dir in active_dirs:
        base_dir = repo_root / rel_dir
        if os.path.islink(base_dir):
            violations.append(f"[SYMLINK_REJECTED] {rel_dir}/: symlink not allowed in open-source export")
            continue
        if not base_dir.is_dir():
            violations.append(f"[WHITELIST_MISSING] required directory missing: {rel_dir}/")
            continue

        dir_reason = match_blacklist_relpath(rel_dir)
        if dir_reason:
            violations.append(f"[BLACKLIST_HIT] {rel_dir}/: {dir_reason}")
            continue

        if rel_dir in submodule_paths:
            empty_dirs.append(rel_dir)
            continue

        for cur_root, dirnames, filenames in os.walk(base_dir, followlinks=False):
            cur_path = Path(cur_root)
            cur_rel = cur_path.relative_to(repo_root).as_posix()

            # Partition subdirectories: junk -> skip; symlink -> reject; submodule -> placeholder; blacklist -> reject
            kept_dirs: list[str] = []
            for dname in sorted(dirnames):
                child_rel = f"{cur_rel}/{dname}"
                child_path = cur_path / dname
                if dname in SKIP_DIR_NAMES or child_rel in SKIP_EXACT_RELPATHS:
                    skipped_junk.append(child_rel + "/")
                    continue
                if os.path.islink(child_path):
                    violations.append(
                        f"[SYMLINK_REJECTED] {child_rel}/: symlink directory not allowed in open-source export"
                    )
                    continue
                if child_rel in submodule_paths:
                    empty_dirs.append(child_rel)
                    continue
                breason = match_blacklist_relpath(child_rel)
                if breason:
                    violations.append(f"[BLACKLIST_HIT] {child_rel}/: {breason}")
                    continue
                kept_dirs.append(dname)
            dirnames[:] = kept_dirs

            kept_files = 0
            for fname in sorted(filenames):
                child_rel = f"{cur_rel}/{fname}"
                child_path = cur_path / fname
                if (
                    fname in SKIP_FILE_NAMES
                    or child_rel in SKIP_EXACT_RELPATHS
                    or child_path.suffix.lower() in SKIP_FILE_SUFFIXES
                ):
                    skipped_junk.append(child_rel)
                    continue
                if os.path.islink(child_path):
                    violations.append(
                        f"[SYMLINK_REJECTED] {child_rel}: symlink file not allowed in open-source export"
                    )
                    continue
                breason = match_blacklist_relpath(child_rel)
                if breason:
                    violations.append(f"[BLACKLIST_HIT] {child_rel}: {breason}")
                    continue
                files.append(child_rel)
                kept_files += 1

            # Preserve empty placeholder directories (e.g. uninitialized git submodules)
            if not kept_dirs and kept_files == 0:
                empty_dirs.append(cur_rel)

    files.sort()
    empty_dirs = sorted(set(empty_dirs))
    skipped_junk.sort()
    return files, empty_dirs, skipped_junk, violations


def strip_code_comments(text: str) -> str:
    """Strip C/Dart/JS style /* ... */ and // comments for code-only token checks."""
    no_block = RE_C_BLOCK_COMMENT.sub("", text)
    return RE_LINE_COMMENT.sub("", no_block)


def scan_content(base_root: Path, rel_files: list[str]) -> tuple[int, list[str]]:
    """Scan all text files under rel_files for sensitive/forbidden content."""
    scanned = 0
    violations: list[str] = []
    try:
        private_patterns = load_private_terms_patterns()
    except RuntimeError as exc:
        return 0, [str(exc)]

    for rel in rel_files:
        fpath = base_root / rel
        if not fpath.is_file() or not is_text_candidate(fpath):
            continue
        scanned += 1
        try:
            text = fpath.read_text(encoding="utf-8", errors="ignore")
        except OSError as exc:
            violations.append(f"[READ_ERROR] {rel}: {exc}")
            continue

        # 1) Banned closed-source dependency (com.google.mlkit)
        if rel not in RULE_GATE_EXEMPT_FILES:
            if BANNED_MLKIT_TOKEN in text.lower():
                violations.append(
                    f"[CONTENT_BANNED_DEP] {rel}: contains forbidden dependency '{BANNED_MLKIT_TOKEN}'"
                )

        # 2) Mobile/portable client forbidden RPC (tool.cu.lease.release)
        if rel.startswith(("clients/portable/", "clients/mobile_shells/")):
            is_mobile_test = any(
                seg in ("test", "tests", "__tests__", "androidTest", "RunnerTests", "ohosTest")
                for seg in rel.split("/")[:-1]
            )
            if not is_mobile_test:
                code_only = strip_code_comments(text)
                if PORTABLE_FORBIDDEN_RPC in code_only:
                    violations.append(
                        f"[CONTENT_AUD15] {rel}: mobile/portable client references '{PORTABLE_FORBIDDEN_RPC}'"
                    )

        # 3) Plaintext private key material & verified public CA bundle assertion
        if rel in ALLOWLIST_PEM_RELPATHS:
            m_pem_key = RE_PRIVATE_KEY.search(text)
            if m_pem_key:
                line_no = text.count("\n", 0, m_pem_key.start()) + 1
                violations.append(
                    f"[CONTENT_PRIVATE_KEY] {rel}:{line_no}: private key forbidden in allowlisted CA bundle"
                )
            if PUBLIC_CERT_MARKER not in text:
                violations.append(
                    f"[CONTENT_INVALID_CA_BUNDLE] {rel}: missing required public certificate header"
                )
        elif rel not in RULE_GATE_EXEMPT_FILES:
            m_key = RE_PRIVATE_KEY.search(text)
            if m_key:
                line_no = text.count("\n", 0, m_key.start()) + 1
                violations.append(
                    f"[CONTENT_PRIVATE_KEY] {rel}:{line_no}: plaintext private key header detected"
                )

        # 4) Hardcoded personal/host absolute paths (generic pattern, placeholder allowlist only)
        for m_path in RE_PERSONAL_PATHS.finditer(text):
            matched = m_path.group(0)
            if matched in ALLOWED_PLACEHOLDER_PATHS:
                continue
            line_no = text.count("\n", 0, m_path.start()) + 1
            violations.append(
                f"[CONTENT_HOST_PATH] {rel}:{line_no}: hardcoded local path '{matched}' detected"
            )
            break

        # 5) Generic privacy guards (24-char Apple UDID, .local/.localhost emails, optional runtime denylist)
        if rel not in RULE_GATE_EXEMPT_FILES:
            for m_udid in RE_APPLE_UDID.finditer(text):
                if m_udid.group(0).lower() in ALLOWED_PLACEHOLDER_UDIDS:
                    continue
                line_no = text.count("\n", 0, m_udid.start()) + 1
                violations.append(
                    f"[CONTENT_PRIVACY_UDID] {rel}:{line_no}: hardware UDID detected"
                )
                break
            for m_email in RE_LOCAL_EMAIL.finditer(text):
                if m_email.group(0).lower() in ALLOWED_PLACEHOLDER_LOCAL_EMAILS:
                    continue
                line_no = text.count("\n", 0, m_email.start()) + 1
                violations.append(
                    f"[CONTENT_PRIVACY_LOCAL_EMAIL] {rel}:{line_no}: local/internal email detected"
                )
                break
            for _raw_term, pat in private_patterns:
                m_priv = pat.search(text)
                if m_priv:
                    line_no = text.count("\n", 0, m_priv.start()) + 1
                    violations.append(
                        f"[CONTENT_PRIVACY_GUARD] {rel}:{line_no}: matched local private denylist term"
                    )
                    break

        # 6) Closed-whitelist security checks on .github/workflows/*.yml
        if rel.startswith(".github/workflows/") and (
            rel.endswith(".yml") or rel.endswith(".yaml")
        ):
            violations.extend(scan_workflow_content(rel, text))

    return scanned, violations


def verify_export_tree(out_dir: Path) -> tuple[int, int, list[str]]:
    """Independently walk exported out_dir and verify zero docx/blacklist/junk/content leaks."""
    violations: list[str] = []
    exported_files: list[str] = []

    if (out_dir / "docx").exists():
        violations.append("[OUT_VERIFY] docx/ exists in exported directory!")

    for cur_root, dirnames, filenames in os.walk(out_dir, followlinks=False):
        cur_path = Path(cur_root)
        cur_rel = "" if cur_path == out_dir else cur_path.relative_to(out_dir).as_posix()

        for dname in sorted(dirnames):
            drel = dname if not cur_rel else f"{cur_rel}/{dname}"
            if os.path.islink(cur_path / dname):
                violations.append(f"[SYMLINK_REJECTED] symlink directory leaked into output: {drel}/")
            if dname in SKIP_DIR_NAMES:
                violations.append(f"[OUT_JUNK] build/cache dir leaked into output: {drel}/")
            breason = match_blacklist_relpath(drel)
            if breason:
                violations.append(f"[OUT_BLACKLIST] {drel}/: {breason}")

        for fname in sorted(filenames):
            frel = fname if not cur_rel else f"{cur_rel}/{fname}"
            if os.path.islink(cur_path / fname):
                violations.append(f"[SYMLINK_REJECTED] symlink file leaked into output: {frel}")
            if fname in SKIP_FILE_NAMES:
                violations.append(f"[OUT_JUNK] junk file leaked into output: {frel}")
            breason = match_blacklist_relpath(frel)
            if breason:
                violations.append(f"[OUT_BLACKLIST] {frel}: {breason}")
            if not is_whitelisted_relpath(frel):
                violations.append(f"[OUT_NON_WHITELIST] unexpected file in output: {frel}")
            exported_files.append(frel)

    docx_hits = sum(
        1 for f in exported_files if f == "docx" or f.startswith("docx/") or "/docx/" in f
    )
    if docx_hits != 0:
        violations.append(f"[OUT_VERIFY] docx hits in exported files = {docx_hits} (must be 0)")

    scanned, content_violations = scan_content(out_dir, exported_files)
    violations.extend(content_violations)
    return len(exported_files), scanned, violations


def copy_export(repo_root: Path, out_dir: Path, rel_files: list[str], empty_dirs: list[str]) -> None:
    """Copy whitelisted files and empty placeholder dirs cleanly into out_dir."""
    repo_resolved = repo_root.resolve()
    out_resolved = out_dir.resolve()
    if out_resolved == repo_resolved or out_resolved in repo_resolved.parents:
        raise ValueError(f"refusing to export into repo root or ancestor: {out_resolved}")
    if repo_resolved in out_resolved.parents:
        raise ValueError(f"refusing to export inside source repository: {out_resolved}")

    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    for drel in empty_dirs:
        (out_dir / drel).mkdir(parents=True, exist_ok=True)

    for rel in rel_files:
        src = repo_root / rel
        if os.path.islink(src):
            raise ValueError(f"[SYMLINK_REJECTED] refusing to dereference symlink: {rel}")
        dst = out_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="BotFlow open-source whitelist exporter and compliance verifier"
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="Path to BotFlow repository root (default: auto-detected)",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Do not write to disk; collect whitelist manifest and verify only",
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=None,
        help="Target directory to copy clean open-source files into",
    )
    parser.add_argument(
        "--verify",
        action="store_true",
        help="Assert docx/ == 0, blacklist == 0, and run full sensitive content scan",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        dest="json_output",
        help="Emit summary in JSON format",
    )
    parser.add_argument(
        "--allow-main-promote",
        action="store_true",
        help="Explicitly allow exporting into a target git repo checked out on 'main' (formal release promotion only)",
    )
    return parser.parse_args(argv)


def _detect_git_branch(target_dir: Path) -> str | None:
    probe = target_dir.resolve()
    while not probe.exists() and probe != probe.parent:
        probe = probe.parent
    if not probe.is_dir():
        return None
    try:
        res = subprocess.run(
            ["git", "-C", str(probe), "symbolic-ref", "--short", "HEAD"],
            capture_output=True,
            text=True,
            timeout=5,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    if res.returncode != 0:
        return None
    branch = res.stdout.strip()
    return branch or None


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.dry_run and args.out_dir is not None:
        print("[export_oss] ERROR: --dry-run and --out-dir are mutually exclusive", file=sys.stderr)
        return 2
    if not args.dry_run and args.out_dir is None and not args.verify:
        print(
            "[export_oss] ERROR: specify --dry-run --verify or --out-dir <dir> [--verify]",
            file=sys.stderr,
        )
        return 2
    if args.out_dir is not None and not args.allow_main_promote:
        target_branch = _detect_git_branch(args.out_dir)
        if target_branch == "main":
            print(
                "[export_oss] ERROR: refusing to export directly into git repo checked out on 'main' "
                "(sync public OSS mirror on 'trunk' first, then promote 'trunk' -> 'main' only on approved formal release; "
                "pass --allow-main-promote only with explicit release approval)",
                file=sys.stderr,
            )
            return 2

    repo_root = args.repo_root.resolve()
    files, empty_dirs, skipped_junk, violations = collect_whitelist(repo_root)

    docx_hits = sum(
        1 for f in files if f == "docx" or f.startswith("docx/") or "/docx/" in f
    )
    if docx_hits != 0:
        violations.append(f"[DOCX_LEAK] docx hits in manifest = {docx_hits} (must be 0)")

    scanned_files = 0
    if args.verify:
        scanned_files, content_violations = scan_content(repo_root, files)
        violations.extend(content_violations)

    out_verified_files = 0
    out_verified_scanned = 0
    if args.out_dir is not None and not violations:
        try:
            copy_export(repo_root, args.out_dir, files, empty_dirs)
        except (OSError, ValueError) as exc:
            violations.append(f"[EXPORT_ERROR] {exc}")
        else:
            if args.verify:
                out_verified_files, out_verified_scanned, out_violations = verify_export_tree(
                    args.out_dir
                )
                violations.extend(out_violations)

    mode = "dry-run" if args.dry_run else ("export" if args.out_dir is not None else "verify")
    summary: dict[str, Any] = {
        "status": "PASS" if not violations else "FAIL",
        "mode": mode,
        "repo_root": repo_root.name,
        "whitelist_files_count": len(files),
        "placeholder_dirs_count": len(empty_dirs),
        "skipped_build_junk_count": len(skipped_junk),
        "docx_hits": docx_hits,
        "content_scanned_files": scanned_files,
        "violations_count": len(violations),
        "violations": violations,
    }
    if args.out_dir is not None:
        summary["out_dir"] = str(args.out_dir)
        summary["out_verified_files"] = out_verified_files
        summary["out_verified_scanned"] = out_verified_scanned

    if args.json_output:
        print(json.dumps(summary, ensure_ascii=False, indent=2))
    else:
        print(
            f"[export_oss] {summary['status']} mode={mode} "
            f"files={len(files)} placeholder_dirs={len(empty_dirs)} "
            f"skipped_junk={len(skipped_junk)} docx_hits={docx_hits} "
            f"scanned={scanned_files} violations={len(violations)}"
        )
        if args.out_dir is not None and args.verify and not violations:
            print(
                f"[export_oss] out-dir verified: {args.out_dir} "
                f"(files={out_verified_files}, scanned={out_verified_scanned}, docx_exists=False)"
            )
        for v in violations:
            print(f"  - {v}", file=sys.stderr)

    return 0 if not violations else 1


if __name__ == "__main__":
    sys.exit(main())
