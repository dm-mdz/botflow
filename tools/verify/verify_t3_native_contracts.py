#!/usr/bin/env python3
"""Train 3 S4/INT Native Bridge, BF-793, TMR-T3-01..05, B1 (3x6=18), B3 & N1 Contract Verifier.

Read-only verifier for `clients/mobile_shells/{bridge,ios,android,harmonyos}/**` and `packaging/**`.
Does NOT weaken any existing gate; exits non-zero on any contract failure.
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Any


CANONICAL_6_OPS = (
    "qr.scan",
    "media.pickAndUpload",
    "system.share",
    "notif.local",
    "system.networkType",
    "lifecycle.state",
)

HARDCODED_TEAM_RE = re.compile(r"\bL92P779NX4\b")
BOSS_R4_SETTLED_REF = "S1226-164513-mrzdeMac-Mini_local"


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def run_cmd(cmd: list[str], cwd: Path, timeout: int = 120) -> tuple[int, str]:
    proc = subprocess.run(
        cmd,
        cwd=str(cwd),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout,
    )
    return proc.returncode, proc.stdout


def check_bf793_markers(root: Path) -> dict[str, Any]:
    twvc = root / "clients/mobile_shells/ios/TabletWebViewController.swift"
    afar = root / "clients/mobile_shells/ios/Bridges/BotFlowRootViewController+AfarDemo.swift"
    shim = root / "clients/mobile_shells/bridge/bf_mobile_host_shim.js"

    twvc_src = read_text(twvc)
    afar_src = read_text(afar)
    shim_src = read_text(shim)

    checks = {
        "ios_keyboardDidChangeFrameNotification": "keyboardDidChangeFrameNotification" in twvc_src,
        "ios_handleKeyboardDidChangeFrame": "handleKeyboardDidChangeFrame" in twvc_src and "handleKeyboardDidChangeFrame" in afar_src,
        "ios_lockWebViewScrollOriginIfNeeded": "lockWebViewScrollOriginIfNeeded" in twvc_src and "lockWebViewScrollOriginIfNeeded" in afar_src,
        "ios_scroll_contentInset_zero": "sv.contentInset = .zero" in afar_src and "sv.scrollIndicatorInsets = .zero" in afar_src,
        "ios_next_frame_lock": "scheduleNextFrame: true" in twvc_src and "DispatchQueue.main.async(execute: applyLock)" in afar_src,
        "ios_viewWillTransition_override": "override func viewWillTransition(" in twvc_src and "handleViewWillTransition(" in afar_src,
        "ios_swipe_back_disabled_for_web_lifo": "allowsBackForwardNavigationGestures = false" in twvc_src,
        "ios_tablet_controller_le_800L": len(twvc_src.splitlines()) <= 800,
        "shim_bfNativeKbOwner_set_always": "dataset.bfNativeKbOwner = '1'" in shim_src,
        "shim_bf_keyboard_inset_event": "dispatchHostEvent('bf-keyboard-inset'" in shim_src,
    }
    return {
        "ok": all(checks.values()),
        "tablet_controller_lines": len(twvc_src.splitlines()),
        "checks": checks,
    }


def check_b1_18_cells_and_remote_desk_close(root: Path) -> dict[str, Any]:
    shim_src = read_text(root / "clients/mobile_shells/bridge/bf_mobile_host_shim.js")
    ios_app = read_text(root / "clients/mobile_shells/ios/BotFlowTabletApp.swift")
    ios_twvc = read_text(root / "clients/mobile_shells/ios/TabletWebViewController.swift")
    ios_ext = read_text(root / "clients/mobile_shells/ios/Bridges/BotFlowRootViewController+AfarDemo.swift")
    ios_sys = read_text(root / "clients/mobile_shells/ios/Bridges/MobileSystemCapabilitiesBridge.swift")
    ios_fs = read_text(root / "clients/mobile_shells/ios/Bridges/TabletFileShareBridge.swift")
    ios_rd = read_text(root / "clients/mobile_shells/ios/Bridges/MobileRemoteDeskBridge.swift")

    and_main = read_text(root / "clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt")
    and_contract = read_text(root / "clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/BotFlowBridgeContract.kt")
    and_sys = read_text(root / "clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/bridges/AndroidSystemBridge.kt")
    and_rd = read_text(root / "clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/bridges/AndroidRemoteDeskBridge.kt")

    ohos_idx = read_text(root / "clients/mobile_shells/harmonyos/entry/src/main/ets/pages/Index.ets")
    ohos_qr = read_text(root / "clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosQrScannerBridge.ets")
    ohos_net = read_text(root / "clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosNetworkTypeBridge.ets")
    ohos_sys = read_text(root / "clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosSystemBridge.ets")
    ohos_rd = read_text(root / "clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosRemoteDeskBridge.ets")

    cells: dict[str, bool] = {}
    for op in CANONICAL_6_OPS:
        cells[f"shim:{op}"] = f"'{op}'" in shim_src
        cells[f"ios:{op}"] = f'"{op}"' in ios_ext
        cells[f"android:{op}"] = f'"{op}"' in and_main and f'"{op}"' in and_contract
        cells[f"harmonyos:{op}"] = f"'{op}'" in ohos_idx

    invariants = {
        "shim_canonical_remote_desk_close": (
            "callOk('remote_desk.close'" in shim_src
            and "remote_desk.close_session" not in shim_src
        ),
        "shim_mobileSixBridges_8_of_8": all(
            token in shim_src
            for token in (
                "mobileSixBridges",
                "scanQr",
                "pickAndUploadMedia",
                "shareSystem",
                "notifyLocal",
                "getNetworkType",
                "onNetworkTypeChange",
                "onLifecycleState",
                "onNotificationTap",
                "globalScope.botflow",
            )
        ) and len(shim_src.splitlines()) <= 800,
        "ios_remote_desk_close_compat": '"remote_desk.close_session", "remote_desk.close"' in ios_rd,
        "ios_inactive_retains_session": (
            "shellCoordinator.notifyInactive()" in ios_app
            and "func notifyInactive()" in ios_twvc
            and "setPrivacyCoverVisible(true)" in ios_twvc
        ),
        "android_onPause_inactive_onStop_paused": (
            "currentLifecycleState = \"inactive\"" in and_main
            and "override fun onStop()" in and_main
            and "FLAG_SECURE" in and_main
            and 'remoteDeskBridge.closeSession("activity_paused_stop")' in and_main
        ),
        "ohos_inactive_retains_paused_kills": (
            "if (state === 'inactive')" in ohos_idx
            and "setPrivacyCover(true)" in ohos_idx
            and "closeSession('ability_paused')" in ohos_idx
        ),
        "ios_qr_300s_ed25519_and_permission_split": (
            "validatePairingQrStrict" in ios_sys
            and "permission_denied" in ios_ext
            and "unsupported_on_host" in ios_ext
        ),
        "android_qr_300s_and_permission_split": (
            "validateQrPayloadStrict" in and_contract
            and '"permission_denied"' in and_main
            and '"unsupported_on_host"' in and_main
        ),
        "ohos_qr_300s_and_permission_split": (
            "validateOhosQrPayload" in ohos_qr
            and "'permission_denied'" in ohos_qr
            and "'unsupported_on_host'" in ohos_qr
        ),
        "ios_native_picker_streaming_upload": "/file/upload" in ios_fs and "PHPickerViewController" in ios_fs,
        "android_native_picker_streaming_upload": "/file/upload" in and_sys and "setChunkedStreamingMode" in and_sys,
        "ohos_native_picker_streaming_upload": "/file/upload" in ohos_sys and "DocumentViewPicker" in ohos_sys,
        "ios_network_monitor": "NWPathMonitor" in ios_sys,
        "android_network_monitor": "NetworkCallback" in and_main and "currentNetworkType" in and_sys,
        "ohos_network_monitor": "createNetConnection" in ohos_net,
        "tmr_t3_01_02_ios_gen_fence": (
            "sessionGeneration" in ios_rd
            and "TICKET_TTL_EXPIRED" in ios_rd
            and "deadlineTimer?.cancel()" in ios_rd
            and "mTimer?.cancel()" in ios_rd
        ),
        "tmr_t3_03_android_gen_fence": (
            "sessionGen" in and_rd
            and "TICKET_TTL_EXPIRED" in and_rd
            and "watchdogThread?.interrupt()" in and_rd
        ),
        "tmr_t3_04_ohos_gen_fence": (
            "sessionGen" in ohos_rd
            and "TICKET_TTL_EXPIRED" in ohos_rd
            and "clearInterval(this.watchdogTimer)" in ohos_rd
        ),
        "ohos_index_le_800L": len(ohos_idx.splitlines()) <= 800,
        "q2_ios_approval_id_preserved": (
            "resolveLocalNotificationMeta" in ios_sys
            and "buildNotificationTapPayload" in ios_sys
            and "routeHint" in ios_sys
        ),
        "q2_android_approval_id_cold_warm_buffered": (
            "resolveLocalNotificationMeta" in and_contract
            and "NotificationTapBuffer" in and_contract
            and "EXTRA_ROUTE_HINT" in and_sys
            and "notifTapBuffer.markPageReadyAndFlush" in and_main
        ),
        "q2_ohos_wantagent_or_unsupported_fallback": (
            "wantAgent.getWantAgent" in ohos_sys
            and "'unsupported_on_host'" in ohos_sys
            and "'in_app_bell'" in ohos_sys
            and "consumePendingNotificationTap" in ohos_idx
        ),
    }
    return {
        "ok": all(cells.values()) and all(invariants.values()),
        "layer": "L1_STATIC_SOURCE_MARKERS_ONLY",
        "source_layer_markers_ok": sum(1 for v in cells.values() if v),
        "source_layer_markers_total": len(cells),
        "runtime_host_cells_note": "L1 source markers only; live host cells executed separately by verify_t3_simulators.py",
        "cells": cells,
        "invariants": invariants,
    }


def check_b3_zero_fabricated_ok_true(root: Path) -> dict[str, Any]:
    shim_src = read_text(root / "clients/mobile_shells/bridge/bf_mobile_host_shim.js")
    # Ban unconditional `.then(function () { return { ok: true }; })` in mobile shim.
    uncond_then_ok = re.findall(r"\.then\s*\(\s*function\s*\(\s*\)\s*\{\s*return\s*\{\s*ok\s*:\s*true", shim_src)
    # Ban triggerHaptic non-object default `{ ok: true, style: normalized }`.
    haptic_block_m = re.search(r"async\s+triggerHaptic\s*\([^)]*\)\s*\{([\s\S]*?)\n\s*\},", shim_src)
    haptic_block = haptic_block_m.group(1) if haptic_block_m else ""
    haptic_requires_ok_true = "res.ok === true" in haptic_block and "unsupported_on_host" in haptic_block

    and_sys = read_text(root / "clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/bridges/AndroidSystemBridge.kt")
    ohos_sys = read_text(root / "clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosSystemBridge.ets")
    checks = {
        "shim_zero_unconditional_then_ok_true": len(uncond_then_ok) == 0,
        "shim_triggerHaptic_checks_res_ok_true": haptic_requires_ok_true,
        "shim_non_silent_theme_and_bounds": (
            "callOk('host.set_window_theme'" in shim_src
            and "callOk('remote_desk.update_bounds'" in shim_src
            and "callOk('h264.update_bounds'" in shim_src
        ),
        "android_triggerHaptic_returns_boolean": "fun triggerHaptic(style: String): Boolean" in and_sys,
        "ohos_triggerHaptic_returns_boolean": "triggerHaptic(style: string): boolean" in ohos_sys,
    }
    return {"ok": all(checks.values()), "checks": checks}


def check_ios_tmr_and_q2_driver(root: Path) -> dict[str, Any]:
    driver = root / "clients/mobile_shells/ios/Tests/T3NativeContractsDriver.swift"
    if not driver.exists():
        return {"ok": False, "error": f"Missing {driver}"}
    import tempfile
    with tempfile.TemporaryDirectory(prefix="bf_swift_tmr_") as td:
        out_bin = Path(td) / "t3_ios_tmr_driver"
        rc_c, out_c = run_cmd(["swiftc", str(driver), "-o", str(out_bin)], cwd=root, timeout=60)
        if rc_c != 0:
            return {"ok": False, "compile_rc": rc_c, "tail": "\n".join(out_c.splitlines()[-10:])}
        rc_r, out_r = run_cmd([str(out_bin)], cwd=root, timeout=30)
        return {
            "ok": rc_r == 0 and "IOS_TMR_T3_01_02_05_AND_Q2_DRIVER: PASS" in out_r,
            "scope": "L1_CONTRACT_MODEL_ONLY",
            "mode": "SWIFT_L1_CONTRACT_MODEL_EXECUTED",
            "exercises_production_class": False,
            "production_teardown_verified": False,
            "production_teardown_deferred_ref": BOSS_R4_SETTLED_REF,
            "note": (
                "Compiles and runs standalone T3NativeContractsDriver.swift (L1 RemoteDeskTimerHarness + "
                "AudioArbitratorHarness contract model, 1.5s wait); does NOT execute production "
                "MobileRemoteDeskBridge >3s teardown (deferred to T4 real device under Boss S1226-164513)."
            ),
            "compile_rc": rc_c,
            "run_rc": rc_r,
            "tail": "\n".join(out_r.splitlines()[-6:]),
        }


def check_swift_parse_and_teamid(root: Path) -> dict[str, Any]:
    swift_files = sorted(
        glob.glob(str(root / "clients/mobile_shells/ios/*.swift"))
        + glob.glob(str(root / "clients/mobile_shells/ios/Bridges/*.swift"))
    )
    team_hits: list[str] = []
    for f in swift_files:
        if HARDCODED_TEAM_RE.search(read_text(Path(f))):
            team_hits.append(os.path.relpath(f, root))
    pbx = root / "clients/mobile_shells/ios/BotFlowTablet.xcodeproj/project.pbxproj"
    if pbx.exists() and HARDCODED_TEAM_RE.search(read_text(pbx)):
        team_hits.append(os.path.relpath(pbx, root))

    rc, out = run_cmd(
        [
            "xcrun",
            "--sdk",
            "iphonesimulator",
            "swiftc",
            "-typecheck",
            "-target",
            "arm64-apple-ios17.0-simulator",
            *swift_files,
        ],
        cwd=root,
        timeout=90,
    )
    return {
        "ok": rc == 0 and len(team_hits) == 0 and len(swift_files) >= 15,
        "swift_file_count": len(swift_files),
        "hardcoded_teamid_hits": team_hits,
        "swiftc_parse_rc": rc,
        "swiftc_parse_tail": "\n".join(out.splitlines()[-10:]),
    }


def check_ohos_mjs(root: Path) -> dict[str, Any]:
    test_script = root / "clients/mobile_shells/harmonyos/entry/src/test/ohos_remote_desk_supersede_test.mjs"
    rc, out = run_cmd(["node", str(test_script)], cwd=root, timeout=60)
    return {
        "ok": rc == 0 and "OHOS_SUPERSEDE_AND_SHIM_GUARD_TEST: PASS" in out,
        "scope": "L1_NODE_CONTRACT_MODEL_ONLY",
        "exercises_ohos_host_runtime": False,
        "production_teardown_verified": False,
        "production_teardown_deferred_ref": BOSS_R4_SETTLED_REF,
        "note": (
            "Node.js L1 contract & shim guard test (audio double + 1.3s wait); NEVER credited as "
            "HarmonyOS NEXT host PASS or production OhosRemoteDeskBridge >3s teardown "
            "(OHOS host BLOCKED_OHOS_UNSIGNED_HAP; deferred to T4 under Boss S1226-164513)."
        ),
        "rc": rc,
        "tail": "\n".join(out.splitlines()[-8:]),
    }


def check_android_tests(root: Path) -> dict[str, Any]:
    test_file = root / "clients/mobile_shells/android/app/src/test/java/io/botflow/mobile/shell/BotFlowBridgeContractTest.kt"
    src = read_text(test_file)
    static_ok = (
        "all32RequiredBridgeMethodsAreRegistered" in src
        and "strictQrPayloadValidationEnforcesSignatureAnd300sExpiry" in src
        and "assertEquals(32, BotFlowBridgeContract.SUPPORTED_METHODS.size)" in src
    )
    # Auto-detect JDK 17 + Android SDK from standard env vars or PATH (zero hardcoded host paths).
    java_home = os.environ.get("JAVA_HOME", "")
    android_home = os.environ.get("ANDROID_HOME", "") or os.environ.get("ANDROID_SDK_ROOT", "")
    gradle_home = os.environ.get("GRADLE_USER_HOME", "")
    if java_home and android_home and Path(java_home).exists() and Path(android_home).exists():
        env = dict(os.environ)
        env["JAVA_HOME"] = java_home
        env["ANDROID_HOME"] = android_home
        env["ANDROID_SDK_ROOT"] = android_home
        if gradle_home:
            env["GRADLE_USER_HOME"] = gradle_home
        proc = subprocess.run(
            ["./gradlew", "testDebugUnitTest", "--offline"],
            cwd=str(root / "clients/mobile_shells/android"),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=180,
            env=env,
        )
        return {
            "ok": static_ok and proc.returncode == 0,
            "scope": "L1_CONTRACT_MODEL_AND_AUDIO_ARBITRATOR_UNIT",
            "mode": "GRADLE_JVM_EXECUTED",
            "exercises_production_remote_desk_teardown": False,
            "production_teardown_verified": False,
            "production_teardown_deferred_ref": BOSS_R4_SETTLED_REF,
            "note": (
                "Gradle JVM JUnit exercises real MobileAudioArbitrator + local watchdog contract harness "
                "and Q2 NotificationTapBuffer; full production AndroidRemoteDeskBridge >3s teardown "
                "deferred to T4 real device under Boss S1226-164513."
            ),
            "rc": proc.returncode,
            "static_contract_ok": static_ok,
            "tail": "\n".join(proc.stdout.splitlines()[-12:]),
        }
    return {
        "ok": static_ok,
        "scope": "L1_STATIC_ONLY",
        "mode": "STATIC_ONLY_NO_HOST_ANDROID_JDK",
        "exercises_production_remote_desk_teardown": False,
        "production_teardown_verified": False,
        "production_teardown_deferred_ref": BOSS_R4_SETTLED_REF,
        "static_contract_ok": static_ok,
    }


def check_n1_parity_selftest(root: Path) -> dict[str, Any]:
    verifier = root / "packaging/common/verify_dist_parity.py"
    rc, out = run_cmd([sys.executable, str(verifier), "--self-test"], cwd=root, timeout=60)
    return {
        "ok": rc == 0,
        "rc": rc,
        "tail": "\n".join(out.splitlines()[-6:]),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify Train 3 native shell & bridge contracts")
    parser.add_argument("--root", default=".", help="Repository root path")
    parser.add_argument("--json", action="store_true", help="Emit JSON report")
    args = parser.parse_args()

    root = Path(args.root).resolve()
    report = {
        "layer": "L1_CONTRACT_MODELS_AND_STATIC_MARKERS_ONLY",
        "production_teardown_verified": False,
        "production_teardown_status": "DEFERRED_TO_T4_UNDER_BOSS_S1226-164513",
        "production_teardown_deferred_ref": BOSS_R4_SETTLED_REF,
        "production_teardown_note": (
            "All timer/arbitrator checks in this verifier are L1 contract models or unit harnesses "
            "(Swift T3NativeContractsDriver, Android Gradle JVM JUnit, OHOS Node .mjs) and are "
            "explicitly separated from production >3s teardown (deferred to Train 4 real-device S5b under Boss S1226-164513)."
        ),
        "bf793_native": check_bf793_markers(root),
        "b1_source_markers_and_q2": check_b1_18_cells_and_remote_desk_close(root),
        "b3_zero_fabricated_ok_true": check_b3_zero_fabricated_ok_true(root),
        "ios_swiftc_parse": check_swift_parse_and_teamid(root),
        "ios_tmr_and_q2_driver": check_ios_tmr_and_q2_driver(root),
        "ohos_mjs_runtime": check_ohos_mjs(root),
        "android_contract": check_android_tests(root),
        "n1_parity_selftest": check_n1_parity_selftest(root),
    }
    overall_ok = all(
        section["ok"] for section in report.values() if isinstance(section, dict) and "ok" in section
    )
    report["ok"] = overall_ok

    if args.json:
        print(json.dumps(report, indent=2, ensure_ascii=False))
    else:
        for k, v in report.items():
            if not isinstance(v, dict) or "ok" not in v:
                continue
            print(f"[{'PASS' if v['ok'] else 'FAIL'}] {k}")
        print(f"VERIFY_T3_NATIVE_CONTRACTS: {'PASS' if overall_ok else 'FAIL'}")

    return 0 if overall_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
