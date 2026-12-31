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
        assert payload is not None
        expected_gates = len(ca.ALL_GATES)
        self.assertEqual(payload["total_count"], expected_gates)
        v3_gen_ready = (
            (REPO_ROOT / "packages" / "core" / "protocol" / "rpc.gen.ts").is_file()
            and (REPO_ROOT / "test" / "contracts" / "dart_presence_golden" / "lib" / "shared" / "proto" / "gen" / "rpc.gen.dart").is_file()
        )
        if v3_gen_ready:
            self.assertEqual(rc, 0, f"Expected {expected_gates}/{expected_gates} PASS, stderr={stderr}")
            self.assertTrue(payload["ok"])
            self.assertEqual(payload["passed_count"], expected_gates)
        else:
            # Pre-merge S2 worktree: only BF-ARCH-07 reports missing S1/S3 generated files
            failed = [g["gate"] for g in payload["gates"] if not g["passed"]]
            self.assertEqual(failed, ["BF-ARCH-07"], f"Unexpected failures on pre-merge repo: {failed}")
            self.assertEqual(payload["passed_count"], 28)
        self.assertIsInstance(payload.get("ceiling_skirting"), list)
        self.assertEqual(payload["ceiling_skirting"], [])
        g05 = find_gate(payload, "BF-ARCH-05")
        self.assertTrue(g05["passed"])
        self.assertIn(f"/{ca.MAIN_GROUP_MAX_LINES}L/2 files", g05["summary"])
        self.assertIn("ceiling-skirting=0", g05["summary"])
        self.assertEqual(g05["ceiling_skirting"], payload["ceiling_skirting"])
        self.assertEqual(g05["known_parasites"], 0)

        # Text mode omits [bloat-report] by default and reports 0 ceiling-skirting
        rc_txt, _, out_txt, _ = run_cli("--all", "--strict-periodic", root=REPO_ROOT, as_json=False)
        if v3_gen_ready:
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
        assert payload is not None
        g02 = find_gate(payload, "BF-ARCH-02")
        self.assertTrue(g02["passed"], f"BF-ARCH-02 failed: stderr={stderr}")
        self.assertEqual(g02["findings"], [])
        self.assertEqual(g02["cross_layer_reads"], [])
        _ = rc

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
            # Desktop shell > 95% of DESKTOP_SHELL_MAX_LINES across compliant <=350L files
            shell_dir = root / "clients" / "desktop" / "shell" / "common"
            shell_dir.mkdir(parents=True, exist_ok=True)
            for i in range(9):
                (shell_dir / f"mod_{i}.ts").write_text(
                    "".join(f"export const x_{i}_{j} = {j};\n" for j in range(290)),
                    encoding="utf-8",
                    newline="\n",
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
        self.assertEqual(res.findings, [])
        self.assertEqual(res.extra["whitelist_count"], 25)
        self.assertEqual(res.extra["known_parasites"], 0)
        self.assertFalse(any("BotAvatar.svelte" in f.file for f in res.findings))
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
        self.assertEqual(ca.DESKTOP_SHELL_MAX_LINES, 2700)
        self.assertEqual(ca.DESKTOP_SHELL_FILE_MAX_LINES, 350)
        self.assertEqual(ca.DESKTOP_UI_SVELTE_MAX_LINES, 800)
        self.assertEqual(ca.DESKTOP_UI_SCRIPT_MAX_LINES, 800)
        self.assertEqual(ca.DESKTOP_UI_CSS_MAX_LINES, 1200)
        self.assertEqual(ca.PORTABLE_DART_MAX_LINES, 1000)


class TestBF698FeCoreArchGates(unittest.TestCase):
    def test_15_bf_arch_19_t2_zero_hard_lock_and_negative_injections(self) -> None:
        res_real = ca.check_bf_arch_19(ca.CheckContext(root=REPO_ROOT))
        self.assertTrue(res_real.passed, f"Real repo BF-ARCH-19 must pass: {res_real.findings}")
        self.assertEqual(res_real.extra.get("direct_rpc_import_count"), 0)
        self.assertEqual(res_real.extra.get("direct_rpc_call_count"), 0)
        res_real_strict = ca.check_bf_arch_19(ca.CheckContext(root=REPO_ROOT, strict_fe=True))
        self.assertTrue(res_real_strict.passed, f"Real repo BF-ARCH-19 --strict-fe must pass: {res_real_strict.findings}")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            vdir = root / "packages" / "ui" / "src" / "components" / "demo"
            vdir.mkdir(parents=True, exist_ok=True)
            (vdir / "CleanPane.svelte").write_text("<script>export let x = 1;</script>\n", encoding="utf-8")
            _write_json(
                root / "tools" / "arch_fe_rpc_baseline.json",
                {
                    "schema_version": 2,
                    "max_count": 0,
                    "max_call_count": 0,
                    "max_direct_rpc_files": 0,
                    "max_direct_rpc_calls": 0,
                    "files": [],
                },
            )
            res_ok = ca.check_bf_arch_19(ca.CheckContext(root=root))
            self.assertTrue(res_ok.passed, f"Clean T2 v3 repo with zeroed baseline must pass: {res_ok.findings}")
            self.assertEqual(res_ok.extra["direct_rpc_import_count"], 0)
            self.assertEqual(res_ok.extra["direct_rpc_call_count"], 0)

            # Negative 0: non-zero baseline in T2 v3 mode MUST fail [RATCHET_REGRESSION]
            _write_json(
                root / "tools" / "arch_fe_rpc_baseline.json",
                {
                    "schema_version": 2,
                    "max_count": 1,
                    "max_call_count": 1,
                    "files": ["packages/ui/src/components/demo/CleanPane.svelte"],
                },
            )
            res_nz = ca.check_bf_arch_19(ca.CheckContext(root=root))
            self.assertFalse(res_nz.passed)
            self.assertTrue(any("RATCHET_REGRESSION" in f.message for f in res_nz.findings))
            _write_json(
                root / "tools" / "arch_fe_rpc_baseline.json",
                {"schema_version": 2, "max_count": 0, "max_call_count": 0, "files": []},
            )

            # Negative 1: any .svelte calling rpcClient MUST fail in default AND --strict-fe
            (vdir / "NewBadPane.svelte").write_text(
                "<script>rpcClient.call('sec.vault.list');</script>\n",
                encoding="utf-8",
            )
            for strict in (False, True):
                res_new = ca.check_bf_arch_19(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res_new.passed)
                self.assertTrue(any("STRICT_DIRECT_RPC" in f.message for f in res_new.findings))
            (vdir / "NewBadPane.svelte").unlink()

            # Negative 2: raw fetch('/rpc') MUST fail [FORBIDDEN_RAW_TRANSPORT]
            (vdir / "RawFetch.svelte").write_text(
                "<script>fetch('/rpc', { method: 'POST' });</script>\n",
                encoding="utf-8",
            )
            res_raw = ca.check_bf_arch_19(ca.CheckContext(root=root))
            self.assertFalse(res_raw.passed)
            self.assertTrue(any("FORBIDDEN_RAW_TRANSPORT" in f.message for f in res_raw.findings))
            (vdir / "RawFetch.svelte").unlink()

            # Negative 3: rpcClient in packages/core/contracts MUST fail [FE_CORE_L3_RPC]
            l3 = root / "packages" / "core" / "contracts"
            l3.mkdir(parents=True, exist_ok=True)
            (l3 / "bad_widget.ts").write_text("export const x = rpcClient.call('bad');\n", encoding="utf-8")
            res_l3 = ca.check_bf_arch_19(ca.CheckContext(root=root))
            self.assertFalse(res_l3.passed)
            self.assertTrue(any("FE_CORE_L3_RPC" in f.message for f in res_l3.findings))

    def test_16_bf_arch_20_t2_hard_lock_zero_set_interval_n_b20(self) -> None:
        for strict in (False, True):
            res_real = ca.check_bf_arch_20(ca.CheckContext(root=REPO_ROOT, strict_fe=strict))
            self.assertTrue(res_real.passed, f"Real repo BF-ARCH-20 (strict={strict}) must pass: {res_real.findings}")
            self.assertEqual(res_real.extra["ratcheted_state_set_interval"], 0)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            vdir = root / "packages" / "ui" / "src" / "components" / "demo"
            bdir = root / "packages" / "ui" / "src" / "bindings"
            cluster_dir = root / "packages" / "core" / "state" / "cluster"
            chat_dir = root / "packages" / "core" / "state" / "chat"
            vmdir = root / "packages" / "core" / "viewmodels"
            for d in (vdir, bdir, cluster_dir, chat_dir, vmdir):
                d.mkdir(parents=True, exist_ok=True)

            # Comment/string mentioning setInterval must NOT false-positive
            (vdir / "CleanPane.svelte").write_text(
                "<script>// 0 setInterval() allowed here\nconst label = 'setInterval(ok)';</script>\n",
                encoding="utf-8",
            )
            self.assertTrue(ca.check_bf_arch_20(ca.CheckContext(root=root)).passed)

            # T2-M01 N-B20: setInterval in core/state (including retired primary_redirector.ts!) MUST FAIL in default AND --strict-fe
            pr_exact = cluster_dir / "primary_redirector.ts"
            pr_exact.write_text(
                "export function startFollowerPoll(cb: () => void) { return setInterval(cb, 20000); }\n",
                encoding="utf-8",
            )
            for strict in (False, True):
                res_nb20_state = ca.check_bf_arch_20(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res_nb20_state.passed, f"N-B20: state setInterval must FAIL (strict={strict})")
                self.assertTrue(any("FORBIDDEN_SET_INTERVAL" in f.message for f in res_nb20_state.findings))
            pr_exact.unlink()

            # Wrong-dir spoof packages/core/state/chat/primary_redirector.ts -> FAIL
            pr_spoof = chat_dir / "primary_redirector.ts"
            pr_spoof.write_text("export const t = setInterval(() => {}, 20000);\n", encoding="utf-8")
            res_neg2 = ca.check_bf_arch_20(ca.CheckContext(root=root))
            self.assertFalse(res_neg2.passed)
            self.assertTrue(any(f.file == "packages/core/state/chat/primary_redirector.ts" for f in res_neg2.findings))
            pr_spoof.unlink()

            # T2-M01 N-B20: ANY setInterval in packages/ui/src/bindings/ MUST FAIL in default AND --strict-fe
            for bname in ("control_primary_redirector.svelte.ts", "minute_clock.svelte.ts", "second_clock.svelte.ts"):
                bf = bdir / bname
                bf.write_text("export const id = setInterval(() => {}, 1000);\n", encoding="utf-8")
                for strict in (False, True):
                    res_b = ca.check_bf_arch_20(ca.CheckContext(root=root, strict_fe=strict))
                    self.assertFalse(res_b.passed, f"N-B20: bindings/{bname} setInterval must FAIL (strict={strict})")
                    self.assertTrue(any(f.file == f"packages/ui/src/bindings/{bname}" for f in res_b.findings))
                bf.unlink()

            # setInterval in viewmodels/ or components/ MUST fail immediately
            (vdir / "PollerPane.svelte").write_text(
                "<script>const id = setInterval(() => {}, 1000);</script>\n",
                encoding="utf-8",
            )
            res_bad = ca.check_bf_arch_20(ca.CheckContext(root=root))
            self.assertFalse(res_bad.passed)
            self.assertTrue(any("FORBIDDEN_SET_INTERVAL" in f.message for f in res_bad.findings))

    def test_17_bf_arch_21_t2_hard_lock_zero_ratchets_and_clock_direction(self) -> None:
        for strict in (False, True):
            res_real = ca.check_bf_arch_21(ca.CheckContext(root=REPO_ROOT, strict_fe=strict))
            self.assertTrue(res_real.passed, f"Real repo BF-ARCH-21 (strict={strict}) must pass: {res_real.findings}")
            self.assertEqual(res_real.extra["ratcheted_stores_to_view"], 0)
            self.assertEqual(res_real.extra["ratcheted_rpc_error_only"], 0)
            self.assertEqual(res_real.extra["ratcheted_pre_t2_exact"], 0)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO_ROOT / "tools" / "arch_client_layers.json", root / "tools" / "arch_client_layers.json")
            for rel, txt in (
                ("packages/core/transport/rpc_client.ts", "export class RpcError {}\nexport const rpcClient = {};\n"),
                ("packages/core/state/chat/chat_store.ts", "import { rpcClient } from '../../transport/rpc_client';\nexport const s = rpcClient;\n"),
                ("packages/core/viewmodels/layout_vm.ts", "export const mode = 'wide';\n"),
                ("packages/ui/src/bindings/minute_clock.svelte.ts", "export const minuteClock = { tickNow() {} };\n"),
                ("packages/ui/src/bindings/chat_bind.ts", "import { s } from '@botflow/core/state/chat/chat_store';\nimport { minuteClock } from './minute_clock.svelte';\nexport const b = { s, minuteClock };\n"),
                ("packages/ui/src/app/ui_clock_driver.ts", "import { minuteClock } from '../bindings/minute_clock.svelte';\nexport function startClock() { minuteClock.tickNow(); }\n"),
                ("packages/ui/src/components/chat/ChatBubble.svelte", "<script>import { b } from '../../bindings/chat_bind';</script>\n"),
                ("packages/ui/src/shells/wide/WideShell.svelte", "<script>import ChatBubble from '../../components/chat/ChatBubble.svelte';</script>\n"),
                ("packages/ui/src/shells/compact/CompactShell.svelte", "<script>import ChatBubble from '../../components/chat/ChatBubble.svelte';</script>\n"),
            ):
                p = root / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(txt, encoding="utf-8")

            # Clean 9-layer tree incl. unidirectional app/ui_clock_driver.ts -> bindings/* and .svelte.ts non-component import -> PASS
            res_clean = ca.check_bf_arch_21(ca.CheckContext(root=root))
            self.assertTrue(res_clean.passed, f"Clean 9-layer v3 tree must pass: {res_clean.findings}")

            # N-CLOCK-DIR: reverse bindings -> app import MUST FAIL
            rev_bind = root / "packages/ui/src/bindings/minute_clock.svelte.ts"
            rev_bind.write_text("import { startClock } from '../app/ui_clock_driver';\nexport const minuteClock = { startClock };\n", encoding="utf-8")
            res_clock_dir = ca.check_bf_arch_21(ca.CheckContext(root=root))
            self.assertFalse(res_clock_dir.passed, "N-CLOCK-DIR: bindings -> app must FAIL")
            self.assertTrue(any("LAYER_VIOLATION" in f.message and f.file == "packages/ui/src/bindings/minute_clock.svelte.ts" for f in res_clock_dir.findings))
            rev_bind.write_text("export const minuteClock = { tickNow() {} };\n", encoding="utf-8")

            # Negative 1: unmapped file in packages/ui/src/stray/ MUST fail
            stray = root / "packages/ui/src/stray/orphan.ts"
            stray.parent.mkdir(parents=True, exist_ok=True)
            stray.write_text("export const x = 1;\n", encoding="utf-8")
            res_unmapped = ca.check_bf_arch_21(ca.CheckContext(root=root))
            self.assertFalse(res_unmapped.passed)
            self.assertTrue(any("UNMAPPED_CLIENT_FILE" in f.message for f in res_unmapped.findings))
            stray.unlink()

            # Negative 2: cross-shell wide -> compact import MUST fail
            bad_wide = root / "packages/ui/src/shells/wide/BadCross.svelte"
            bad_wide.write_text("<script>import CompactShell from '../compact/CompactShell.svelte';</script>\n", encoding="utf-8")
            res_cross = ca.check_bf_arch_21(ca.CheckContext(root=root))
            self.assertFalse(res_cross.passed)
            self.assertTrue(any("CROSS_SHELL_IMPORT" in f.message for f in res_cross.findings))
            bad_wide.unlink()

            # Negative 3: electron / node:* import inside packages/ui/ MUST fail
            bad_node = root / "packages/ui/src/components/chat/BadNode.svelte"
            bad_node.write_text("<script>import fs from 'node:fs';</script>\n", encoding="utf-8")
            res_node = ca.check_bf_arch_21(ca.CheckContext(root=root))
            self.assertFalse(res_node.passed)
            self.assertTrue(any("FORBIDDEN_NODE_ELECTRON_IMPORT" in f.message for f in res_node.findings))
            bad_node.unlink()

            # Negative 4: core importing real .svelte component MUST fail
            bad_core = root / "packages/core/state/chat/bad_core.ts"
            bad_core.write_text("import ChatBubble from '../../../ui/src/components/chat/ChatBubble.svelte';\n", encoding="utf-8")
            res_core = ca.check_bf_arch_21(ca.CheckContext(root=root))
            self.assertFalse(res_core.passed)
            self.assertTrue(any("CORE_IMPORT_SVELTE" in f.message for f in res_core.findings))
            bad_core.unlink()

            # Retired T1 stores->view ratchet: bindings/account.svelte.ts -> components MUST FAIL in default AND --strict-fe
            common_helper = root / "packages/ui/src/components/common/plush_presets.ts"
            common_helper.parent.mkdir(parents=True, exist_ok=True)
            common_helper.write_text("export const preset = 1;\n", encoding="utf-8")
            acct_exact = root / "packages/ui/src/bindings/account.svelte.ts"
            acct_exact.write_text("import { preset } from '../components/common/plush_presets';\nexport const p = preset;\n", encoding="utf-8")
            for strict in (False, True):
                res_acct = ca.check_bf_arch_21(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res_acct.passed, f"Retired T1 bindings->view must FAIL (strict={strict})")
            acct_exact.unlink()

            # Retired T1 RpcError-only ratchet: ComposerModelPopover -> l0_transport MUST FAIL in default AND --strict-fe
            rpc_err_sv = root / "packages/ui/src/components/chat/ComposerModelPopover.svelte"
            rpc_err_sv.write_text("<script>import { RpcError } from '@botflow/core/transport/rpc_client';</script>\n", encoding="utf-8")
            for strict in (False, True):
                res_r = ca.check_bf_arch_21(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res_r.passed, f"Retired T1 RpcError-only ratchet must FAIL (strict={strict})")
            rpc_err_sv.unlink()

    def test_18_bf_arch_22_23_24_25_26_27_and_05_t2_hard_lock_n_allow_n_barrel_n_b23(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO_ROOT / "tools" / "arch_client_layers.json", root / "tools" / "arch_client_layers.json")

            # BF-ARCH-22: pure viewmodels pass; DOM/RPC/Svelte/host_bridge fail
            vm = root / "packages/core/viewmodels/layout_responsive_vm.ts"
            vm.parent.mkdir(parents=True, exist_ok=True)
            vm.write_text("export function derive(w: number) { return w >= 600 ? 'wide' : 'compact'; }\n", encoding="utf-8")
            self.assertTrue(ca.check_bf_arch_22(ca.CheckContext(root=root)).passed)
            (root / "packages/core/viewmodels/bad_vm.ts").write_text("export const w = window.innerWidth;\n", encoding="utf-8")
            res22 = ca.check_bf_arch_22(ca.CheckContext(root=root))
            self.assertFalse(res22.passed)
            self.assertTrue(any("IMPURE_VIEWMODEL" in f.message for f in res22.findings))
            (root / "packages/core/viewmodels/bad_vm.ts").unlink()

            # T2-M01 N-B23: compact shell fake || 0.28 and Math.max(0.06, ...) MUST FAIL in default AND --strict-fe
            cmp_f = root / "packages/ui/src/shells/compact/CompactComposer.svelte"
            cmp_f.parent.mkdir(parents=True, exist_ok=True)
            for payload_js in ("<script>const pct = ratio || 0.28;</script>\n", "<script>const pct = Math.max(0.06, ratio);</script>\n"):
                cmp_f.write_text(payload_js, encoding="utf-8")
                for strict in (False, True):
                    res23 = ca.check_bf_arch_23(ca.CheckContext(root=root, strict_fe=strict))
                    self.assertFalse(res23.passed, f"N-B23 must FAIL (strict={strict}) for {payload_js!r}")
                    self.assertTrue(any("COMPACT_DUAL_TRACK" in f.message for f in res23.findings))
            cmp_f.unlink()

            # BF-ARCH-24: Tarjan SCC cross-domain cycle + L1 view back-ref MUST FAIL in default AND --strict-fe
            st_a = root / "packages/core/state/chat/a.ts"
            st_b = root / "packages/core/state/tasks/b.ts"
            st_a.parent.mkdir(parents=True, exist_ok=True)
            st_b.parent.mkdir(parents=True, exist_ok=True)
            st_a.write_text("import { b } from '../tasks/b';\nexport const a = b;\n", encoding="utf-8")
            st_b.write_text("import { a } from '../chat/a';\nexport const b = a; const x = routerStore.activePane;\n", encoding="utf-8")
            for strict in (False, True):
                res24 = ca.check_bf_arch_24(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res24.passed, f"BF-ARCH-24 must FAIL (strict={strict})")
                msgs24 = "\n".join(f.message for f in res24.findings)
                self.assertIn("STATE_DOMAIN_CYCLE", msgs24)
                self.assertIn("L1_VIEW_BACKREF", msgs24)

            # BF-ARCH-25: retired clients/portable, clients/tablet_shell, flutter build, flutter_ohos build fail
            pkg_sh = root / "packaging/android/build_android.sh"
            pkg_sh.parent.mkdir(parents=True, exist_ok=True)
            pkg_sh.write_text("#!/bin/sh\nflutter build apk --release\ncd clients/portable/plat/android\n", encoding="utf-8")
            res25 = ca.check_bf_arch_25(ca.CheckContext(root=root))
            self.assertFalse(res25.passed)
            self.assertGreaterEqual(len(res25.findings), 2)
            pkg_sh.write_text("#!/bin/sh\n./gradlew assembleRelease\n", encoding="utf-8")
            self.assertTrue(ca.check_bf_arch_25(ca.CheckContext(root=root)).passed)

            # T2-M01 N-BARREL + BF-ARCH-27a/b/c: bad naming, UTF-8 BOM, CRLF, deep import, bare any, @ts-ignore, empty catch MUST FAIL in default AND --strict-fe
            bad_kebab = root / "packages/ui/src/components/common/bad-kebab.ts"
            bad_kebab.parent.mkdir(parents=True, exist_ok=True)
            bad_kebab.write_bytes(b"\xef\xbb\xbfexport const x: any = 1;\r\n// @ts-ignore\r\ntry {} catch {}\r\n")
            bad_sv = root / "packages/ui/src/components/common/bad_snake.svelte"
            bad_sv.write_text("<script>import { a } from '@botflow/core/state/chat/a';</script>\n", encoding="utf-8")
            # clients/desktop/shell kebab-case MUST be exempt from 27a
            ex_sh = root / "clients/desktop/shell/common/electron-entry.ts"
            ex_sh.parent.mkdir(parents=True, exist_ok=True)
            ex_sh.write_text("export const ok = 1;\n", encoding="utf-8")

            for strict in (False, True):
                res27 = ca.check_bf_arch_27(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res27.passed, f"N-BARREL / BF-ARCH-27 must FAIL (strict={strict})")
                msgs27 = "\n".join(f.message for f in res27.findings)
                self.assertIn("BF-ARCH-27a", msgs27)
                self.assertIn("BF-ARCH-27b", msgs27)
                self.assertIn("UTF-8 BOM", msgs27)
                self.assertIn("CRLF", msgs27)
                self.assertIn("Bare 'any'", msgs27)
                self.assertIn("@ts-ignore", msgs27)
                self.assertIn("Empty catch", msgs27)
                self.assertNotIn("electron-entry.ts", msgs27)

            # T2-M01 N-ALLOW: BF-ARCH-05 v3 .ts<=500L & .svelte<=400L + dual-sign arch_fe_line_whitelist.json enforced in BOTH default and --strict-fe
            bad_kebab.unlink()
            bad_sv.unlink()
            long_ts = root / "packages/core/state/chat/long_module.ts"
            long_ts.write_text("export const x = 1;\n" * 520, encoding="utf-8")
            long_sv = root / "packages/ui/src/components/common/LongPane.svelte"
            long_sv.write_text("<div>x</div>\n" * 410, encoding="utf-8")
            # Unregistered >500L .ts and >400L .svelte MUST fail in BOTH default and --strict-fe
            for strict in (False, True):
                res05_unreg = ca.check_bf_arch_05(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res05_unreg.passed, f"N-ALLOW: unregistered >500L/.svelte>400L must FAIL (strict={strict})")
                fail_files = {f.file for f in res05_unreg.findings}
                self.assertIn("packages/core/state/chat/long_module.ts", fail_files)
                self.assertIn("packages/ui/src/components/common/LongPane.svelte", fail_files)
            long_sv.unlink()

            # T1-FE-S2B unified arch_line_whitelist.json (`fe_entries` 5-field audit validation)
            _write_json(
                root / "tools/arch_line_whitelist.json",
                {
                    "schema_version": 2,
                    "entries": {},
                    "fe_entries": {
                        "packages/core/state/chat/long_module.ts": {
                            "approved_max_lines": 550,
                            "reason": "Cohesive FSM",
                            "cohesion_domain": "chat_fsm",
                            "max_complexity_ratchets": 0,
                        }
                    },
                },
            )
            for strict in (False, True):
                res05_missing = ca.check_bf_arch_05(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res05_missing.passed, f"N-ALLOW: missing owner_audit_ref must FAIL (strict={strict})")
                self.assertTrue(any("WHITELIST_INVALID" in f.message for f in res05_missing.findings))
            # Proper 5-field fe_entries passes BOTH default and --strict-fe
            _write_json(
                root / "tools/arch_line_whitelist.json",
                {
                    "schema_version": 2,
                    "entries": {},
                    "fe_entries": {
                        "packages/core/state/chat/long_module.ts": {
                            "approved_max_lines": 550,
                            "reason": "Cohesive FSM",
                            "cohesion_domain": "chat_fsm",
                            "owner_audit_ref": "OD-4 / conv392-1475371",
                            "max_complexity_ratchets": 0,
                        }
                    },
                },
            )
            for strict in (False, True):
                res05_valid = ca.check_bf_arch_05(ca.CheckContext(root=root, strict_fe=strict))
                self.assertTrue(res05_valid.passed, f"Unified 5-field FE whitelist must pass (strict={strict}): {res05_valid.findings}")

            # BF-ARCH-15 T2 hard-lock: Android AfarV6Crypto.kt ForTest hook MUST FAIL in BOTH default and --strict-fe
            kt_bad = root / "clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/bridges/AfarV6Crypto.kt"
            kt_bad.parent.mkdir(parents=True, exist_ok=True)
            kt_bad.write_text("fun generateRandomMasterKeyBase64ForTest(): String = \"\"\n", encoding="utf-8")
            for strict in (False, True):
                res15 = ca.check_bf_arch_15(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res15.passed, f"BF-ARCH-15 must FAIL on AfarV6Crypto.kt ForTest (strict={strict})")

    def test_19_bf41681_a1_multiline_exact_edges_retired_in_t2_and_zero_basename_fallback(self) -> None:
        self.assertFalse(hasattr(ca, "T1_ARCH21_LEGACY_RPC_HELPER_TARGETS"))
        self.assertEqual(len(ca.T1_ARCH21_PRE_T2_EXACT_EDGES), 0)
        self.assertEqual(len(ca.T1_ARCH20_STATE_RATCHET_PATHS), 0)
        self.assertEqual(len(ca.T1_ARCH21_STORES_TO_VIEW_PATHS), 0)
        self.assertEqual(len(ca.T1_ARCH21_RPC_ERROR_ONLY_PATHS), 0)
        for strict in (False, True):
            res_real = ca.check_bf_arch_21(ca.CheckContext(root=REPO_ROOT, strict_fe=strict))
            self.assertTrue(res_real.passed, f"Real repo BF-ARCH-21 (strict={strict}) must pass: {res_real.findings}")
            self.assertEqual(res_real.extra.get("ratcheted_pre_t2_exact"), 0)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO_ROOT / "tools" / "arch_client_layers.json", root / "tools" / "arch_client_layers.json")
            for rel, txt in (
                ("packages/ui/src/rpc/host_bridge.ts", "export const hostBridge = {};\n"),
                ("packages/ui/src/rpc/error_format.ts", "export function formatErr() { return ''; }\n"),
                ("packages/ui/src/rpc/push_router.ts", "export function onPush() {}\n"),
                ("packages/ui/src/shells/wide/sidebar/quota_parser.ts", "export const parseQ = () => 1;\nexport const fmtQ = () => '';\n"),
                ("packages/ui/src/shells/compact/compact_quota_helper.ts", "import {\n  parseQ,\n  fmtQ,\n} from '../wide/sidebar/quota_parser';\nexport const q = parseQ() + fmtQ().length;\n"),
            ):
                p = root / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(txt, encoding="utf-8")

            # Formerly T1-inherited multiline cross-shell pair MUST FAIL in BOTH default AND --strict-fe after T2 hard-lock
            for strict in (False, True):
                res_exact = ca.check_bf_arch_21(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res_exact.passed, f"Retired pre-T2 multiline cross-shell pair must FAIL (strict={strict})")
                self.assertTrue(any("CROSS_SHELL_IMPORT" in f.message for f in res_exact.findings))
            (root / "packages/ui/src/shells/compact/compact_quota_helper.ts").unlink()

            # A1-neg1: Unauthorized multiline import `import {\n a,\n b,\n} from '../wide/...'` REJECTED
            unauth_multi = root / "packages/ui/src/shells/compact/new_compact_helper.ts"
            unauth_multi.write_text(
                "import {\n  parseQ,\n  fmtQ,\n} from '../wide/sidebar/quota_parser';\nexport const x = parseQ();\n",
                encoding="utf-8",
            )
            res_multi = ca.check_bf_arch_21(ca.CheckContext(root=root))
            self.assertFalse(res_multi.passed, "Unauthorized multiline cross-shell import must FAIL")
            self.assertTrue(
                any(
                    f.file == "packages/ui/src/shells/compact/new_compact_helper.ts"
                    and "CROSS_SHELL_IMPORT" in f.message
                    for f in res_multi.findings
                )
            )
            unauth_multi.unlink()

            # A1-neg2: New L3 source importing host_bridge, error_format, or push_router REJECTED
            for helper_spec in ("../../rpc/host_bridge", "../../rpc/error_format", "../../rpc/push_router"):
                new_l3 = root / "packages/ui/src/components/chat/NewUnapprovedWidget.svelte"
                new_l3.parent.mkdir(parents=True, exist_ok=True)
                new_l3.write_text(
                    f"<script>\nimport {{\n  hostBridge,\n}} from '{helper_spec}';\n</script>\n",
                    encoding="utf-8",
                )
                res_new_l3 = ca.check_bf_arch_21(ca.CheckContext(root=root))
                self.assertFalse(
                    res_new_l3.passed,
                    f"New L3 source importing {helper_spec} must FAIL",
                )
                self.assertTrue(
                    any(
                        f.file == "packages/ui/src/components/chat/NewUnapprovedWidget.svelte"
                        and "LAYER_VIOLATION" in f.message
                        for f in res_new_l3.findings
                    )
                )
                new_l3.unlink()

            # A1-neg3: Wrong-dir spoof of cross-shell pair REJECTED
            spoof_nested = root / "packages/ui/src/shells/compact/nested/compact_quota_helper.ts"
            spoof_nested.parent.mkdir(parents=True, exist_ok=True)
            spoof_nested.write_text(
                "import {\n  parseQ,\n} from '../../wide/sidebar/quota_parser';\nexport const z = parseQ();\n",
                encoding="utf-8",
            )
            res_spoof = ca.check_bf_arch_21(ca.CheckContext(root=root))
            self.assertFalse(res_spoof.passed, "Wrong-dir spoof of cross-shell pair must FAIL")
            self.assertTrue(
                any(f.file == "packages/ui/src/shells/compact/nested/compact_quota_helper.ts" for f in res_spoof.findings)
            )
            spoof_nested.unlink()

        # A1-neg4: Legacy BF-ARCH-19 wrong-dir same-basename spoof REJECTED (proves allowlist_basenames is gone)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            legacy_dir = root / "clients" / "desktop" / "ui" / "src" / "view" / "chat"
            wrong_dir = root / "clients" / "desktop" / "ui" / "src" / "view" / "spoof"
            legacy_dir.mkdir(parents=True, exist_ok=True)
            wrong_dir.mkdir(parents=True, exist_ok=True)
            (legacy_dir / "LegacyPane.svelte").write_text(
                "<script>rpcClient.call('ok');</script>\n",
                encoding="utf-8",
            )
            (wrong_dir / "LegacyPane.svelte").write_text(
                "<script>rpcClient.call('spoof');</script>\n",
                encoding="utf-8",
            )
            _write_json(
                root / "tools" / "arch_fe_rpc_baseline.json",
                {
                    "schema_version": 2,
                    "max_count": 2,
                    "max_call_count": 2,
                    "files": [
                        "clients/desktop/ui/src/view/chat/LegacyPane.svelte",
                    ],
                },
            )
            res_leg = ca.check_bf_arch_19(ca.CheckContext(root=root))
            self.assertFalse(res_leg.passed, "Legacy BF-ARCH-19 same-basename wrong-dir spoof MUST fail")
            self.assertTrue(
                any(
                    f.file == "clients/desktop/ui/src/view/spoof/LegacyPane.svelte"
                    and "NEW_DIRECT_RPC" in f.message
                    for f in res_leg.findings
                )
            )

    def test_20_bf_arch_27c_b2_sync_effect_and_hardcoded_color_gates(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO_ROOT / "tools" / "arch_client_layers.json", root / "tools" / "arch_client_layers.json")

            # Clean positive control: tokens in styles/tokens.css + var(--...) & async/cleanup $effect callbacks in component
            styles_dir = root / "packages/ui/src/styles"
            comp_dir = root / "packages/ui/src/components/chat"
            shell_dir = root / "packages/ui/src/shells/compact"
            for d in (styles_dir, comp_dir, shell_dir):
                d.mkdir(parents=True, exist_ok=True)

            (styles_dir / "tokens.css").write_text(
                ":root {\n  --bf-bg: #16161b;\n  --bf-overlay: rgba(0, 0, 0, 0.45);\n  --bf-accent: hsl(215, 90%, 56%);\n}\n",
                encoding="utf-8",
                newline="\n",
            )
            (comp_dir / "CleanCard.svelte").write_text(
                "<script lang=\"ts\">\n"
                "  let open = $state(false);\n"
                "  let count = $state(0);\n"
                "  const doubled = $derived(count * 2);\n"
                "  $effect(() => {\n"
                "    const id = setTimeout(() => { count = 1; }, 50);\n"
                "    return () => { clearTimeout(id); open = false; };\n"
                "  });\n"
                "  $effect(() => () => { count = 0; });\n"
                "</script>\n"
                "{#each [doubled] as item (item)}<div class=\"card\">{item}</div>{/each}\n"
                "<style>\n"
                "  /* #ff0000 in comment is ignored */\n"
                "  .card { background: var(--bf-bg); color: var(--bf-accent); }\n"
                "</style>\n",
                encoding="utf-8",
                newline="\n",
            )
            for strict in (False, True):
                res_ok = ca.check_bf_arch_27(ca.CheckContext(root=root, strict_fe=strict))
                self.assertTrue(res_ok.passed, f"Clean tokens + async/cleanup $effect must pass (strict={strict}): {res_ok.findings}")

            # N-EFFECT-WRITE (ComposerExecDeviceSection.svelte:39-51 pattern): sync top-level $state write inside $effect MUST FAIL
            bad_eff = comp_dir / "BadEffectWrite.svelte"
            bad_eff.write_text(
                "<script lang=\"ts\">\n"
                "  let { open }: { open: boolean } = $props();\n"
                "  let deviceListOpen = $state(false);\n"
                "  let switchDeviceNotice = $state<string | null>(null);\n"
                "  let switchDeviceError = $state<string | null>(null);\n"
                "  $effect(() => {\n"
                "    if (!open) {\n"
                "      deviceListOpen = false;\n"
                "      return;\n"
                "    }\n"
                "    switchDeviceNotice = null;\n"
                "    switchDeviceError = null;\n"
                "  });\n"
                "</script>\n",
                encoding="utf-8",
            )
            for strict in (False, True):
                res_eff = ca.check_bf_arch_27(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res_eff.passed, f"N-EFFECT-WRITE must FAIL (strict={strict})")
                msgs = "\n".join(f.message for f in res_eff.findings)
                self.assertIn("Synchronous $state write to 'deviceListOpen'", msgs)
                self.assertIn("Synchronous $state write to 'switchDeviceNotice'", msgs)
                self.assertIn("Synchronous $state write to 'switchDeviceError'", msgs)
            # Single-expression arrow sync write `$effect(() => (deviceListOpen = false))` MUST also FAIL
            bad_eff.write_text(
                "<script lang=\"ts\">\n"
                "  let deviceListOpen = $state(false);\n"
                "  $effect(() => (deviceListOpen = false));\n"
                "</script>\n",
                encoding="utf-8",
            )
            res_expr = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertFalse(res_expr.passed, "Single-expression sync $effect write must FAIL")
            self.assertTrue(any("deviceListOpen" in f.message for f in res_expr.findings))
            bad_eff.unlink()

            # N-HARDCODED-COLOR: raw #hex / rgb() / rgba() / hsl() / hsla() in components/ and shells/ (.svelte & .css) MUST FAIL
            bad_sv = comp_dir / "BadColorCard.svelte"
            bad_sv.write_text(
                "<div style=\"color: #ff0000\"></div>\n"
                "<style>.x { background: rgb(255, 0, 0); border-color: hsl(0, 100%, 50%); }</style>\n",
                encoding="utf-8",
            )
            for strict in (False, True):
                res_c1 = ca.check_bf_arch_27(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res_c1.passed, f"N-HARDCODED-COLOR (.svelte) must FAIL (strict={strict})")
                msgs_c1 = "\n".join(f.message for f in res_c1.findings)
                self.assertIn("#ff0000", msgs_c1)
                self.assertIn("rgb(255, 0, 0)", msgs_c1)
                self.assertIn("hsl(0, 100%, 50%)", msgs_c1)
            bad_sv.unlink()

            bad_css = shell_dir / "bad_shell_color.css"
            bad_css.write_text(
                ".bar { background: rgba(15, 23, 42, 0.88); color: hsla(200, 50%, 50%, 0.5); }\n",
                encoding="utf-8",
            )
            for strict in (False, True):
                res_c2 = ca.check_bf_arch_27(ca.CheckContext(root=root, strict_fe=strict))
                self.assertFalse(res_c2.passed, f"N-HARDCODED-COLOR (.css) must FAIL (strict={strict})")
                msgs_c2 = "\n".join(f.message for f in res_c2.findings)
                self.assertIn("rgba(15, 23, 42, 0.88)", msgs_c2)
                self.assertIn("hsla(200, 50%, 50%, 0.5)", msgs_c2)
            bad_css.unlink()

            # Clean state restored -> PASS
            self.assertTrue(ca.check_bf_arch_27(ca.CheckContext(root=root)).passed)

    def test_21_t1_fe_s2b_s81_s82_s1228_190042_and_27def(self) -> None:
        """T1-TC-07..10: §8.1 compact ratchet/no new *.ts, §8.2 BF-ARCH-27g + Boss S-* slot, 27d/e/f."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO_ROOT / "tools" / "arch_client_layers.json", root / "tools" / "arch_client_layers.json")

            def _w(p: Path, text: str) -> None:
                p.write_text(text, encoding="utf-8", newline="\n")

            app_dir = root / "packages/ui/src/app"
            bind_dir = root / "packages/ui/src/bindings"
            comp_dir = root / "packages/ui/src/components/chat"
            compact_dir = root / "packages/ui/src/shells/compact"
            i18n_dir = root / "packages/ui/src/lib/i18n"
            proto_dir = root / "packages/core/protocol"
            for d in (app_dir, bind_dir, comp_dir, compact_dir, i18n_dir, proto_dir):
                d.mkdir(parents=True, exist_ok=True)

            _w(
                app_dir / "main.ts",
                "import { helper } from '../bindings/clean_binding';\n"
                "import { uiUtil } from '../components/chat';\n"
                "import { DICT } from '../lib/i18n/dict';\n"
                "import '../shells/compact/CompactMini.svelte';\n"
                "export const boot = () => helper() + uiUtil() + Number(Boolean(DICT.a));\n",
            )
            _w(bind_dir / "clean_binding.ts", "export function helper(): number {\n  return 1;\n}\n")
            _w(comp_dir / "index.ts", "export * from './clean_helper';\n")
            _w(comp_dir / "clean_helper.ts", "export function uiUtil(): number {\n  return 2;\n}\n")
            _w(compact_dir / "CompactMini.svelte", "<div>mini</div>\n")
            # Exempt files: .gen.ts and lib/i18n/*
            _w(proto_dir / "rpc.gen.ts", "export const GEN = 1;\n" * 60)
            _w(i18n_dir / "dict.ts", "export const DICT = { a: '1' };\n" * 60)
            _w(root / "packages/core/index.ts", "export * from './protocol/rpc.gen';\n")

            base_wl = {
                "schema_version": 2,
                "entries": {},
                "fe_compact_ratchet_max": 5,
                "fe_compact_ts_allowlist": ["packages/ui/src/shells/compact/compact_types.ts"],
                "fe_business_ratchet_max": 5,
                "fe_business_ratchet_exceptions": [],
                "fe_components_ts_ratchet_max": 5,
                "fe_normalizer_parser_allowlist": [],
                "fe_fn_over_150_max": 0,
                "fe_nest_over_4_max": 0,
                "fe_crammed_files_max": 0,
                "fe_dead_file_exempt": [],
                "fe_entries": {},
            }
            _write_json(root / "tools/arch_line_whitelist.json", base_wl)

            # 0. Clean baseline passes BF-ARCH-23 & BF-ARCH-27 (gen.ts & i18n exempt!)
            self.assertTrue(ca.check_bf_arch_23(ca.CheckContext(root=root)).passed)
            res27_ok = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertTrue(res27_ok.passed, f"Clean baseline must pass: {res27_ok.findings}")

            # 1. §8.1 negative: new unauthorized .ts in shells/compact/ -> FAIL
            bad_compact_ts = compact_dir / "sneaky_biz.ts"
            _w(bad_compact_ts, "export const x = 1;\n")
            res23_ts = ca.check_bf_arch_23(ca.CheckContext(root=root))
            self.assertFalse(res23_ts.passed)
            self.assertTrue(any("COMPACT_NEW_TS_FORBIDDEN" in f.message for f in res23_ts.findings))
            bad_compact_ts.unlink()

            # 2. §8.1 negative: compact LOC over fe_compact_ratchet_max -> FAIL
            _w(compact_dir / "CompactMini.svelte", "<div>line</div>\n" * 6)
            res23_loc = ca.check_bf_arch_23(ca.CheckContext(root=root))
            self.assertFalse(res23_loc.passed)
            self.assertTrue(any("COMPACT_LOC_RATCHET" in f.message for f in res23_loc.findings))
            _w(compact_dir / "CompactMini.svelte", "<div>mini</div>\n")

            # 3. §8.2 negative: bindings/ +5 lines over fe_business_ratchet_max -> FAIL
            _w(
                bind_dir / "clean_binding.ts",
                "export function helper(): number {\n  const a = 1;\n  const b = 2;\n  const c = 3;\n  const d = 4;\n  return a + b + c + d;\n}\n",
            )
            res27_biz = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertFalse(res27_biz.passed)
            self.assertTrue(any("BF-ARCH-27g_BIZ_RATCHET" in f.message for f in res27_biz.findings))

            # 4. Boss S1228-190042-POWERPC: forged AI settled_id MUST FAIL; valid Boss S-* exception PASSES
            wl_bad_exc = dict(base_wl)
            wl_bad_exc["fe_business_ratchet_exceptions"] = [
                {"settled_id": "AI-SELF-APPROVED", "reason": "self", "delta_loc": 10}
            ]
            _write_json(root / "tools/arch_line_whitelist.json", wl_bad_exc)
            res27_bad_exc = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertFalse(res27_bad_exc.passed)
            self.assertTrue(any("BF-ARCH-27g_INVALID_EXCEPTION" in f.message for f in res27_bad_exc.findings))

            wl_good_exc = dict(base_wl)
            wl_good_exc["fe_business_ratchet_exceptions"] = [
                {"settled_id": "S1228-190042-POWERPC", "reason": "Boss approved pure-FE canvas helper", "delta_loc": 10}
            ]
            _write_json(root / "tools/arch_line_whitelist.json", wl_good_exc)
            res27_good_exc = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertTrue(res27_good_exc.passed, f"Valid Boss S-* exception must pass: {res27_good_exc.findings}")
            _write_json(root / "tools/arch_line_whitelist.json", base_wl)
            _w(bind_dir / "clean_binding.ts", "export function helper(): number {\n  return 1;\n}\n")

            # 5. §8.2 anti-escape: components/**/*.ts over cap -> FAIL
            _w(comp_dir / "clean_helper.ts", "export function uiUtil(): number {\n" + "  const x = 1;\n" * 6 + "  return x;\n}\n")
            res27_esc = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertFalse(res27_esc.passed)
            self.assertTrue(any("BF-ARCH-27g_ANTI_ESCAPE" in f.message for f in res27_esc.findings))
            _w(comp_dir / "clean_helper.ts", "export function uiUtil(): number {\n  return 2;\n}\n")

            # 6. §8.2 new *_normalizer*.ts -> FAIL
            bad_norm = bind_dir / "foo_normalizer.ts"
            _w(bad_norm, "export const n = 1;\n")
            res27_norm = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertFalse(res27_norm.passed)
            self.assertTrue(any("BF-ARCH-27g_NEW_NORMALIZER_FORBIDDEN" in f.message for f in res27_norm.findings))
            bad_norm.unlink()

            # 7. BF-ARCH-27d (fn >150L + nest >4) & 27e (crammed lines) -> FAIL even if whitelisted in fe_entries
            big_fn_body = "export function hugeFn(a: number): number {\n" + "  const v = a;\n" * 155 + "  return a;\n}\n"
            _w(comp_dir / "clean_helper.ts", big_fn_body)
            res27_fn = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertFalse(res27_fn.passed)
            self.assertTrue(any("BF-ARCH-27d" in f.message and ">150L" in f.message for f in res27_fn.findings))

            deep_nest = (
                "export function deepFn(x: number): number {\n"
                "  if (x > 0) { if (x > 1) { if (x > 2) { if (x > 3) { if (x > 4) { return x; } } } } }\n"
                "  return 0;\n}\n"
            )
            _w(comp_dir / "clean_helper.ts", deep_nest)
            res27_nest = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertFalse(res27_nest.passed)
            self.assertTrue(any("BF-ARCH-27d" in f.message and "nesting >4" in f.message for f in res27_nest.findings))

            crammed = (
                "export function cramFn(x: number): number {\n"
                "  let a = 1; a = 2; a = 3;\n"
                "  let b = 1; b = 2; b = 3;\n"
                "  let c = 1; c = 2; c = 3;\n"
                "  return a + b + c + x;\n}\n"
            )
            _w(comp_dir / "clean_helper.ts", crammed)
            res27_cram = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertFalse(res27_cram.passed)
            self.assertTrue(any("BF-ARCH-27e" in f.message for f in res27_cram.findings))
            _w(comp_dir / "clean_helper.ts", "export function uiUtil(): number {\n  return 2;\n}\n")

            # 8. BF-ARCH-27f dead unreachable FE file -> FAIL
            dead_f = comp_dir / "orphan_dead.ts"
            _w(dead_f, "export const dead = 1;\n")
            res27_dead = ca.check_bf_arch_27(ca.CheckContext(root=root))
            self.assertFalse(res27_dead.passed)
            self.assertTrue(any("BF-ARCH-27f" in f.message and "orphan_dead.ts" in f.message for f in res27_dead.findings))
            dead_f.unlink()

            self.assertTrue(ca.check_bf_arch_27(ca.CheckContext(root=root)).passed)

    def test_bf_arch_04_bans_raw_crt_env_and_allows_dm_env(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src_dir = root / "src" / "biz" / "demo"
            src_dir.mkdir(parents=True, exist_ok=True)
            sample = src_dir / "demo_env.c"

            # 1. Raw CRT getenv() / setenv() MUST fail BF-ARCH-04
            sample.write_text(
                'const char *a = getenv("FOO");\n'
                'int b = setenv("FOO", "1", 1);\n',
                encoding="utf-8",
            )
            res_bad = ca.check_bf_arch_04(ca.CheckContext(root=root))
            self.assertFalse(res_bad.passed)
            self.assertTrue(
                any("getenv()" in f.message and "Win32 PEB parity" in f.message for f in res_bad.findings),
                f"Expected getenv() violation, got: {res_bad.findings}",
            )
            self.assertTrue(
                any("setenv()" in f.message and "Win32 PEB parity" in f.message for f in res_bad.findings),
                f"Expected setenv() violation, got: {res_bad.findings}",
            )

            # 2. DM-native dm_os_getenv() & canonical bf_env_get() MUST pass BF-ARCH-04
            sample.write_text(
                'char buf[64]; size_t sz = sizeof(buf);\n'
                '(void)dm_os_getenv("FOO", buf, &sz);\n'
                '(void)bf_env_get("FOO", buf, sizeof(buf));\n'
                '(void)bf_env_truthy("FOO");\n',
                encoding="utf-8",
            )
            res_ok = ca.check_bf_arch_04(ca.CheckContext(root=root))
            self.assertTrue(res_ok.passed, f"Expected dm_os_getenv/bf_env_get to pass, got: {res_ok.findings}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
