#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow Project-Local Shift-Left Static Gates (BF-ARCH-30 / 31 / 32).

Aligned 1:1 with locked DAO-173/174 (shu-code-ui-render-gate.md):
  BF-ARCH-30  Form-Factor Zero-Logic-Divergence Gate (business/transport/sync/store/Swift)
  BF-ARCH-31  Dist-Freshness Gate (packages/ui/dist fresher than packages/ui/src & packages/core)
  BF-ARCH-32  Static CSS/DOM Anti-Crush Lint (flex-shrink:0, bounded portrait modals, stacked tables)

Standalone CLI (<1s pre-commit mode) and duck-type compatible with tools/check_arch.py.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable

IGNORE_DIRS: frozenset[str] = frozenset(
    {".git", "node_modules", "build", "dist", ".dart_tool", ".gradle", "__pycache__", ".svelte-kit"}
)
DIST_MTIME_TOLERANCE_SEC = 1.0


@dataclass
class ShiftLeftFinding:
    gate: str
    file: str
    line: int
    message: str

    def to_dict(self) -> dict[str, Any]:
        return {"gate": self.gate, "file": self.file, "line": self.line, "message": self.message}


@dataclass
class ShiftLeftGateResult:
    gate: str
    name: str
    passed: bool
    summary: str
    skipped: bool = False
    findings: list[ShiftLeftFinding] = field(default_factory=list)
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


def _rel(root: Path, path: Path) -> str:
    return path.relative_to(root).as_posix()


def _is_test_file(path: Path) -> bool:
    if "__tests__" in path.parts:
        return True
    name = path.name.lower()
    return name.endswith((".test.ts", ".test.js", ".spec.ts"))


def _iter_files(base: Path, exts: tuple[str, ...], *, skip_tests: bool = True) -> Iterable[Path]:
    if not base.is_dir():
        return
    for p in sorted(base.rglob("*")):
        if not p.is_file():
            continue
        if any(part in IGNORE_DIRS for part in p.relative_to(base).parts):
            continue
        if skip_tests and _is_test_file(p):
            continue
        if p.suffix.lower() in exts:
            yield p


_RE_C_COMMENT_OR_STR = re.compile(
    r"'(?:\\.|[^'\\\n])*'|\"(?:\\.|[^\"\\\n])*\"|`(?:\\.|[^`\\])*`|//[^\n]*|/\*[\s\S]*?\*/"
)


def _strip_c_style_comments(text: str) -> str:
    """Remove // and /* */ comments while preserving string literals and exact line numbers."""
    def _repl(m: re.Match[str]) -> str:
        s = m.group(0)
        return "\n" * s.count("\n") if s.startswith(("//", "/*")) else s
    return _RE_C_COMMENT_OR_STR.sub(_repl, text)


def _strip_css_comments(text: str) -> str:
    return re.sub(r"/\*[\s\S]*?\*/", lambda m: "\n" * m.group(0).count("\n"), text)


def _strip_svelte_style_blocks(text: str) -> str:
    return re.sub(r"<style\b[^>]*>[\s\S]*?</style>", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.IGNORECASE)


def _line_no(text: str, pos: int) -> int:
    return text.count("\n", 0, pos) + 1


# ---------------------------------------------------------------------------
# BF-ARCH-30: Form-Factor Zero-Logic-Divergence Gate (DAO-173/174)
# ---------------------------------------------------------------------------

