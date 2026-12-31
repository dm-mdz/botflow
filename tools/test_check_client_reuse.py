#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Unit tests for tools/check_client_reuse.py (BF-ARCH-26 & Q5 exact SLOC baseline)."""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))
import check_client_reuse as ccr  # noqa: E402


class TestCheckClientReuse(unittest.TestCase):
    def test_01_f03e761b_or_v3_repo_baseline_counts_and_ag_guards(self) -> None:
        rep = ccr.compute_client_reuse_report(REPO_ROOT)
        self.assertTrue(rep["passed"], f"Baseline check_client_reuse failed: {rep}")
        da = rep["dimension_a"]
        if rep["layout_mode"] == "legacy_f03e761b":
            self.assertEqual(da["web_active"]["files"], 428)
            self.assertEqual(da["web_active"]["sloc"], 94281)
            self.assertEqual(da["native_shells"]["files"], 78)
            self.assertEqual(da["native_shells"]["sloc"], 16450)
            self.assertEqual(da["all_active"]["files"], 506)
            self.assertEqual(da["all_active"]["sloc"], 110731)
            self.assertEqual(da["separate_notes"]["ohos_napi_cpp"]["files"], 3)
            self.assertEqual(da["separate_notes"]["ohos_napi_cpp"]["sloc"], 1198)
            self.assertGreaterEqual(da["separate_notes"]["style_sloc"], 21000)
        self.assertEqual(rep["dimension_b"]["total_actions"], 24)
        self.assertEqual(rep["dimension_b"]["R_action_verified"], "0/24")

    def test_02_v3_layout_dual_shell_attribution_exclusions_and_thresholds(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bf_reuse_v3_") as td:
            root = Path(td)
            (root / "tools").mkdir(parents=True)
            shutil.copy2(REPO_ROOT / "tools" / "arch_client_layers.json", root / "tools" / "arch_client_layers.json")

            # Protocol gen + .d.ts + css + tests MUST be excluded from logic SLOC
            (root / "packages/core/protocol").mkdir(parents=True)
            (root / "packages/core/protocol/rpc.gen.ts").write_text("export const A = 1;\n" * 50, encoding="utf-8")
            (root / "packages/core/transport").mkdir(parents=True)
            (root / "packages/core/transport/rpc_client.ts").write_text(
                "// comment ignored\n/* block */\n" + "export const c = 1;\n" * 60, encoding="utf-8"
            )
            (root / "packages/core/transport/types.d.ts").write_text("export type X = string;\n" * 40, encoding="utf-8")
            (root / "packages/core/state/chat").mkdir(parents=True)
            (root / "packages/core/state/chat/send_message.ts").write_text(
                "export const send = 'chat.msg.send';\n" * 40, encoding="utf-8"
            )
            (root / "packages/core/__tests__").mkdir(parents=True)
            (root / "packages/core/__tests__/send.test.ts").write_text("expect(1).toBe(1);\n" * 100, encoding="utf-8")

            # Shared UI component reachable by BOTH wide & compact stays in S_shared_ui;
            # component reachable ONLY by wide is reattributed to S_wide (AG-02)!
            (root / "packages/ui/src/components/chat").mkdir(parents=True)
            (root / "packages/ui/src/components/chat/SharedBubble.svelte").write_text(
                "<script>\n" + "const a = 1;\n" * 20 + "</script>\n<style>\n.x { color: red; }\n</style>\n",
                encoding="utf-8",
            )
            (root / "packages/ui/src/components/chat/WideOnlyWidget.svelte").write_text(
                "<script>\n" + "const w = 1;\n" * 10 + "</script>\n", encoding="utf-8"
            )
            (root / "packages/ui/src/shells/wide").mkdir(parents=True)
            (root / "packages/ui/src/shells/wide/WideShell.svelte").write_text(
                "<script>\nimport SharedBubble from '../../components/chat/SharedBubble.svelte';\n"
                "import WideOnlyWidget from '../../components/chat/WideOnlyWidget.svelte';\n"
                "console.log(SharedBubble, WideOnlyWidget);\n</script>\n",
                encoding="utf-8",
            )
            (root / "packages/ui/src/shells/compact").mkdir(parents=True)
            (root / "packages/ui/src/shells/compact/CompactShell.svelte").write_text(
                "<script>\nimport SharedBubble from '../../components/chat/SharedBubble.svelte';\n"
                "console.log(SharedBubble);\n</script>\n",
                encoding="utf-8",
            )
            (root / "packages/ui/src/styles").mkdir(parents=True)
            (root / "packages/ui/src/styles/tokens.css").write_text(":root { --a: 1; }\n" * 25, encoding="utf-8")

            # Native shells + excluded OHOS index.d.ts + separate OHOS NAPI cpp
            (root / "clients/mobile_shells/bridge").mkdir(parents=True)
            (root / "clients/mobile_shells/bridge/bf_mobile_host_shim.js").write_text("const s = 1;\n" * 10, encoding="utf-8")
            (root / "clients/mobile_shells/harmonyos/entry/src/main/ets").mkdir(parents=True)
            (root / "clients/mobile_shells/harmonyos/entry/src/main/ets/Index.ets").write_text("const e = 1;\n" * 10, encoding="utf-8")
            (root / "clients/mobile_shells/harmonyos/entry/src/main/ets/index.d.ts").write_text("declare const d: number;\n" * 39, encoding="utf-8")
            (root / "clients/mobile_shells/harmonyos/entry/src/main/cpp").mkdir(parents=True)
            (root / "clients/mobile_shells/harmonyos/entry/src/main/cpp/afar.cpp").write_text("int x = 1;\n" * 30, encoding="utf-8")

            rep = ccr.compute_client_reuse_report(root, enforce_t2=True)
            self.assertTrue(rep["passed"], f"Clean v3 fixture should pass T2: {rep}")
            da = rep["dimension_a"]
            self.assertEqual(da["buckets"]["S_shared_ui"]["files"], 1)
            self.assertEqual(da["buckets"]["S_wide"]["files"], 2)  # WideShell + reattributed WideOnlyWidget
            self.assertEqual(da["buckets"]["S_compact"]["files"], 1)
            self.assertEqual(da["native_shells"]["sloc"], 20)  # excludes index.d.ts and afar.cpp
            self.assertEqual(da["separate_notes"]["ohos_napi_cpp"]["sloc"], 30)
            self.assertEqual(rep["anti_gaming"]["AG-02"]["reattributed_count"], 1)
            self.assertEqual(rep["anti_gaming"]["AG-04"]["protocol_gen_excluded_files"], 1)

            # Negative 1: unmapped file triggers AG-07 fail
            (root / "packages/ui/src/rogue").mkdir(parents=True)
            (root / "packages/ui/src/rogue/stray.ts").write_text("export const z = 1;\n", encoding="utf-8")
            rep_unmapped = ccr.compute_client_reuse_report(root)
            self.assertFalse(rep_unmapped["passed"])
            self.assertFalse(rep_unmapped["anti_gaming"]["AG-07"]["passed"])
            (root / "packages/ui/src/rogue/stray.ts").unlink()

            # Negative 2: compact bypass || 0.28 fails AG-06 under enforce_t2
            (root / "packages/ui/src/shells/compact/CompactShell.svelte").write_text(
                "<script>\nimport SharedBubble from '../../components/chat/SharedBubble.svelte';\n"
                "const ratio = raw || 0.28;\nconsole.log(SharedBubble, ratio);\n</script>\n",
                encoding="utf-8",
            )
            rep_bypass = ccr.compute_client_reuse_report(root, enforce_t2=True)
            self.assertFalse(rep_bypass["passed"])
            self.assertFalse(rep_bypass["anti_gaming"]["AG-06"]["passed"])

            # Negative 3: evidence JSON binding for Dimension B R_action_verified
            ev_path = root / "qc_evidence.json"
            ev_path.write_text(
                json.dumps(
                    {
                        "records": [
                            {
                                "action_id": "ACT-01",
                                "platform": "ios",
                                "source_sha": "abc123",
                                "artifact_sha256": "deadbeef",
                                "case_id": "TC-PH-03",
                                "status": "PASS",
                            }
                        ]
                    }
                ),
                encoding="utf-8",
            )
            rep_ev = ccr.compute_client_reuse_report(root, evidence_json=ev_path)
            self.assertEqual(rep_ev["dimension_b"]["R_action_verified"], "1/24")

    def test_03_cli_json_invocation(self) -> None:
        cp = subprocess.run(
            [sys.executable, str(REPO_ROOT / "tools" / "check_client_reuse.py"), "--client-reuse-report", "--json", "--root", str(REPO_ROOT)],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(cp.returncode, 0, cp.stderr)
        doc = json.loads(cp.stdout)
        self.assertIn("dimension_a", doc)
        self.assertIn("dimension_b", doc)
        self.assertIn("anti_gaming", doc)


if __name__ == "__main__":
    unittest.main(verbosity=2)
