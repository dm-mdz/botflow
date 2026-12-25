#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BF-361 Positive & Negative-Injection Verification Suite for tools/check_arch.py:
  1. BF-ARCH-05: src/main*.c combined ratchet (<=596L) & spillover file-set lock
  2. BF-ARCH-02: src/main* & src/api/ cross-layer raw SELECT/JOIN ratchet (0 historical) + --strict-reads
  3. BF-ARCH-05: >1450L C files & >95% module budget ceiling-skirting [WARN] + --json + --strict-skirting

All mutations execute strictly inside tempfile.TemporaryDirectory() and leave the repo untouched.
"""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any

import importlib.util

REPO_ROOT = Path(__file__).resolve().parent.parent
CHECK_ARCH = REPO_ROOT / "tools" / "check_arch.py"
_SPEC = importlib.util.spec_from_file_location("check_arch", CHECK_ARCH)
assert _SPEC is not None and _SPEC.loader is not None
ca = importlib.util.module_from_spec(_SPEC)
sys.modules["check_arch"] = ca
_SPEC.loader.exec_module(ca)


def run_cli(*args: str, root: Path, as_json: bool = False) -> tuple[int, dict[str, Any] | None, str, str]:
    cmd = [sys.executable, str(CHECK_ARCH), "--root", str(root), *args]
    if as_json:
        cmd.append("--json")
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    payload: dict[str, Any] | None = None
    if as_json:
        payload = json.loads(proc.stdout)
    return proc.returncode, payload, proc.stdout, proc.stderr


def copy_min_c_repo(dst: Path) -> None:
    """Create a lightweight isolated temp repo with real src/main*.c, src/api/, and tools baseline."""
    (dst / "src").mkdir(parents=True, exist_ok=True)
    for mf in (REPO_ROOT / "src").glob("main*.c"):
        shutil.copy2(mf, dst / "src" / mf.name)
    api_src = REPO_ROOT / "src" / "api"
    if api_src.is_dir():
        shutil.copytree(api_src, dst / "src" / "api")
    (dst / "tools").mkdir(parents=True, exist_ok=True)
    shutil.copy2(
        REPO_ROOT / "tools" / "arch_sql_read_baseline.json",
        dst / "tools" / "arch_sql_read_baseline.json",
    )


def find_gate(payload: dict[str, Any], gate_id: str) -> dict[str, Any]:
    for g in payload["gates"]:
        if g["gate"] == gate_id:
            return g
    raise AssertionError(f"Gate {gate_id} not found")


class TestBF361ArchHardening(unittest.TestCase):
    def test_01_real_repo_passes_strict_periodic_and_emits_skirting_json(self) -> None:
        rc, payload, _, stderr = run_cli("--all", "--strict-periodic", root=REPO_ROOT, as_json=True)
        self.assertEqual(rc, 0, f"Expected 18/18 PASS, stderr={stderr}")
        assert payload is not None
        self.assertTrue(payload["ok"])
        self.assertEqual(payload["passed_count"], 18)
        self.assertEqual(payload["total_count"], 18)
        self.assertIsInstance(payload.get("ceiling_skirting"), list)
        self.assertEqual(payload["ceiling_skirting"], [])
        g05 = find_gate(payload, "BF-ARCH-05")
        self.assertTrue(g05["passed"])
        self.assertIn(f"/{ca.MAIN_GROUP_MAX_LINES}L/2 files", g05["summary"])
        self.assertIn("ceiling-skirting=0", g05["summary"])
        self.assertEqual(g05["ceiling_skirting"], payload["ceiling_skirting"])
        self.assertEqual(g05["known_parasites"], 0)

        # Text mode passes cleanly with 0 ceiling-skirting and omits [bloat-report] by default
        rc_txt, _, out_txt, _ = run_cli("--all", "--strict-periodic", root=REPO_ROOT, as_json=False)
        self.assertEqual(rc_txt, 0)
        self.assertIn("ceiling-skirting=0", out_txt)
        self.assertNotIn("[WARN] ceiling-skirting", out_txt)
        self.assertNotIn("[bloat-report]", out_txt)

    def test_02_vuln1_main_group_new_spillover_file_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            copy_min_c_repo(root)

            # Even if main_hooks.c shrinks so combined lines stay <= 2860, a new src/main_extra.c MUST fail
            hooks = root / "src" / "main_hooks.c"
            hooks_lines = hooks.read_text(encoding="utf-8").splitlines()
            hooks.write_text("\n".join(hooks_lines[:-20]) + "\n", encoding="utf-8")
            (root / "src" / "main_extra.c").write_text("int bf_extra_stub(void) { return 0; }\n", encoding="utf-8")

            res = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(
                any(f.file == "src/main_extra.c" and "spillover" in f.message for f in res.findings),
                f"Expected spillover file lock failure, got: {res.findings}",
            )

    def test_03_vuln1_main_group_added_line_exceeds_ratchet_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            copy_min_c_repo(root)

            hooks = root / "src" / "main_hooks.c"
            cur_total = sum(ca.count_lines(p) for p in (root / "src").glob("main*.c"))
            pad_lines = max(1, ca.MAIN_GROUP_MAX_LINES - cur_total + 1)
            hooks.write_text(
                hooks.read_text(encoding="utf-8") + ("/* +1 line */\n" * pad_lines),
                encoding="utf-8",
            )

            res = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res.passed)
            expected_over = str(cur_total + pad_lines)
            expected_max = str(ca.MAIN_GROUP_MAX_LINES)
            self.assertTrue(
                any(f.file == "src/main*.c" and expected_over in f.message and expected_max in f.message for f in res.findings),
                f"Expected combined ratchet failure ({expected_over} > {expected_max}), got: {res.findings}",
            )

    def test_04_vuln2_cross_layer_select_and_join_blocked_while_proxy_own_allowed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            copy_min_c_repo(root)

            # Baseline alone must pass BF-ARCH-02 with 0 cross-layer raw SELECTs (BF-362 cleared)
            res_ok = ca.check_bf_arch_02(ca.CheckContext(root=root))
            self.assertTrue(res_ok.passed, f"Baseline should pass: {res_ok.findings}")
            self.assertEqual(len(res_ok.extra["cross_layer_reads"]), 0)

            # Positive: api/proxy reading its own 3 tables MUST pass
            proxy_ok = root / "src" / "api" / "proxy" / "bf_proxy_read_ok.c"
            proxy_ok.write_text(
                'const char *a = "SELECT * FROM proxy_config";\n'
                'const char *b = "SELECT * FROM proxy_upstream u JOIN proxy_req_log l ON l.id = u.id";\n',
                encoding="utf-8",
            )
            res_proxy = ca.check_bf_arch_02(ca.CheckContext(root=root))
            self.assertTrue(res_proxy.passed, f"api/proxy own 3 tables must pass: {res_proxy.findings}")

            # Negative 1: new raw SELECT * FROM chat_msg under src/api/ -> FAIL
            bad_api = root / "src" / "api" / "local_rpc" / "bf_bad_read.c"
            bad_api.write_text('const char *q = "SELECT * FROM chat_msg WHERE id=?1;";\n', encoding="utf-8")
            res_bad1 = ca.check_bf_arch_02(ca.CheckContext(root=root))
            self.assertFalse(res_bad1.passed)
            self.assertTrue(
                any(f.file == "src/api/local_rpc/bf_bad_read.c" and "chat_msg" in f.message for f in res_bad1.findings),
                f"Expected chat_msg read violation, got: {res_bad1.findings}",
            )
            bad_api.unlink()

            # Negative 2: new JOIN on chat_bot in src/main_hooks.c -> FAIL
            hooks = root / "src" / "main_hooks.c"
            hooks.write_text(
                hooks.read_text(encoding="utf-8")
                + '\nconst char *q_join = "SELECT 1 FROM sqlite_master m JOIN chat_bot b ON 1=1";\n',
                encoding="utf-8",
            )
            res_bad2 = ca.check_bf_arch_02(ca.CheckContext(root=root))
            self.assertFalse(res_bad2.passed)
            self.assertTrue(
                any(f.file == "src/main_hooks.c" and "chat_bot" in f.message for f in res_bad2.findings),
                f"Expected main_hooks JOIN violation, got: {res_bad2.findings}",
            )

    def test_05_vuln2_strict_reads_passes_with_zero_historical_sites(self) -> None:
        rc, payload, _, stderr = run_cli("--all", "--strict-periodic", "--strict-reads", root=REPO_ROOT, as_json=True)
        self.assertEqual(rc, 0, f"Expected 18/18 PASS with 0 cross-layer reads, stderr={stderr}")
        assert payload is not None
        g02 = find_gate(payload, "BF-ARCH-02")
        self.assertTrue(g02["passed"])
        self.assertEqual(g02["findings"], [])
        self.assertEqual(g02["cross_layer_reads"], [])

        # Negative injection: strict_reads must still reject any injected raw SELECT
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            copy_min_c_repo(root)
            bad_api = root / "src" / "api" / "local_rpc" / "bf_strict_read_probe.c"
            bad_api.write_text('const char *q = "SELECT proj_id FROM chat_conv WHERE id=?1;";\n', encoding="utf-8")
            res_strict = ca.check_bf_arch_02(ca.CheckContext(root=root, strict_reads=True))
            self.assertFalse(res_strict.passed)
            self.assertTrue(any("chat_conv" in f.message for f in res_strict.findings))

    def test_06_vuln3_skirting_warn_and_strict_skirting_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src" / "svc" / "demo").mkdir(parents=True, exist_ok=True)
            (root / "src" / "main.c").write_text("int main(void) { return 0; }\n", encoding="utf-8")
            # 1460-line C file (> 1450L skirting, <= 1500L hard limit)
            (root / "src" / "svc" / "demo" / "near_cap.c").write_text(
                "/* pad */\n" * 1460, encoding="utf-8"
            )
            # Desktop shell > 95% of 2200L (> 2090L, <= 2200L) across 7 compliant <=350L files
            shell_dir = root / "clients" / "desktop" / "shell" / "common"
            shell_dir.mkdir(parents=True, exist_ok=True)
            for i in range(7):
                (shell_dir / f"mod_{i}.ts").write_text(
                    "".join(f"export const x_{i}_{j} = {j};\n" for j in range(300)),
                    encoding="utf-8",
                )

            # Normal mode: non-whitelisted C file >1450L fails by default ([C_CEILING_SKIRTING]),
            # while module_total (>95%) emits a [WARN] unless --strict-skirting is enabled.
            res_norm = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res_norm.passed)
            sk = res_norm.extra["ceiling_skirting"]
            targets = {item["target"] for item in sk}
            self.assertIn("src/svc/demo/near_cap.c", targets)
            self.assertIn("clients/desktop/shell/", targets)
            self.assertTrue(
                any(f.file == "src/svc/demo/near_cap.c" and "C_CEILING_SKIRTING" in f.message for f in res_norm.findings)
            )
            self.assertFalse(any(f.file == "clients/desktop/shell/" for f in res_norm.findings))
            self.assertTrue(any("ceiling-skirting" in w for w in res_norm.warnings))

            # --strict-skirting: FAIL on both C file & module total
            res_strict = ca.check_bf_arch_05(ca.CheckContext(root=root, strict_skirting=True))
            self.assertFalse(res_strict.passed)
            fail_files = {f.file for f in res_strict.findings}
            self.assertIn("src/svc/demo/near_cap.c", fail_files)
            self.assertIn("clients/desktop/shell/", fail_files)


def _write_json(path: Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


class TestBF628W0AWhitelistAndLint(unittest.TestCase):
    def _make_base_repo(self, root: Path) -> None:
        (root / "src").mkdir(parents=True, exist_ok=True)
        (root / "src" / "main.c").write_text("int main(void) { return 0; }\n", encoding="utf-8")
        _write_json(
            root / "tools" / "arch_complexity_baseline.json",
            {
                "schema_version": 1,
                "long_functions": {},
                "deep_functions": {},
                "clang_format_warnings": {},
            },
        )

    def test_07_whitelist_valid_entry_pass_and_budget_enforcement(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_base_repo(root)
            wl_file = root / "src" / "biz" / "demo" / "cohesive_engine.c"
            wl_file.parent.mkdir(parents=True, exist_ok=True)
            wl_file.write_text("/* line */\n" * 1620, encoding="utf-8")

            _write_json(
                root / "tools" / "arch_line_whitelist.json",
                {
                    "schema_version": 1,
                    "entries": {
                        "src/biz/demo/cohesive_engine.c": {
                            "approved_max_lines": 1650,
                            "reason": "Single cohesive state machine",
                            "cohesion_domain": "demo_engine_fsm",
                            "owner_audit_ref": "BF-628-TEST",
                            "max_complexity_ratchets": 0,
                        }
                    },
                },
            )

            # 1620L <= approved_max_lines 1650L -> PASS
            res_ok = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertTrue(res_ok.passed, f"Valid whitelisted file should pass: {res_ok.findings}")
            self.assertEqual(res_ok.extra["whitelist_count"], 1)

            # Non-whitelisted C file at 1460L still fails 1450L default cap
            non_wl = root / "src" / "biz" / "demo" / "regular.c"
            non_wl.write_text("/* line */\n" * 1460, encoding="utf-8")
            res_non_wl = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res_non_wl.passed)
            self.assertTrue(
                any(f.file == "src/biz/demo/regular.c" and "C_CEILING_SKIRTING" in f.message for f in res_non_wl.findings)
            )
            non_wl.unlink()

            # Whitelisted file exceeding approved_max_lines (1660 > 1650) -> FAIL
            wl_file.write_text("/* line */\n" * 1660, encoding="utf-8")
            res_over = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res_over.passed)
            self.assertTrue(
                any(
                    f.file == "src/biz/demo/cohesive_engine.c" and "WHITELIST_OVER_BUDGET" in f.message
                    for f in res_over.findings
                )
            )

    def test_08_whitelist_invalid_over_1800_missing_field_and_complexity_fail(self) -> None:
        # Case A: approved_max_lines > 1800 -> FAIL
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_base_repo(root)
            _write_json(
                root / "tools" / "arch_line_whitelist.json",
                {
                    "schema_version": 1,
                    "entries": {
                        "src/biz/demo/too_big.c": {
                            "approved_max_lines": 1850,
                            "reason": "Too high",
                            "cohesion_domain": "demo",
                            "owner_audit_ref": "BF-628",
                            "max_complexity_ratchets": 0,
                        }
                    },
                },
            )
            res = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(any("WHITELIST_CEILING" in f.message for f in res.findings))

        # Case B: missing mandatory audit field -> FAIL
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_base_repo(root)
            _write_json(
                root / "tools" / "arch_line_whitelist.json",
                {
                    "schema_version": 1,
                    "entries": {
                        "src/biz/demo/no_ref.c": {
                            "approved_max_lines": 1600,
                            "reason": "Missing owner_audit_ref",
                            "cohesion_domain": "demo",
                            "max_complexity_ratchets": 0,
                        }
                    },
                },
            )
            res = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(
                any("WHITELIST_INVALID" in f.message and "owner_audit_ref" in f.message for f in res.findings)
            )

        # Case C: whitelisted file has >0 entries in arch_complexity_baseline.json -> FAIL
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_base_repo(root)
            _write_json(
                root / "tools" / "arch_complexity_baseline.json",
                {
                    "schema_version": 1,
                    "long_functions": {
                        "src/biz/demo/complex.c:giant_fn": {"max_lines": 210, "issue": "BF-318"}
                    },
                    "deep_functions": {},
                    "clang_format_warnings": {},
                },
            )
            _write_json(
                root / "tools" / "arch_line_whitelist.json",
                {
                    "schema_version": 1,
                    "entries": {
                        "src/biz/demo/complex.c": {
                            "approved_max_lines": 1600,
                            "reason": "Should be rejected by complexity coupling",
                            "cohesion_domain": "demo",
                            "owner_audit_ref": "BF-628",
                            "max_complexity_ratchets": 0,
                        }
                    },
                },
            )
            res = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(
                any("WHITELIST_COMPLEXITY" in f.message and "complex.c" in f.message for f in res.findings)
            )

        # Case D: max_complexity_ratchets != 0 -> FAIL
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_base_repo(root)
            _write_json(
                root / "tools" / "arch_line_whitelist.json",
                {
                    "schema_version": 1,
                    "entries": {
                        "src/biz/demo/nonzero_mcr.c": {
                            "approved_max_lines": 1600,
                            "reason": "Non-zero max_complexity_ratchets",
                            "cohesion_domain": "demo",
                            "owner_audit_ref": "BF-628",
                            "max_complexity_ratchets": 1,
                        }
                    },
                },
            )
            res = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res.passed)
            self.assertTrue(
                any("WHITELIST_COMPLEXITY" in f.message and "must be 0" in f.message for f in res.findings)
            )

    def test_09_anti_parasite_default_fail_and_clean_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_base_repo(root)
            d = root / "src" / "biz" / "demo"
            d.mkdir(parents=True, exist_ok=True)
            # Non-comment string literal should NOT false-positive
            (d / "clean.c").write_text('const char *s = "外提自";\n', encoding="utf-8")

            # Clean repo (0 parasites): PASS under default and compatible --strict-parasite
            res_clean = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertTrue(res_clean.passed, f"0 parasites must PASS by default: {res_clean.findings}")
            self.assertEqual(res_clean.extra["known_parasites"], 0)
            res_clean_strict = ca.check_bf_arch_05(ca.CheckContext(root=root, strict_parasite=True))
            self.assertTrue(res_clean_strict.passed)
            self.assertEqual(res_clean_strict.extra["known_parasites"], 0)

            (d / "p1.c").write_text("/* 脱敏助手（自 proto.c 外移） */\nint p1(void) { return 1; }\n", encoding="utf-8")
            (d / "p2.c").write_text("/* 辅助函数（外提自 b4.c） */\nint p2(void) { return 2; }\n", encoding="utf-8")
            (d / "p3.c").write_text("/* 从 worker.c 拆出控行 <=1450L */\nint p3(void) { return 3; }\n", encoding="utf-8")

            # Wave 4B default: FAIL on all 3 (0 allowed)
            res_def = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res_def.passed, "Wave 4B default must FAIL on parasite comments")
            self.assertEqual(res_def.extra["known_parasites"], 3)
            anti_def = [f for f in res_def.findings if "ANTI_PARASITE" in f.message]
            self.assertEqual(len(anti_def), 3)
            self.assertEqual(
                {f.file for f in anti_def},
                {"src/biz/demo/p1.c", "src/biz/demo/p2.c", "src/biz/demo/p3.c"},
            )

            # Compatible --strict-parasite flag: also FAIL on all 3
            res_strict = ca.check_bf_arch_05(ca.CheckContext(root=root, strict_parasite=True))
            self.assertFalse(res_strict.passed)
            anti_findings = [f for f in res_strict.findings if "ANTI_PARASITE" in f.message]
            self.assertEqual(len(anti_findings), 3)
            self.assertEqual(
                {f.file for f in anti_findings},
                {"src/biz/demo/p1.c", "src/biz/demo/p2.c", "src/biz/demo/p3.c"},
            )

    def test_10_report_bloat_text_and_json_cli(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_base_repo(root)
            d = root / "src" / "biz" / "demo"
            d.mkdir(parents=True, exist_ok=True)
            (d / "fat_non_wl.c").write_text("/* line */\n" * 1380, encoding="utf-8")
            (d / "wl_engine.c").write_text("/* line */\n" * 1550, encoding="utf-8")
            _write_json(
                root / "tools" / "arch_line_whitelist.json",
                {
                    "schema_version": 1,
                    "entries": {
                        "src/biz/demo/wl_engine.c": {
                            "approved_max_lines": 1650,
                            "reason": "Cohesive engine",
                            "cohesion_domain": "demo_engine",
                            "owner_audit_ref": "BF-628",
                            "max_complexity_ratchets": 0,
                        }
                    },
                },
            )

            # Default text output must NOT emit [bloat-report]
            rc_def, _, out_def, err_def = run_cli("--check-desktop-ui", root=root, as_json=False)
            self.assertEqual(rc_def, 0, f"stderr={err_def}\nstdout={out_def}")
            self.assertNotIn("[bloat-report]", out_def)

            # --report-bloat text output prints concise summary table
            rc_txt, _, out_txt, err_txt = run_cli("--check-desktop-ui", "--report-bloat", root=root, as_json=False)
            self.assertEqual(rc_txt, 0, f"stderr={err_txt}\nstdout={out_txt}")
            self.assertIn("[bloat-report] Top-bloat & ceiling-skirting summary", out_txt)
            self.assertIn("src/biz/demo/fat_non_wl.c", out_txt)
            self.assertIn("src/biz/demo/wl_engine.c", out_txt)

            # --report-bloat --json includes top-level bloat_report
            rc_js, payload, _, err_js = run_cli("--check-desktop-ui", "--report-bloat", root=root, as_json=True)
            self.assertEqual(rc_js, 0, f"stderr={err_js}")
            assert payload is not None
            self.assertIn("bloat_report", payload)
            self.assertEqual(payload["bloat_report"]["c_whitelisted_count"], 1)
            self.assertEqual(payload["bloat_report"]["c_skirting_band_count"], 1)

    def test_11_svelte_and_ts_v11_canon_800_warn_680(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_base_repo(root)
            ui_dir = root / "clients" / "desktop" / "ui" / "src" / "view" / "common"
            ui_dir.mkdir(parents=True, exist_ok=True)
            (ui_dir / "BotAvatar.svelte").write_text("<div>a</div>\n" * 680, encoding="utf-8")
            (ui_dir / "Exact680.ts").write_text("export const x = 1;\n" * 680, encoding="utf-8")

            res_ok = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertTrue(res_ok.passed, f"<=680L Svelte/TS must pass without warn: {res_ok.findings}")
            self.assertNotIn("BotAvatar.svelte", res_ok.summary)
            self.assertNotIn("Exact680.ts", res_ok.summary)

            (ui_dir / "Over680.svelte").write_text("<div>c</div>\n" * 681, encoding="utf-8")
            res_warn = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertTrue(res_warn.passed)
            self.assertIn("Over680.svelte(681>680)", res_warn.summary)

            (ui_dir / "Over800.svelte").write_text("<div>d</div>\n" * 801, encoding="utf-8")
            (ui_dir / "Over1200.css").write_text(".a { color: red; }\n" * 1201, encoding="utf-8")
            res_fail = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res_fail.passed)
            self.assertTrue(any("Over800.svelte" in f.file for f in res_fail.findings))
            self.assertTrue(any("Over1200.css" in f.file for f in res_fail.findings))

    def test_12_real_repo_whitelist_and_parasite_baseline(self) -> None:
        res = ca.check_bf_arch_05(ca.CheckContext(root=REPO_ROOT))
        self.assertTrue(res.passed, f"Real repo BF-ARCH-05 must pass: {res.findings}")
        self.assertEqual(res.extra["whitelist_count"], 25)
        self.assertEqual(res.extra["known_parasites"], 0)
        self.assertNotIn("BotAvatar.svelte", res.summary)
        self.assertNotIn("HarnessInstallCard.svelte", res.summary)

    def test_13_bf717_dart_v11_canon_and_fe_dart_whitelist(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_base_repo(root)
            ui_dir = root / "clients" / "desktop" / "ui" / "src" / "stores"
            ui_dir.mkdir(parents=True, exist_ok=True)
            (ui_dir / "wl_store.ts").write_text("export const a = 1;\n" * 890, encoding="utf-8")

            dart_dir = root / "clients" / "portable" / "lib" / "shared" / "state"
            dart_dir.mkdir(parents=True, exist_ok=True)
            (dart_dir / "ok_dart.dart").write_text("// ok\n" * 999, encoding="utf-8")
            (dart_dir / "wl_dart.dart").write_text("// wl\n" * 1080, encoding="utf-8")

            _write_json(
                root / "tools" / "arch_line_whitelist.json",
                {
                    "schema_version": 2,
                    "entries": {},
                    "fe_entries": {
                        "clients/desktop/ui/src/stores/wl_store.ts": {
                            "approved_max_lines": 920,
                            "reason": "Cohesive store",
                            "cohesion_domain": "demo_fe_store",
                            "owner_audit_ref": "BF-717 / S1223-143021",
                            "max_complexity_ratchets": 0,
                        }
                    },
                    "dart_entries": {
                        "clients/portable/lib/shared/state/wl_dart.dart": {
                            "approved_max_lines": 1120,
                            "reason": "Cohesive dart module",
                            "cohesion_domain": "demo_dart_state",
                            "owner_audit_ref": "BF-717 / S1223-143021",
                            "max_complexity_ratchets": 0,
                        }
                    },
                },
            )
            res_ok = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertTrue(res_ok.passed, f"Valid FE/Dart whitelist must PASS: {res_ok.findings}")

            # Exceeding FE 950L or Dart 1150L hard ceiling MUST fail
            _write_json(
                root / "tools" / "arch_line_whitelist.json",
                {
                    "schema_version": 2,
                    "entries": {},
                    "fe_entries": {
                        "clients/desktop/ui/src/stores/wl_store.ts": {
                            "approved_max_lines": 951,
                            "reason": "Too high",
                            "cohesion_domain": "demo",
                            "owner_audit_ref": "BF-717",
                            "max_complexity_ratchets": 0,
                        }
                    },
                    "dart_entries": {
                        "clients/portable/lib/shared/state/wl_dart.dart": {
                            "approved_max_lines": 1151,
                            "reason": "Too high",
                            "cohesion_domain": "demo",
                            "owner_audit_ref": "BF-717",
                            "max_complexity_ratchets": 0,
                        }
                    },
                },
            )
            res_bad = ca.check_bf_arch_05(ca.CheckContext(root=root))
            self.assertFalse(res_bad.passed)
            ceil_msgs = [f.message for f in res_bad.findings if "WHITELIST_CEILING" in f.message]
            self.assertEqual(len(ceil_msgs), 2)

    def test_14_bf717_preserves_c11_and_shell_caps(self) -> None:
        self.assertEqual(ca.C_FILE_SKIRTING_LINES, 1450)
        self.assertEqual(ca.C_FILE_WHITELIST_CEILING_MAX, 1800)
        self.assertEqual(ca.DESKTOP_SHELL_MAX_LINES, 2200)
        self.assertEqual(ca.DESKTOP_SHELL_FILE_MAX_LINES, 350)
        self.assertEqual(ca.DESKTOP_UI_SVELTE_MAX_LINES, 800)
        self.assertEqual(ca.DESKTOP_UI_SCRIPT_MAX_LINES, 800)
        self.assertEqual(ca.DESKTOP_UI_CSS_MAX_LINES, 1200)
        self.assertEqual(ca.PORTABLE_DART_MAX_LINES, 1000)


if __name__ == "__main__":
    unittest.main(verbosity=2)