RE_SHELL_MODE = re.compile(r"\bphone_portrait\b|data-shell-mode|dataset\.shellMode")
RE_IDIOM = re.compile(r"\buserInterfaceIdiom\b")
RE_IOS_IPAD_CMP = re.compile(r"(?:===|!==|==|!=)\s*['\"](?:ipad|ios)['\"]")
RE_PHONE_TABLET_CMP = re.compile(r"(?:===|!==|==|!=)\s*['\"](?:phone|tablet)['\"]")
RE_TOUCH_TABLET_CALL = re.compile(r"\b(?:isTouchTabletHost|isTabletHost)\s*\(")
RE_IPAD_CMP_ONLY = re.compile(r"(?:===|!==|==|!=)\s*['\"]ipad['\"]")
RE_HARDCODED_IPAD_TERNARY = re.compile(r"\bisTouchTabletHost\s*\(\s*\)\s*\?\s*['\"]ipad['\"]")
RE_SWIFT_FORBIDDEN = re.compile(r"\buserInterfaceIdiom\b|(?:==|!=)\s*[\"'](?:ipad|phone|tablet)[\"']")
RE_REMOTE_NODE_FF = re.compile(r"\bdeviceFormFactor\b")
RE_MOBILE_OS_GROUP = re.compile(r"['\"]android['\"]|['\"]harmonyos['\"]")

# Tight, explicit presentation/capability allowlists ONLY.
# Business/transport/WS/push/store layers have ZERO allowlist.
BF30_CORE_ALLOW: dict[str, frozenset[str]] = {
    # Canonical host capability normalizer (maps hostPlatform -> HostPlatformKind/HostFormFactor)
    "packages/core/transport/host_bridge.ts": frozenset({"ios_ipad_cmp", "phone_tablet_cmp"}),
    # Groups mobile OSes (ios|android|harmonyos) into isControlOnly capability snapshot only
    "packages/core/transport/mobile_six_bridges.ts": frozenset({"mobile_os_group"}),
}

BF30_UI_ALLOW: dict[str, frozenset[str]] = {
    # Host capability normalizer & isTouchTabletHost definition
    "packages/ui/src/rpc/host_bridge.ts": frozenset({"ios_ipad_cmp", "phone_tablet_cmp", "touch_tablet_call"}),
    # Presentation shellMode routing ONLY (still forbids userInterfaceIdiom & ios/ipad/phone/tablet splits)
    "packages/ui/src/app/App.svelte": frozenset({"shell_mode"}),
    # Viewport metrics -> ResponsiveShellMode presentation calculation ONLY
    "packages/ui/src/app/viewport_dom_adapter.ts": frozenset({"phone_tablet_cmp"}),
    # Host capability re-export adapter
    "packages/ui/src/app/host_platform_adapter.ts": frozenset({"ios_ipad_cmp", "phone_tablet_cmp", "touch_tablet_call"}),
    # Touch WebKit pageshow/visibility lifecycle ONLY (still forbids phone_portrait & ios-vs-ipad split)
    "packages/ui/src/app/app_reconnect_hooks.ts": frozenset({"touch_tablet_call"}),
    "packages/ui/src/app/ui_clock_driver.ts": frozenset({"touch_tablet_call"}),
    "packages/ui/src/bindings/reconnect_reconcile.ts": frozenset({"touch_tablet_call"}),
    # Memory-tier LRU cache size table ONLY (HOST_LRU_LIMITS; zero sync/stream/RPC divergence)
    "packages/ui/src/bindings/chat_lru.ts": frozenset({"ios_ipad_cmp", "phone_tablet_cmp"}),
}

BF30_SWIFT_ALLOW: frozenset[str] = frozenset(
    {
        # Reports UIDevice userInterfaceIdiom -> formFactor/sizeClass capability metadata only
        "clients/mobile_shells/ios/Bridges/MobileSystemCapabilitiesBridge.swift",
        # Popover/sheet presentation sizing on iPad vs iPhone only
        "clients/mobile_shells/ios/Bridges/MobilePreviewWebViewController.swift",
        # Stage-2 DE-01 presentation HUD only; iPad-only Pro Draw button per Boss BF-1050 ruling
        "clients/mobile_shells/ios/Bridges/AfarStreamHudController.swift",
    }
)


