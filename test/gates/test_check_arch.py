#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Self-test & Negative-Injection Verification Suite for tools/check_arch.py.

Guarantees zero working-tree pollution: every violation scenario runs inside an
isolated tempfile.TemporaryDirectory() copy of the minimal repo skeleton.
"""

from __future__ import annotations

import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
CHECK_ARCH = REPO_ROOT / "tools" / "check_arch.py"


def run_check_arch(
    *extra_args: str,
    root: Path | None = None,
    as_json: bool = True,
) -> tuple[int, dict[str, Any] | None, str, str]:
    cmd = [sys.executable, str(CHECK_ARCH)]
    if root is not None:
        cmd.extend(["--root", str(root)])
    cmd.extend(extra_args)
    if as_json and "--json" not in cmd:
        cmd.append("--json")
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    parsed: dict[str, Any] | None = None
    if as_json and proc.stdout.strip():
        parsed = json.loads(proc.stdout)
    return proc.returncode, parsed, proc.stdout, proc.stderr


def build_isolated_clean_repo(dst: Path) -> None:
    """Create a minimal clean copy of the real repo inside dst (isolated from worktree)."""
    dirs_to_copy = [
        "schema",
        "src",
        "packages",
        "clients",
        "sidecar",
        "public/core/dm",
    ]
    ignore_junk = shutil.ignore_patterns(
        "node_modules", "dist", "build", ".dart_tool", ".gradle", "Pods", "oh_modules", "__pycache__"
    )
    for rel in dirs_to_copy:
        src_path = REPO_ROOT / rel
        if src_path.exists():
            shutil.copytree(src_path, dst / rel, ignore=ignore_junk)

    # Copy tools/gen_schema.py & arch baseline manifests so BF-ARCH-07/16/17/18/19/21/26/27 execute against dst
    (dst / "tools").mkdir(parents=True, exist_ok=True)
    for tool_file in (
        "gen_schema.py",
        "check_client_reuse.py",
        "arch_orphan_baseline.json",
        "arch_periodic_tasks.json",
        "arch_complexity_baseline.json",
        "arch_sql_read_baseline.json",
        "arch_line_whitelist.json",
        "arch_fe_line_whitelist.json",
        "arch_fe_rpc_baseline.json",
        "arch_client_layers.json",
        "stage_cua_driver.py",
        "stage_afar_host.py",
    ):
        tf = REPO_ROOT / "tools" / tool_file
        if tf.is_file():
            shutil.copy2(tf, dst / "tools" / tool_file)
    for extra_dir in ("packaging", "third/cua-driver", "third/afar-host"):
        esrc = REPO_ROOT / extra_dir
        if esrc.is_dir():
            shutil.copytree(esrc, dst / extra_dir)
    tomb_test = REPO_ROOT / "test/unit/svc/sync/test_sync_tombstone_contract.c"
    if tomb_test.is_file():
        (dst / "test/unit/svc/sync").mkdir(parents=True, exist_ok=True)
        shutil.copy2(tomb_test, dst / "test/unit/svc/sync/test_sync_tombstone_contract.c")
    if (REPO_ROOT / ".clang-format").is_file():
        shutil.copy2(REPO_ROOT / ".clang-format", dst / ".clang-format")

    # Copy top CMakeLists.txt & license registry doc
    if (REPO_ROOT / "CMakeLists.txt").is_file():
        shutil.copy2(REPO_ROOT / "CMakeLists.txt", dst / "CMakeLists.txt")
    lic_src = REPO_ROOT / "docx" / "开源许可清单_v1.md"
    if lic_src.is_file():
        (dst / "docx").mkdir(parents=True, exist_ok=True)
        shutil.copy2(lic_src, dst / "docx" / "开源许可清单_v1.md")

    # Ensure v3/Option-A generated protocol files exist in isolated dst so BF-ARCH-07 passes cleanly
    subprocess.run([sys.executable, str(dst / "tools" / "gen_schema.py")], cwd=str(dst), check=True, capture_output=True)


def find_gate(payload: dict[str, Any], gate_id: str) -> dict[str, Any]:
    for g in payload.get("gates", []):
        if g["gate"] == gate_id:
            return g
    raise AssertionError(f"Gate {gate_id} not found in JSON output")


def make_pe_bytes(machine: int, total_size: int = 1024) -> bytes:
    """Build a minimal valid PE header with the given COFF Machine field."""
    buf = bytearray(total_size)
    buf[0:2] = b"MZ"
    pe_off = 0x40
    buf[0x3C:0x40] = pe_off.to_bytes(4, "little")
    buf[pe_off : pe_off + 4] = b"PE\x00\x00"
    buf[pe_off + 4 : pe_off + 6] = machine.to_bytes(2, "little")
    return bytes(buf)


def make_elf_bytes(e_machine: int, total_size: int = 1024) -> bytes:
    """Build a minimal valid 64-bit little-endian ELF header with e_machine."""
    buf = bytearray(total_size)
    buf[0:4] = b"\x7fELF"
    buf[4] = 2  # ELFCLASS64
    buf[5] = 1  # ELFDATA2LSB
    buf[18:20] = e_machine.to_bytes(2, "little")
    return bytes(buf)


class TestCheckArchGates(unittest.TestCase):
    """Positive + Negative-Injection verification cases for BF-ARCH-01..15 & role diff."""

    def _assert_real_repo_ok(self, rc: int, payload: dict[str, Any] | None, stdout: str, stderr: str = "") -> None:
        assert payload is not None
        self.assertEqual(payload["total_count"], 31)
        self.assertEqual(rc, 0, f"Expected exit 0 on clean repo, stderr={stderr}\nstdout={stdout}")
        self.assertTrue(payload["ok"])
        self.assertEqual(payload["passed_count"], 31)

    def test_00_real_clean_repo_passes_all_gates(self) -> None:
        rc, payload, stdout, stderr = run_check_arch("--all", root=REPO_ROOT, as_json=True)
        self._assert_real_repo_ok(rc, payload, stdout, stderr)

    def test_00b_positive_valid_proxy_tables_prefs_and_sensitive_handler(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            # Valid api/proxy SQL on its 3 exclusive tables
            proxy_c = root / "src/api/proxy/bf_proxy_store.c"
            proxy_c.parent.mkdir(parents=True, exist_ok=True)
            proxy_c.write_text(
                '#include <dm/type.h>\n'
                'const char *q1 = "INSERT INTO proxy_config (k, v) VALUES (?, ?)";\n'
                'const char *q2 = "UPDATE proxy_upstream SET enabled = 1 WHERE id = ?";\n'
                'const char *q3 = "DELETE FROM proxy_req_log WHERE created_ms < ?";\n',
                encoding="utf-8",
            )

            # Valid prefs.svelte.ts using whitelisted localStorage key
            prefs_ts = root / "clients/desktop/ui/src/stores/prefs.svelte.ts"
            prefs_ts.parent.mkdir(parents=True, exist_ok=True)
            prefs_ts.write_text(
                "export function saveTheme(v: string) { localStorage.setItem('theme', v); }\n",
                encoding="utf-8",
            )

            # Valid sensitive RPC handler checking DM_FRAME_F_SENSITIVE + dm_json_read_sensitive
            vault_c = root / "src/svc/sec/bf_vault_handler.c"
            vault_c.parent.mkdir(parents=True, exist_ok=True)
            vault_c.write_text(
                '#include "bf_svc_gate.h"\n'
                'int handle_vault(unsigned flag, const char *buf, unsigned len)\n'
                '{\n'
                '  if (!(flag & DM_FRAME_F_SENSITIVE))\n'
                '    return -202004;\n'
                '  /* handles "sec.vault.submit" */\n'
                '  const char *op = "sec.vault.submit";\n'
                '  (void)op;\n'
                '  return dm_json_read_sensitive(buf, len);\n'
                '}\n',
                encoding="utf-8",
            )

            rc, payload, stdout, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertEqual(rc, 0, f"Valid code should pass all gates:\n{stdout}")
            assert payload is not None
            self.assertTrue(payload["ok"])

    def test_01_bf_arch_01_layer_and_svc_dag_violation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_svc = root / "src/svc/proc/bad_dep.c"
            bad_svc.write_text('#include "../../biz/chat/chat_api.h"\n', encoding="utf-8")

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-01")
            self.assertFalse(g["passed"])
            self.assertTrue(any("BF-ARCH-01" == f["gate"] for f in g["findings"]))

    def test_02_bf_arch_02_cross_module_sql_write_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_task = root / "src/biz/task/bad_cross_write.c"
            bad_task.parent.mkdir(parents=True, exist_ok=True)
            bad_task.write_text(
                'static const char *sql = "INSERT INTO chat_msg (id, body) VALUES (1, \'hi\')";\n',
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-02")
            self.assertFalse(g["passed"])
            self.assertTrue(any("chat_msg" in f["message"] for f in g["findings"]))

    def test_02b_bf_arch_02_sql_alias_and_schema_prefix_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_task = root / "src/biz/task/bad_alias_write.c"
            bad_task.parent.mkdir(parents=True, exist_ok=True)
            bad_task.write_text(
                'static const char *q1 = "UPDATE main.chat_msg AS m SET m.body = \'x\'";\n'
                'static const char *q2 = "DELETE FROM temp.chat_bot AS b WHERE b.id = 1";\n',
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-02")
            self.assertFalse(g["passed"])
            msgs = " ".join(f["message"] for f in g["findings"])
            self.assertIn("chat_msg", msgs)
            self.assertIn("chat_bot", msgs)

    def test_03_bf_arch_03_os_ifdef_in_src_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_os = root / "src/biz/chat/bad_os.c"
            bad_os.parent.mkdir(parents=True, exist_ok=True)
            bad_os.write_text("#ifdef _WIN32\nint x = 1;\n#endif\n", encoding="utf-8")

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-03")
            self.assertFalse(g["passed"])
            self.assertTrue(any("_WIN32" in f["message"] for f in g["findings"]))

    def test_04_bf_arch_04_raw_malloc_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_mem = root / "src/biz/chat/bad_mem.c"
            bad_mem.parent.mkdir(parents=True, exist_ok=True)
            bad_mem.write_text(
                "void *f(void) { void *p = malloc(128); free(p); return 0; }\n",
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-04")
            self.assertFalse(g["passed"])
            self.assertTrue(any("malloc" in f["message"] for f in g["findings"]))

    def test_05_bf_arch_05_main_c_over_250_lines_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            main_c = root / "src/main.c"
            orig = main_c.read_text(encoding="utf-8")
            main_c.write_text(orig + ("\n/* padding line */\n" * 260), encoding="utf-8")

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-05")
            self.assertFalse(g["passed"])
            self.assertTrue(any("src/main.c" == f["file"] for f in g["findings"]))

    def test_05b_bf_arch_05_main_thread_sync_db_and_blocking_proc_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            # Compliant DB job & worker thread functions pass (formatted to .clang-format)
            good_c = root / "src/biz/chat/good_async.c"
            good_c.parent.mkdir(parents=True, exist_ok=True)
            good_c.write_text(
                'int bf_chat_db_job(void *db)\n'
                '{\n'
                '  return dm_db_exec(db, "SELECT 1");\n'
                '}\n'
                '\n'
                'int bf_chat_probe_worker(void)\n'
                '{\n'
                '  return dm_proc_run_isolated("echo");\n'
                '}\n',
                encoding="utf-8",
            )
            rc_ok, _, stdout_ok, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertEqual(rc_ok, 0, f"DB job & worker functions must pass:\n{stdout_ok}")

            # Main-thread RPC handlers directly calling sync DB / blocking proc fail BF-ARCH-05
            bad_c = root / "src/biz/chat/bad_blocking.c"
            bad_c.write_text(
                "int bf_chat_rpc_send(void *db) { return dm_db_exec(db, \"SELECT 1\"); }\n"
                "int bf_chat_on_msg(void) { return dm_proc_run_isolated(\"echo\"); }\n",
                encoding="utf-8",
            )
            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-05")
            self.assertFalse(g["passed"])
            msgs = " ".join(f["message"] for f in g["findings"])
            self.assertIn("dm_db_exec", msgs)
            self.assertIn("dm_proc_run_isolated", msgs)

    def test_05c_bf_arch_05_desktop_ui_and_shell_budgets(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            # Baseline production totals before injecting synthetic files
            rc_base, payload_base, stdout_base, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertEqual(rc_base, 0, f"Baseline repo should pass:\n{stdout_base}")
            assert payload_base is not None
            base_summary = find_gate(payload_base, "BF-ARCH-05")["summary"]
            self.assertIn("ui_prod=", base_summary)
            self.assertIn("/2200", base_summary)
            base_ui_lines = int(base_summary.split("ui_prod=")[1].split(" ")[0])
            base_shell_lines = int(base_summary.split("shell_prod=")[1].split("/")[0])

            # 1. Excluded UI paths (__tests__, .css, assets/plush/*.webp & assets/*.ts)
            # and excluded shell paths (test/, dist/, __tests__/) must NOT count.
            ui_test_f = root / "packages/ui/src/__tests__/ignored_bloat.test.ts"
            ui_test_f.parent.mkdir(parents=True, exist_ok=True)
            ui_test_f.write_text("// ignored test line\n" * 900, encoding="utf-8")

            ui_css_f = root / "packages/ui/src/styles/ignored_extra.css"
            ui_css_f.parent.mkdir(parents=True, exist_ok=True)
            ui_css_f.write_text("/* ignored css */\n" * 900, encoding="utf-8")

            ui_webp_f = root / "packages/ui/src/assets/plush/mascot.webp"
            ui_webp_f.parent.mkdir(parents=True, exist_ok=True)
            ui_webp_f.write_bytes(b"RIFF\x00\x00\x00\x00WEBP" + b"\n" * 800)

            ui_asset_ts = root / "packages/ui/src/assets/plush/ignored_helper.ts"
            ui_asset_ts.write_text("// ignored asset script\n" * 900, encoding="utf-8")

            shell_test_f = root / "clients/desktop/shell/test/ignored_shell.test.ts"
            shell_test_f.parent.mkdir(parents=True, exist_ok=True)
            shell_test_f.write_text("// ignored shell test\n" * 1500, encoding="utf-8")

            shell_dist_f = root / "clients/desktop/shell/dist/ignored_bundle.js"
            shell_dist_f.parent.mkdir(parents=True, exist_ok=True)
            shell_dist_f.write_text("// ignored shell dist\n" * 1500, encoding="utf-8")

            shell_tests_f = root / "clients/desktop/shell/__tests__/ignored_unit.ts"
            shell_tests_f.parent.mkdir(parents=True, exist_ok=True)
            shell_tests_f.write_text("// ignored shell __tests__\n" * 1500, encoding="utf-8")

            # 2. Push desktop UI total > 12,000 lines with compliant T2 per-file sizes (.svelte<=400, .ts<=500, warn>300) -> PASS
            # Also inject a 290-line .svelte (<=300L, no WARN) and a 350-line .svelte (>300L & <=400L, soft [WARN])
            added_ui = 0
            mid_svelte = root / "packages/ui/src/shells/wide/home/MidOkPane.svelte"
            mid_svelte.parent.mkdir(parents=True, exist_ok=True)
            mid_svelte.write_text("<div>ok line</div>\n" * 290, encoding="utf-8")
            added_ui += 290
            warn_svelte = root / "packages/ui/src/shells/wide/home/WarnPane.svelte"
            warn_svelte.write_text("<div>warn line</div>\n" * 350, encoding="utf-8")
            added_ui += 350
            for idx in range(10):
                mod_f = root / f"packages/ui/src/lib/synth_ok_{idx}.ts"
                mod_f.parent.mkdir(parents=True, exist_ok=True)
                mod_f.write_text(
                    "".join(f"export const v_{idx}_{j} = {j};\n" for j in range(300)),
                    encoding="utf-8",
                )
                added_ui += 300

            # Keep desktop shell production total inside (1500, 2200] with per-file <= 350 -> PASS
            added_shell = 0
            shell_headroom = max(0, 2200 - base_shell_lines)
            if shell_headroom > 0:
                synth_lines = min(shell_headroom, 10 if base_shell_lines > 1500 else min(shell_headroom, 300))
                sh_f = root / "clients/desktop/shell/common/synth_shell_0.ts"
                sh_f.parent.mkdir(parents=True, exist_ok=True)
                sh_f.write_text(
                    "".join(f"export const s_0_{j} = {j};\n" for j in range(synth_lines)),
                    encoding="utf-8",
                )
                added_shell += synth_lines

            rc_ok, payload_ok, stdout_ok, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertEqual(rc_ok, 0, f"UI >12k (compliant per-file) & shell <=2200 must pass:\n{stdout_ok}")
            assert payload_ok is not None
            g_ok = find_gate(payload_ok, "BF-ARCH-05")
            self.assertTrue(g_ok["passed"])
            new_ui_lines = int(g_ok["summary"].split("ui_prod=")[1].split(" ")[0])
            new_shell_lines = int(g_ok["summary"].split("shell_prod=")[1].split("/")[0])
            self.assertEqual(new_ui_lines, base_ui_lines + added_ui)
            self.assertGreater(new_ui_lines, 12000)
            self.assertEqual(new_shell_lines, base_shell_lines + added_shell)
            self.assertGreater(new_shell_lines, 1500)
            self.assertLessEqual(new_shell_lines, 2200)
            self.assertIn("[WARN]", g_ok["summary"])
            self.assertIn("WarnPane.svelte", g_ok["summary"])
            self.assertNotIn("MidOkPane.svelte", g_ok["summary"])

            # 3. Single desktop UI .svelte > 400 lines (T2 hard-lock) -> FAIL
            bloat_svelte = root / "packages/ui/src/shells/wide/home/BloatPane.svelte"
            bloat_svelte.parent.mkdir(parents=True, exist_ok=True)
            bloat_svelte.write_text("<div>line</div>\n" * 405, encoding="utf-8")
            rc_sv, p_sv, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_sv, 0)
            assert p_sv is not None
            g_sv = find_gate(p_sv, "BF-ARCH-05")
            self.assertFalse(g_sv["passed"])
            self.assertTrue(any("BloatPane.svelte" in f["file"] for f in g_sv["findings"]))
            bloat_svelte.unlink()

            # 4. Single desktop UI .ts > 500 lines (T2 hard-lock) -> FAIL
            bloat_ts = root / "packages/ui/src/lib/bloat_script.ts"
            bloat_ts.write_text("export const x = 1;\n" * 505, encoding="utf-8")
            rc_ts, p_ts, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_ts, 0)
            assert p_ts is not None
            g_ts = find_gate(p_ts, "BF-ARCH-05")
            self.assertFalse(g_ts["passed"])
            self.assertTrue(any("bloat_script.ts" in f["file"] for f in g_ts["findings"]))
            bloat_ts.unlink()

            # 5. Desktop shell single file > 350 lines -> FAIL
            bloat_sh = root / "clients/desktop/shell/common/bloat_shell.ts"
            bloat_sh.write_text("export const y = 1;\n" * 355, encoding="utf-8")
            rc_sh1, p_sh1, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_sh1, 0)
            assert p_sh1 is not None
            g_sh1 = find_gate(p_sh1, "BF-ARCH-05")
            self.assertFalse(g_sh1["passed"])
            self.assertTrue(any("bloat_shell.ts" in f["file"] for f in g_sh1["findings"]))
            bloat_sh.unlink()

            # 6. Desktop shell production total > 2,200 lines (each file <= 350) -> FAIL
            for idx in range(2):
                over_f = root / f"clients/desktop/shell/common/synth_over_{idx}.ts"
                over_f.write_text("export const z = 1;\n" * 250, encoding="utf-8")
            rc_sh2, p_sh2, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_sh2, 0)
            assert p_sh2 is not None
            g_sh2 = find_gate(p_sh2, "BF-ARCH-05")
            self.assertFalse(g_sh2["passed"])
            self.assertTrue(
                any(
                    f["file"] == "clients/desktop/shell/" and "2200" in f["message"]
                    for f in g_sh2["findings"]
                )
            )

    def test_06_bf_arch_06_sensitive_rpc_missing_flag_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_sec = root / "src/svc/sec/bad_vault.c"
            bad_sec.parent.mkdir(parents=True, exist_ok=True)
            bad_sec.write_text(
                'int handle_bad_vault(void) { const char *n = "sec.vault.submit"; return n != 0; }\n',
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-06")
            self.assertFalse(g["passed"])
            msgs = " ".join(f["message"] for f in g["findings"])
            self.assertIn("DM_FRAME_F_SENSITIVE", msgs)
            self.assertIn("dm_json_read_sensitive", msgs)

    def test_06b_bf_arch_06_second_handler_same_file_blocked_and_router_allowed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            # Central router using bf_rpc_is_sensitive + DM_FRAME_F_SENSITIVE must NOT false-positive
            router_c = root / "src/api/local_rpc/router.c"
            router_c.parent.mkdir(parents=True, exist_ok=True)
            router_c.write_text(
                "int bf_rpc_dispatch(unsigned id, unsigned flag)\n"
                "{\n"
                "  if (bf_rpc_is_sensitive(id) && !(flag & DM_FRAME_F_SENSITIVE))\n"
                "    return -202004;\n"
                "  switch (id)\n"
                "  {\n"
                "  case BF_RPC_SEC_VAULT_SUBMIT:\n"
                "    return 0;\n"
                "  default:\n"
                "    return -1;\n"
                "  }\n"
                "}\n",
                encoding="utf-8",
            )
            rc_router, _, out_router, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertEqual(rc_router, 0, f"Central router should not false-positive:\n{out_router}")

            # 2nd sensitive handler in same file missing sensitive guards MUST be caught
            mixed_c = root / "src/svc/sec/mixed_vault.c"
            mixed_c.parent.mkdir(parents=True, exist_ok=True)
            mixed_c.write_text(
                'int handle_vault_submit(unsigned flag, const char *b, unsigned n) {\n'
                '  if (!(flag & DM_FRAME_F_SENSITIVE)) return -202004;\n'
                '  const char *op = "sec.vault.submit"; (void)op;\n'
                '  return dm_json_read_sensitive(b, n);\n'
                '}\n'
                'int handle_vault_upsert(const char *b, unsigned n) {\n'
                '  const char *op = "sec.vault.upsert"; (void)op; (void)b; (void)n;\n'
                '  return 0;\n'
                '}\n',
                encoding="utf-8",
            )
            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-06")
            self.assertFalse(g["passed"])
            msgs = " ".join(f["message"] for f in g["findings"])
            self.assertIn("handle_vault_upsert", msgs)
            self.assertNotIn("handle_vault_submit", msgs)

    def test_07_bf_arch_07_schema_drift_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            gen_ts = root / "packages/core/protocol/rpc.gen.ts"
            gen_ts.write_text(gen_ts.read_text(encoding="utf-8") + "\n// manual tamper\n", encoding="utf-8")

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-07")
            self.assertFalse(g["passed"])

    def test_08_bf_arch_08_business_local_storage_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_ui = root / "packages/ui/src/components/workbench/tasks/TasksPane.svelte"
            bad_ui.parent.mkdir(parents=True, exist_ok=True)
            bad_ui.write_text(
                "<script>localStorage.setItem('pausedTaskIds', JSON.stringify([1, 2]));</script>\n",
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-08")
            self.assertFalse(g["passed"])
            self.assertTrue(any("pausedTaskIds" in f["message"] for f in g["findings"]))

    def test_09_bf_arch_09_portable_5665_leak_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_dart = root / "clients/portable/lib/shared/media/bad_kill.dart"
            bad_dart.parent.mkdir(parents=True, exist_ok=True)
            bad_dart.write_text(
                "void releaseLease(dynamic rpc) { rpc.call(5665, {}); }\n",
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-09")
            self.assertFalse(g["passed"])
            self.assertTrue(any("5665" in f["message"] for f in g["findings"]))

    def test_10a_bf_arch_10_dm_business_word_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_dm = root / "public/core/dm/src/infra/bad_dm.c"
            bad_dm.write_text('const char *app = "botflow";\n', encoding="utf-8")

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-10")
            self.assertFalse(g["passed"])
            self.assertTrue(any("botflow" in f["message"].lower() for f in g["findings"]))

    def test_10b_bf_arch_10_dm_public_header_yyjson_leak_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_hdr = root / "public/core/dm/include/dm/bad_leak.h"
            bad_hdr.write_text("#include <yyjson.h>\n", encoding="utf-8")

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-10")
            self.assertFalse(g["passed"])
            self.assertTrue(any("yyjson.h" in f["message"] for f in g["findings"]))

    def test_11_bf_arch_11_mlkit_closed_source_dep_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            gradle = root / "clients/portable/plat/android/build.gradle"
            gradle.parent.mkdir(parents=True, exist_ok=True)
            gradle.write_text(
                'dependencies { implementation "com.google.mlkit:barcode-scanning:17.2.0" }\n',
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-11")
            self.assertFalse(g["passed"])
            self.assertTrue(any("com.google.mlkit" in f["message"].lower() for f in g["findings"]))

    def test_11b_bf_arch_11_missing_license_registry_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            (root / "docx/开源许可清单_v1.md").unlink()
            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-11")
            self.assertFalse(g["passed"])
            self.assertTrue(any("license registry" in f["message"].lower() for f in g["findings"]))

    def test_12_bf_arch_12_legacy_6402_dead_track_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_legacy = root / "src/biz/cluster/bad_route.c"
            bad_legacy.parent.mkdir(parents=True, exist_ok=True)
            bad_legacy.write_text(
                'int old_route = 6402; const char *m = "dev.route.resolve";\n',
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-12")
            self.assertFalse(g["passed"])
            self.assertTrue(any("6402" in f["message"] for f in g["findings"]))

    def test_13_bf_arch_13_electron_node_integration_and_portable_tier_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_shell = root / "clients/desktop/shell/common/bad_win.ts"
            bad_shell.write_text(
                "export const webPreferences = { nodeIntegration: true, contextIsolation: false };\n",
                encoding="utf-8",
            )
            bad_port = root / "clients/portable/lib/shared/proto/bad_hello.dart"
            bad_port.parent.mkdir(parents=True, exist_ok=True)
            bad_port.write_text(
                "final hello = {'device_form_factor': 'phone', 'role_tier': 20};\n",
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-13")
            self.assertFalse(g["passed"])
            msgs = " ".join(f["message"] for f in g["findings"])
            self.assertIn("nodeIntegration", msgs)
            self.assertIn("role_tier", msgs)

    def test_13b_bf_arch_13_sk_api_key_and_windows_drive_path_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_sec = root / "src/biz/chat/bad_secret.c"
            bad_sec.parent.mkdir(parents=True, exist_ok=True)
            bad_sec.write_text(
                'const char *k = "sk-proj_1234567890abcdefghij";\n'
                'const char *p = "D:\\\\private\\\\keys\\\\bot.pem";\n',
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g = find_gate(payload, "BF-ARCH-13")
            self.assertFalse(g["passed"])
            msgs = " ".join(f["message"] for f in g["findings"])
            self.assertIn("sk-proj_", msgs)
            self.assertIn("D:\\\\", msgs)

    def test_14_bf_arch_14_packaging_dual_stage_pass_and_tamper_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            # Build valid Stage 1 + Stage 2 package for win
            pkg_dir = root / "packaging/win"
            staging = pkg_dir / "staging"
            (staging / "resources/bin").mkdir(parents=True, exist_ok=True)

            core_bytes = make_pe_bytes(0x8664, 1024)
            core_path = staging / "resources/bin/botflow-core.exe"
            core_path.write_bytes(core_bytes)
            core_sha = hashlib.sha256(core_bytes).hexdigest()
            cua_bytes = make_pe_bytes(0x8664, 65536)
            (staging / "resources/bin/cua-driver.exe").write_bytes(cua_bytes)
            cua_sha = hashlib.sha256(cua_bytes).hexdigest()

            rel_manifest = {
                "version": "3.0.0",
                "files": {
                    "resources/bin/botflow-core.exe": core_sha,
                    "resources/bin/cua-driver.exe": cua_sha,
                },
            }
            (staging / "release-manifest.json").write_text(
                json.dumps(rel_manifest), encoding="utf-8"
            )

            artifact_zip = pkg_dir / "BotFlow-3.0.0-win.zip"
            with zipfile.ZipFile(artifact_zip, "w") as zf:
                zf.writestr("resources/bin/botflow-core.exe", core_bytes)
                zf.writestr("resources/bin/cua-driver.exe", cua_bytes)
                zf.writestr("release-manifest.json", json.dumps(rel_manifest))

            spec = {
                "platform": "win-x64",
                "version": "3.0.0",
                "staging_dir": "packaging/win/staging",
                "artifact_path": "packaging/win/BotFlow-3.0.0-win.zip",
                "required_entries": [
                    {
                        "path": "resources/bin/botflow-core.exe",
                        "min_bytes": 512,
                        "arch": "pe-x86-64",
                        "forbid_dlls": ["libgcc_s_seh-1.dll"],
                    },
                    {
                        "path": "resources/bin/cua-driver.exe",
                        "min_bytes": 65536,
                        "arch": "pe-x86-64",
                    },
                ],
            }
            (pkg_dir / "manifest.spec.json").write_text(json.dumps(spec), encoding="utf-8")

            # Valid packaging passes
            rc, payload, stdout, _ = run_check_arch(
                "--check-packaging", "win", root=root, as_json=True
            )
            self.assertEqual(rc, 0, f"Valid BF-261 package should pass:\n{stdout}")

            # Tamper Stage 2 zip payload -> must fail BF-ARCH-14
            with zipfile.ZipFile(artifact_zip, "w") as zf:
                zf.writestr("resources/bin/botflow-core.exe", make_pe_bytes(0x8664, 1024) + b"\xFF")
                zf.writestr("release-manifest.json", json.dumps(rel_manifest))

            rc2, payload2, _, _ = run_check_arch(
                "--check-packaging", "win", root=root, as_json=True
            )
            self.assertNotEqual(rc2, 0)
            assert payload2 is not None
            g = find_gate(payload2, "BF-ARCH-14")
            self.assertFalse(g["passed"])
            self.assertTrue(any("SHA-256" in f["message"] for f in g["findings"]))

    def test_14b_bf_arch_14_pe_elf_arch_mismatch_and_missing_stage2_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            # 1. PE arm64 (0xAA64) wrongly packaged as pe-x86-64 + missing artifact_path
            pkg_win = root / "packaging/win"
            stg_win = pkg_win / "staging"
            (stg_win / "bin").mkdir(parents=True, exist_ok=True)
            wrong_pe = make_pe_bytes(0xAA64, 1024)
            (stg_win / "bin/core.exe").write_bytes(wrong_pe)
            (stg_win / "release-manifest.json").write_text(
                json.dumps({"version": "3.0.0", "files": {"bin/core.exe": hashlib.sha256(wrong_pe).hexdigest()}}),
                encoding="utf-8",
            )
            (pkg_win / "manifest.spec.json").write_text(
                json.dumps({
                    "platform": "win-x64",
                    "version": "3.0.0",
                    "staging_dir": "packaging/win/staging",
                    "required_entries": [{"path": "bin/core.exe", "min_bytes": 512, "arch": "pe-x86-64"}],
                }),
                encoding="utf-8",
            )
            rc_win, p_win, _, _ = run_check_arch("--check-packaging", "win", root=root, as_json=True)
            self.assertNotEqual(rc_win, 0)
            assert p_win is not None
            g_win = find_gate(p_win, "BF-ARCH-14")
            msgs_win = " ".join(f["message"] for f in g_win["findings"])
            self.assertIn("PE COFF Machine mismatch", msgs_win)
            self.assertIn("artifact_path missing", msgs_win)

            # 2. ELF arm64 (0x00B7) wrongly packaged as elf-x86-64
            pkg_lin = root / "packaging/linux"
            stg_lin = pkg_lin / "staging"
            (stg_lin / "bin").mkdir(parents=True, exist_ok=True)
            wrong_elf = make_elf_bytes(0x00B7, 1024)
            (stg_lin / "bin/core").write_bytes(wrong_elf)
            rm_lin = {"version": "3.0.0", "files": {"bin/core": hashlib.sha256(wrong_elf).hexdigest()}}
            (stg_lin / "release-manifest.json").write_text(json.dumps(rm_lin), encoding="utf-8")
            art_lin = pkg_lin / "core.zip"
            with zipfile.ZipFile(art_lin, "w") as zf:
                zf.writestr("bin/core", wrong_elf)
                zf.writestr("release-manifest.json", json.dumps(rm_lin))
            (pkg_lin / "manifest.spec.json").write_text(
                json.dumps({
                    "platform": "linux-x64",
                    "version": "3.0.0",
                    "staging_dir": "packaging/linux/staging",
                    "artifact_path": "packaging/linux/core.zip",
                    "required_entries": [{"path": "bin/core", "min_bytes": 512, "arch": "elf-x86-64"}],
                }),
                encoding="utf-8",
            )
            rc_lin, p_lin, _, _ = run_check_arch("--check-packaging", "linux", root=root, as_json=True)
            self.assertNotEqual(rc_lin, 0)
            assert p_lin is not None
            g_lin = find_gate(p_lin, "BF-ARCH-14")
            self.assertTrue(any("ELF e_machine mismatch" in f["message"] for f in g_lin["findings"]))

    def test_15_role_diff_blocks_out_of_bounds_git_change(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init"], cwd=root, check=True, capture_output=True)
            subprocess.run(
                ["git", "config", "user.email", "qa@botflow.local"],
                cwd=root,
                check=True,
                capture_output=True,
            )
            subprocess.run(
                ["git", "config", "user.name", "QA"],
                cwd=root,
                check=True,
                capture_output=True,
            )
            (root / "src").mkdir(parents=True, exist_ok=True)
            (root / "src/main.c").write_text("int main(void){return 0;}\n", encoding="utf-8")
            (root / "test/cli").mkdir(parents=True, exist_ok=True)
            (root / "test/cli/smoke.py").write_text("print('ok')\n", encoding="utf-8")
            subprocess.run(["git", "add", "."], cwd=root, check=True, capture_output=True)
            subprocess.run(
                ["git", "commit", "-m", "init"], cwd=root, check=True, capture_output=True
            )

            # In-bounds change for P8 -> PASS
            (root / "test/cli/smoke.py").write_text("print('ok2')\n", encoding="utf-8")
            rc_ok, payload_ok, stdout_ok, _ = run_check_arch(
                "--check-role-diff", "P8", "--base", "HEAD", root=root, as_json=True
            )
            self.assertEqual(rc_ok, 0, f"In-bounds P8 change must pass:\n{stdout_ok}")
            assert payload_ok is not None
            self.assertTrue(payload_ok["ok"])

            # Out-of-bounds change for P8 (editing src/main.c) -> FAIL
            (root / "src/main.c").write_text("int main(void){return 1;}\n", encoding="utf-8")
            rc_bad, payload_bad, _, _ = run_check_arch(
                "--check-role-diff", "P8", "--base", "HEAD", root=root, as_json=True
            )
            self.assertNotEqual(rc_bad, 0)
            assert payload_bad is not None
            g = find_gate(payload_bad, "BF-ROLE-DIFF")
            self.assertFalse(g["passed"])
            self.assertTrue(any("src/main.c" == f["file"] for f in g["findings"]))

    def test_15b_role_diff_p1a_p1b_p1c_dm_simple_disjoint_plat(self) -> None:
        # P1-A valid files pass
        rc_a_ok, _, out_a_ok, _ = run_check_arch(
            "--check-role-diff",
            "P1-A",
            "--files",
            "public/ext/proc_ext/src/proc_ext.c",
            "public/ext/screen/src/screen.c",
            "test/unit/dm/test_dm_proc_ext.c",
            root=REPO_ROOT,
            as_json=True,
        )
        self.assertEqual(rc_a_ok, 0, f"P1-A valid files must pass:\n{out_a_ok}")

        # P1-A touching P1-B's crypto.c MUST fail
        rc_a_bad, p_a_bad, _, _ = run_check_arch(
            "--check-role-diff",
            "P1-A",
            "--files",
            "public/ext/crypto/src/crypto.c",
            root=REPO_ROOT,
            as_json=True,
        )
        self.assertNotEqual(rc_a_bad, 0)
        assert p_a_bad is not None
        g_a = find_gate(p_a_bad, "BF-ROLE-DIFF")
        self.assertFalse(g_a["passed"])
        self.assertTrue(any("crypto.c" in f["file"] for f in g_a["findings"]))

        # P1-B valid files pass; touching P1-A's proc_ext.c fails
        rc_b_ok, _, out_b_ok, _ = run_check_arch(
            "--check-role-diff",
            "P1-B",
            "--files",
            "public/ext/proto_http/src/http.c",
            "public/ext/crypto/src/crypto.c",
            "test/unit/dm/test_dm_crypto_aead.c",
            root=REPO_ROOT,
            as_json=True,
        )
        self.assertEqual(rc_b_ok, 0, f"P1-B valid files must pass:\n{out_b_ok}")

        rc_b_bad, p_b_bad, _, _ = run_check_arch(
            "--check-role-diff",
            "P1-B",
            "--files",
            "public/ext/proc_ext/src/proc_ext.c",
            root=REPO_ROOT,
            as_json=True,
        )
        self.assertNotEqual(rc_b_bad, 0)
        assert p_b_bad is not None
        self.assertFalse(find_gate(p_b_bad, "BF-ROLE-DIFF")["passed"])

        # P1-C valid files pass
        rc_c_ok, _, out_c_ok, _ = run_check_arch(
            "--check-role-diff",
            "P1-C",
            "--files",
            "public/ext/db_sqlite/src/db.c",
            "public/ext/json/src/dm_json.c",
            "public/core/dm/CMakeLists.txt",
            "test/unit/dm/test_dm_db_queue.c",
            root=REPO_ROOT,
            as_json=True,
        )
        self.assertEqual(rc_c_ok, 0, f"P1-C valid files must pass:\n{out_c_ok}")

    def test_16_bf_arch_15_zero_test_mock_hooks_in_src(self) -> None:
        # Positive case: minimal clean src/ passes BF-ARCH-15 (even if comments mention keywords)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            clean_c = root / "src/api/local_rpc/clean_sample.c"
            clean_c.parent.mkdir(parents=True, exist_ok=True)
            clean_c.write_text(
                "/* Historical note: set_mock_exe and test_sink were removed. */\n"
                "// pcOverrideExe and for_test are banned in production code.\n"
                "int bf_clean_fn(void) { return 0; }\n",
                encoding="utf-8",
            )
            rc_ok, payload_ok, stdout_ok, _ = run_check_arch("--all", root=root, as_json=True)
            assert payload_ok is not None
            g_ok = find_gate(payload_ok, "BF-ARCH-15")
            self.assertTrue(g_ok["passed"], f"Clean src/ must pass BF-ARCH-15:\n{stdout_ok}")
            self.assertEqual(g_ok["findings"], [])
            _ = rc_ok

        # Negative cases: injecting forbidden hooks in code or strings MUST FAIL BF-ARCH-15
        bad_cases = [
            ("set_mock_exe", "int bf_pool_set_mock_exe(const char *p) { return p != 0; }\n"),
            ("test_sink", "void bf_ws_set_test_sink(void *fn) { (void)fn; }\n"),
            ("pcOverrideExe", "struct opt { const char *pcOverrideExe; };\n"),
            ("for_test", "int bf_helper_for_test(void) { return 1; }\n"),
            ("BF_ACP_MOCK", "#define BF_ACP_MOCK_ARGS_MAX 8u\n"),
            ("MOCK_MAX", "enum { BF_MOCK_MAX = 8 };\n"),
            ("mock_exe", "const char *k = \"mock_exe\";\n"),
            ("bf_acp_mock_ent", "typedef struct bf_acp_mock_ent { int x; } t_st;\n"),
            ("astMocks", "static int astMocks[4];\n"),
        ]
        for token, snippet in bad_cases:
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                bad_c = root / "src/api/local_rpc/bad_hook.c"
                bad_c.parent.mkdir(parents=True, exist_ok=True)
                bad_c.write_text("int ok_line(void) { return 0; }\n" + snippet, encoding="utf-8")
                rc_bad, payload_bad, _, _ = run_check_arch("--all", root=root, as_json=True)
                self.assertNotEqual(rc_bad, 0, f"BF-ARCH-15 must fail for '{token}'")
                assert payload_bad is not None
                g_bad = find_gate(payload_bad, "BF-ARCH-15")
                self.assertFalse(g_bad["passed"], f"BF-ARCH-15 gate must fail for '{token}'")
                self.assertTrue(
                    any(
                        f["file"] == "src/api/local_rpc/bad_hook.c"
                        and f["line"] == 2
                        and token in f["message"]
                        for f in g_bad["findings"]
                    ),
                    f"Expected file:2 finding mentioning '{token}', got {g_bad['findings']}",
                )

    def test_17_bf_arch_15_all_client_production_dirs_and_test_exclusions(self) -> None:
        # Positive case: test directories & test files containing ForTest/resetForTest and comments MUST PASS
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            allowed_files = {
                "clients/desktop/ui/src/__tests__/helper.ts": "export function resetForTest() {}\n",
                "clients/desktop/ui/src/stores/chat.test.ts": "setTransportForTest(null);\n",
                "clients/desktop/ui/src/stores/clean.svelte.ts": "// resetForTest was removed\nexport class CleanStore {}\n",
                "clients/desktop/ui/src/view/Clean.svelte": "<!-- setHostBridgeForTest removed -->\n<div>ok</div>\n",
                "clients/desktop/shell/test/shell.test.ts": "export const fooForTest = 1;\n",
                "clients/desktop/shell/dist/bundle.js": "function resetForTest() {}\n",
                "clients/desktop/shell/common/clean.ts": "// forTest banned\nexport const ok = 1;\n",
                "clients/portable/lib/clean_store.dart": "// for_test banned\nclass CleanStore {}\n",
                "clients/portable/test/widget_test.dart": "void resetForTest() {}\n",
                "clients/portable/android/app/src/androidTest/AppTest.kt": "fun resetForTest() {}\n",
                "clients/portable/ios/RunnerTests/RunnerTests.swift": "func resetForTest() {}\n",
                "clients/portable/plat/android/app/src/main/Clean.kt": "// ForTest banned\nclass Clean\n",
                "clients/portable/plat/ios/Runner/Clean.swift": "// resetForTest banned\nstruct Clean {}\n",
                "clients/portable/plat/harmony/entry/Clean.ets": "// setHostBridgeForTest banned\nexport const x = 1;\n",
            }
            for rel, content in allowed_files.items():
                p = root / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(content, encoding="utf-8")

            rc_ok, payload_ok, stdout_ok, _ = run_check_arch("--all", root=root, as_json=True)
            assert payload_ok is not None
            g_ok = find_gate(payload_ok, "BF-ARCH-15")
            self.assertTrue(g_ok["passed"], f"Clean clients & excluded test files must pass BF-ARCH-15:\n{stdout_ok}")
            self.assertEqual(g_ok["findings"], [])
            _ = rc_ok

        # Negative cases: forbidden hooks in each client production directory MUST FAIL BF-ARCH-15
        bad_client_cases = [
            ("clients/desktop/ui/src/rpc/client.ts", "setTransportForTest", "export function setTransportForTest() {}\n"),
            ("clients/desktop/ui/src/rpc/host_bridge.ts", "setHostBridgeForTest", "export function setHostBridgeForTest() {}\n"),
            ("clients/desktop/ui/src/stores/chat.svelte.ts", "resetForTest", "export class S { resetForTest() {} }\n"),
            ("clients/desktop/shell/common/bridge.ts", "ForTest", "export function setMockForTest() {}\n"),
            ("clients/portable/lib/shared/state/chat.dart", "forTest", "void seedforTest() {}\n"),
            ("clients/portable/android/app/src/main/Bridge.kt", "ForTest", "fun injectForTest() {}\n"),
            ("clients/portable/ios/Runner/Bridge.swift", "resetForTest", "func resetForTest() {}\n"),
            ("clients/portable/harmony/Bridge.ets", "test_sink", "export const test_sink = 1;\n"),
        ]
        for rel, token, snippet in bad_client_cases:
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                p = root / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text("// line 1\n" + snippet, encoding="utf-8")
                rc_bad, payload_bad, _, _ = run_check_arch("--all", root=root, as_json=True)
                self.assertNotEqual(rc_bad, 0, f"BF-ARCH-15 must fail for {rel} ({token})")
                assert payload_bad is not None
                g_bad = find_gate(payload_bad, "BF-ARCH-15")
                self.assertFalse(g_bad["passed"], f"BF-ARCH-15 gate must fail for {rel}")
                self.assertTrue(
                    any(
                        f["file"] == rel and f["line"] == 2 and token in f["message"]
                        for f in g_bad["findings"]
                    ),
                    f"Expected {rel}:2 finding mentioning '{token}', got {g_bad['findings']}",
                )


    def test_16_bf_arch_16_orphan_public_c_function_ratchet(self) -> None:
        # 1) Adding an uncalled public C function MUST fail BF-ARCH-16 even if unit-tested
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)
            hdr = root / "src/svc/sched/bf_svc_sched.h"
            hdr.write_text(
                hdr.read_text(encoding="utf-8") + "\nint bf_newly_added_orphan_fn(void);\n",
                encoding="utf-8",
            )
            src = root / "src/svc/sched/bf_svc_sched.c"
            src.write_text(
                src.read_text(encoding="utf-8") + "\nint bf_newly_added_orphan_fn(void) { return 0; }\n",
                encoding="utf-8",
            )
            # Even calling it from test/ MUST STILL FAIL
            tfile = root / "test/unit/test_orphan_probe.c"
            tfile.parent.mkdir(parents=True, exist_ok=True)
            tfile.write_text("void t(void) { (void)bf_newly_added_orphan_fn(); }\n", encoding="utf-8")

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g16 = find_gate(payload, "BF-ARCH-16")
            self.assertFalse(g16["passed"])
            self.assertTrue(
                any("bf_newly_added_orphan_fn" in f["message"] and "NEW_ORPHAN" in f["message"] for f in g16["findings"]),
                g16["findings"],
            )

        # 2) Strict verification against real repo MUST pass with 0 orphans (B-2 zeroed)
        rc_s, payload_s, stdout_s, _ = run_check_arch("--all", "--strict-orphans", root=REPO_ROOT, as_json=True)
        self._assert_real_repo_ok(rc_s, payload_s, stdout_s)
        assert payload_s is not None
        g16_s = find_gate(payload_s, "BF-ARCH-16")
        self.assertTrue(g16_s["passed"], g16_s["findings"])
        self.assertEqual(len(g16_s["findings"]), 0, g16_s["findings"])

    def test_17_bf_arch_17_periodic_task_registration(self) -> None:
        # 1) All 4 periodic tasks are active on real repo -> --strict-periodic MUST PASS
        rc_s, payload_s, stdout_s, _ = run_check_arch("--all", "--strict-periodic", root=REPO_ROOT, as_json=True)
        self._assert_real_repo_ok(rc_s, payload_s, stdout_s)
        assert payload_s is not None
        g17_s = find_gate(payload_s, "BF-ARCH-17")
        self.assertTrue(g17_s["passed"], g17_s["findings"])
        self.assertEqual(len(g17_s["findings"]), 0, g17_s["findings"])

        # 2) Active task properly wired passes; pending task under --strict-periodic MUST FAIL
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)
            cfile = root / "src/svc/push/bf_svc_push.c"
            cfile.write_text(
                cfile.read_text(encoding="utf-8")
                + "\nstatic void _demo_cb(const bf_sched_fire_ctx_st *c, void *u)\n"
                + "{\n"
                + "  (void)c;\n"
                + "  (void)u;\n"
                + "  push_presence_sweep(0u);\n"
                + "}\n"
                + "\nstatic void _demo_reg(void)\n"
                + "{\n"
                + "  bf_sched_job_req_st r = {0};\n"
                + '  r.pcKey = "demo.presence.sweep";\n'
                + "  r.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;\n"
                + "  r.u32RepeatMs = 3000u;\n"
                + "  r.pfCb = _demo_cb;\n"
                + "  (void)sched_schedule(&r, NULL);\n"
                + "}\n",
                encoding="utf-8",
            )
            manifest = root / "tools/arch_periodic_tasks.json"
            manifest.write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "tasks": [
                            {
                                "task_key": "demo.presence.sweep",
                                "period_ms": 3000,
                                "scope": "LOCAL_ONLY",
                                "register_file": "src/svc/push/bf_svc_push.c",
                                "register_func": "_demo_reg",
                                "callback_func": "push_presence_sweep",
                                "status": "active",
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            rc_ok, payload_ok, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert payload_ok is not None
            g17_ok = find_gate(payload_ok, "BF-ARCH-17")
            self.assertTrue(g17_ok["passed"], g17_ok["findings"])
            _ = rc_ok

            manifest.write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "tasks": [
                            {
                                "task_key": "demo.pending.sweep",
                                "period_ms": 5000,
                                "scope": "LOCAL_ONLY",
                                "register_file": "src/svc/push/bf_svc_push.c",
                                "register_func": "_demo_reg",
                                "callback_func": "push_presence_sweep",
                                "status": "pending",
                                "issue": "BF-320",
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            rc_neg, payload_neg, _, _ = run_check_arch("--all", "--strict-periodic", root=root, as_json=True)
            self.assertNotEqual(rc_neg, 0)
            assert payload_neg is not None
            g17_neg = find_gate(payload_neg, "BF-ARCH-17")
            self.assertFalse(g17_neg["passed"])
            self.assertEqual(len(g17_neg["findings"]), 1, g17_neg["findings"])


    def test_18_bf_arch_18_complexity_and_clang_format_ratchet(self) -> None:
        # 1) Inject new >150 line function, depth=5 function, and >100-col compressed line -> MUST FAIL
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)
            bad_c = root / "src/svc/sched/bf_sched_bad_style_demo.c"
            body_lines = "\n".join(f"  acc += {i};" for i in range(155))
            bad_c.write_text(
                "static int bad_long_fn(int x)\n"
                "{\n"
                "  int acc = x;\n"
                f"{body_lines}\n"
                "  return acc;\n"
                "}\n"
                "\n"
                "static int bad_deep_fn(int a)\n"
                "{\n"
                "  if (a > 0) { if (a > 1) { if (a > 2) { if (a > 3) { if (a > 4) { return a; } } } } }\n"
                "  return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g18 = find_gate(payload, "BF-ARCH-18")
            self.assertFalse(g18["passed"])
            msgs = "\n".join(f["message"] for f in g18["findings"])
            self.assertIn("NEW_LONG_FUNC", msgs)
            self.assertIn("NEW_DEEP_NESTING", msgs)
            self.assertIn("NEW_FORMAT_VIOLATION", msgs)

        # 2) Strict mode against real repo MUST match arch_complexity_baseline.json backlog (0/0 -> PASS)
        rc_s, payload_s, _, _ = run_check_arch("--all", "--strict-style", root=REPO_ROOT, as_json=True)
        assert payload_s is not None
        g18_s = find_gate(payload_s, "BF-ARCH-18")
        baseline = json.loads(
            (REPO_ROOT / "tools" / "arch_complexity_baseline.json").read_text(encoding="utf-8")
        )
        expected_backlog = (
            len(baseline.get("long_functions", {}))
            + len(baseline.get("deep_functions", {}))
            + len(baseline.get("clang_format_warnings", {}))
        )
        self.assertEqual(len(baseline.get("clang_format_warnings", {})), 6)
        if expected_backlog == 0:
            self._assert_real_repo_ok(rc_s, payload_s, "")
            self.assertTrue(g18_s["passed"])
            self.assertEqual(len(g18_s["findings"]), 0)
        else:
            self.assertNotEqual(rc_s, 0)
            self.assertFalse(g18_s["passed"])
            self.assertEqual(len(g18_s["findings"]), expected_backlog)

    def test_b9_13_apple_team_id_guard_blocks_pbxproj_and_xcconfig(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            pbx = root / "clients/portable/plat/ios/Runner.xcodeproj/project.pbxproj"
            pbx.parent.mkdir(parents=True, exist_ok=True)
            pbx.write_text('DEVELOPMENT_TEAM = ABCDE12345;\n', encoding="utf-8")

            xcc = root / "clients/tablet/Release.xcconfig"
            xcc.parent.mkdir(parents=True, exist_ok=True)
            xcc.write_text("DEVELOPMENT_TEAM = XYZ9876543\n", encoding="utf-8")

            doc_leak = root / "docs/team_leak.md"
            doc_leak.parent.mkdir(parents=True, exist_ok=True)
            doc_leak.write_text("team=TEAMID0000\n", encoding="utf-8")

            env_leak = root / "packaging/mac/env_leak.sh"
            env_leak.parent.mkdir(parents=True, exist_ok=True)
            env_leak.write_text("BOTFLOW_MAC_TEAM_ID=TEAMID1234\n", encoding="utf-8")

            # QA P2 negative control: all-letter 10-char Team ID under strict key must be caught
            all_letter_pbx = root / "clients/portable/plat/ios/Runner/AllLetter.xcconfig"
            all_letter_pbx.parent.mkdir(parents=True, exist_ok=True)
            all_letter_pbx.write_text("DEVELOPMENT_TEAM = ABCDEFGHIJ;\n", encoding="utf-8")

            # Loose key with all-letter English word must NOT false-positive
            ok_prose = root / "docs/team_prose.md"
            ok_prose.parent.mkdir(parents=True, exist_ok=True)
            ok_prose.write_text("team=MANAGEMENT\n", encoding="utf-8")

            # Test files must be excluded via rel_posix segment / suffix checks
            ok_test = root / "clients/desktop/ui/src/__tests__/guard.test.ts"
            ok_test.parent.mkdir(parents=True, exist_ok=True)
            ok_test.write_text('const sample = "DEVELOPMENT_TEAM = TEAMID0000";\n', encoding="utf-8")

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g13 = find_gate(payload, "BF-ARCH-13")
            self.assertFalse(g13["passed"])
            files = {f["file"] for f in g13["findings"]}
            self.assertIn("clients/portable/plat/ios/Runner.xcodeproj/project.pbxproj", files)
            self.assertIn("clients/tablet/Release.xcconfig", files)
            self.assertIn("docs/team_leak.md", files)
            self.assertIn("packaging/mac/env_leak.sh", files)
            self.assertIn("clients/portable/plat/ios/Runner/AllLetter.xcconfig", files)
            self.assertNotIn("docs/team_prose.md", files)
            self.assertNotIn("clients/desktop/ui/src/__tests__/guard.test.ts", files)

        rc_real, payload_real, stdout_real, _ = run_check_arch("--all", root=REPO_ROOT, as_json=True)
        self._assert_real_repo_ok(rc_real, payload_real, stdout_real)
        assert payload_real is not None
        g13_real = find_gate(payload_real, "BF-ARCH-13")
        self.assertTrue(g13_real["passed"])
        self.assertEqual(len(g13_real["findings"]), 0)

    def test_b9_09_portable_alert_dialog_and_debug_print_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            bad_dart = root / "clients/portable/lib/ui/bad_dialog.dart"
            bad_dart.parent.mkdir(parents=True, exist_ok=True)
            bad_dart.write_text(
                "// AlertDialog( and debugPrint( in comments are ignored\n"
                "final s = 'AlertDialog( debugPrint(';\n"
                "Object build() { debugPrint('leak'); return AlertDialog(); }\n",
                encoding="utf-8",
            )
            ok_test = root / "clients/portable/test/widget_test.dart"
            ok_test.parent.mkdir(parents=True, exist_ok=True)
            ok_test.write_text(
                "void main() { debugPrint('ok'); AlertDialog(); }\n",
                encoding="utf-8",
            )

            rc, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc, 0)
            assert payload is not None
            g09 = find_gate(payload, "BF-ARCH-09")
            self.assertFalse(g09["passed"])
            msgs = "\n".join(f["message"] for f in g09["findings"])
            files = {f["file"] for f in g09["findings"]}
            self.assertIn("AlertDialog(", msgs)
            self.assertIn("debugPrint(", msgs)
            self.assertEqual(files, {"clients/portable/lib/ui/bad_dialog.dart"})

        rc_real, payload_real, stdout_real, _ = run_check_arch("--all", root=REPO_ROOT, as_json=True)
        self._assert_real_repo_ok(rc_real, payload_real, stdout_real)
        assert payload_real is not None
        g09_real = find_gate(payload_real, "BF-ARCH-09")
        self.assertTrue(g09_real["passed"])
        self.assertEqual(len(g09_real["findings"]), 0)

    def test_19_ui_store_circular_import_detector(self) -> None:
        # 1) Clean repo & clean synthetic DAG (including type-only back-edge) -> PASS
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)
            stores = root / "packages/core/state"
            (stores / "synth_dag_a.ts").write_text(
                "import { bVal } from './synth_dag_b';\n"
                "export interface AType { v: number; }\n"
                "export const aVal = bVal + 1;\n",
                encoding="utf-8",
            )
            (stores / "synth_dag_b.ts").write_text(
                "import type { AType } from './synth_dag_a';\n"
                "export const bVal = 41;\n"
                "export function mkA(): AType { return { v: bVal }; }\n",
                encoding="utf-8",
            )
            rc_ok, payload_ok, stdout_ok, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertEqual(rc_ok, 0, f"Clean store DAG with type-only back-edge must pass:\n{stdout_ok}")
            assert payload_ok is not None
            g01_ok = find_gate(payload_ok, "BF-ARCH-01")
            self.assertTrue(g01_ok["passed"])
            self.assertIn("UI store cycles=0", g01_ok["summary"])

            # 2) Inject synthetic runtime value cycle -> BF-ARCH-01 MUST FAIL
            (stores / "synth_cyc_a.ts").write_text(
                "import { cycB } from './synth_cyc_b';\n"
                "export const cycA = cycB + 1;\n",
                encoding="utf-8",
            )
            (stores / "synth_cyc_b.ts").write_text(
                "import { cycA } from './synth_cyc_a';\n"
                "export const cycB = cycA + 1;\n",
                encoding="utf-8",
            )
            rc_bad, payload_bad, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_bad, 0)
            assert payload_bad is not None
            g01_bad = find_gate(payload_bad, "BF-ARCH-01")
            self.assertFalse(g01_bad["passed"])
            msgs = "\n".join(f["message"] for f in g01_bad["findings"])
            self.assertIn("UI_STORE_CYCLE", msgs)
            self.assertIn("synth_cyc_a.ts -> synth_cyc_b.ts -> synth_cyc_a.ts", msgs)

            # 3) Direct check of 3-node cycle & .svelte <script> cycle via detector helper
            tools_dir = str(REPO_ROOT / "tools")
            if tools_dir not in sys.path:
                sys.path.insert(0, tools_dir)
            import check_arch as check_arch_mod  # type: ignore

            (stores / "synth_cyc_a.ts").unlink()
            (stores / "synth_cyc_b.ts").unlink()
            (stores / "tri_a.ts").write_text("export { b } from './tri_b';\n", encoding="utf-8")
            (stores / "tri_b.ts").write_text("import { c } from './tri_c.svelte';\nexport const b = c;\n", encoding="utf-8")
            (stores / "tri_c.svelte").write_text(
                "<script lang=\"ts\">\nimport { b } from './tri_a';\nexport const c = b;\n</script>\n<div>{c}</div>\n",
                encoding="utf-8",
            )
            _, tri_cycles = check_arch_mod.detect_ui_store_import_cycles(root)
            self.assertEqual(len(tri_cycles), 1, tri_cycles)
            self.assertIn("tri_a.ts -> tri_b.ts -> tri_c.svelte -> tri_a.ts", tri_cycles[0][2])

    def test_20_c_ceiling_skirting_default_enforced(self) -> None:
        # 1) Clean repo passes both default and --strict-skirting with 0 ceiling-skirting
        rc_clean, payload_clean, stdout_clean, _ = run_check_arch(
            "--all", "--strict-skirting", root=REPO_ROOT, as_json=True
        )
        self._assert_real_repo_ok(rc_clean, payload_clean, stdout_clean)
        assert payload_clean is not None
        self.assertEqual(payload_clean.get("ceiling_skirting"), [])
        g05_clean = find_gate(payload_clean, "BF-ARCH-05")
        self.assertTrue(g05_clean["passed"])
        self.assertIn("ceiling-skirting=0", g05_clean["summary"])

        # 2) C file in (1450, 1500] lines MUST fail BF-ARCH-05 by default (without --strict-skirting)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)
            skirt_c = root / "src/svc/sched/bf_sched_skirting_demo.c"
            skirt_c.write_text("/* skirting line */\n" * 1460, encoding="utf-8")
            rc_bad, payload_bad, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_bad, 0)
            assert payload_bad is not None
            g05_bad = find_gate(payload_bad, "BF-ARCH-05")
            self.assertFalse(g05_bad["passed"])
            msgs = "\n".join(f["message"] for f in g05_bad["findings"])
            self.assertIn("C_CEILING_SKIRTING", msgs)
            self.assertTrue(
                any("bf_sched_skirting_demo.c" in f["file"] for f in g05_bad["findings"])
            )

    def test_21_parse_args_and_help_percent_escaping(self) -> None:
        # Exercise argparse help formatting (--help triggers %-interpolation across all help strings,
        # catching Python 3.14 unescaped '%' ValueError even when run on older Python versions).
        rc_help, _, stdout_help, stderr_help = run_check_arch("--help", as_json=False)
        self.assertEqual(rc_help, 0, f"--help failed: stderr={stderr_help}")
        self.assertIn("--strict-skirting", stdout_help)
        self.assertIn(">95%", stdout_help)

        tools_dir = str(REPO_ROOT / "tools")
        if tools_dir not in sys.path:
            sys.path.insert(0, tools_dir)
        import check_arch as check_arch_mod  # type: ignore

        ns = check_arch_mod.parse_args(["--all", "--strict-skirting", "--strict-parasite", "--report-bloat"])
        self.assertTrue(ns.all)
        self.assertTrue(ns.strict_skirting)
        self.assertTrue(ns.strict_parasite)
        self.assertTrue(ns.report_bloat)

    def test_22_anti_parasite_default_enforced(self) -> None:
        # 1) Clean repo passes both default and compatible --strict-parasite with 0 parasites
        rc_clean, payload_clean, stdout_clean, _ = run_check_arch(
            "--all", "--strict-parasite", root=REPO_ROOT, as_json=True
        )
        self._assert_real_repo_ok(rc_clean, payload_clean, stdout_clean)
        assert payload_clean is not None
        g05_clean = find_gate(payload_clean, "BF-ARCH-05")
        self.assertTrue(g05_clean["passed"])
        self.assertEqual(g05_clean["known_parasites"], 0)
        self.assertEqual(g05_clean["parasite_hits"], [])

        # 2) Isolated repo: 0 parasites passes, adding parasite comment FAILS by default (0 allowed)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)
            clean_c = root / "src/svc/sched/bf_sched_clean_demo.c"
            clean_c.write_text('static const char *g_clean_lit = "外提自";\n', encoding="utf-8")
            rc_ok, payload_ok, _, _ = run_check_arch("--check-desktop-ui", root=root, as_json=True)
            self.assertEqual(rc_ok, 0)
            assert payload_ok is not None
            g05_ok = find_gate(payload_ok, "BF-ARCH-05")
            self.assertTrue(g05_ok["passed"])
            self.assertEqual(g05_ok["known_parasites"], 0)

            bad_c = root / "src/svc/sched/bf_sched_parasite_demo.c"
            bad_c.write_text(
                "/* 辅助函数（外提自 b4.c） */\nstatic int bf_sched_demo(void) { return 0; }\n",
                encoding="utf-8",
            )
            rc_bad, payload_bad, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_bad, 0)
            assert payload_bad is not None
            g05_bad = find_gate(payload_bad, "BF-ARCH-05")
            self.assertFalse(g05_bad["passed"])
            self.assertEqual(g05_bad["known_parasites"], 1)
            msgs = "\n".join(f["message"] for f in g05_bad["findings"])
            self.assertIn("ANTI_PARASITE", msgs)
            self.assertTrue(
                any("bf_sched_parasite_demo.c" in f["file"] for f in g05_bad["findings"])
            )

            # Compatible --strict-parasite flag remains accepted and also fails
            rc_strict, payload_strict, _, _ = run_check_arch(
                "--check-desktop-ui", "--strict-parasite", root=root, as_json=True
            )
            self.assertNotEqual(rc_strict, 0)
            assert payload_strict is not None
            g05_strict = find_gate(payload_strict, "BF-ARCH-05")
            self.assertFalse(g05_strict["passed"])
            self.assertEqual(g05_strict["known_parasites"], 1)

    def test_t2_m01_hard_lock_negative_injections(self) -> None:
        """T2-M01 Seam C hard-lock CLI negatives: N-ALLOW, N-BARREL, N-B23, N-B20 (default mode)."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_isolated_clean_repo(root)

            # 1) N-ALLOW: single-signed arch_fe_line_whitelist.json entry (missing qa_sign) MUST fail BF-ARCH-05
            wl_path = root / "tools/arch_fe_line_whitelist.json"
            wl_orig = wl_path.read_text(encoding="utf-8")
            long_ts = root / "packages/core/state/chat/n_allow_probe.ts"
            long_ts.write_text("export const x = 1;\n" * 520, encoding="utf-8")
            wl_path.write_text(
                json.dumps(
                    {
                        "version": 1,
                        "policy": "architect+independent_qa_dual_sign",
                        "entries": [
                            {
                                "file": "packages/core/state/chat/n_allow_probe.ts",
                                "approved_max_lines": 550,
                                "ticket": "BF-T2-M01",
                                "reason": "Single-sign negative probe",
                                "architect_sign": "#88488",
                            }
                        ],
                    }
                )
                + "\n",
                encoding="utf-8",
            )
            rc_al, p_al, _, _ = run_check_arch("--check-desktop-ui", root=root, as_json=True)
            self.assertNotEqual(rc_al, 0)
            assert p_al is not None
            g05_al = find_gate(p_al, "BF-ARCH-05")
            self.assertFalse(g05_al["passed"])
            self.assertTrue(any("FE_WHITELIST_INVALID" in f["message"] for f in g05_al["findings"]))
            long_ts.unlink()
            wl_path.write_text(wl_orig, encoding="utf-8")

            # 2) N-BARREL: deep cross-module import bypassing index.ts MUST fail BF-ARCH-27b
            barrel_probe = root / "packages/ui/src/components/common/BarrelBypassProbe.svelte"
            barrel_probe.write_text(
                "<script>import { sendChatMessage } from '@botflow/core/state/chat/send_message';</script>\n",
                encoding="utf-8",
            )
            rc_br, p_br, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_br, 0)
            assert p_br is not None
            g27_br = find_gate(p_br, "BF-ARCH-27")
            self.assertFalse(g27_br["passed"])
            self.assertTrue(any("BF-ARCH-27b" in f["message"] for f in g27_br["findings"]))
            barrel_probe.unlink()

            # 3) N-B23: fake || 0.28 / Math.max(0.06, ...) in compact shell MUST fail BF-ARCH-23
            b23_probe = root / "packages/ui/src/shells/compact/FakeContextProbe.svelte"
            b23_probe.write_text(
                "<script>const ratio = Math.max(0.06, raw || 0.28);</script>\n",
                encoding="utf-8",
            )
            rc_23, p_23, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_23, 0)
            assert p_23 is not None
            g23 = find_gate(p_23, "BF-ARCH-23")
            self.assertFalse(g23["passed"])
            self.assertTrue(any("COMPACT_DUAL_TRACK" in f["message"] for f in g23["findings"]))
            b23_probe.unlink()

            # 4) N-B20: setInterval in packages/core/state/ MUST fail BF-ARCH-20
            b20_probe = root / "packages/core/state/cluster/primary_redirector.ts"
            b20_orig = b20_probe.read_text(encoding="utf-8") if b20_probe.is_file() else None
            b20_probe.write_text(
                "export function badPoll(fn: () => void) { return setInterval(fn, 20000); }\n",
                encoding="utf-8",
            )
            rc_20, p_20, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_20, 0)
            assert p_20 is not None
            g20 = find_gate(p_20, "BF-ARCH-20")
            self.assertFalse(g20["passed"])
            self.assertTrue(any("FORBIDDEN_SET_INTERVAL" in f["message"] for f in g20["findings"]))
            if b20_orig is not None:
                b20_probe.write_text(b20_orig, encoding="utf-8")
            else:
                b20_probe.unlink()

    def test_t2_b2_sync_effect_and_hardcoded_color_negatives(self) -> None:
        """T2-R2 B2 CLI negatives & positive control: N-EFFECT-WRITE & N-HARDCODED-COLOR (BF-ARCH-27c)."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO_ROOT / "tools" / "arch_client_layers.json", root / "tools" / "arch_client_layers.json")
            for sub in (
                "packages/ui/src/styles",
                "packages/ui/src/components/chat",
                "packages/ui/src/shells/compact",
            ):
                (root / sub).mkdir(parents=True, exist_ok=True)

            # Positive: tokens in styles/tokens.css + var(--...) & async/cleanup $effect in component -> BF-ARCH-27 PASS
            (root / "packages/ui/src/styles/tokens.css").write_text(
                ":root { --bf-bg: #141416; --bf-fg: rgba(255, 255, 255, 0.9); }\n",
                encoding="utf-8",
            )
            (root / "packages/ui/src/components/chat/CleanProbe.svelte").write_text(
                "<script lang=\"ts\">\n"
                "  let open = $state(false);\n"
                "  $effect(() => {\n"
                "    const id = setTimeout(() => { open = true; }, 10);\n"
                "    return () => { clearTimeout(id); open = false; };\n"
                "  });\n"
                "</script>\n"
                "<style>.p { background: var(--bf-bg); color: var(--bf-fg); }</style>\n",
                encoding="utf-8",
            )
            rc_ok, p_ok, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert p_ok is not None
            g27_ok = find_gate(p_ok, "BF-ARCH-27")
            self.assertTrue(g27_ok["passed"], f"Clean styles/tokens.css + var(--...) must pass BF-ARCH-27: {g27_ok}")
            self.assertEqual(g27_ok["findings"], [])
            _ = rc_ok

            # Negative 1: N-EFFECT-WRITE (sync top-level $state write inside $effect) MUST fail-closed (exit != 0)
            eff_probe = root / "packages/ui/src/components/chat/EffectWriteProbe.svelte"
            eff_probe.write_text(
                "<script lang=\"ts\">\n"
                "  let { open }: { open: boolean } = $props();\n"
                "  let deviceListOpen = $state(false);\n"
                "  let switchDeviceNotice = $state<string | null>(null);\n"
                "  $effect(() => {\n"
                "    if (!open) { deviceListOpen = false; return; }\n"
                "    switchDeviceNotice = null;\n"
                "  });\n"
                "</script>\n",
                encoding="utf-8",
            )
            rc_eff, p_eff, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_eff, 0)
            assert p_eff is not None
            g27_eff = find_gate(p_eff, "BF-ARCH-27")
            self.assertFalse(g27_eff["passed"])
            eff_msgs = "\n".join(f["message"] for f in g27_eff["findings"])
            self.assertIn("BF-ARCH-27c", eff_msgs)
            self.assertIn("deviceListOpen", eff_msgs)
            self.assertIn("switchDeviceNotice", eff_msgs)
            eff_probe.unlink()

            # Negative 2: N-HARDCODED-COLOR (#ff0000 / rgb / hsl in component .svelte & shell .css) MUST fail-closed
            col_sv = root / "packages/ui/src/components/chat/ColorProbe.svelte"
            col_sv.write_text(
                "<style>.bad { color: #ff0000; background: rgb(255, 0, 0); border-color: hsl(0, 100%, 50%); }</style>\n",
                encoding="utf-8",
            )
            col_css = root / "packages/ui/src/shells/compact/color_probe.css"
            col_css.write_text(".bad-shell { background: #141416; }\n", encoding="utf-8")
            rc_col, p_col, _, _ = run_check_arch("--all", root=root, as_json=True)
            self.assertNotEqual(rc_col, 0)
            assert p_col is not None
            g27_col = find_gate(p_col, "BF-ARCH-27")
            self.assertFalse(g27_col["passed"])
            col_msgs = "\n".join(f["message"] for f in g27_col["findings"])
            self.assertIn("#ff0000", col_msgs)
            self.assertIn("rgb(255, 0, 0)", col_msgs)
            self.assertIn("hsl(0, 100%, 50%)", col_msgs)
            self.assertIn("#141416", col_msgs)
            col_sv.unlink()
            col_css.unlink()

            # Restored clean fixture passes BF-ARCH-27 again
            _, p_clean, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert p_clean is not None
            self.assertTrue(find_gate(p_clean, "BF-ARCH-27")["passed"])

    def test_23_bf_arch_02_l1_svc_biz_sql_forbidden(self) -> None:
        """T3-S4-1b-M4: BF-ARCH-02 blocks L2 biz table SQL references inside src/svc/."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src/svc/sec").mkdir(parents=True, exist_ok=True)
            (root / "src/svc/usage").mkdir(parents=True, exist_ok=True)

            bad_sec = root / "src/svc/sec/bad_l1_biz_sql.c"
            bad_sec.write_text(
                'static const char *q = "SELECT id FROM chat_proj WHERE id = ?";\n',
                encoding="utf-8",
            )
            bad_usage = root / "src/svc/usage/bad_l1_task_sql.c"
            bad_usage.write_text(
                'static const char *q = "SELECT uid FROM task_item WHERE id = ?";\n',
                encoding="utf-8",
            )

            _, payload, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert payload is not None
            g02 = find_gate(payload, "BF-ARCH-02")
            self.assertFalse(g02["passed"])
            msgs = "\n".join(f["message"] for f in g02["findings"])
            self.assertIn("L1_BIZ_SQL_FORBIDDEN", msgs)
            self.assertIn("chat_proj", msgs)
            self.assertIn("task_item", msgs)

            bad_sec.unlink()
            bad_usage.unlink()
            _, p_ok, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert p_ok is not None
            self.assertTrue(find_gate(p_ok, "BF-ARCH-02")["passed"])

    def test_24_bf_arch_29_l3_api_lock(self) -> None:
        """T3-S4-1b-M4: BF-ARCH-29 locks local_rpc/mcp_server at 0 and ratchets agent_acp/proxy."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            shutil.copytree(REPO_ROOT / "src/api", root / "src/api")

            # Baseline passes with exact Option-A ratchet counts
            _, p_base, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert p_base is not None
            g29_base = find_gate(p_base, "BF-ARCH-29")
            self.assertTrue(g29_base["passed"], f"Baseline BF-ARCH-29 should pass: {g29_base}")
            self.assertEqual(g29_base["counts"]["local_rpc"], {"create_table": 0, "dm_db_submit": 0, "dm_timer_init": 0})
            self.assertEqual(g29_base["counts"]["mcp_server"], {"create_table": 0, "dm_db_submit": 0, "dm_timer_init": 0})
            self.assertEqual(g29_base["counts"]["agent_acp"], {"create_table": 0, "dm_db_submit": 0, "dm_timer_init": 4})
            self.assertEqual(g29_base["counts"]["proxy"], {"create_table": 3, "dm_db_submit": 5, "dm_timer_init": 0})

            # 1) local_rpc hard-0 check: CREATE TABLE + dm_db_submit + dm_timer_init
            bad_rpc = root / "src/api/local_rpc/bad_l3_lock.c"
            bad_rpc.write_text(
                'static const char *ddl = "CREATE TABLE foo_tmp (id INT)";\n'
                "int f(void *a, void *b) { dm_db_submit(a, b, 0); return dm_timer_init(a, b); }\n",
                encoding="utf-8",
            )
            _, p1, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert p1 is not None
            g29_1 = find_gate(p1, "BF-ARCH-29")
            self.assertFalse(g29_1["passed"])
            m1 = "\n".join(f["message"] for f in g29_1["findings"])
            self.assertIn("create_table", m1)
            self.assertIn("dm_db_submit", m1)
            self.assertIn("dm_timer_init", m1)
            bad_rpc.unlink()

            # 2) mcp_server hard-0 check
            bad_mcp = root / "src/api/mcp_server/bad_mcp_db.c"
            bad_mcp.write_text("int f(void *a) { return dm_db_submit(a, 0, 0); }\n", encoding="utf-8")
            _, p2, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert p2 is not None
            self.assertFalse(find_gate(p2, "BF-ARCH-29")["passed"])
            bad_mcp.unlink()

            # 3) agent_acp ratchet check (5th dm_timer_init exceeds limit=4)
            bad_acp = root / "src/api/agent_acp/bad_acp_timer.c"
            bad_acp.write_text("int f(void *a, void *b) { return dm_timer_init(a, b); }\n", encoding="utf-8")
            _, p3, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert p3 is not None
            g29_3 = find_gate(p3, "BF-ARCH-29")
            self.assertFalse(g29_3["passed"])
            self.assertTrue(any("agent_acp" in f["message"] and "limit=4" in f["message"] for f in g29_3["findings"]))
            bad_acp.unlink()

            # 4) proxy ratchet check (4th CREATE TABLE & 6th dm_db_submit & 1st dm_timer_init)
            bad_proxy = root / "src/api/proxy/bad_proxy_ratchet.c"
            bad_proxy.write_text(
                'static const char *ddl = "CREATE TABLE proxy_extra (id INT)";\n'
                "int f(void *a, void *b) { dm_db_submit(a, b, 0); return dm_timer_init(a, b); }\n",
                encoding="utf-8",
            )
            _, p4, _, _ = run_check_arch("--all", root=root, as_json=True)
            assert p4 is not None
            g29_4 = find_gate(p4, "BF-ARCH-29")
            self.assertFalse(g29_4["passed"])
            m4 = "\n".join(f["message"] for f in g29_4["findings"])
            self.assertIn("limit=3", m4)
            self.assertIn("limit=5", m4)
            self.assertIn("dm_timer_init", m4)
            bad_proxy.unlink()


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(TestCheckArchGates)
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
