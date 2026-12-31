#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Deterministic Positive & Negative Verification Suite for tools/check_arch_shift_left.py:
  - BF-ARCH-30: Form-Factor Zero-Logic-Divergence Gate (DAO-173/174)
  - BF-ARCH-31: Dist-Freshness Gate (packages/ui/dist vs packages/ui/src & packages/core)
  - BF-ARCH-32: Static CSS/DOM Anti-Crush Lint (Gate 3a / UI-LAYOUT-BLINDSPOT)
  - Wiring into tools/check_arch.py (ALL_GATES + --check-desktop-ui) & .githooks/pre-commit

All mutations run strictly inside tempfile.TemporaryDirectory() with neutral relative paths.
"""

from __future__ import annotations

import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SHIFT_LEFT_PATH = REPO_ROOT / "tools" / "check_arch_shift_left.py"
CHECK_ARCH_PATH = REPO_ROOT / "tools" / "check_arch.py"

_SL_SPEC = importlib.util.spec_from_file_location("check_arch_shift_left", SHIFT_LEFT_PATH)
assert _SL_SPEC is not None and _SL_SPEC.loader is not None
sl = importlib.util.module_from_spec(_SL_SPEC)
sys.modules["check_arch_shift_left"] = sl
_SL_SPEC.loader.exec_module(sl)

_CA_SPEC = importlib.util.spec_from_file_location("check_arch", CHECK_ARCH_PATH)
assert _CA_SPEC is not None and _CA_SPEC.loader is not None
ca = importlib.util.module_from_spec(_CA_SPEC)
sys.modules["check_arch"] = ca
_CA_SPEC.loader.exec_module(ca)


def _write(root: Path, rel: str, content: str) -> Path:
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def _make_ui_dist_fixture(root: Path, *, dist_mtime: float = 1_700_000_100.0, src_mtime: float = 1_700_000_090.0) -> None:
    _write(root, "packages/ui/package.json", '{"name":"@botflow/ui"}\n')
    idx = _write(
        root,
        "packages/ui/dist/index.html",
        '<!doctype html><script type="module" src="./assets/index-abc123.js"></script>'
        '<link rel="stylesheet" href="./assets/index-abc123.css"><script src="./boot-splash.js"></script>\n',
    )
    js = _write(root, "packages/ui/dist/assets/index-abc123.js", "console.log('ok');\n")
    css = _write(root, "packages/ui/dist/assets/index-abc123.css", "body{margin:0}\n")
    bs = _write(root, "packages/ui/dist/boot-splash.js", "window.__boot=1;\n")

    app = _write(root, "packages/ui/src/app/App.svelte", "<script>export let ok = true;</script>\n")
    bs_src = _write(root, "packages/ui/src/lib/boot_splash_runner.ts", "export const boot = 1;\n")
    ps_src = _write(root, "packages/ui/src/lib/portal_splash_engine.ts", "export const portal = 1;\n")
    core_src = _write(root, "packages/core/state/session.ts", "export const s = 1;\n")

    for p in (idx, js, css, bs):
        os.utime(p, (dist_mtime, dist_mtime))
    for p in (app, bs_src, ps_src, core_src):
        os.utime(p, (src_mtime, src_mtime))


class TestBFArch30FormFactor(unittest.TestCase):
    def test_real_repo_passes_bf_arch_30(self) -> None:
        res = sl.check_bf_arch_30(sl._SimpleCtx(root=REPO_ROOT))
        self.assertTrue(res.passed, f"Expected BF-ARCH-30 PASS on repo, got: {res.findings}")

    def test_negative_phone_portrait_in_stream_binding_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/bindings/chat_stream_merge.ts",
                "export function merge(mode: string) { if (mode === 'phone_portrait') return null; return mode; }\n",
            )
            res = sl.check_bf_arch_30(sl._SimpleCtx(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(any("chat_stream_merge.ts" in f.file for f in res.findings))

    def test_negative_ipad_check_in_ws_transport_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/rpc/ws_transport.ts",
                "export function reconnectDelay(p: string) { return p === 'ipad' ? 5000 : 1000; }\n",
            )
            res = sl.check_bf_arch_30(sl._SimpleCtx(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(any("ws_transport.ts" in f.file for f in res.findings))

    def test_negative_ios_swift_bridge_idiom_fails_while_allowlist_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "clients/mobile_shells/ios/Bridges/MobileSystemCapabilitiesBridge.swift",
                'let ff = UIDevice.current.userInterfaceIdiom == .pad ? "tablet" : "phone"\n',
            )
            _write(
                root,
                "clients/mobile_shells/ios/Bridges/MobilePreviewWebViewController.swift",
                "let isPad = UIDevice.current.userInterfaceIdiom == .pad\n",
            )
            res_ok = sl.check_bf_arch_30(sl._SimpleCtx(root=root))
            self.assertTrue(res_ok.passed, f"Allowlisted presentation Swift files should pass: {res_ok.findings}")

            _write(
                root,
                "clients/mobile_shells/ios/Bridges/NativeWsBridge.swift",
                "if UIDevice.current.userInterfaceIdiom == .pad { skipPushStream() }\n",
            )
            res_fail = sl.check_bf_arch_30(sl._SimpleCtx(root=root))
            self.assertFalse(res_fail.passed)
            self.assertTrue(any("NativeWsBridge.swift" in f.file for f in res_fail.findings))

    def test_negative_core_state_and_hardcoded_ipad_component_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/core/state/chat/reducer.ts",
                "export const x = (ff: string) => (ff === 'phone' ? 1 : 2);\n",
            )
            _write(
                root,
                "packages/ui/src/components/settings/settings/ClientDiagCard.svelte",
                "<script>const c = isTouchTabletHost() ? 'ipad' : 'android_tablet';</script>\n",
            )
            _write(
                root,
                "packages/ui/src/app/app_reconnect_hooks.ts",
                "export const bad = (p: string) => p === 'ipad';\n",
            )
            res = sl.check_bf_arch_30(sl._SimpleCtx(root=root))
            self.assertFalse(res.passed)
            hit_files = {f.file for f in res.findings}
            self.assertIn("packages/core/state/chat/reducer.ts", hit_files)
            self.assertIn("packages/ui/src/components/settings/settings/ClientDiagCard.svelte", hit_files)
            self.assertIn("packages/ui/src/app/app_reconnect_hooks.ts", hit_files)

    def test_positive_remote_node_device_form_factor_allowed_in_compact(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/shells/compact/CompactDevicesTab.svelte",
                "<script>const isCtrl = node.deviceFormFactor === 'phone' || node.deviceFormFactor === 'tablet';</script>\n",
            )
            res = sl.check_bf_arch_30(sl._SimpleCtx(root=root))
            self.assertTrue(res.passed, f"Remote peer deviceFormFactor check must pass: {res.findings}")


class TestBFArch31DistFreshness(unittest.TestCase):
    def test_minimal_c_only_fixture_skips_cleanly(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(root, "src/main.c", "int main(void) { return 0; }\n")
            res = sl.check_bf_arch_31(sl._SimpleCtx(root=root))
            self.assertTrue(res.passed)
            self.assertTrue(res.skipped)

    def test_positive_fresh_dist_and_tolerance_and_ignored_tests(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            base = 1_700_000_100.0
            _make_ui_dist_fixture(root, dist_mtime=base, src_mtime=base - 10.0)
            # Newer test file must NOT invalidate dist freshness
            tfile = _write(root, "packages/ui/src/__tests__/sample.test.ts", "export const t = 1;\n")
            os.utime(tfile, (base + 500.0, base + 500.0))
            # Within 1.0s tolerance must PASS
            app = root / "packages/ui/src/app/App.svelte"
            os.utime(app, (base + 0.5, base + 0.5))

            res = sl.check_bf_arch_31(sl._SimpleCtx(root=root))
            self.assertTrue(res.passed, f"Expected PASS within tolerance, got: {res.findings}")
            self.assertFalse(res.skipped)

    def test_negative_stale_ui_src_and_core_src_and_boot_splash_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            base = 1_700_000_100.0
            _make_ui_dist_fixture(root, dist_mtime=base, src_mtime=base - 10.0)
            app = root / "packages/ui/src/app/App.svelte"
            os.utime(app, (base + 5.0, base + 5.0))
            res_ui = sl.check_bf_arch_31(sl._SimpleCtx(root=root))
            self.assertFalse(res_ui.passed)
            self.assertTrue(any("App.svelte" in f.file and "+5.0s" in f.message for f in res_ui.findings))

            # Reset app, make boot_splash_runner.ts newer than boot-splash.js
            os.utime(app, (base - 10.0, base - 10.0))
            bs_src = root / "packages/ui/src/lib/boot_splash_runner.ts"
            os.utime(bs_src, (base + 6.0, base + 6.0))
            res_bs = sl.check_bf_arch_31(sl._SimpleCtx(root=root))
            self.assertFalse(res_bs.passed)
            self.assertTrue(any("[BOOT_SPLASH_STALE]" in f.message for f in res_bs.findings))

            # Reset boot splash, make core source newer
            os.utime(bs_src, (base - 10.0, base - 10.0))
            core_src = root / "packages/core/state/session.ts"
            os.utime(core_src, (base + 4.0, base + 4.0))
            res_core = sl.check_bf_arch_31(sl._SimpleCtx(root=root))
            self.assertFalse(res_core.passed)
            self.assertTrue(any("packages/core/state/session.ts" in f.file for f in res_core.findings))

    def test_negative_missing_referenced_asset_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _make_ui_dist_fixture(root)
            (root / "packages/ui/dist/assets/index-abc123.js").unlink()
            res = sl.check_bf_arch_31(sl._SimpleCtx(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(any("[DIST_MISSING_ASSET]" in f.message for f in res.findings))

    def test_precommit_mode_enforces_dist_freshness_only_when_fe_staged(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            base = 1_700_000_100.0
            _make_ui_dist_fixture(root, dist_mtime=base, src_mtime=base - 10.0)
            subprocess.run(["git", "-C", str(root), "init", "-q"], check=True)
            app = root / "packages/ui/src/app/App.svelte"
            os.utime(app, (base + 8.0, base + 8.0))

            # Unstaged stale FE file: --precommit skips BF-ARCH-31
            res_unstaged = sl.run_shift_left(root, precommit=True)
            r31_unstaged = next(r for r in res_unstaged if r.gate == "BF-ARCH-31")
            self.assertTrue(r31_unstaged.passed and r31_unstaged.skipped)

            # Stage stale FE file: --precommit MUST enforce BF-ARCH-31 and FAIL
            subprocess.run(["git", "-C", str(root), "add", "packages/ui/src/app/App.svelte"], check=True)
            res_staged = sl.run_shift_left(root, precommit=True)
            r31_staged = next(r for r in res_staged if r.gate == "BF-ARCH-31")
            self.assertFalse(r31_staged.passed)
            self.assertFalse(r31_staged.skipped)


class TestBFArch32CssAntiCrush(unittest.TestCase):
    def test_real_repo_passes_bf_arch_32(self) -> None:
        res = sl.check_bf_arch_32(sl._SimpleCtx(root=REPO_ROOT))
        self.assertTrue(res.passed, f"Expected BF-ARCH-32 PASS on repo, got: {res.findings}")

    def test_negative_flex_column_scroll_chip_bar_missing_flex_shrink_0_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/shells/compact/DemoTab.svelte",
                """<style>
  .ph-demo-scroll { display: flex; flex-direction: column; overflow-y: auto; }
  .ph-demo-chips { display: flex; gap: 8px; overflow-x: auto; }