def _scan_ts_form_factor(
    rel: str, text: str, allowed: frozenset[str], *, compact_shell: bool = False
) -> list[ShiftLeftFinding]:
    cleaned = _strip_c_style_comments(_strip_svelte_style_blocks(text) if rel.endswith(".svelte") else text)
    lines = cleaned.splitlines()
    findings: list[ShiftLeftFinding] = []
    for idx, line in enumerate(lines, start=1):
        if "shell_mode" not in allowed and not compact_shell and RE_SHELL_MODE.search(line):
            findings.append(ShiftLeftFinding("BF-ARCH-30", rel, idx, "[FORM_FACTOR_DIVERGENCE] forbidden shellMode/phone_portrait branch outside presentation root"))
        if RE_IDIOM.search(line):
            findings.append(ShiftLeftFinding("BF-ARCH-30", rel, idx, "[FORM_FACTOR_DIVERGENCE] forbidden userInterfaceIdiom reference in web/core layer"))
        if "ios_ipad_cmp" not in allowed and RE_IOS_IPAD_CMP.search(line):
            win = "\n".join(lines[max(0, idx - 2) : min(len(lines), idx + 2)])
            is_grouped = "mobile_os_group" in allowed and RE_MOBILE_OS_GROUP.search(win) is not None and RE_IPAD_CMP_ONLY.search(line) is None
            if not is_grouped:
                findings.append(ShiftLeftFinding("BF-ARCH-30", rel, idx, "[FORM_FACTOR_DIVERGENCE] forbidden ios/ipad platform split in logic/transport/store layer"))
        if "phone_tablet_cmp" not in allowed and RE_PHONE_TABLET_CMP.search(line):
            if RE_REMOTE_NODE_FF.search(line) is None:
                findings.append(ShiftLeftFinding("BF-ARCH-30", rel, idx, "[FORM_FACTOR_DIVERGENCE] forbidden phone-vs-tablet split in logic/transport/store layer"))
        if "touch_tablet_call" not in allowed and RE_TOUCH_TABLET_CALL.search(line):
            findings.append(ShiftLeftFinding("BF-ARCH-30", rel, idx, "[FORM_FACTOR_DIVERGENCE] forbidden isTouchTabletHost()/isTabletHost() branch in logic layer"))
    return findings


def check_bf_arch_30(ctx: Any) -> ShiftLeftGateResult:
    gate, name = "BF-ARCH-30", "Form-factor zero-logic-divergence gate (DAO-173/174)"
    root = Path(ctx.root)
    findings: list[ShiftLeftFinding] = []
    scanned = 0

    for sub in ("state", "transport", "protocol"):
        for path in _iter_files(root / "packages" / "core" / sub, (".ts",)):
            scanned += 1
            rel = _rel(root, path)
            findings.extend(_scan_ts_form_factor(rel, path.read_text(encoding="utf-8", errors="replace"), BF30_CORE_ALLOW.get(rel, frozenset())))

    for sub in ("rpc", "bindings", "app"):
        for path in _iter_files(root / "packages" / "ui" / "src" / sub, (".ts", ".svelte")):
            scanned += 1
            rel = _rel(root, path)
            findings.extend(_scan_ts_form_factor(rel, path.read_text(encoding="utf-8", errors="replace"), BF30_UI_ALLOW.get(rel, frozenset())))

    for path in _iter_files(root / "packages" / "ui" / "src" / "shells" / "compact", (".ts", ".svelte")):
        scanned += 1
        rel = _rel(root, path)
        findings.extend(_scan_ts_form_factor(rel, path.read_text(encoding="utf-8", errors="replace"), frozenset(), compact_shell=True))

    for path in _iter_files(root / "packages" / "ui" / "src" / "components", (".ts", ".svelte")):
        scanned += 1
        rel = _rel(root, path)
        raw = path.read_text(encoding="utf-8", errors="replace")
        cleaned = _strip_c_style_comments(_strip_svelte_style_blocks(raw) if rel.endswith(".svelte") else raw)
        for idx, line in enumerate(cleaned.splitlines(), start=1):
            if RE_IDIOM.search(line) or RE_IPAD_CMP_ONLY.search(line):
                findings.append(ShiftLeftFinding(gate, rel, idx, "[FORM_FACTOR_DIVERGENCE] forbidden userInterfaceIdiom or === 'ipad' split in component"))
        for m in RE_HARDCODED_IPAD_TERNARY.finditer(cleaned):
            findings.append(ShiftLeftFinding(gate, rel, _line_no(cleaned, m.start()), "[FORM_FACTOR_DIVERGENCE] hardcoded isTouchTabletHost() ? 'ipad' fallback forbidden"))

    for path in _iter_files(root / "clients" / "mobile_shells" / "ios", (".swift",), skip_tests=False):
        scanned += 1
        rel = _rel(root, path)
        if rel in BF30_SWIFT_ALLOW:
            continue
        cleaned = _strip_c_style_comments(path.read_text(encoding="utf-8", errors="replace"))
        for idx, line in enumerate(cleaned.splitlines(), start=1):
            if RE_SWIFT_FORBIDDEN.search(line):
                findings.append(ShiftLeftFinding(gate, rel, idx, "[FORM_FACTOR_DIVERGENCE] forbidden userInterfaceIdiom/form-factor split outside presentation Swift allowlist"))

    passed = len(findings) == 0
    return ShiftLeftGateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=f"0 form-factor logic divergences across {scanned} file(s)" if passed else f"{len(findings)} form-factor logic divergence(s) across {scanned} file(s)",
        findings=findings,
        extra={"scanned_files": scanned},
    )


