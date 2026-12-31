#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow DAO-148 3-Tier Branch <-> 3-Tier Version Label SSOT & Fail-Closed Guard.

Implements shi-code-team-release.md §6 (DAO-148 / G1228-201305):
  - proj/* (and feature/fix/dev/batch/hotfix/detached fallback):
      * Default label: <base>-dev  (or <short7> with --short-sha / BOTFLOW_DEV_LABEL_STYLE=sha)
      * Allowed explicit labels: exact <base>-dev OR exact 7-char lowercase hex == HEAD short7
      * FORBIDS rc/-rc/rc.N, bare vX.Y.Z / X.Y.Z, --mode rc|release, clutter suffixes, semver != <base>
      * FORBIDS source semver edits vs HEAD
  - trunk (exact trunk / refs/heads/trunk / origin/trunk OR intranet trunk RC refs rc/* / feat/bf-*-rc*):
      * Default label: v<base>-rc.<rc_num> (default rc_num=1)
      * Allowed explicit labels: ^v<X>.<Y>.<Z>-rc.[1-9][0-9]*$ with X.Y.Z == <base>
      * FORBIDS -dev, short7, bare vX.Y.Z / X.Y.Z, rc.0, rc1 (no dot), --mode dev|release, clutter, semver != <base>
      * FORBIDS source semver edits vs HEAD
  - main (exact main / refs/heads/main / origin/main):
      * Default label: v<base>
      * Allowed explicit labels: ^v<X>.<Y>.<Z>$ (or bare <base>, normalized to v<base>) with X.Y.Z == <base>
      * FORBIDS -dev, -rc.N, short7, --mode dev|rc, clutter, semver != <base>
      * ONLY window allowed to bump tracked source semver files

Stdlib-only Python 3; never mutates repository files.
"""

from __future__ import annotations

import argparse
import json
import os
import plistlib
import re
import shlex
import subprocess
import sys
from pathlib import Path
from typing import Any

DEFAULT_FALLBACK_SEMVER = "3.1.0"
SEMVER_RE = re.compile(r"^\d+\.\d+\.\d+$")
SHORT7_RE = re.compile(r"^[0-9a-f]{7}$")
CMAKE_PROJECT_VER_RE = re.compile(
    r"project\s*\([^)]*\bVERSION\s+(\d+\.\d+\.\d+)\b",
    re.DOTALL | re.IGNORECASE,
)
PUBSPEC_VER_RE = re.compile(r"^\s*version\s*:\s*([^\s+#]+)", re.MULTILINE)
ANDROID_GRADLE_VER_RE = re.compile(r'\bversionName\s*=\s*"([^"]+)"')
PBXPROJ_MARKETING_VER_RE = re.compile(r"\bMARKETING_VERSION\s*=\s*([^;\s]+)\s*;")
HARMONY_APP_VER_RE = re.compile(r'"versionName"\s*:\s*"([^"]+)"')
INFO_PLIST_VER_RE = re.compile(
    r"<key>\s*CFBundleShortVersionString\s*</key>\s*<string>\s*([^<]+?)\s*</string>",
    re.DOTALL,
)
NSIS_APP_VER_RE = re.compile(r'^\s*!define\s+APP_VERSION\s+"([^"]+)"', re.MULTILINE)
TRUNK_RC_BRANCH_RE = re.compile(r"^(?:rc/.+|feat/bf-[^/\s]*-rc[^/\s]*)$")

TRACKED_SEMVER_FILES: tuple[str, ...] = (
    "CMakeLists.txt",
    "package.json",
    "packages/ui/package.json",
    "clients/desktop/shell/package.json",
    "mobile/pubspec.yaml",
    "VERSION",
    "clients/mobile_shells/android/app/build.gradle.kts",
    "clients/mobile_shells/ios/BotFlowTablet.xcodeproj/project.pbxproj",
    "clients/mobile_shells/harmonyos/AppScope/app.json5",
    "packaging/mac/Info.plist",
    "packaging/win/installer.nsi",
)

CLUTTER_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("build metadata '+'", re.compile(r"\+")),
    ("whitespace", re.compile(r"\s")),
    ("underscore '_'", re.compile(r"_")),
    ("'dirty' suffix", re.compile(r"(?:^|[-.+])dirty(?:$|[-.+])", re.IGNORECASE)),
    ("prerelease alpha/beta/pre/snapshot/nightly/canary", re.compile(r"(?:^|[-.])(alpha|beta|pre|snapshot|nightly|canary)(?:$|[-.\d])", re.IGNORECASE)),
    ("dotted '.dev' suffix", re.compile(r"\.dev(?:$|[-.\d])", re.IGNORECASE)),
    ("multi-segment '-dev.' or '-dev-' suffix", re.compile(r"-dev[.-]", re.IGNORECASE)),
    ("chained '-rc' + '-dev' suffix", re.compile(r"-rc.*-dev|-dev.*-rc", re.IGNORECASE)),
)

TIER_DEFAULT_MODE: dict[str, str] = {
    "proj": "dev",
    "trunk": "rc",
    "main": "release",
}


class Dao148Error(ValueError):
    """Fail-closed DAO-148 branch/version label policy violation."""


def _fail(msg: str) -> None:
    raise Dao148Error(f"[DAO-148] {msg}")


def _run_git(repo_root: Path, args: list[str]) -> tuple[int, str]:
    try:
        proc = subprocess.run(
            ["git", "-C", str(repo_root), *args],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=10,
        )
        return proc.returncode, (proc.stdout or "").strip()
    except (OSError, subprocess.SubprocessError):
        return 1, ""


def _extract_semver_from_text(rel_path: str, text: str) -> str:
    norm = rel_path.replace("\\", "/")
    if norm == "CMakeLists.txt":
        m = CMAKE_PROJECT_VER_RE.search(text)
        return m.group(1) if m else ""
    if norm.endswith("package.json"):
        try:
            data = json.loads(text)
        except json.JSONDecodeError:
            return ""
        ver = str(data.get("version", "")).strip()
        return ver if SEMVER_RE.fullmatch(ver) else ""
    if norm == "mobile/pubspec.yaml":
        m = PUBSPEC_VER_RE.search(text)
        if not m:
            return ""
        raw_ver = m.group(1).strip().strip("\"'")
        core_ver = raw_ver.split("+", 1)[0].strip()
        return core_ver if SEMVER_RE.fullmatch(core_ver) else ""
    if norm == "VERSION":
        for line in text.splitlines():
            cand = line.strip()
            if cand and not cand.startswith("#"):
                return cand if SEMVER_RE.fullmatch(cand) else ""
        return ""
    if norm == "clients/mobile_shells/android/app/build.gradle.kts":
        m = ANDROID_GRADLE_VER_RE.search(text)
        return m.group(1).strip() if m else ""
    if norm == "clients/mobile_shells/ios/BotFlowTablet.xcodeproj/project.pbxproj":
        matches = [v.strip().strip("\"'") for v in PBXPROJ_MARKETING_VER_RE.findall(text) if v.strip()]
        if not matches:
            return ""
        if len(set(matches)) == 1:
            return matches[0]
        return ",".join(matches)
    if norm == "clients/mobile_shells/harmonyos/AppScope/app.json5":
        m = HARMONY_APP_VER_RE.search(text)
        return m.group(1).strip() if m else ""
    if norm == "packaging/mac/Info.plist":
        try:
            data = plistlib.loads(text.encode("utf-8"))
            if isinstance(data, dict) and data.get("CFBundleShortVersionString") is not None:
                return str(data["CFBundleShortVersionString"]).strip()
        except Exception:  # noqa: BLE001
            pass
        m = INFO_PLIST_VER_RE.search(text)
        return m.group(1).strip() if m else ""
    if norm == "packaging/win/installer.nsi":
        m = NSIS_APP_VER_RE.search(text)
        return m.group(1).strip() if m else ""
    return ""


def read_source_semver(repo_root: Path) -> str:
    """Read authoritative frozen semver X.Y.Z without mutating any repository file."""
    root = Path(repo_root).resolve()
    for rel in ("CMakeLists.txt", "package.json", "VERSION"):
        fp = root / rel
        if not fp.is_file():
            continue
        try:
            text = fp.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        ver = _extract_semver_from_text(rel, text)
        if ver:
            return ver
    return DEFAULT_FALLBACK_SEMVER


def _normalize_ref_name(raw: str) -> str:
    s = raw.strip()
    for prefix in ("refs/heads/", "refs/remotes/origin/", "origin/"):
        if s.startswith(prefix):
            return s[len(prefix):]
    return s


def resolve_branch_tier(
    repo_root: Path,
    branch_hint: str = "",
    ref_hint: str = "",
) -> tuple[str, str]:
    """Resolve (branch_tier, branch_ref) where branch_tier in {'main', 'trunk', 'proj'}."""
    root = Path(repo_root).resolve()
    raw_ref = (ref_hint or "").strip() or (branch_hint or "").strip()
    if not raw_ref:
        rc_sym, sym_out = _run_git(root, ["symbolic-ref", "-q", "HEAD"])
        if rc_sym == 0 and sym_out:
            raw_ref = _normalize_ref_name(sym_out)
        else:
            rc_ab, ab_out = _run_git(root, ["rev-parse", "--abbrev-ref", "HEAD"])
            raw_ref = ab_out if (rc_ab == 0 and ab_out) else "HEAD"

    norm = _normalize_ref_name(raw_ref)
    if norm == "main":
        return "main", raw_ref
    if norm == "trunk" or TRUNK_RC_BRANCH_RE.fullmatch(norm):
        return "trunk", raw_ref
    return "proj", raw_ref


def resolve_head_short7(repo_root: Path) -> str:
    """Return 7-char lowercase hex commit SHA for HEAD (or empty string if unavailable)."""
    root = Path(repo_root).resolve()
    rc, out = _run_git(root, ["rev-parse", "--short=7", "HEAD"])
    if rc != 0 or not out:
        return ""
    cand = out.splitlines()[0].strip().lower()
    if len(cand) >= 7:
        cand = cand[:7]
    return cand if SHORT7_RE.fullmatch(cand) else ""


def _validate_no_clutter(label: str) -> None:
    for desc, pat in CLUTTER_PATTERNS:
        if pat.search(label):
            _fail(f"cluttered/multi-suffix label '{label}' forbidden ({desc}); use exact DAO-148 tier format")
    if label.count("-") > 1:
        _fail(f"multi-hyphen label '{label}' forbidden; use exact DAO-148 tier format")


def check_no_semver_bump(repo_root: Path, tier: str) -> list[str]:
    """When tier != 'main', fail closed if any tracked source semver file changed vs HEAD."""
    if tier == "main":
        return []
    root = Path(repo_root).resolve()
    rc_head, _ = _run_git(root, ["rev-parse", "--verify", "HEAD^{commit}"])
    if rc_head != 0:
        return []

    changed: set[str] = set()
    for diff_args in (
        ["diff", "--name-only", "HEAD", "--", *TRACKED_SEMVER_FILES],
        ["diff", "--cached", "--name-only", "HEAD", "--", *TRACKED_SEMVER_FILES],
    ):
        rc_d, out_d = _run_git(root, diff_args)
        if rc_d == 0 and out_d:
            for line in out_d.splitlines():
                rel = line.strip().replace("\\", "/")
                if rel:
                    changed.add(rel)

    violations: list[str] = []
    for rel in sorted(changed):
        rc_h, head_txt = _run_git(root, ["show", f"HEAD:{rel}"])
        if rc_h != 0:
            continue
        head_ver = _extract_semver_from_text(rel, head_txt)
        if not head_ver:
            continue

        rc_idx, idx_txt = _run_git(root, ["show", f":{rel}"])
        idx_ver = _extract_semver_from_text(rel, idx_txt) if rc_idx == 0 else ""

        wt_fp = root / rel
        wt_ver = ""
        if wt_fp.is_file():
            try:
                wt_ver = _extract_semver_from_text(rel, wt_fp.read_text(encoding="utf-8", errors="replace"))
            except OSError:
                wt_ver = ""

        if rc_idx == 0 and idx_ver != head_ver:
            violations.append(
                f"{rel}: staged source semver changed ({head_ver} -> {idx_ver or '<removed>'}) on tier '{tier}' (only 'main' may bump source semver)"
            )
        elif wt_fp.is_file() and wt_ver != head_ver:
            violations.append(
                f"{rel}: unstaged source semver changed ({head_ver} -> {wt_ver or '<removed>'}) on tier '{tier}' (only 'main' may bump source semver)"
            )
    return violations


def resolve_version_label(
    repo_root: Path,
    *,
    branch_hint: str = "",
    ref_hint: str = "",
    mode: str = "",
    explicit_label: str = "",
    base_version_arg: str = "",
    rc_num: int = 1,
    short_sha: bool = False,
    check_semver_bump: bool = False,
) -> dict[str, Any]:
    """Resolve and validate DAO-148 version label, mode, tier, and source-semver freeze guard."""
    root = Path(repo_root).resolve()
    base_version = read_source_semver(root)
    tier, branch_ref = resolve_branch_tier(root, branch_hint=branch_hint, ref_hint=ref_hint)
    head_short7 = resolve_head_short7(root)

    # Handle caller --version <arg> cleanly: exact base_version is allowed as frozen semver;
    # any non-base value is validated strictly as an explicit label (unless --label already set).
    label_in = (explicit_label or "").strip()
    bv_arg = (base_version_arg or "").strip()
    if bv_arg:
        if bv_arg != base_version:
            if label_in:
                _fail(
                    f"--version '{bv_arg}' disagrees with frozen source semver '{base_version}' "
                    f"(use frozen '{base_version}' and pass tier label via --package-label)"
                )
            label_in = bv_arg

    # Validate --mode against tier
    mode_norm = (mode or "").strip().lower()
    expected_mode = TIER_DEFAULT_MODE[tier]
    if mode_norm in ("", "auto"):
        resolved_mode = expected_mode
    elif mode_norm not in ("dev", "rc", "release"):
        _fail(f"invalid --mode '{mode}'; expected auto|dev|rc|release")
    elif mode_norm != expected_mode:
        _fail(
            f"--mode '{mode_norm}' is forbidden on tier '{tier}' (branch '{branch_ref}'); "
            f"only '--mode {expected_mode}' is allowed on '{tier}'"
        )
    else:
        resolved_mode = mode_norm

    # Validate rc_num
    if not isinstance(rc_num, int) or rc_num < 1:
        _fail(f"invalid --rc-num '{rc_num}'; must be integer >= 1 (rc.0 is forbidden)")

    # Validate dev style env
    env_dev_style = os.environ.get("BOTFLOW_DEV_LABEL_STYLE", "").strip().lower()
    if env_dev_style not in ("", "dev", "sha"):
        _fail(f"invalid BOTFLOW_DEV_LABEL_STYLE='{env_dev_style}'; allowed values: dev|sha")
    use_short_sha = bool(short_sha) or (env_dev_style == "sha")

    # Resolve / validate package_label per tier
    if tier == "proj":
        if not label_in:
            if use_short_sha:
                if not head_short7:
                    _fail("cannot resolve 7-char HEAD short SHA for proj tier (--short-sha)")
                package_label = head_short7
            else:
                package_label = f"{base_version}-dev"
        else:
            _validate_no_clutter(label_in)
            if re.search(r"(?:^|[-.])rc(?:$|[.\d-])", label_in, re.IGNORECASE):
                _fail(f"RC label '{label_in}' is forbidden on proj tier ('{branch_ref}'); only '{base_version}-dev' or HEAD short7 SHA is allowed")
            if label_in == f"{base_version}-dev":
                package_label = label_in
            elif SHORT7_RE.fullmatch(label_in):
                if head_short7 and label_in != head_short7:
                    _fail(f"short SHA label '{label_in}' does not match HEAD short7 '{head_short7}' on proj tier")
                package_label = label_in
            elif label_in in (f"v{base_version}", base_version):
                _fail(f"formal release label '{label_in}' is forbidden on proj tier ('{branch_ref}'); only '{base_version}-dev' or HEAD short7 SHA is allowed")
            else:
                _fail(
                    f"invalid proj tier label '{label_in}' for frozen semver '{base_version}' ('{branch_ref}'); "
                    f"allowed: '{base_version}-dev' or HEAD short7 '{head_short7 or '<7-hex>'}'"
                )

    elif tier == "trunk":
        if not label_in:
            package_label = f"v{base_version}-rc.{rc_num}"
        else:
            _validate_no_clutter(label_in)
            m_rc = re.fullmatch(r"v(\d+\.\d+\.\d+)-rc\.([1-9][0-9]*)", label_in)
            if not m_rc:
                _fail(
                    f"invalid trunk tier label '{label_in}' ('{branch_ref}'); "
                    f"expected exact 'v{base_version}-rc.<N>' (N >= 1; -dev, short7, bare vX.Y.Z, rc.0, rcN without dot forbidden)"
                )
            if m_rc.group(1) != base_version:
                _fail(
                    f"trunk RC label '{label_in}' semver '{m_rc.group(1)}' != frozen source semver '{base_version}'"
                )
            package_label = label_in

    else:  # main
        if not label_in:
            package_label = f"v{base_version}"
        else:
            _validate_no_clutter(label_in)
            norm_main = label_in[1:] if label_in.startswith("v") else label_in
            if not SEMVER_RE.fullmatch(norm_main):
                _fail(
                    f"invalid main tier label '{label_in}' ('{branch_ref}'); "
                    f"expected exact 'v{base_version}' (-dev, -rc.N, short7 forbidden on main)"
                )
            if norm_main != base_version:
                _fail(
                    f"main release label '{label_in}' semver '{norm_main}' != source semver '{base_version}'"
                )
            package_label = f"v{base_version}"

    if check_semver_bump:
        violations = check_no_semver_bump(root, tier)
        if violations:
            _fail("source semver bump forbidden outside 'main': " + "; ".join(violations))

    return {
        "base_version": base_version,
        "package_label": package_label,
        "branch_tier": tier,
        "branch_ref": branch_ref,
        "mode": resolved_mode,
        "head_short7": head_short7,
        "semver_bump_allowed": tier == "main",
        "semver_bump_checked": bool(check_semver_bump),
    }


def _parse_args(argv: list[str]) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="BotFlow DAO-148 3-tier branch/version suffix SSOT resolver & fail-closed validator"
    )
    ap.add_argument(
        "--repo",
        default=str(Path(__file__).resolve().parent.parent.parent),
        help="Repository root directory (default: auto)",
    )
    ap.add_argument("--branch", default=os.environ.get("BOTFLOW_BRANCH_HINT", ""), help="Optional branch hint")
    ap.add_argument("--ref", default=os.environ.get("BOTFLOW_BRANCH_REF", ""), help="Optional git ref hint (e.g. refs/heads/rc/...)")
    ap.add_argument("--mode", default="", help="Optional build mode (auto|dev|rc|release); validated against branch tier")
    ap.add_argument("--label", "--package-label", dest="label", default="", help="Optional explicit package label to validate")
    ap.add_argument("--base-version-arg", default="", help="Optional caller --version value (base semver or label)")
    ap.add_argument("--rc-num", type=int, default=int(os.environ.get("BOTFLOW_RC_NUM", "1") or "1"), help="Trunk RC number N >= 1 (default: 1)")
    ap.add_argument("--short-sha", action="store_true", default=False, help="Use 7-char HEAD short SHA on proj tier")
    ap.add_argument("--check-no-semver-bump", action="store_true", default=False, help="Fail closed if tracked source semver changed vs HEAD on non-main")
    ap.add_argument("--format", choices=("json", "label", "shell", "kv"), default="json", help="Output format (default: json)")
    return ap.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = _parse_args(argv if argv is not None else sys.argv[1:])
    try:
        res = resolve_version_label(
            Path(args.repo),
            branch_hint=args.branch,
            ref_hint=args.ref,
            mode=args.mode,
            explicit_label=args.label,
            base_version_arg=args.base_version_arg,
            rc_num=args.rc_num,
            short_sha=args.short_sha,
            check_semver_bump=args.check_no_semver_bump,
        )
    except Dao148Error as exc:
        print(str(exc), file=sys.stderr)
        return 1

    if args.format == "json":
        print(json.dumps(res, ensure_ascii=False))
    elif args.format == "label":
        print(res["package_label"])
    elif args.format == "shell":
        print(f"BASE_VERSION={shlex.quote(res['base_version'])}")
        print(f"PACKAGE_LABEL={shlex.quote(res['package_label'])}")
        print(f"BRANCH_TIER={shlex.quote(res['branch_tier'])}")
        print(f"BRANCH_REF={shlex.quote(res['branch_ref'])}")
        print(f"BUILD_MODE={shlex.quote(res['mode'])}")
        print(f"HEAD_SHORT7={shlex.quote(res['head_short7'])}")
    else:  # kv
        for k in ("base_version", "package_label", "branch_tier", "branch_ref", "mode", "head_short7"):
            print(f"{k}={res[k]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