</style>\n""",
            )
            res = sl.check_bf_arch_32(sl._SimpleCtx(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(any("[CSS_FLEX_CRUSH]" in f.message for f in res.findings))

            # Adding flex-shrink: 0 fixes it
            _write(
                root,
                "packages/ui/src/shells/compact/DemoTab.svelte",
                """<style>
  .ph-demo-scroll { display: flex; flex-direction: column; overflow-y: auto; }
  .ph-demo-chips { display: flex; gap: 8px; overflow-x: auto; flex-shrink: 0; }
</style>\n""",
            )
            res_ok = sl.check_bf_arch_32(sl._SimpleCtx(root=root))
            self.assertTrue(res_ok.passed, f"Expected PASS with flex-shrink:0, got: {res_ok.findings}")

    def test_negative_modal_overflow_visible_and_missing_ph_scroll_guard_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/components/common/ModalShell.svelte",
                "<style>.bf-shell-dialog { max-height: 100dvh; overflow: visible; }</style>\n",
            )
            _write(
                root,
                "packages/ui/src/shells/compact/compact_shell.css",
                ".ph-util-sheet { max-height: 82dvh; overflow: hidden; }\n",
            )
            res = sl.check_bf_arch_32(sl._SimpleCtx(root=root))
            self.assertFalse(res.passed)
            msgs = "\n".join(f.message for f in res.findings)
            self.assertIn("[CSS_MODAL_OVERFLOW_VISIBLE]", msgs)
            self.assertIn("[CSS_FLEX_CRUSH]", msgs)

    def test_negative_stacked_table_missing_min_width_or_wrap_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/components/settings/settings/demo_table.css",
                ".bf-upg-tbl td { display: block; width: 100%; }\n",
            )
            res = sl.check_bf_arch_32(sl._SimpleCtx(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(any("[CSS_TABLE_OVERFLOW]" in f.message for f in res.findings))

            _write(
                root,
                "packages/ui/src/components/settings/settings/demo_table.css",
                ".bf-upg-tbl td { display: block; width: 100%; min-width: 0; overflow-wrap: anywhere; }\n",
            )
            res_ok = sl.check_bf_arch_32(sl._SimpleCtx(root=root))
            self.assertTrue(res_ok.passed, f"Expected PASS with min-width:0 & overflow-wrap:anywhere: {res_ok.findings}")


class TestWiringAndPreCommit(unittest.TestCase):
    def test_check_arch_registers_bf_arch_30_31_32(self) -> None:
        gate_names = [fn.__name__ for fn in ca.ALL_GATES]
        self.assertIn("check_bf_arch_30", gate_names)
        self.assertIn("check_bf_arch_31", gate_names)
        self.assertIn("check_bf_arch_32", gate_names)

        # CLI --check-desktop-ui --json on minimal fixture includes BF-ARCH-30/31/32
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            proc = subprocess.run(
                [sys.executable, str(CHECK_ARCH_PATH), "--root", str(root), "--check-desktop-ui", "--json"],
                capture_output=True,
                text=True,
                check=False,
            )
            payload = json.loads(proc.stdout)
            ids = {g["gate"] for g in payload["gates"]}
            self.assertTrue({"BF-ARCH-30", "BF-ARCH-31", "BF-ARCH-32"}.issubset(ids))

    def test_precommit_hook_wires_shift_left_script(self) -> None:
        hook = (REPO_ROOT / ".githooks" / "pre-commit").read_text(encoding="utf-8")
        self.assertIn("tools/check_arch_shift_left.py", hook)
        self.assertIn("--precommit", hook)


class TestBFArch23Build9Guards(unittest.TestCase):
    def test_positive_clean_compact_files_pass_build9_guards(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/shells/compact/compact_chat_perspective.ts",
                "export type UnifiedPerspective = 'conversation' | 'bot_view';\n",
            )
            _write(
                root,
                "packages/ui/src/shells/compact/CompactChatHeader.svelte",
                '<header class="ph-chat-head"><span class="ph-chat-title">Bot</span></header>\n',
            )
            _write(
                root,
                "packages/ui/src/shells/compact/CompactLeftDrawer.svelte",
                '<nav class="ph-drawer-nav"><button data-testid="phone-drawer-nav-home">Home</button></nav>\n',
            )
            res = ca.check_bf_arch_23(ca.CheckContext(root=root))
            self.assertTrue(res.passed, f"Clean compact fixtures must pass BF-ARCH-23: {res.findings}")

    def test_negative_portrait_perspective_fork_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/shells/compact/compact_chat_perspective.ts",
                "export type BadPerspective = 'chat_only' | 'process_tools';\n",
            )
            res = ca.check_bf_arch_23(ca.CheckContext(root=root))
            self.assertFalse(res.passed)
            msgs = "\n".join(f.message for f in res.findings)
            self.assertIn("[COMPACT_PERSPECTIVE_FORK]", msgs)
            self.assertIn("chat_only", msgs)
            self.assertIn("process_tools", msgs)

    def test_negative_duplicate_host_pill_in_compact_chat_header_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/shells/compact/CompactChatHeader.svelte",
                '<header><span class="ph-chat-host-pill">MacMini</span></header>\n',
            )
            res = ca.check_bf_arch_23(ca.CheckContext(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(any("[COMPACT_DUPLICATE_HOST_PILL]" in f.message for f in res.findings))

    def test_negative_duplicate_drawer_pair_nav_in_compact_left_drawer_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/shells/compact/CompactLeftDrawer.svelte",
                '<nav><button data-testid="phone-drawer-nav-pair">Scan Pair</button></nav>\n',
            )
            res = ca.check_bf_arch_23(ca.CheckContext(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(any("[COMPACT_DUPLICATE_DRAWER_PAIR]" in f.message for f in res.findings))


class TestBFArch33PlanAShiftLeftGuards(unittest.TestCase):
    def test_account_switch_purge_coverage_positive_and_negative(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(root, "packages/ui/src/bindings/account.svelte.ts", "export const accountStore = {};\n")
            _write(root, "packages/ui/src/bindings/vault.svelte.ts", "export const vaultStore = {};\n")
            _write(root, "packages/ui/src/bindings/secret_leak.svelte.ts", "export const leakStore = {};\n")
            _write(
                root,
                "packages/ui/src/bindings/account_switch_purge.ts",
                "import { vaultStore } from './vault.svelte';\nexport function purgeAccountStores() { vaultStore.reset(); }\n",
            )
            bad = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertFalse(bad.passed)
            self.assertTrue(any("[ACCOUNT_SWITCH_PURGE_COVERAGE]" in f.message and "secret_leak.svelte.ts" in f.message for f in bad.findings))

            # Imported without any reset/clear call MUST still fail (P2 R1230-063814)
            _write(
                root,
                "packages/ui/src/bindings/account_switch_purge.ts",
                "import { vaultStore } from './vault.svelte';\nimport { leakStore } from './secret_leak.svelte';\n"
                "export function purgeAccountStores() { vaultStore.reset(); void leakStore; }\n",
            )
            bad_unused = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertFalse(bad_unused.passed)
            self.assertTrue(any("[ACCOUNT_SWITCH_PURGE_COVERAGE]" in f.message and "secret_leak.svelte.ts" in f.message for f in bad_unused.findings))

            _write(
                root,
                "packages/ui/src/bindings/account_switch_purge.ts",
                "import { vaultStore } from './vault.svelte';\nimport { leakStore } from './secret_leak.svelte';\n"
                "export function purgeAccountStores() { vaultStore.reset(); leakStore.reset(); }\n",
            )
            ok = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertTrue(ok.passed, f"Expected PASS when all stateful stores purged: {ok.findings}")

    def test_drag_animation_fill_mode_positive_and_negative(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/shells/compact/DemoSheet.svelte",
                '<div class="ph-sheet-card" class:is-dragging={dragging} style:transform={dragY ? `translateY(${dragY}px)` : undefined}></div>\n',
            )
            _write(
                root,
                "packages/ui/src/shells/compact/demo_sheet.css",
                ".ph-sheet-card { animation: ph-sheet-up 260ms ease both; }\n",
            )
            bad = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertFalse(bad.passed)
            self.assertTrue(any("[DRAG_ANIMATION_FILL_MODE]" in f.message for f in bad.findings))

            # Positive 1: open animation uses backwards
            _write(
                root,
                "packages/ui/src/shells/compact/demo_sheet.css",
                ".ph-sheet-card { animation: ph-sheet-up 260ms ease backwards; }\n",
            )
            ok1 = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertTrue(ok1.passed, f"Expected PASS with backwards fill-mode: {ok1.findings}")

            # Positive 2: both + .is-dragging { animation: none; }
            _write(
                root,
                "packages/ui/src/shells/compact/demo_sheet.css",
                ".ph-sheet-card { animation: ph-sheet-up 260ms ease both; }\n.ph-sheet-card.is-dragging { animation: none; }\n",
            )
            ok2 = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertTrue(ok2.passed, f"Expected PASS with .is-dragging animation: none: {ok2.findings}")

    def test_phone_shell_touch_action_override_positive_and_negative(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "packages/ui/src/shells/compact/compact_shell.css",
                ".bf-phone-shell button { touch-action: manipulation; }\n",
            )
            bad = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertFalse(bad.passed)
            self.assertTrue(any("[PHONE_SHELL_TOUCH_ACTION_OVERRIDE]" in f.message for f in bad.findings))

            _write(
                root,
                "packages/ui/src/shells/compact/compact_shell.css",
                ".bf-phone-shell button:not(.ph-dock-center-btn) { touch-action: manipulation; }\n"
                ".bf-phone-shell .ph-dock-center-btn { touch-action: none; }\n",
            )
            ok = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertTrue(ok.passed, f"Expected PASS with :not(.ph-dock-center-btn) & touch-action:none: {ok.findings}")

    def test_android_proguard_jni_js_keep_positive_and_negative(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write(
                root,
                "clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt",
                "class MainActivity {\n  inner class JsBridgeProxy {\n    @JavascriptInterface fun call() {}\n  }\n}\n",
            )
            _write(
                root,
                "clients/mobile_shells/android/app/src/main/cpp/afar_android_jni.c",
                "JNIEXPORT void JNICALL Java_io_botflow_mobile_shell_bridges_AfarMobileNativeClient_nativeCreate(JNIEnv *env, jclass cls) {\n"
                '  (*env)->GetMethodID(env, cls, "onNativeState", "(I)V");\n}\n',
            )
            _write(root, "clients/mobile_shells/android/app/proguard-rules.pro", "# empty\n")
            bad = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertFalse(bad.passed)
            msgs = "\n".join(f.message for f in bad.findings)
            self.assertIn("[ANDROID_PROGUARD_JNI_JS_KEEP]", msgs)
            self.assertIn("JsBridgeProxy", msgs)
            self.assertIn("AfarMobileNativeClient", msgs)

            _write(
                root,
                "clients/mobile_shells/android/app/proguard-rules.pro",
                "-keep class io.botflow.mobile.shell.MainActivity$JsBridgeProxy { @android.webkit.JavascriptInterface <methods>; }\n"
                "-keep class io.botflow.mobile.shell.bridges.AfarMobileNativeClient { *; }\n",
            )
            ok = ca.check_bf_arch_33(ca.CheckContext(root=root))
            self.assertTrue(ok.passed, f"Expected PASS when ProGuard keeps both classes: {ok.findings}")


if __name__ == "__main__":
    unittest.main()