# ---------------------------------------------------------------------------
# BF-ARCH-31: Dist-Freshness Gate
# ---------------------------------------------------------------------------

RE_DIST_ASSET_REF = re.compile(r"""(?:src|href)=["']\./(assets/[^"']+\.(?:js|css))["']""")
BOOT_SPLASH_SOURCES: tuple[str, ...] = (
    "packages/ui/src/lib/boot_splash_runner.ts",
    "packages/ui/src/lib/portal_splash_engine.ts",
)


def _iter_fe_prod_sources(root: Path) -> Iterable[Path]:
    for rel_dir in ("packages/ui/src", "packages/core"):
        base = root / rel_dir
        if not base.is_dir():
            continue
        for p in sorted(base.rglob("*")):
            if not p.is_file():
                continue
            if any(part in IGNORE_DIRS for part in p.relative_to(base).parts):
                continue
            if _is_test_file(p) or p.name.endswith(".d.ts"):
                continue
            yield p


def check_bf_arch_31(ctx: Any) -> ShiftLeftGateResult:
    gate, name = "BF-ARCH-31", "Frontend dist-freshness gate (dist >= src & boot-splash)"
    root = Path(ctx.root)
    if not (root / "packages" / "ui" / "package.json").is_file():
        return ShiftLeftGateResult(gate=gate, name=name, passed=True, skipped=True, summary="SKIP: no packages/ui/package.json in fixture repo")

    findings: list[ShiftLeftFinding] = []
    dist_dir = root / "packages" / "ui" / "dist"
    index_html = dist_dir / "index.html"
    boot_splash_js = dist_dir / "boot-splash.js"

    if not dist_dir.is_dir() or not index_html.is_file():
        findings.append(ShiftLeftFinding(gate, "packages/ui/dist/index.html", 0, "[DIST_MISSING] packages/ui/dist/index.html missing; run pnpm run fe:ui:build"))
        return ShiftLeftGateResult(gate=gate, name=name, passed=False, summary="packages/ui/dist/index.html missing", findings=findings)

    dist_targets: list[Path] = [index_html]
    if not boot_splash_js.is_file():
        findings.append(ShiftLeftFinding(gate, "packages/ui/dist/boot-splash.js", 0, "[DIST_MISSING] packages/ui/dist/boot-splash.js missing; run pnpm run fe:ui:build"))
    else:
        dist_targets.append(boot_splash_js)

    refs = sorted(set(RE_DIST_ASSET_REF.findall(index_html.read_text(encoding="utf-8", errors="replace"))))
    has_js = any(r.startswith("assets/index-") and r.endswith(".js") for r in refs)
    has_css = any(r.startswith("assets/index-") and r.endswith(".css") for r in refs)
    for ref in refs:
        asset_path = dist_dir / ref
        if not asset_path.is_file():
            findings.append(ShiftLeftFinding(gate, f"packages/ui/dist/{ref}", 0, f"[DIST_MISSING_ASSET] index.html references missing asset {ref}"))
        else:
            dist_targets.append(asset_path)
    if not has_js or not has_css:
        findings.append(ShiftLeftFinding(gate, "packages/ui/dist/index.html", 0, f"[DIST_MISSING_ASSET] index.html missing assets/index-*.js ({has_js}) or .css ({has_css})"))
    if findings:
        return ShiftLeftGateResult(gate=gate, name=name, passed=False, summary=f"{len(findings)} missing dist artifact(s)", findings=findings)

    oldest_dist = min(dist_targets, key=lambda p: p.stat().st_mtime)
    oldest_mtime = oldest_dist.stat().st_mtime
    oldest_rel = _rel(root, oldest_dist)

    stale: list[tuple[float, str]] = []
    src_count = 0
    for src in _iter_fe_prod_sources(root):
        src_count += 1
        delta = src.stat().st_mtime - oldest_mtime
        if delta > DIST_MTIME_TOLERANCE_SEC:
            stale.append((delta, _rel(root, src)))
    stale.sort(reverse=True)
    for delta, src_rel in stale[:10]:
        findings.append(ShiftLeftFinding(gate, src_rel, 0, f"[DIST_STALE] source is +{delta:.1f}s newer than {oldest_rel} (tolerance={DIST_MTIME_TOLERANCE_SEC:.1f}s); run pnpm run fe:ui:build"))

    bs_mtime = boot_splash_js.stat().st_mtime
    for rel_bs in BOOT_SPLASH_SOURCES:
        bs_src = root / rel_bs
        if bs_src.is_file():
            delta = bs_src.stat().st_mtime - bs_mtime
            if delta > DIST_MTIME_TOLERANCE_SEC:
                findings.append(ShiftLeftFinding(gate, rel_bs, 0, f"[BOOT_SPLASH_STALE] {rel_bs} is +{delta:.1f}s newer than packages/ui/dist/boot-splash.js"))

    passed = len(findings) == 0
    return ShiftLeftGateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=f"dist fresh ({len(dist_targets)} artifact(s) >= {src_count} src file(s))" if passed else f"dist stale: {len(stale)} newer src file(s) vs {oldest_rel}",
        findings=findings,
        extra={"dist_artifacts": len(dist_targets), "source_files": src_count, "stale_count": len(stale)},
    )


# ---------------------------------------------------------------------------
# BF-ARCH-32: Static CSS/DOM Anti-Crush Lint (Gate 3a / UI-LAYOUT-BLINDSPOT)
# ---------------------------------------------------------------------------

RE_STYLE_BLOCK = re.compile(r"<style\b[^>]*>([\s\S]*?)</style>", re.IGNORECASE)
RE_HORIZ_BAR_SEL = re.compile(
    r"(?:^|[-_.])(?:chips?|filters?|tabs?|pills?|bars?|botbar|topbar|navbar|nav|side|head|header|footer|sticky)(?:$|[-_.\s,:])",
    re.IGNORECASE,
)
RE_SCROLL_GUARD_SEL = re.compile(r"([^{},]+?)\s*>\s*\*\s*$")
RE_MODAL_GUARD_SEL = re.compile(r"\.(?:bf-shell-dialog|ph-subpage|ph-subpage-body|ph-util-sheet|bf-pair-card)\b")
RE_OVERFLOW_VISIBLE = re.compile(r"\boverflow(?:-y)?\s*:\s*visible\b", re.IGNORECASE)
RE_FLEX_SHRINK_ZERO = re.compile(r"\bflex-shrink\s*:\s*0\b|\bflex\s*:\s*(?:none|0\s+0\b)", re.IGNORECASE)
RE_OVERFLOW_X_SCROLL = re.compile(r"\boverflow-x\s*:\s*(?:auto|scroll)\b", re.IGNORECASE)
RE_OVERFLOW_Y_SCROLL = re.compile(r"\boverflow-y\s*:\s*(?:auto|scroll)\b", re.IGNORECASE)
RE_FLEX_COL = re.compile(r"\bflex-direction\s*:\s*column\b", re.IGNORECASE)
RE_DISPLAY_FLEX = re.compile(r"\bdisplay\s*:\s*(?:inline-)?flex\b", re.IGNORECASE)
RE_STICKY = re.compile(r"\bposition\s*:\s*sticky\b", re.IGNORECASE)
STACKED_TABLE_CLASSES: tuple[str, ...] = (".bf-vsp-table", ".bf-upg-tbl", ".bf-ep-table")


def _extract_css_rules(css_text: str, base_line: int = 1) -> list[tuple[str, str, int]]:
    """Parse top-level and @media/@container/@supports nested CSS rules into (selector, body, line_no)."""
    cleaned = _strip_css_comments(css_text)
    rules: list[tuple[str, str, int]] = []

    def _walk(src: str, offset_line: int) -> None:
        i, n = 0, len(src)
        while i < n:
            while i < n and src[i] in " \t\r\n;":
                i += 1
            if i >= n:
                break
            start = i
            while i < n and src[i] not in "{;":
                i += 1
            if i >= n:
                break
            if src[i] == ";":
                i += 1
                continue
            header = src[start:i].strip()
            brace_start, depth = i, 1
            i += 1
            while i < n and depth > 0:
                if src[i] == "{":
                    depth += 1
                elif src[i] == "}":
                    depth -= 1
                i += 1
            body = src[brace_start + 1 : i - 1]
            ln = offset_line + src.count("\n", 0, start)
            if header.startswith("@"):
                if header.lower().startswith(("@media", "@container", "@supports", "@layer")):
                    _walk(body, offset_line + src.count("\n", 0, brace_start + 1))
            elif header:
                rules.append((header, body, ln))

    _walk(cleaned, base_line)
    return rules


def _extract_file_css_chunks(path: Path) -> list[tuple[str, int]]:
    text = path.read_text(encoding="utf-8", errors="replace")
    if path.suffix.lower() == ".css":
        return [(text, 1)]
    return [(m.group(1), _line_no(text, m.start(1))) for m in RE_STYLE_BLOCK.finditer(text)]


def _class_tokens(selector: str) -> set[str]:
    return set(re.findall(r"\.[a-zA-Z0-9_-]+", selector))


def _check_modal_invariants(rel: str, rules: list[tuple[str, str, int]], findings: list[ShiftLeftFinding]) -> None:
    gate = "BF-ARCH-32"
    merged: dict[str, str] = {}
    for sel, body, ln in rules:
        if RE_MODAL_GUARD_SEL.search(sel) and RE_OVERFLOW_VISIBLE.search(body):
            findings.append(ShiftLeftFinding(gate, rel, ln, f"[CSS_MODAL_OVERFLOW_VISIBLE] unbounded overflow:visible on {sel}"))
        for cls in _class_tokens(sel):
            merged[cls] = merged.get(cls, "") + "\n" + body

    if rel == "packages/ui/src/components/common/ModalShell.svelte":
        dlg = merged.get(".bf-shell-dialog", "")
        if not (re.search(r"100dvh", dlg) and re.search(r"max-height\s*:", dlg) and re.search(r"overflow\s*:\s*hidden", dlg)):
            findings.append(ShiftLeftFinding(gate, rel, 1, "[CSS_MODAL_UNBOUNDED] .bf-shell-dialog must enforce 100dvh max-height & overflow:hidden"))
    elif rel == "packages/ui/src/shells/compact/CompactSubpageSheet.svelte":
        body_css = merged.get(".ph-subpage-body", "")
        if not (re.search(r"min-height\s*:\s*0", body_css) and RE_OVERFLOW_Y_SCROLL.search(body_css)):
            findings.append(ShiftLeftFinding(gate, rel, 1, "[CSS_SHEET_UNBOUNDED] .ph-subpage-body must enforce min-height:0 & overflow-y:auto"))
    elif rel == "packages/ui/src/components/modals/control_only_pair_modal.css":
        card_css = merged.get(".bf-pair-card", "")
        if not (re.search(r"max-height\s*:[^;]*100dvh", card_css) and RE_OVERFLOW_Y_SCROLL.search(card_css)):
            findings.append(ShiftLeftFinding(gate, rel, 1, "[CSS_MODAL_UNBOUNDED] .bf-pair-card must enforce 100dvh max-height & overflow-y:auto"))
    elif rel == "packages/ui/src/shells/compact/compact_shell.css":
        sheet_css = merged.get(".ph-util-sheet", "")
        if not (re.search(r"max-height\s*:[^;]*dvh", sheet_css) and re.search(r"overflow\s*:\s*hidden", sheet_css)):
            findings.append(ShiftLeftFinding(gate, rel, 1, "[CSS_SHEET_UNBOUNDED] .ph-util-sheet must enforce dvh max-height & overflow:hidden"))
        if not any(".ph-scroll" in sel and "> *" in sel.replace(">*", "> *") and RE_FLEX_SHRINK_ZERO.search(body) for sel, body, _ in rules):
            findings.append(ShiftLeftFinding(gate, rel, 1, "[CSS_FLEX_CRUSH] .ph-scroll > * { flex-shrink: 0 } guard missing in compact_shell.css"))


def check_bf_arch_32(ctx: Any) -> ShiftLeftGateResult:
    gate, name = "BF-ARCH-32", "Static CSS/DOM anti-crush lint (Gate 3a / UI-LAYOUT-BLINDSPOT)"
    root = Path(ctx.root)
    findings: list[ShiftLeftFinding] = []
    scanned = 0

    for base in (root / "packages" / "ui" / "src" / "shells" / "compact", root / "packages" / "ui" / "src" / "components"):
        for path in _iter_files(base, (".css", ".svelte")):
            scanned += 1
            rel = _rel(root, path)
            rules: list[tuple[str, str, int]] = []
            for css_text, base_ln in _extract_file_css_chunks(path):
                rules.extend(_extract_css_rules(css_text, base_ln))
            if not rules:
                continue

            _check_modal_invariants(rel, rules, findings)

            has_flex_col_scroll = False
            has_blanket_guard = False
            shrink_classes: set[str] = set()
            for sel, body, _ in rules:
                if RE_FLEX_COL.search(body) and (RE_OVERFLOW_Y_SCROLL.search(body) or ".ph-" in sel):
                    if RE_DISPLAY_FLEX.search(body) or RE_OVERFLOW_Y_SCROLL.search(body):
                        has_flex_col_scroll = True
                if RE_FLEX_SHRINK_ZERO.search(body):
                    if any(RE_SCROLL_GUARD_SEL.search(part.strip()) for part in sel.split(",")):
                        has_blanket_guard = True
                    shrink_classes.update(_class_tokens(sel))

            if has_flex_col_scroll and not has_blanket_guard:
                for sel, body, ln in rules:
                    if not (RE_OVERFLOW_X_SCROLL.search(body) or RE_STICKY.search(body)):
                        continue
                    if not RE_HORIZ_BAR_SEL.search(sel) or RE_FLEX_SHRINK_ZERO.search(body):
                        continue
                    last_tokens = _class_tokens(sel.split(",")[-1].split()[-1])
                    if last_tokens and last_tokens.issubset(shrink_classes):
                        continue
                    findings.append(ShiftLeftFinding(gate, rel, ln, f"[CSS_FLEX_CRUSH] flex-column scroll bar/header '{sel}' with overflow-x/sticky missing flex-shrink: 0"))

            for tbl_cls in STACKED_TABLE_CLASSES:
                td_bodies = [body for sel, body, _ in rules if tbl_cls in sel and re.search(r"\btd\b", sel)]
                if not td_bodies:
                    continue
                combined = "\n".join(td_bodies)
                has_min_w0 = re.search(r"\bmin-width\s*:\s*0\b", combined, re.IGNORECASE) is not None
                has_wrap = re.search(r"\boverflow-wrap\s*:\s*anywhere\b|\bword-break\s*:\s*break-word\b", combined, re.IGNORECASE) is not None
                if not has_min_w0 or not has_wrap:
                    first_ln = next((ln for sel, _, ln in rules if tbl_cls in sel and re.search(r"\btd\b", sel)), 1)
                    findings.append(ShiftLeftFinding(gate, rel, first_ln, f"[CSS_TABLE_OVERFLOW] stacked table '{tbl_cls} td' must preserve min-width:0 ({has_min_w0}) & overflow-wrap:anywhere/word-break:break-word ({has_wrap})"))

    passed = len(findings) == 0
    return ShiftLeftGateResult(
        gate=gate,
        name=name,
        passed=passed,
        summary=f"0 static CSS/DOM anti-crush violations across {scanned} file(s)" if passed else f"{len(findings)} static CSS/DOM anti-crush violation(s) across {scanned} file(s)",
        findings=findings,
        extra={"scanned_files": scanned},
    )


# ---------------------------------------------------------------------------
# Pre-Commit & Standalone CLI
# ---------------------------------------------------------------------------


def _staged_fe_prod_files(root: Path) -> list[str]:
    try:
        proc = subprocess.run(
            ["git", "-C", str(root), "diff", "--cached", "--name-only", "--diff-filter=ACMR"],
            capture_output=True, text=True, check=False, timeout=5,
        )
    except (OSError, subprocess.SubprocessError):
        return []
    if proc.returncode != 0:
        return []
    out: list[str] = []
    for raw in proc.stdout.splitlines():
        rel = raw.strip().replace("\\", "/")
        if rel and (rel.startswith("packages/ui/src/") or rel.startswith("packages/core/")):
            if not _is_test_file(Path(rel)) and not rel.endswith(".d.ts"):
                out.append(rel)
    return out


@dataclass
class _SimpleCtx:
    root: Path


def run_shift_left(root: Path, *, precommit: bool = False) -> list[ShiftLeftGateResult]:
    ctx = _SimpleCtx(root=root)
    r30 = check_bf_arch_30(ctx)
    if precommit and not _staged_fe_prod_files(root):
        r31 = ShiftLeftGateResult(
            gate="BF-ARCH-31",
            name="Frontend dist-freshness gate (dist >= src & boot-splash)",
            passed=True,
            skipped=True,
            summary="SKIP: no staged non-test packages/ui/src or packages/core changes",
        )
    else:
        r31 = check_bf_arch_31(ctx)
    r32 = check_bf_arch_32(ctx)
    return [r30, r31, r32]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="BotFlow shift-left static gates (BF-ARCH-30 / 31 / 32)")
    parser.add_argument("--repo", "--root", dest="repo", type=str, default=None, help="Repository root directory")
    parser.add_argument("--precommit", action="store_true", help="Fast pre-commit mode (enforces BF-ARCH-31 when FE sources are staged)")
    parser.add_argument("--json", action="store_true", help="Emit JSON output")
    args = parser.parse_args(argv)
    root = Path(args.repo).resolve() if args.repo else Path(__file__).resolve().parent.parent
    results = run_shift_left(root, precommit=args.precommit)
    all_ok = all(r.passed for r in results)
    if args.json:
        print(json.dumps({"ok": all_ok, "root": root.as_posix(), "gates": [r.to_dict() for r in results]}, ensure_ascii=False, indent=2))
    else:
        for r in results:
            status = "SKIP" if r.skipped else ("PASS" if r.passed else "FAIL")
            print(f"[{status}] {r.gate} ({r.name}): {r.summary}")
            for w in r.warnings:
                print(f"       [WARN] {w}")
            for f in r.findings:
                loc = f"{f.file}:{f.line}" if f.line > 0 else f.file
                print(f"       - [{f.gate}] {loc}: {f.message}")
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
